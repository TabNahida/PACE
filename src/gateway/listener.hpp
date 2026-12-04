#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http1
{
task<void> serve_prefixed_http1(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::string pre_read,
    deadline first_head
);
#ifdef PACE_HAS_TLS
task<void> serve_gateway_http1(tls::stream stream, http::handler handle, server_options options, deadline first_head);
#endif
} // namespace pace::http1
