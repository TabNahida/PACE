#include "http2/hpack.hpp"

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

struct huffman_code
{
    std::uint32_t bits;
    unsigned length;
};

constexpr std::array<huffman_code, 257> huffman_codes{{
    {0x1ff8, 13},    {0x7fffd8, 23},   {0xfffffe2, 28}, {0xfffffe3, 28}, {0xfffffe4, 28},  {0xfffffe5, 28},
    {0xfffffe6, 28}, {0xfffffe7, 28},  {0xfffffe8, 28}, {0xffffea, 24},  {0x3ffffffc, 30}, {0xfffffe9, 28},
    {0xfffffea, 28}, {0x3ffffffd, 30}, {0xfffffeb, 28}, {0xfffffec, 28}, {0xfffffed, 28},  {0xfffffee, 28},
    {0xfffffef, 28}, {0xffffff0, 28},  {0xffffff1, 28}, {0xffffff2, 28}, {0x3ffffffe, 30}, {0xffffff3, 28},
    {0xffffff4, 28}, {0xffffff5, 28},  {0xffffff6, 28}, {0xffffff7, 28}, {0xffffff8, 28},  {0xffffff9, 28},
    {0xffffffa, 28}, {0xffffffb, 28},  {0x14, 6},       {0x3f8, 10},     {0x3f9, 10},      {0xffa, 12},
    {0x1ff9, 13},    {0x15, 6},        {0xf8, 8},       {0x7fa, 11},     {0x3fa, 10},      {0x3fb, 10},
    {0xf9, 8},       {0x7fb, 11},      {0xfa, 8},       {0x16, 6},       {0x17, 6},        {0x18, 6},
    {0x0, 5},        {0x1, 5},         {0x2, 5},        {0x19, 6},       {0x1a, 6},        {0x1b, 6},
    {0x1c, 6},       {0x1d, 6},        {0x1e, 6},       {0x1f, 6},       {0x5c, 7},        {0xfb, 8},
    {0x7ffc, 15},    {0x20, 6},        {0xffb, 12},     {0x3fc, 10},     {0x1ffa, 13},     {0x21, 6},
    {0x5d, 7},       {0x5e, 7},        {0x5f, 7},       {0x60, 7},       {0x61, 7},        {0x62, 7},
    {0x63, 7},       {0x64, 7},        {0x65, 7},       {0x66, 7},       {0x67, 7},        {0x68, 7},
    {0x69, 7},       {0x6a, 7},        {0x6b, 7},       {0x6c, 7},       {0x6d, 7},        {0x6e, 7},
    {0x6f, 7},       {0x70, 7},        {0x71, 7},       {0x72, 7},       {0xfc, 8},        {0x73, 7},
    {0xfd, 8},       {0x1ffb, 13},     {0x7fff0, 19},   {0x1ffc, 13},    {0x3ffc, 14},     {0x22, 6},
    {0x7ffd, 15},    {0x3, 5},         {0x23, 6},       {0x4, 5},        {0x24, 6},        {0x5, 5},
    {0x25, 6},       {0x26, 6},        {0x27, 6},       {0x6, 5},        {0x74, 7},        {0x75, 7},
    {0x28, 6},       {0x29, 6},        {0x2a, 6},       {0x7, 5},        {0x2b, 6},        {0x76, 7},
    {0x2c, 6},       {0x8, 5},         {0x9, 5},        {0x2d, 6},       {0x77, 7},        {0x78, 7},
    {0x79, 7},       {0x7a, 7},        {0x7b, 7},       {0x7ffe, 15},    {0x7fc, 11},      {0x3ffd, 14},
    {0x1ffd, 13},    {0xffffffc, 28},  {0xfffe6, 20},   {0x3fffd2, 22},  {0xfffe7, 20},    {0xfffe8, 20},
    {0x3fffd3, 22},  {0x3fffd4, 22},   {0x3fffd5, 22},  {0x7fffd9, 23},  {0x3fffd6, 22},   {0x7fffda, 23},
    {0x7fffdb, 23},  {0x7fffdc, 23},   {0x7fffdd, 23},  {0x7fffde, 23},  {0xffffeb, 24},   {0x7fffdf, 23},
    {0xffffec, 24},  {0xffffed, 24},   {0x3fffd7, 22},  {0x7fffe0, 23},  {0xffffee, 24},   {0x7fffe1, 23},
    {0x7fffe2, 23},  {0x7fffe3, 23},   {0x7fffe4, 23},  {0x1fffdc, 21},  {0x3fffd8, 22},   {0x7fffe5, 23},
    {0x3fffd9, 22},  {0x7fffe6, 23},   {0x7fffe7, 23},  {0xffffef, 24},  {0x3fffda, 22},   {0x1fffdd, 21},
    {0xfffe9, 20},   {0x3fffdb, 22},   {0x3fffdc, 22},  {0x7fffe8, 23},  {0x7fffe9, 23},   {0x1fffde, 21},
    {0x7fffea, 23},  {0x3fffdd, 22},   {0x3fffde, 22},  {0xfffff0, 24},  {0x1fffdf, 21},   {0x3fffdf, 22},
    {0x7fffeb, 23},  {0x7fffec, 23},   {0x1fffe0, 21},  {0x1fffe1, 21},  {0x3fffe0, 22},   {0x1fffe2, 21},
    {0x7fffed, 23},  {0x3fffe1, 22},   {0x7fffee, 23},  {0x7fffef, 23},  {0xfffea, 20},    {0x3fffe2, 22},
    {0x3fffe3, 22},  {0x3fffe4, 22},   {0x7ffff0, 23},  {0x3fffe5, 22},  {0x3fffe6, 22},   {0x7ffff1, 23},
    {0x3ffffe0, 26}, {0x3ffffe1, 26},  {0xfffeb, 20},   {0x7fff1, 19},   {0x3fffe7, 22},   {0x7ffff2, 23},
    {0x3fffe8, 22},  {0x1ffffec, 25},  {0x3ffffe2, 26}, {0x3ffffe3, 26}, {0x3ffffe4, 26},  {0x7ffffde, 27},
    {0x7ffffdf, 27}, {0x3ffffe5, 26},  {0xfffff1, 24},  {0x1ffffed, 25}, {0x7fff2, 19},    {0x1fffe3, 21},
    {0x3ffffe6, 26}, {0x7ffffe0, 27},  {0x7ffffe1, 27}, {0x3ffffe7, 26}, {0x7ffffe2, 27},  {0xfffff2, 24},
    {0x1fffe4, 21},  {0x1fffe5, 21},   {0x3ffffe8, 26}, {0x3ffffe9, 26}, {0xffffffd, 28},  {0x7ffffe3, 27},
    {0x7ffffe4, 27}, {0x7ffffe5, 27},  {0xfffec, 20},   {0xfffff3, 24},  {0xfffed, 20},    {0x1fffe6, 21},
    {0x3fffe9, 22},  {0x1fffe7, 21},   {0x1fffe8, 21},  {0x7ffff3, 23},  {0x3fffea, 22},   {0x3fffeb, 22},
    {0x1ffffee, 25}, {0x1ffffef, 25},  {0xfffff4, 24},  {0xfffff5, 24},  {0x3ffffea, 26},  {0x7ffff4, 23},
    {0x3ffffeb, 26}, {0x7ffffe6, 27},  {0x3ffffec, 26}, {0x3ffffed, 26}, {0x7ffffe7, 27},  {0x7ffffe8, 27},
    {0x7ffffe9, 27}, {0x7ffffea, 27},  {0x7ffffeb, 27}, {0xffffffe, 28}, {0x7ffffec, 27},  {0x7ffffed, 27},
    {0x7ffffee, 27}, {0x7ffffef, 27},  {0x7fffff0, 27}, {0x3ffffee, 26}, {0x3fffffff, 30},
}};

