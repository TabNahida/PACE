#include "http2/hpack.hpp"

#include "http/field_compression.hpp"

#include <array>
#include <cstdint>
#include <limits>

namespace pace::http2
{
namespace
{
// The static table and Huffman code assignments are specified in RFC 7541, Appendices A and B.
struct static_field
{
    std::string_view name;
    std::string_view value;
};

constexpr std::array<static_field, 62> static_table{{
    {},
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
}};

constexpr std::size_t static_hash(std::string_view value)
{
    std::size_t hash = 0;
    for (unsigned char c : value)
    {
        hash = hash * 31 + c;
    }
    return hash % 128;
}

constexpr auto static_names = []
{
    std::array<std::size_t, 128> lookup{};
    for (std::size_t i = 1; i < static_table.size(); ++i)
    {
        const auto name = static_table[i].name;
        auto index = static_hash(name);
        while (lookup[index] != 0 && static_table[lookup[index]].name != name)
        {
            index = (index + 1) % lookup.size();
        }
        if (lookup[index] == 0)
        {
            lookup[index] = i;
        }
    }
    return lookup;
}();

std::size_t static_name_index(std::string_view name)
{
    auto index = static_hash(name);
    while (static_names[index] != 0 && static_table[static_names[index]].name != name)
    {
        index = (index + 1) % static_names.size();
    }
    return static_names[index];
}

using http::compression::write_integer;
using http::compression::write_string;

std::optional<std::size_t> read_integer(std::string_view& input, unsigned prefix)
{
    if (input.empty())
    {
        return {};
    }
    const auto mask = (1U << prefix) - 1;
    std::size_t result = static_cast<unsigned char>(input.front()) & mask;
    input.remove_prefix(1);
    if (result < mask)
    {
        return result;
    }
    for (unsigned shift = 0; !input.empty() && shift < std::numeric_limits<std::size_t>::digits; shift += 7)
    {
        const auto byte = static_cast<unsigned char>(input.front());
        input.remove_prefix(1);
        const auto part = std::size_t{byte} & 127;
        if (part > ((std::numeric_limits<std::size_t>::max() - result) >> shift))
        {
            return {};
        }
        result += part << shift;
        if (byte < 128)
        {
            return result;
        }
    }
    return {};
}

hpack_error append_string(std::string_view& input, std::string* output, std::size_t& size, std::size_t limit)
{
    const bool coded = !input.empty() && (static_cast<unsigned char>(input.front()) & 128) != 0;
    const auto length = read_integer(input, 7);
    if (!length || *length > input.size())
    {
        return hpack_error::invalid_encoding;
    }
    const auto value = input.substr(0, *length);
    input.remove_prefix(*length);
    if (coded)
    {
        return static_cast<hpack_error>(http::compression::decode_huffman(value, output, size, limit));
    }
    if (value.size() > limit)
    {
        return hpack_error::header_limit;
    }
    size = value.size();
    if (output)
    {
        output->append(value);
    }
    return hpack_error::none;
}

std::size_t field_size(const http::header_field& field)
{
    return field.name.size() + field.value.size() + 32;
}

} // namespace

bool hpack::sensitive(std::string_view name) noexcept
{
    return name == "authorization" || name == "proxy-authorization" || name == "cookie" || name == "set-cookie";
}

hpack::hpack(std::size_t table_limit)
    : capacity_(std::min<std::size_t>(table_limit, 4096))
    , limit_(table_limit)
{
}

void hpack::resize(std::size_t capacity)
{
    capacity_ = capacity;
    while (size_ > capacity_)
    {
        evict();
    }
}

void hpack::require_table_update()
{
    require_update_ = signaled_capacity_ > limit_;
}

void hpack::decoder_limit(std::size_t limit)
{
    limit_ = limit;
    require_table_update();
}

void hpack::encoder_limit(std::size_t limit)
{
    if (capacity_ != limit)
    {
        ++revision_;
        minimum_update_ = std::min(minimum_update_.value_or(limit), limit);
        resize(limit);
    }
}

std::size_t hpack::field_hash::operator()(const indexed_field& key) const noexcept
{
    const std::hash<std::string_view> hash;
    return hash(key.name) * 31 + hash(key.value);
}

void hpack::evict()
{
    const auto& field = entries_.back();
    if (!encoded_entries_.empty())
    {
        encoded_entries_.erase({field.name, field.value});
    }
    size_ -= field_size(field);
    entries_.pop_back();
}

void hpack::insert(const http::header_field& field, bool encoding)
{
    const auto bytes = field_size(field);
    if (bytes > capacity_)
    {
        encoded_entries_.clear();
        entries_.clear();
        size_ = 0;
        return;
    }
    while (size_ > capacity_ - bytes)
    {
        evict();
    }
    entries_.push_front(field);
    if (encoding)
    {
        ++revision_;
        const auto& inserted = entries_.front();
        encoded_entries_.emplace(indexed_field{inserted.name, inserted.value}, ++inserted_);
    }
    size_ += bytes;
}

std::optional<indexed_field> hpack::lookup(std::size_t index) const
{
    if (index == 0)
    {
        return {};
    }
    if (index < static_table.size())
    {
        const auto [name, value] = static_table[index];
        return indexed_field{name, value};
    }
    index -= static_table.size();
    if (index < entries_.size())
    {
        return indexed_field{entries_[index].name, entries_[index].value};
    }
    return {};
}

bool hpack::decode_views(
    std::string_view input,
    std::size_t list_limit,
    std::size_t decoded_limit,
    std::size_t field_limit,
    hpack_field_block& block
) const
{
    constexpr std::size_t max_input = 256;
    if (require_update_ || input.size() > max_input)
    {
        return false;
    }
    block.count = 0;
    block.list_size = 0;

    // Each encoded byte emits at most two characters. A field needs at least one byte.
    static_assert(2 * max_input <= std::numeric_limits<std::uint16_t>::max());

    // Offsets survive growth of the shared buffer. Publish views only after the
    // last append, so a move out of the string's inline storage is safe.
    struct literal
    {
        std::uint16_t field, size;
    };

    std::array<literal, std::tuple_size_v<decltype(block.entries)>> literals{};
    std::size_t count = 0;
    block.literals.clear();
    while (!input.empty())
    {
        const auto first = static_cast<unsigned char>(input.front());
        const bool indexed = (first & 128) != 0;
        if ((!indexed && (first & 0xf0) != 0) || list_limit < 32
            || block.count == std::min(field_limit, block.entries.size()))
        {
            return false;
        }
        const auto index = read_integer(input, indexed ? 7 : 4);
        auto field = index ? lookup(*index) : std::nullopt;
        const auto limit = std::min(list_limit - 32, decoded_limit);
        if (!field || field->name.size() > limit)
        {
            return false;
        }
        std::size_t size = 0;
        if (indexed)
        {
            size = field->value.size();
            if (size > limit - field->name.size())
            {
                return false;
            }
        }
        else
        {
            if (append_string(input, &block.literals, size, limit - field->name.size()) != hpack_error::none)
            {
                return false;
            }
            literals[count++] = {static_cast<std::uint16_t>(block.count), static_cast<std::uint16_t>(size)};
        }
        const auto bytes = field->name.size() + size;
        block.entries[block.count++] = *field;
        block.list_size += bytes + 32;
        list_limit -= bytes + 32;
        decoded_limit -= bytes;
    }
    std::string_view values = block.literals;
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto [field, size] = literals[i];
        block.entries[field].value = values.substr(0, size);
        values.remove_prefix(size);
    }
    return true;
}

