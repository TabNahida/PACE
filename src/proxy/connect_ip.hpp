#pragma once

#include <pace/proxy/connect_ip.hpp>
#include "proxy/datagram_route.hpp"

namespace pace::proxy
{
struct ip_tunnel_access
{
    using state = ip_tunnel::state;

    static ip_tunnel make(std::shared_ptr<state> value) noexcept
    {
        return ip_tunnel(std::move(value));
    }

    // A client tunnel over the datagrams a chain opened for `scope`. Over QUIC DATAGRAM frames it waits, until
    // `expires`, for the path to carry 1280-byte packets; throws std::system_error(message_size) when it cannot.
    static task<ip_tunnel> client(opened_datagrams opened, ip_scope scope, deadline expires);
};
} // namespace pace::proxy
