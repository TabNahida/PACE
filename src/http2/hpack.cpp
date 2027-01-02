#include "http2/hpack.hpp"

#include "http/field_compression.hpp"
#include "http/header_storage.hpp"
#include "http/multiplex_fields.hpp"
#include "http/url.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <vector>

namespace pace::http2
{
namespace
{
constexpr std::size_t minimum_date_table = 512;
constexpr std::size_t max_compact_input = 256;

// RFC 7541 Appendix A. Only complete indexed fields can supply a
// checked value. Checked methods here are GET and POST, never HEAD or CONNECT.
constexpr std::array<hpack_entry<std::string_view>, 62> static_table{{
    {},
    {":authority", ""},
    {":method", "GET", hpack_name::method | hpack_name::checked},
    {":method", "POST", hpack_name::method | hpack_name::checked},
    {":path", "/", hpack_name::path | hpack_name::checked},
    {":path", "/index.html", hpack_name::path | hpack_name::checked},
    {":scheme", "http", hpack_name::scheme | hpack_name::checked},
    {":scheme", "https", hpack_name::scheme | hpack_name::checked},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate", hpack_name::regular | hpack_name::checked},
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
    {"content-type", "", hpack_name::regular | hpack_name::checked},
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
    {"user-agent", "", hpack_name::regular | hpack_name::checked},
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

struct encoded_string
{
    std::string_view bytes;
    bool coded;
};

std::optional<encoded_string> read_string(std::string_view& input)
{
    const bool coded = !input.empty() && (static_cast<unsigned char>(input.front()) & 128U) != 0;
    const auto length = read_integer(input, 7);
    if (!length || *length > input.size())
    {
        return {};
    }
    const auto bytes = input.substr(0, *length);
    input.remove_prefix(*length);
    return encoded_string{bytes, coded};
}

hpack_error append_string(std::string_view& input, std::string* output, std::size_t& size, std::size_t limit)
{
    const auto literal = read_string(input);
    if (!literal)
    {
        return hpack_error::invalid_encoding;
    }
    if (literal->coded)
    {
        return static_cast<hpack_error>(http::compression::decode_huffman(literal->bytes, output, size, limit));
    }
    if (literal->bytes.size() > limit)
    {
        return hpack_error::header_limit;
    }
    size = literal->bytes.size();
    if (output)
    {
        output->append(literal->bytes);
    }
    return hpack_error::none;
}

bool read_literal_view(
    std::string_view& input,
    std::string& scratch,
    std::size_t& used,
    std::string_view& value,
    std::size_t limit
)
{
    const auto literal = read_string(input);
    if (!literal)
    {
        return false;
    }
    const auto bytes = literal->bytes;
    if (bytes.empty())
    {
        value = "";
        return true;
    }
    // Each encoded byte emits at most two characters. Size once for the
    // remaining section before publishing a view into the shared storage.
    if (used == 0)
    {
        const auto bound = 2 * (input.size() + bytes.size());
        if (scratch.size() < bound)
        {
            scratch.resize(bound);
        }
    }
    auto space = std::span(scratch).subspan(used);
    if (literal->coded)
    {
        // A compact section always fits. Never publish a view into spill.
        std::string spill;
        if (http::compression::decode_huffman_view(bytes, space, spill, value, limit)
                != http::compression::string_error::none
            || value.data() != space.data())
        {
            return false;
        }
    }
    else
    {
        if (bytes.size() > limit)
        {
            return false;
        }
        std::copy(bytes.begin(), bytes.end(), space.begin());
        value = {space.data(), bytes.size()};
    }
    used += value.size();
    return true;
}

// Defer Huffman decoding until the complete pseudo-field set is known.
// No view into the compressed input or this scratch buffer can escape.
bool assign_request_path(encoded_string path, bool checked, std::string& target, std::size_t limit)
{
    if (path.coded)
    {
        // Each transition writes at most two bytes. Only the initialized
        // prefix returned by the decoder is copied into the request.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
        std::array<char, 2 * max_compact_input> decoded;
        std::string spill;
        std::string_view value;
        if (http::compression::decode_huffman_view(path.bytes, decoded, spill, value, limit)
            != http::compression::string_error::none)
        {
            return false;
        }
        http::detail::idle_targets::assign(target, value);
    }
    else
    {
        if (path.bytes.size() > limit)
        {
            return false;
        }
        http::detail::idle_targets::assign(target, path.bytes);
    }
    return checked || http::multiplex_fields::valid_path(target, {});
}

std::size_t field_size(const auto& field)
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
    auto& entry = entries_.emplace_front(field.name, field.value);
    if (!encoding)
    {
        // This property belongs to the immutable table entry. An invalid
        // field still updates HPACK even when HTTP rejects the stream.
        if (entry.kind == hpack_name::authority && http::http_url::is_origin_site(entry.value))
        {
            entry.kind |= hpack_name::checked | hpack_name::site;
        }
        else if (
            (entry.kind == hpack_name::regular && http::multiplex_fields::valid_field_value(entry.value))
            || (entry.kind == hpack_name::authority && !entry.value.starts_with('[')
                && http::multiplex_fields::valid_authority_field(entry.value))
        )
        {
            entry.kind |= hpack_name::checked;
        }
    }
    else
    {
        ++revision_;
        const auto& inserted = entries_.front();
        encoded_entries_.emplace(indexed_field{inserted.name, inserted.value}, ++inserted_);
    }
    size_ += bytes;
}

std::optional<indexed_field> hpack::lookup(std::size_t index, std::uint8_t* kind) const
{
    if (index == 0)
    {
        return {};
    }
    const auto borrow = [kind](const auto& field)
    {
        if (kind)
        {
            *kind = field.kind;
        }
        return indexed_field{field.name, field.value};
    };
    if (index < static_table.size())
    {
        return borrow(static_table[index]);
    }
    index -= static_table.size();
    if (index < entries_.size())
    {
        return borrow(entries_[index]);
    }
    return {};
}

// Read-only sections may reference a whole entry or only its name.
// Leave table changes and never-indexed fields to the full decoder.
PACE_ALWAYS_INLINE std::optional<indexed_field> hpack::read_reference(
    std::string_view& input,
    std::uint8_t& kind,
    bool& literal
) const
{
    const auto first = static_cast<unsigned char>(input.front());
    literal = (first & 128U) == 0;
    if (!literal && first != 0xff)
    {
        input.remove_prefix(1);
        return lookup(first & 127U, &kind);
    }
    if (literal && (first & 0xf0U) != 0)
    {
        return {};
    }
    const auto index = read_integer(input, literal ? 4 : 7);
    const auto item = index ? lookup(*index, &kind) : std::nullopt;
    if (item && literal)
    {
        // A literal with an indexed name supplies its own unchecked value.
        kind &= ~static_cast<unsigned>(hpack_name::value_flags);
    }
    return item;
}

bool hpack::compact_section(std::string_view input) const
{
    // Each field borrows at most one table entry. Allow room for a
    // literal value (at most two bytes per input byte), a static name
    // and the list overhead even if every field repeats the same entry.
    constexpr auto max_entry = std::numeric_limits<std::size_t>::max() / hpack_field_block::capacity;
    return !require_update_ && input.size() <= max_compact_input && size_ <= max_entry - 2 * max_compact_input - 32;
}

bool hpack::decode_views(
    std::string_view input,
    std::size_t list_limit,
    std::size_t decoded_limit,
    std::size_t field_limit,
    hpack_field_block& block
) const
{
    if (!compact_section(input))
    {
        return false;
    }
    block.count = 0;
    block.list_size = 0;
    const auto fields = std::min(field_limit, block.entries.size());
    std::size_t total = 0;
    std::size_t used = 0;
    std::size_t count = 0;
    while (!input.empty())
    {
        if (count == fields)
        {
            return false;
        }
        bool literal = false;
        const auto item = read_reference(input, block.kinds[count], literal);
        if (!item)
        {
            return false;
        }
        auto& field = block.entries[count];
        field = *item;
        if (literal
            && !read_literal_view(input, block.literals, used, field.value, std::min(list_limit, decoded_limit)))
        {
            return false;
        }
        total += field.name.size() + field.value.size();
        ++count;
    }
    // Nothing has been published and the dynamic table is unchanged.
    // On failure the full decoder retains its usual error precedence.
    const auto list_size = total + 32 * count;
    if (total > decoded_limit || list_size > list_limit)
    {
        return false;
    }
    block.count = count;
    block.list_size = list_size;
    return true;
}

void hpack_request::prepare_headers(http::header_map& headers, std::size_t count)
{
    if (auto* fields = http::detail::header_storage::descriptors(headers))
    {
        fields->resize(count);
    }
    else if (count == 1)
    {
        headers.push_back({});
    }
    else
    {
        http::detail::idle_headers::local().take(headers, count);
    }
}

bool hpack::decode_request(
    std::string_view input,
    std::size_t list_limit,
    std::size_t decoded_limit,
    std::size_t field_limit,
    hpack_request& row
) const
{
    using names = hpack_name;
    constexpr std::size_t pseudo = 4;
    if (!compact_section(input) || field_limit < pseudo || list_limit < 32 * pseudo)
    {
        return false;
    }
    unsigned mask = 0;
    std::string_view method;
    std::string_view scheme;
    std::string_view authority;
    encoded_string path{};
    bool checked_path = false;
    for (std::size_t i = 0; i < pseudo; ++i)
    {
        if (input.empty())
        {
            return false;
        }
        std::uint8_t kind = 0;
        bool literal = false;
        const auto field = read_reference(input, kind, literal);
        if (!field)
        {
            return false;
        }
        const auto role = names::roles[kind];
        mask |= role;
        switch (role & names::required)
        {
            case names::method_role:
                method = field->value;
                break;
            case names::scheme_role:
                scheme = field->value;
                break;
            case names::path_role:
                if (literal)
                {
                    const auto value = read_string(input);
                    if (!value)
                    {
                        return false;
                    }
                    path = *value;
                }
                else
                {
                    path = {field->value, false};
                    checked_path = kind != names::path;
                }
                break;
            case names::authority_role:
                authority = field->value;
                break;
            default:
                return false;
        }
    }
    // A literal or table change after the pseudo-fields needs full
    // validation. Detect it before decoding a potentially long path.
    if ((mask & names::required) != names::required
        || (!input.empty() && (static_cast<unsigned char>(input.front()) & 128U) == 0))
    {
        return false;
    }
    // Exactly one of each pseudo-field. The list charge uses the wire
    // name :authority, even though the application receives Host.
    constexpr auto names_size = names::pseudo[names::method].size() + names::pseudo[names::scheme].size()
                                + names::pseudo[names::path].size() + names::pseudo[names::authority].size();
    auto bytes = names_size + method.size() + scheme.size() + authority.size();
    const auto limit = std::min(decoded_limit, list_limit - 32 * pseudo);
    auto& request = row.request;
    if (bytes > limit || !assign_request_path(path, checked_path, request.target, limit - bytes))
    {
        return false;
    }
    bytes += request.target.size();
    request.method.append(method);
    // Only the indexed values http and https carry the scheme role.
    row.port = scheme.size() == 5 ? 443 : 80;
    row.site = (mask & names::site) != 0;

    // Each remaining field takes at least one byte. Keep the first
    // slot for :authority and trim any excess after extended indices.
    const auto slots = std::min(input.size(), std::min(field_limit, hpack_field_block::capacity) - pseudo);
    auto& headers = request.headers;
    if (headers.size() != slots + 1)
    {
        hpack_request::prepare_headers(headers, slots + 1);
    }
    auto* next = headers.begin();
    hpack_request::append_header(next, "host", authority);
    std::size_t count = 0;
    while (!input.empty())
    {
        std::uint8_t kind = 0;
        bool literal = false;
        const auto field = read_reference(input, kind, literal);
        if (!field || literal || kind != (names::regular | names::checked) || count == slots)
        {
            return false;
        }
        ++count;
        bytes += field->name.size() + field->value.size();
        if (bytes > decoded_limit || bytes + 32 * (pseudo + count) > list_limit)
        {
            return false;
        }
        hpack_request::append_header(next, field->name, field->value);
    }
    if (count != slots)
    {
        http::detail::header_storage::descriptors(headers)->resize(count + 1);
    }
    row.fields = static_cast<std::uint8_t>(pseudo + count);
    row.list_size = bytes + 32 * (pseudo + count);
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
    // Each field takes at least one byte. Decode into a vector only when
    // multiple retained fields are possible. Discarded sections still
    // process dynamic table inserts and check all limits.
    if (keep_fields && input.size() > 1 && field_limit > 1)
    {
        return decode_fields<true>(input, list_limit, decoded_limit, field_limit);
    }
    return decode_fields<false>(input, list_limit, decoded_limit, field_limit, keep_fields);
}

template <bool multiple>
hpack_result hpack::decode_fields(
    std::string_view input,
    std::size_t list_limit,
    std::size_t decoded_limit,
    std::size_t field_limit,
    bool keep_single
)
{
    const bool keep_fields = multiple || keep_single;
    hpack_result result;
    if (require_update_ && (input.empty() || (static_cast<unsigned char>(input.front()) & 224) != 32))
    {
        return {{}, hpack_error::invalid_encoding};
    }
    // Decode straight into the final vector. A dynamic table insertion
    // can evict the source of either string, so copy before inserting.
    std::vector<http::header_field> owned;
    if constexpr (multiple)
    {
        owned.reserve(std::min({input.size(), field_limit, std::size_t{8}}));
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
        http::header_field single;
        auto& field = multiple ? owned.emplace_back() : single;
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
                field.name.append(entry->name);
            }
            if (indexed)
            {
                value_size = entry->value.size();
                if (keep_fields)
                {
                    field.value.append(entry->value);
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
        if (!multiple && keep_single)
        {
            result.fields.push_back(std::move(single));
        }
    }
    if constexpr (multiple)
    {
        http::detail::header_storage::take(result.fields, owned);
    }
    return result;
}

std::string hpack::encode(const http::header_map& fields)
{
    // A final field section often has just one field. Try the newest
    // dynamic entries before hashing its name and value. Only an encoder
    // table with no pending size update can emit the index on its own.
    constexpr std::size_t recent = 4;
    static_assert(static_table.size() + recent <= 127);
    if (fields.size() == 1 && !minimum_update_ && !entries_.empty() && encoded_entries_.size() == entries_.size())
    {
        const auto& field = fields[0];
        if (!field.never_index && field.name != "date" && !sensitive(field.name))
        {
            const auto count = std::min(recent, entries_.size());
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto& entry = entries_[i];
                if (entry.value == field.value && entry.name == field.name)
                {
                    return {static_cast<char>(128U | (static_table.size() + i))};
                }
            }
        }
    }
    return encode_fields(fields, false);
}

std::string hpack::encode_fields(
    const http::header_map& fields,
    bool index_date,
    hpack_indices* hints,
    bool preserve_table
)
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
            if (hints && exact_index < 127 && hints->count < hints->positions.size())
            {
                hints->positions[hints->count++] = static_cast<std::uint8_t>(exact_index);
            }
            write_integer(result, exact_index, 7, 128);
            continue;
        }
        // A missing length on a repeated head can evict its much larger
        // validators. Its short decimal value has a static name, so send
        // it literally instead. Existing indices were used above.
        const bool index = !secret && !literal_date && !(preserve_table && field.name == "content-length")
                           && field_size(field) <= capacity_;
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

std::string hpack::encode(const http::header_map& fields, hpack_indices& hints)
{
    if (hints.count && hints.revision == revision_ && hints.count == fields.size())
    {
        // Every field still has a single-byte index. Generate a new block.
        if (hints.count == hints.positions.size())
        {
            auto block = hints.positions;
            for (auto& index : block)
            {
                index |= 128U;
            }
            return {reinterpret_cast<const char*>(block.data()), block.size()};
        }
        std::string result(hints.count, '\0');
        for (unsigned i = 0; i < hints.count; ++i)
        {
            result[i] = static_cast<char>(128U | hints.positions[i]);
        }
        return result;
    }
    hints.count = 0;
    hints.revision = revision_;
    const bool index_date = hints.generated_date && hints.seen && capacity_ >= minimum_date_table;
    hints.seen = true;
    auto result = encode_fields(fields, index_date, &hints);
    if (hints.revision != revision_ || hints.count != fields.size())
    {
        hints.count = 0;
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
        const bool promote = cached.generated_date && capacity_ >= minimum_date_table;
        const bool first = promote && cached.bytes.empty();
        // Detect pressure only after eviction, when the previous encoding
        // of this same head could not be reused. Give a resized table its
        // usual chance to index every eligible field.
        const bool preserve =
            !cached.bytes.empty() && !cached.revision && inserted_ > entries_.size() && !minimum_update_;
        cached.bytes = encode_fields(fields, promote && !first, nullptr, preserve);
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
