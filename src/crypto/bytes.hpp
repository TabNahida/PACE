#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

// Implementation shorthands for binary data. The public API spells out the standard types.
namespace pace::crypto::detail
{
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;

// The provider and vendored C code take unsigned char pointers.
inline const unsigned char* raw(const std::byte* data) noexcept
{
    return reinterpret_cast<const unsigned char*>(data);
}

inline unsigned char* raw(std::byte* data) noexcept
{
    return reinterpret_cast<unsigned char*>(data);
}

inline bytes text(std::string_view value) noexcept
{
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

inline std::string_view chars(bytes value) noexcept
{
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

inline void append(buffer& output, bytes value)
{
    output.insert(output.end(), value.begin(), value.end());
}

inline buffer copy(bytes value)
{
    return {value.begin(), value.end()};
}

// Literal byte sequences: octets(0x16, 3, 1).
template <typename... Values>
constexpr std::array<std::byte, sizeof...(Values)> octets(Values... values) noexcept
{
    return {static_cast<std::byte>(values)...};
}

template <typename... Values>
buffer buffer_of(Values... values)
{
    return {static_cast<std::byte>(values)...};
}

constexpr unsigned as_uint(std::byte octet) noexcept
{
    return std::to_integer<unsigned>(octet);
}
} // namespace pace::crypto::detail