hpack_result hpack::decode(
    std::string_view input,
    std::size_t list_limit,
    std::size_t decoded_limit,
    std::size_t field_limit,
    bool keep_fields
)
{
    hpack_result result;
    if (require_update_ && (input.empty() || (static_cast<unsigned char>(input.front()) & 224) != 32))
    {
        return {{}, hpack_error::invalid_encoding};
    }
    if (keep_fields)
    {
        result.fields.reserve(std::min({input.size(), field_limit, std::size_t{8}}));
    }
    std::size_t field_count = 0;
    while (!input.empty())
    {
        const auto first = static_cast<unsigned char>(input.front());
        const bool indexed = (first & 128) != 0;
        const bool insert_field = !indexed && (first & 64) != 0;
        if (!indexed && !insert_field && (first & 32) != 0)
        {
            const auto size = read_integer(input, 5);
            if (field_count != 0 || !size || *size > limit_)
            {
                return {{}, hpack_error::invalid_encoding};
            }
            resize(*size);
            signaled_capacity_ = *size;
            require_update_ = false;
            continue;
        }
        if (field_count++ == field_limit || list_limit < 32)
        {
            return {{}, hpack_error::header_limit};
        }
        list_limit -= 32;
        const auto available = std::min(list_limit, decoded_limit);
        const auto index = read_integer(input, indexed ? 7 : insert_field ? 6 : 4);
        if (!index)
        {
            return {{}, hpack_error::invalid_encoding};
        }
        http::header_field field;
        field.never_index = !indexed && !insert_field && (first & 16) != 0;
        // Discarded sections still validate every representation and update the dynamic table.
        const bool materialize = keep_fields || insert_field;
        std::size_t name_size = 0;
        std::size_t value_size = 0;
        if (*index != 0 || indexed)
        {
            auto entry = lookup(*index);
            if (!entry)
            {
                return {{}, hpack_error::invalid_encoding};
            }
            name_size = entry->name.size();
            if (name_size > available || (indexed && entry->value.size() > available - name_size))
            {
                return {{}, hpack_error::header_limit};
            }
            if (materialize)
            {
                field.name.assign(entry->name);
            }
            if (indexed)
            {
                value_size = entry->value.size();
                if (keep_fields)
                {
                    field.value.assign(entry->value);
                }
            }
        }
        else if (
            const auto error = append_string(input, materialize ? &field.name : nullptr, name_size, available);
            error != hpack_error::none
        )
        {
            return {{}, error};
        }
        if (!indexed)
        {
            if (const auto error =
                    append_string(input, materialize ? &field.value : nullptr, value_size, available - name_size);
                error != hpack_error::none)
            {
                return {{}, error};
            }
        }
        if (insert_field)
        {
            insert(field);
        }
        const auto decoded = name_size + value_size;
        list_limit -= decoded;
        decoded_limit -= decoded;
        result.list_size += decoded + 32;
        if (keep_fields)
        {
            result.fields.push_back(std::move(field));
        }
    }
    return result;
}

