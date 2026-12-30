#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pace::http::compression
{
enum class string_error
{
    none,
    invalid_encoding,
    header_limit
};

enum class parse_result
{
    complete,
    incomplete,
    invalid
};

string_error decode_huffman(std::string_view input, std::string* output, std::size_t& size, std::size_t limit);
// The view lasts until the caller reuses the scratch space or overflow string.
string_error decode_huffman_view(
    std::string_view input,
    std::span<char> scratch,
    std::string& spill,
    std::string_view& output,
    std::size_t limit
);
parse_result read_integer(std::string_view& input, unsigned prefix, std::uint64_t& result);
void write_integer(std::string& output, std::uint64_t value, unsigned prefix, unsigned type);
void write_string(std::string& output, std::string_view value, unsigned prefix = 7, unsigned type = 0);
} // namespace pace::http::compression
