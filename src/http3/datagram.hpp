#pragma once

#include "http/capsule.hpp"

namespace pace::http3::wire
{
struct datagram_header
{
    std::int64_t stream;
    std::string_view payload;
};

inline std::optional<datagram_header> parse_datagram(std::string_view bytes)
{
    const auto quarter = http::take_varint(bytes);
    if (!quarter || *quarter >= (1ULL << 60))
    {
        return {};
    }
    return datagram_header{static_cast<std::int64_t>(*quarter * 4), bytes};
}
} // namespace pace::http3::wire
