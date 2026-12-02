#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace pace::http3::wire
{
inline constexpr std::uint64_t max_varint = (std::uint64_t{1} << 62) - 1;

inline bool read_varint(std::string_view& bytes, std::uint64_t& value)
{
    if (bytes.empty())
    {
        return false;
    }
    const auto first = static_cast<unsigned char>(bytes.front());
    const auto size = 1U << (first >> 6);
    if (bytes.size() < size)
    {
        return false;
    }
    value = first & 63U;
    for (unsigned i = 1; i < size; ++i)
    {
        value = (value << 8) | static_cast<unsigned char>(bytes[i]);
    }
    bytes.remove_prefix(size);
    return true;
}

inline void write_varint(std::string& bytes, std::uint64_t value)
{
    if (value > max_varint)
    {
        throw std::invalid_argument("HTTP/3 integer out of range");
    }
    const unsigned width = value < 64 ? 0 : value < 16384 ? 1 : value < (std::uint64_t{1} << 30) ? 2 : 3;
    const auto size = 1U << width;
    value |= static_cast<std::uint64_t>(width) << (size * 8 - 2);
    for (auto i = size; i > 0; --i)
    {
        bytes.push_back(static_cast<char>(value >> ((i - 1) * 8)));
    }
}

struct frame_header
{
    std::uint64_t type = 0;
    std::uint64_t length = 0;
};

inline bool read_frame_header(std::string_view& bytes, frame_header& header)
{
    auto rest = bytes;
    if (!read_varint(rest, header.type) || !read_varint(rest, header.length))
    {
        return false;
    }
    bytes = rest;
    return true;
}

template <class Value, class Read>
bool parse_header(std::string_view& bytes, std::string& partial, Value& value, Read read, std::size_t bound)
{
    if (partial.empty() && read(bytes, value))
    {
        return true;
    }
    // Only fragmented prefixes use scratch storage. All varints fit in eight bytes.
    auto rest = bytes.substr(0, bound - partial.size());
    partial.append(rest);
    auto combined = std::string_view(partial);
    if (!read(combined, value))
    {
        bytes.remove_prefix(rest.size());
        return false;
    }
    bytes.remove_prefix(rest.size() - combined.size());
    partial.clear();
    return true;
}

inline void append_frame(std::string& output, std::uint64_t type, std::string_view payload)
{
    write_varint(output, type);
    write_varint(output, payload.size());
    output.append(payload);
}
} // namespace pace::http3::wire
