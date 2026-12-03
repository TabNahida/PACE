#pragma once

#include <pace/crypto/provider.hpp>

#include <charconv>
#include <stdexcept>

namespace pace::test
{
inline crypto::buffer hex(std::string_view input)
{
    crypto::buffer result;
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
        result.push_back(static_cast<std::uint8_t>(value));
        input.remove_prefix(2);
    }
    return result;
}
} // namespace pace::test
