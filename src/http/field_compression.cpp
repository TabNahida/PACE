#include "http/field_compression.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace pace::http::compression
{
namespace
{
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

// A complete binary tree with 257 leaves has 256 internal states. Leaves
// immediately emit a symbol and return to the root. Number the states in
// breadth-first order so short unfinished codes use adjacent table entries.
constexpr auto state_nodes = []
{
    std::array<unsigned, 256> result{};
    std::size_t next = 1;
    for (std::size_t head = 0; head < next; ++head)
    {
        for (const auto child : huffman_tree[result[head]].next)
        {
            if (huffman_tree[child].symbol < 0)
            {
                result[next++] = child;
            }
        }
    }
    return result;
}();

constexpr auto state_ids = []
{
    std::array<std::uint8_t, huffman_tree.size()> result{};
    for (std::size_t i = 0; i < state_nodes.size(); ++i)
    {
        result[state_nodes[i]] = static_cast<std::uint8_t>(i);
    }
    return result;
}();

struct huffman_step
{
    std::array<char, 2> symbols{};
    std::uint8_t count{};
};

struct transition_row
{
    // The next byte only depends on this state. Load it directly without
    // waiting to extract it from the symbols and their count.
    std::array<std::uint8_t, state_nodes.size()> next{};
    // The spare entry keeps hot columns off a power-of-two row stride.
    std::array<huffman_step, state_nodes.size() + 1> steps{};
};

// The next input byte selects a row independently of the previous step.
// Only the column lookup needs the state returned by that step.
template <std::size_t byte>
constexpr auto huffman_row = []
{
    transition_row row{};
    for (std::size_t state = 0; state < state_nodes.size(); ++state)
    {
        auto node = state_nodes[state];
        auto& step = row.steps[state];
        for (unsigned bit = 8; bit > 0; --bit)
        {
            node = huffman_tree[node].next[(byte >> (bit - 1)) & 1];
            const auto symbol = huffman_tree[node].symbol;
            if (symbol == 256)
            {
                step.count = 3;
                break;
            }
            if (symbol >= 0)
            {
                // The shortest code is five bits, so at most two symbols fit.
                step.symbols[step.count++] = static_cast<char>(symbol);
                node = 0;
            }
        }
        row.next[state] = state_ids[node];
    }
    return row;
}();

constexpr auto transitions = []<std::size_t... bytes>(std::index_sequence<bytes...>)
{ return std::array{huffman_row<bytes>...}; }(std::make_index_sequence<256>{});

constexpr auto valid_padding = []
{
    std::array<bool, state_nodes.size()> result{};
    unsigned node = 0;
    for (unsigned bits = 0; bits <= 7; ++bits)
    {
        result[state_ids[node]] = true;
        node = huffman_tree[node].next[1];
    }
    return result;
}();
} // namespace

namespace
{
// Each transition writes at most two bytes. Both callers provide at
// least twice the encoded length, even for a final zero-byte transition.
string_error decode_part(
    std::string_view part,
    char* output,
    unsigned& state,
    std::size_t& written,
    std::size_t remaining
)
{
    for (unsigned char byte : part)
    {
        const auto& row = transitions[byte];
        const auto& step = row.steps[state];
        state = row.next[state];
        if (step.count > step.symbols.size()) [[unlikely]]
        {
            return string_error::invalid_encoding;
        }
        if (output)
        {
            std::memcpy(output + written, step.symbols.data(), step.symbols.size());
        }
        written += step.count;
        if (written > remaining) [[unlikely]]
        {
            written = remaining;
            return string_error::header_limit;
        }
    }
    return string_error::none;
}

string_error decode(std::string_view input, std::string* output, std::size_t& size, std::size_t limit)
{
    std::array<char, 128> decoded{};
    unsigned state = 0;
    while (!input.empty())
    {
        // One transition emits at most two bytes. Copy both into scratch and
        // advance by the actual count, including a zero-byte transition.
        const auto part = input.substr(0, decoded.size() / 2);
        input.remove_prefix(part.size());
        std::size_t written = 0;
        const auto remaining = limit - std::min(size, limit);
        const auto error = decode_part(part, output ? decoded.data() : nullptr, state, written, remaining);
        size += written;
        if (output)
        {
            output->append(decoded.data(), written);
        }
        if (error != string_error::none)
        {
            return error;
        }
    }
    return valid_padding[state] ? string_error::none : string_error::invalid_encoding;
}
} // namespace

string_error decode_huffman(std::string_view input, std::string* output, std::size_t& size, std::size_t limit)
{
    // The shortest code is five bits: at most this many symbols follow.
    const auto most = std::min(input.size() * 8 / 5, limit - std::min(size, limit));
    if (!output || output->capacity() - output->size() >= most)
    {
        return decode(input, output, size, limit);
    }
    // Grown by appends, a decoded string would keep up to as much capacity again as it holds, and header limits count
    // what it holds. Room for the longest result, then a trim, takes one allocation and a copy at most.
    output->reserve(output->size() + most);
    const auto result = decode(input, output, size, limit);
    if (output->capacity() - output->size() > output->size() / 16 + 16)
    {
        output->shrink_to_fit();
    }
    return result;
}

string_error decode_huffman_view(
    std::string_view input,
    std::span<char> scratch,
    std::string& spill,
    std::string_view& output,
    std::size_t limit
)
{
    std::size_t size = 0;
    if (scratch.empty() || input.size() > scratch.size() / 2)
    {
        spill.clear();
        const auto error = decode_huffman(input, &spill, size, limit);
        output = spill;
        return error;
    }
    unsigned state = 0;
    // A fixed prefix lets the compiler unroll the first few transitions.
    // Carry both the partial code and the output count into the tail.
    constexpr std::size_t prefix = 8;
    auto error = string_error::none;
    if (input.size() >= prefix && limit >= 2 * prefix)
    {
        error = decode_part(input.substr(0, prefix), scratch.data(), state, size, 2 * prefix);
        input.remove_prefix(prefix);
    }
    if (error == string_error::none) [[likely]]
    {
        error = decode_part(input, scratch.data(), state, size, limit);
    }
    output = {scratch.data(), size};
    if (error != string_error::none)
    {
        return error;
    }
    return valid_padding[state] ? string_error::none : string_error::invalid_encoding;
}

void write_integer(std::string& output, std::uint64_t value, unsigned prefix, unsigned type)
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

void write_string(std::string& output, std::string_view value, unsigned prefix, unsigned type)
{
    std::size_t bit_count = 0;
    for (unsigned char byte : value)
    {
        bit_count += huffman_codes[byte].length;
    }
    const auto coded_size = (bit_count + 7) / 8;
    if (coded_size >= value.size())
    {
        write_integer(output, value.size(), prefix, type);
        output.append(value);
        return;
    }
    write_integer(output, coded_size, prefix, type | (1U << prefix));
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

parse_result read_integer(std::string_view& input, unsigned prefix, std::uint64_t& result)
{
    if (input.empty())
    {
        return parse_result::incomplete;
    }
    const auto mask = (1U << prefix) - 1;
    result = static_cast<unsigned char>(input.front()) & mask;
    auto rest = input.substr(1);
    if (result == mask)
    {
        for (unsigned shift = 0;; shift += 7)
        {
            if (rest.empty())
            {
                return parse_result::incomplete;
            }
            const auto byte = static_cast<unsigned char>(rest.front());
            rest.remove_prefix(1);
            const auto part = static_cast<std::uint64_t>(byte & 127);
            if (part > ((std::numeric_limits<std::uint64_t>::max() - result) >> shift))
            {
                return parse_result::invalid;
            }
            result += part << shift;
            if (byte < 128)
            {
                break;
            }
            if (shift >= 63)
            {
                return parse_result::invalid;
            }
        }
    }
    input = rest;
    return parse_result::complete;
}
} // namespace pace::http::compression
