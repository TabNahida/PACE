#pragma once

#include <pace/http1/protocol.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/drain.hpp"

namespace pace::gateway
{
struct keep_alive_position;
struct keep_alive_transfer;
class connection_slot;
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

struct gateway_worker
{
    gateway::worker_balance* balance;
    std::size_t index;
};

// A listener and an inbox each own one group on a single reactor.
// The group outlives all accepted roots, including any waiting for IO.
struct gateway_connections
{
    struct prepared;

    socket_cancellations& sockets;
    const http::handler& handle;
    const server_options& options;
    http::drain_signal* drain;
    std::shared_ptr<const prepared> settings{};

    static gateway_connections& attach(
        task_group& group,
        const http::handler& handle,
        const server_options& options,
        http::drain_signal* drain
    );
};

// Continue a probed HTTP/1 connection in its own session frame.
// The accepted root keeps the listener and reservation alive until it closes.
void start_prefixed_http1(
    tcp::stream&& stream,
    std::string&& pre_read,
    deadline first_head,
    gateway_connections& group,
    gateway::connection_slot&& slot,
    group_access::isolated_root&& lifetime,
    const gateway_worker& worker,
    gateway::keep_alive_position position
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
