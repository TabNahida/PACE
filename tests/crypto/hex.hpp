#pragma once

#include <pace/net/buffer.hpp>

#include <array>
#include <charconv>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pace::test
{
inline std::vector<std::byte> hex(std::string_view input)
{
    std::vector<std::byte> result;
    while (!input.empty())
    {
        if (input.size() < 2)
        {
            throw std::invalid_argument("odd length hex test vector");
        }
        unsigned value{};
        auto end = input.data() + 2;
        auto parsed = std::from_chars(input.data(), end, value, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
        {
            throw std::invalid_argument("invalid hex test vector");
        }
        result.push_back(static_cast<std::byte>(value));
        input.remove_prefix(2);
    }
    return result;
}

// Owned bytes of a text literal, for tests that need a mutable or owned copy.
inline std::vector<std::byte> owned(std::string_view text)
{
    const auto view = pace::as_bytes(text);
    return {view.begin(), view.end()};
}

// Literal byte sequences: octets(0x16, 3, 1).
template <typename... Values>
constexpr std::array<std::byte, sizeof...(Values)> octets(Values... values) noexcept
{
    return {static_cast<std::byte>(values)...};
}

// A byte vector from integer values: bytes_of(1, 2, 3).
template <typename... Values>
std::vector<std::byte> bytes_of(Values... values)
{
    return {static_cast<std::byte>(values)...};
}

inline unsigned octet(std::byte value) noexcept
{
    return std::to_integer<unsigned>(value);
}

inline std::string text(std::span<const std::byte> value)
{
    return std::string(pace::as_string_view(value));
}
} // namespace pace::test
