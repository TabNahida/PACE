#pragma once

#if defined(PACE_HAS_WEBSOCKET) && defined(PACE_HAS_HTTP2)
#include <pace/http2/protocol.hpp>
#include <pace/websocket/tunneled.hpp>

#include <string>
#include <vector>

namespace pace::websocket
{
/// Client: opens an extended CONNECT stream for `target` on `connection`, performs the WebSocket handshake offering
/// `protocols`, then runs `handle` with the stream; other requests can run on the connection meanwhile. Returns when
/// the session ends. Throws std::invalid_argument for an invalid target or protocol list, websocket::protocol_error
/// for a rejected or invalid answer.
task<void> connect(
    http2::connection& connection,
    std::string target,
    tunneled_handler handle,
    std::vector<std::string> protocols = {},
    limits bounds = {}
);
} // namespace pace::websocket
#endif
