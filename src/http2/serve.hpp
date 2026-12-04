#pragma once

#include <pace/http2/protocol.hpp>
#include "http/drain.hpp"

namespace pace::http2
{
// `drain`, when set, belongs to the connection's context and outlives the task: it sends GOAWAY and lets the open
// streams finish.
task<void> serve_prefixed_http2(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::string pre_read,
    deadline first_head,
    http::drain_signal* drain = nullptr
);
#ifdef PACE_HAS_TLS
task<void> serve_gateway_http2(
    tls::stream stream,
    http::handler handle,
    server_options options,
    deadline first_head,
    http::drain_signal* drain = nullptr
);
#endif
} // namespace pace::http2
