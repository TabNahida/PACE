#pragma once

#include <pace/http2/protocol.hpp>

namespace pace::http2
{
task<void> serve_prefixed_http2(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::string pre_read,
    deadline first_head
);
#ifdef PACE_HAS_TLS
task<void> serve_gateway_http2(tls::stream stream, http::handler handle, server_options options, deadline first_head);
#endif
} // namespace pace::http2
