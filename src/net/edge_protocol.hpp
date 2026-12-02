#pragma once

#include "http2/frame.hpp"

#include <string_view>

namespace pace::net
{
enum class edge_protocol
{
    incomplete,
    socks5,
    tls,
    http1,
    http2
};

inline edge_protocol classify_edge_protocol(std::string_view bytes) noexcept
{
    if (bytes.empty())
    {
        return edge_protocol::incomplete;
    }
    switch (bytes.front())
    {
        case 5:
            return edge_protocol::socks5;
        case 22:
            return edge_protocol::tls;
        default:
            if (bytes.starts_with(http2::wire::client_preface))
            {
                return edge_protocol::http2;
            }
            return http2::wire::client_preface.starts_with(bytes) ? edge_protocol::incomplete : edge_protocol::http1;
    }
}
} // namespace pace::net
