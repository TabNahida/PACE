#pragma once

#if defined(PACE_HAS_WEBSOCKET) && (defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3))
#include <pace/http/router.hpp>
#include <pace/websocket/stream.hpp>

#include <functional>
#include <string>
#include <vector>

namespace pace::websocket
{
/// The transport of a WebSocket carried by one HTTP/2 or HTTP/3 extended CONNECT stream (RFC 8441, RFC 9220).
/// Opaque: created by connect() and accept_handler().
class tunnel_transport;

/// A WebSocket over an extended CONNECT stream; the same type for HTTP/2 and HTTP/3. The HTTP exchange is its opening
/// handshake, so it has no handshake() or accept().
using tunneled_stream = basic_stream<tunnel_transport>;
extern template class basic_stream<tunnel_transport>;

/// Runs one WebSocket session. The stream is valid until the returned task completes.
using tunneled_handler = std::function<task<void>(tunneled_stream&)>;

/// An http::handler for an extended CONNECT route on an HTTP/2 or HTTP/3 server. It selects the first of `protocols`
/// the client offered, asks `authorize` (if set; synchronous) and answers 200 and runs `handle`, or answers 400 or 403.
/// Throws std::invalid_argument for an empty handler or an invalid protocol list.
[[nodiscard]] http::handler accept_handler(
    tunneled_handler handle,
    std::vector<std::string> protocols = {},
    std::function<bool(const upgrade_request&)> authorize = {},
    limits bounds = {}
);
} // namespace pace::websocket
#endif
