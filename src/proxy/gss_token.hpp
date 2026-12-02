#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace pace::proxy
{
inline std::optional<std::uint64_t> gss_token_sequence(std::string_view token)
{
    // RFC 4121 wrap tokens carry their 64-bit sequence in the authenticated header.
    if (token.size() < 16 || !token.starts_with("\x05\x04"))
    {
        return std::nullopt;
    }
    std::uint64_t sequence = 0;
    for (unsigned char byte : token.substr(8, 8))
    {
        sequence = (sequence << 8) | byte;
    }
    return sequence;
}
} // namespace pace::proxy
