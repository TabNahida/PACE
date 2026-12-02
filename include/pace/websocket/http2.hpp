#pragma once

#if defined(PACE_HAS_WEBSOCKET) && defined(PACE_HAS_HTTP2)
#include <pace/http2/protocol.hpp>
#include <pace/websocket/stream.hpp>

namespace pace::websocket
{
class h2_transport;

/// An established WebSocket carried by one extended CONNECT stream.
using http2_stream = basic_stream<h2_transport>;
using http2_handler = std::function<task<void>(http2_stream&)>;

/// Open an extended CONNECT stream and run the callback after a successful WebSocket handshake.
task<void> connect_http2(
    http2::connection& connection,
    std::string target,
    http2_handler handle,
    std::vector<std::string> protocols = {},
    limits bounds = {}
);

/// Return a handler suitable for a CONNECT route. The stream is valid until the callback returns.
http::streaming_handler accept_http2(
    http2_handler handle,
    std::vector<std::string> protocols = {},
    std::function<bool(const upgrade_request&)> authorize = {},
    limits bounds = {}
);
} // namespace pace::websocket
#endif
