#pragma once
#include <pace/p2p.hpp>
#include <pace/runtime/operation.hpp>

#include <algorithm>
#include <stdexcept>

namespace pace::p2p::detail
{
inline deadline limit(std::chrono::milliseconds timeout)
{
    using namespace std::chrono_literals;
    if (timeout <= 0ms || timeout > 60s)
    {
        throw std::invalid_argument("invalid ICE timeout");
    }
    return deadline::after(timeout);
}

inline bool ice_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/';
}

inline void validate(const credentials& value)
{
    if (value.ufrag.size() < 4 || value.ufrag.size() > 256 || value.password.size() < 22 || value.password.size() > 256
        || !std::ranges::all_of(value.ufrag, ice_char) || !std::ranges::all_of(value.password, ice_char))
    {
        throw std::invalid_argument("invalid ICE credentials");
    }
}
} // namespace pace::p2p::detail
