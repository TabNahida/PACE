#pragma once

#include <pace/proxy/chain.hpp>
#include "http/datagram.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace pace::http3
{
class connection;
} // namespace pace::http3

namespace pace::proxy
{
// An extended CONNECT (or HTTP/1.1 Upgrade) carrying HTTP Datagrams through a chain's final hop.
struct opened_datagrams
{
    // What keeps the tunnel's connection alive (an HTTP/2 or HTTP/3 connection), or null for HTTP/1.1.
    std::shared_ptr<void> session;
    std::optional<http::datagram_tunnel> tunnel;
    udp::endpoint local;
    // The session again when it is an HTTP/3 connection, so that its owner can close it gracefully.
    std::shared_ptr<http3::connection> http3_session;
};

struct datagram_route
{
    // Sends `request` (an extended CONNECT for `protocol`, with its target set) to the chain's final https:// or
    // masque:// hop: HTTP/3 for masque://, HTTP/2 or HTTP/1.1 Upgrade as ALPN selects for https://.
    static task<opened_datagrams> open(
        const chain& route,
        http::request request,
        std::string_view protocol,
        client_options options
    );
};
} // namespace pace::proxy