struct huffman_node
{
    std::array<unsigned, 2> next{};
    int symbol = -1;
};

constexpr auto make_huffman_tree()
{
    std::array<huffman_node, 513> tree{};
    unsigned used = 0;
    for (unsigned symbol = 0; symbol < huffman_codes.size(); ++symbol)
    {
        const auto [bits, length] = huffman_codes[symbol];
        unsigned node = 0;
        for (unsigned remaining = length; remaining > 0; --remaining)
        {
            auto& next = tree[node].next[(bits >> (remaining - 1)) & 1];
            if (next == 0)
            {
                next = ++used;
            }
            node = next;
        }
        tree[node].symbol = static_cast<int>(symbol);
    }
    return tree;
}

constexpr auto huffman_tree = make_huffman_tree();

hpack_error decode_huffman(std::string_view input, std::string* output, std::size_t& size, std::size_t limit)
{
    unsigned node = 0;
    unsigned padding = 0;
    bool all_ones = true;
    for (unsigned char byte : input)
    {
        for (unsigned remaining = 8; remaining > 0; --remaining)
        {
            const auto bit = (byte >> (remaining - 1)) & 1U;
            node = huffman_tree[node].next[bit];
            ++padding;
            all_ones = all_ones && bit != 0;
            const auto symbol = huffman_tree[node].symbol;
            if (symbol < 0)
            {
                continue;
            }
            if (symbol == 256)
            {
                return hpack_error::invalid_encoding;
            }
            if (size == limit)
            {
                return hpack_error::header_limit;
            }
            ++size;
            if (output)
            {
                output->push_back(static_cast<char>(symbol));
            }
            node = 0;
            padding = 0;
            all_ones = true;
        }
    }
    return padding <= 7 && all_ones ? hpack_error::none : hpack_error::invalid_encoding;
}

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