std::string hpack::encode(const http::header_map& fields)
{
    return encode_fields(fields, false);
}

std::string hpack::encode_fields(const http::header_map& fields, bool index_date)
{
    std::string result;
    if (minimum_update_)
    {
        write_integer(result, *minimum_update_, 5, 32);
        if (*minimum_update_ != capacity_)
        {
            write_integer(result, capacity_, 5, 32);
        }
        ++revision_;
        minimum_update_.reset();
    }
    for (const auto& field : fields)
    {
        const bool secret = field.never_index || sensitive(field.name);
        const auto name_index = static_name_index(field.name);
        std::size_t exact_index = 0;
        if (!secret && name_index != 0)
        {
            for (auto i = name_index; i < static_table.size() && static_table[i].name == field.name; ++i)
            {
                if (static_table[i].value == field.value)
                {
                    exact_index = i;
                    break;
                }
            }
        }
        const bool literal_date = field.name == "date" && !index_date;
        if (!secret && exact_index == 0 && !literal_date)
        {
            const auto match = encoded_entries_.find({field.name, field.value});
            if (match != encoded_entries_.end())
            {
                exact_index = static_table.size() + inserted_ - match->second;
            }
        }
        if (exact_index != 0)
        {
            write_integer(result, exact_index, 7, 128);
            continue;
        }
        const bool index = !secret && !literal_date && field_size(field) <= capacity_;
        write_integer(result, name_index, index ? 6 : 4, secret ? 16 : index ? 64 : 0);
        if (name_index == 0)
        {
            write_string(result, field.name);
        }
        write_string(result, field.value);
        if (index)
        {
            insert(field, true);
        }
    }
    return result;
}

std::string_view hpack::encode(const http::header_map& fields, hpack_encoding& cached)
{
    if (cached.revision != revision_)
    {
        const auto before = revision_;
        // Promote a generated Date only after this exact head repeats in the same second.
        // A new Date costs 65 table bytes. Avoid churning small tables and retain the first
        // literal only long enough to tell a repeat from a one-off response.
        constexpr std::size_t minimum_date_table = 512;
        const bool promote = cached.generated_date && capacity_ >= minimum_date_table;
        const bool first = promote && cached.bytes.empty();
        cached.bytes = encode_fields(fields, promote && !first);
        // Replaying an insertion or a size update would change the peer's table.
        if (!first && before == revision_)
        {
            cached.revision = revision_;
        }
        else
        {
            cached.revision.reset();
        }
    }
    return cached.bytes;
}
} // namespace pace::http2
