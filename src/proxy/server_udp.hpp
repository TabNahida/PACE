#pragma once

#include <pace/proxy/server.hpp>

#include <cstddef>

namespace pace::proxy::detail
{
// What serve() needs beyond the public association: setup within its request deadline and frame bound, and the end
// of the association even while serve() is busy elsewhere.
struct server_udp_access
{
    static task<server_udp_association> open(
        server_request& request,
        const udp_relay_options& options,
        deadline expires,
        std::size_t max_reply
    );
    // Completes once the association has ended: the control connection closed, or close() was called.
    static task<void> ended(server_udp_association& association);
};
} // namespace pace::proxy::detail
