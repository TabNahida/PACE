#pragma once

#include <pace/http1/protocol.hpp>
#include "http/drain.hpp"

namespace pace::http1
{
// `drain`, when set, belongs to the connection's context and outlives the task.
task<void> serve_prefixed_http1(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::string pre_read,
    deadline first_head,
    http::drain_signal* drain = nullptr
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
