#pragma once

#ifdef PACE_HAS_WEBSOCKET
#include <pace/http/router.hpp>
#include <pace/websocket/stream.hpp>

#include <functional>
#include <string>
#include <vector>

namespace pace::websocket
{
/// The transport of a WebSocket that an HTTP server or client opened: one HTTP/2 or HTTP/3 extended CONNECT stream
/// (RFC 8441, RFC 9220), or an HTTP/1.1 connection a server switched with a 101 response (RFC 6455). Opaque: created
/// by connect() and accept_handler().
class tunnel_transport;

/// A WebSocket whose opening handshake the HTTP layer performed; the same type for HTTP/1.1, HTTP/2 and HTTP/3, so it
/// has no handshake() or accept().
using tunneled_stream = basic_stream<tunnel_transport>;
extern template class basic_stream<tunnel_transport>;

/// Runs one WebSocket session. The stream is valid until the returned task completes.
using tunneled_handler = std::function<task<void>(tunneled_stream&)>;

/// An http::handler for a WebSocket route. On a CONNECT route it serves extended CONNECT on HTTP/2 and HTTP/3; on a
/// GET route, the HTTP/1.1 Upgrade handshake (`ws://`, `wss://`). It selects the first of `protocols` the client
/// offered, asks `authorize` (if set; synchronous), answers 200 (extended CONNECT) or 101 (Upgrade) and runs `handle`,
/// or answers 400, 403, or 426 to a WebSocket version other than 13. Throws std::invalid_argument for an empty handler
/// or an invalid protocol list.
[[nodiscard]] http::handler accept_handler(
    tunneled_handler handle,
    std::vector<std::string> protocols = {},
    std::function<bool(const upgrade_request&)> authorize = {},
    limits bounds = {}
);
} // namespace pace::websocket
#endif