void write_integer(std::string& output, std::size_t value, unsigned prefix, unsigned type)
{
    const auto mask = (1U << prefix) - 1;
    if (value < mask)
    {
        output.push_back(static_cast<char>(type | value));
        return;
    }
    output.push_back(static_cast<char>(type | mask));
    value -= mask;
    while (value >= 128)
    {
        output.push_back(static_cast<char>((value & 127) | 128));
        value >>= 7;
    }
    output.push_back(static_cast<char>(value));
}

hpack_error read_string(std::string_view& input, std::string* output, std::size_t& size, std::size_t limit)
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
        return decode_huffman(value, output, size, limit);
    }
    if (value.size() > limit)
    {
        return hpack_error::header_limit;
    }
    size = value.size();
    if (output)
    {
        output->assign(value);
    }
    return hpack_error::none;
}

void write_string(std::string& output, std::string_view value)
{
    std::size_t bit_count = 0;
    for (unsigned char byte : value)
    {
        bit_count += huffman_codes[byte].length;
    }
    const auto coded_size = (bit_count + 7) / 8;
    if (coded_size >= value.size())
    {
        write_integer(output, value.size(), 7, 0);
        output.append(value);
        return;
    }
    write_integer(output, coded_size, 7, 128);
    std::uint64_t bits = 0;
    unsigned available = 0;
    for (unsigned char byte : value)
    {
        const auto [code, length] = huffman_codes[byte];
        bits = (bits << length) | code;
        available += length;
        while (available >= 8)
        {
            available -= 8;
            output.push_back(static_cast<char>(bits >> available));
        }
    }
    if (available)
    {
        const auto fill = 8 - available;
        output.push_back(static_cast<char>((bits << fill) | ((1U << fill) - 1)));
    }
}

std::size_t field_size(const http::header_field& field)
{
    return field.name.size() + field.value.size() + 32;
}

bool sensitive(std::string_view name)
{
    return name == "authorization" || name == "proxy-authorization" || name == "cookie" || name == "set-cookie";
}
} // namespace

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
        minimum_update_ = std::min(minimum_update_.value_or(limit), limit);
        resize(limit);
    }
}

std::size_t hpack::field_hash::operator()(const field_key& key) const noexcept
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
        const auto& inserted = entries_.front();
        encoded_entries_.emplace(field_key{inserted.name, inserted.value}, ++inserted_);
    }
    size_ += bytes;
}

std::optional<hpack::field_key> hpack::lookup(std::size_t index) const
{
    if (index == 0)
    {
        return {};
    }
    if (index < static_table.size())
    {
        const auto [name, value] = static_table[index];
        return field_key{name, value};
    }
    index -= static_table.size();
    if (index < entries_.size())
    {
        return field_key{entries_[index].name, entries_[index].value};
    }
    return {};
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
            const auto error = read_string(input, materialize ? &field.name : nullptr, name_size, available);
            error != hpack_error::none
        )
        {
            return {{}, error};
        }
        if (!indexed)
        {
            if (const auto error =
                    read_string(input, materialize ? &field.value : nullptr, value_size, available - name_size);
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
    std::string result;
    if (minimum_update_)
    {
        write_integer(result, *minimum_update_, 5, 32);
        if (*minimum_update_ != capacity_)
        {
            write_integer(result, capacity_, 5, 32);
        }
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
        if (!secret && exact_index == 0)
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
        const bool index = !secret && field_size(field) <= capacity_;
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
} // namespace pace::http2
