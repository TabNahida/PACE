#pragma once

#if defined(PACE_HAS_WEBSOCKET) && defined(PACE_HAS_HTTP3)
#include <pace/http3/protocol.hpp>
#include <pace/websocket/stream.hpp>

namespace pace::websocket
{
class h2_transport;

/// An established WebSocket carried by an HTTP/3 extended CONNECT.
using http3_stream = basic_stream<h2_transport>;
using http3_handler = std::function<task<void>(http3_stream&)>;

/// Open a WebSocket on an existing HTTP/3 connection. Other request streams can run concurrently.
task<void> connect_http3(
    http3::connection& connection,
    std::string target,
    http3_handler handle,
    std::vector<std::string> protocols = {},
    limits bounds = {}
);

/// Return a handler for a streaming CONNECT route.
http::streaming_handler accept_http3(
    http3_handler handle,
    std::vector<std::string> protocols = {},
    std::function<bool(const upgrade_request&)> authorize = {},
    limits bounds = {}
);
} // namespace pace::websocket
#endif
