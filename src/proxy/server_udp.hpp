#pragma once

#include <pace/proxy/server.hpp>

#include <cstddef>
#include <optional>

namespace pace::proxy::detail
{
// One datagram from the client of a server association and the endpoint it came from.
struct client_datagram
{
    datagram data{};
    udp::endpoint sender{};
};

// What serve() needs beyond the public association: setup within its request deadline and frame bound, and a receive
// that leaves the client's endpoint open, so that only a datagram the server forwarded fixes it.
struct server_udp_access
{
    static task<server_udp_association> open(
        server_request& request,
        const udp_relay_options& options,
        deadline expires,
        std::size_t max_reply
    );
    static task<client_datagram> receive(server_udp_association& association);
    static void pin(server_udp_association& association, const udp::endpoint& client);
    static bool pinned(const server_udp_association& association);
    // Completes once the association has ended: the control connection closed, or close() was called.
    static task<void> ended(server_udp_association& association);
};
} // namespace pace::proxy::detail
