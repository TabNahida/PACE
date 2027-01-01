#pragma once

#include <pace/http1/protocol.hpp>
#include "http/drain.hpp"

namespace pace::gateway
{
struct keep_alive_transfer;
struct worker_balance;
} // namespace pace::gateway

namespace pace::http1
{
struct socket_cancellations;

// With one acceptor, the other workers serve deliveries from their own inbox.
task<void> serve_tcp_worker(
    tcp::listener* listener,
    http::handler handle,
    server_options options,
    gateway::worker_balance* balance,
    std::size_t worker
);

// The gateway owns the connection and the listener configuration until the
// returned task finishes. A stateful admission callback takes over the stream.
task<void> serve_prefixed_http1(
    tcp::stream& stream,
    const http::handler& handle,
    const server_options& options,
    std::string pre_read,
    deadline first_head,
    http::drain_signal* drain = nullptr,
    gateway::keep_alive_transfer* transfer = nullptr,
    socket_cancellations* shared = nullptr
);
#ifdef PACE_HAS_TLS
task<void> serve_gateway_http1(
    tls::stream stream,
    http::handler handle,
    server_options options,
    deadline first_head,
    http::drain_signal* drain = nullptr
);
#endif
} // namespace pace::http1
