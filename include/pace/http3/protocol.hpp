#pragma once

#include <pace/http/datagram.hpp>
#include <pace/http/router.hpp>
#include <pace/http/url_calls.hpp>
#include <pace/quic/connection.hpp>
#include <pace/runtime/blocking.hpp>
#include <pace/tls/handshake.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pace::proxy
{
class chain;
} // namespace pace::proxy

#ifdef PACE_HAS_HTTP3
namespace pace::http3
{
/// The QUIC connection HTTP/3 runs on: any policy set, as quic::connection_base (a quic::connection converts).
using transport_connection = quic::connection_base;
/// The QUIC listener an HTTP/3 server accepts from: any policy set, as quic::listener_base.
using transport_listener = quic::listener_base;

/// Per-connection bounds on what a client or server receives. Header byte and field limits and
/// max_requests_per_connection must be nonzero, the two concurrency limits 1-10000, abuse_window positive;
/// otherwise the call that receives them throws std::invalid_argument. A peer over a limit fails its stream or
/// connection with http::protocol_error.
struct limits
{
    /// Decoded header bytes per stream (name + value + 32 per field), counting the request or final head,
    /// informational heads and trailers together.
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    /// Header fields per stream, counted the same way.
    std::size_t max_header_fields = 100;
    /// Buffered body bytes received per stream; 0 allows only empty bodies.
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    /// Optional total bytes received per streamed body. Empty leaves the total unlimited.
    std::optional<std::size_t> max_streamed_body_bytes{};
    /// Aggregate budget for buffered request or response bodies on one connection.
    std::size_t max_buffered_body_bytes = std::size_t{32} * 1024 * 1024;
    /// Request streams open at once; also the largest client batch.
    std::size_t max_concurrent_streams = 32;
    /// Requests over the life of one connection.
    std::size_t max_requests_per_connection = 1000;
    /// Cooperative handler tasks per server connection; 1 serializes handlers.
    /// The effective cap is min(this value, max_concurrent_streams).
    std::size_t max_concurrent_handlers = 32;
    /// Informational (1xx) responses received per stream.
    std::size_t max_informational_responses = 8;
    /// QPACK dynamic table capacity in each direction. Zero disables dynamic compression.
    std::size_t max_dynamic_table_bytes = 4096;
    /// Streams awaiting peer QPACK insertions.
    std::size_t max_qpack_blocked_streams = 16;
    /// Bytes retained across streams awaiting QPACK insertions.
    std::size_t max_qpack_blocked_bytes = std::size_t{256} * 1024;
    /// Peer-induced stream resets and refused streams in each abuse_window.
    std::size_t max_resets_per_window = 100;
    /// The window of max_resets_per_window.
    std::chrono::milliseconds abuse_window{1000};
    /// Bound per critical input buffer and for queued critical output.
    std::size_t max_control_bytes = std::size_t{64} * 1024;
};

/// Behaviour of the URL calls. Invalid values throw std::invalid_argument.
struct client_options
{
    /// QUIC settings of the origin connection; null uses quic::transport_options{}. Borrowed: it must outlive the
    /// call. HTTP Datagrams are offered when it allows QUIC DATAGRAM frames.
    const quic::transport_options* transport = nullptr;
    /// Route through a proxy chain (a MASQUE hop); null connects directly. Borrowed: it must outlive the call.
    /// Needs the proxy module.
    const proxy::chain* proxy = nullptr;
    /// Origin TLS configuration for https URLs. Null selects verified system trust. The call sets ALPN.
    /// Borrowed until completion. Combining it with http or another configuration throws std::invalid_argument.
    const tls::config* tls = nullptr;
};

/// Server behaviour. A set timeout must be positive; otherwise serving throws std::invalid_argument.
struct server_options
{
    /// Receive limits.
    limits bounds{};
    /// Close a connection gracefully (GOAWAY) once it has had no open request stream for this long. The listener's
    /// QUIC idle timeout still applies. Empty: no limit.
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(60);
    /// Reset a request stream whose request has not completely arrived this long after it opened; a CONNECT request
    /// is complete with its head. A streaming handler's body_reader then fails with http::protocol_error.
    /// Empty: no limit.
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    /// Longest time a response may make no progress because the peer does not read. A request stream that has
    /// response data to send but got no flow-control credit for this long is reset (H3_REQUEST_CANCELLED). Streams
    /// that take turns behind connection-level credit that keeps opening are not stalled. Expiry is found about a
    /// quarter of the timeout late at most. Empty: no limit.
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    /// Offer WebTransport (SETTINGS_WT_ENABLED, draft-ietf-webtrans-http3-17 and the compatible drafts 15 and 16) and
    /// route WebTransport streams to their sessions. Sessions are accepted by a handler from
    /// webtransport::accept_handler() on a CONNECT route. Needs QUIC DATAGRAM support on the listener.
    bool webtransport = false;
    /// Called on a handler failure. An empty callback keeps the built-in error handling.
    http::handler_error_callback on_error{};
};

/// A client HTTP/3 session over an owned QUIC transport that negotiated ALPN "h3". HTTP Datagrams are available
/// when the QUIC connection negotiated DATAGRAM frames. Move only while idle; a moved-from connection may be
/// destroyed, assigned to, or asked is_open() and close().
class connection
{
public:
    explicit connection(transport_connection transport, std::string authority, limits bounds = {});
    connection(connection&&) noexcept;
    connection& operator=(connection&&) noexcept;
    ~connection();

    /// Independent calls can run concurrently on the owning context.
    task<http::response> request(http::request outgoing);
    /// Streams the response to the callback and returns its metadata and trailers.
    task<http::response> request(http::request outgoing, http::request_stream body);
    /// Opens a classic or extended CONNECT byte stream.
    task<http::tunnel> open_tunnel(http::request outgoing);
    /// Open an extended CONNECT carrying HTTP datagrams.
    task<http::datagram_tunnel> open_datagrams(http::request outgoing);

    /// Declines new requests, finishes the active streams, sends GOAWAY and closes; completes once the
    /// CONNECTION_CLOSE has been written to the socket. Cancelled first, for example by a deadline, it closes at
    /// once and still waits up to 100 ms for that packet before the cancellation propagates.
    task<void> close_gracefully();
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;

private:
    friend struct connection_access;
    struct impl;
    explicit connection(std::shared_ptr<impl> state) noexcept;
    std::shared_ptr<impl> state_;
};

namespace detail
{
struct handoff_access;
} // namespace detail

/// Owns the negotiated QUIC connection, or refers to the one a borrowing call was given, and holds HTTP/3's control
/// and QPACK streams. New client-initiated bidirectional streams use application framing. Destroying it, or assigning
/// to it, leaves those streams open without resetting them (a peer closes the connection when a critical stream
/// ends), so a borrowed connection stays usable after the object is gone.
class handed_off_connection
{
public:
    handed_off_connection(handed_off_connection&&) noexcept = default;
    handed_off_connection& operator=(handed_off_connection&&) noexcept;
    ~handed_off_connection();

    /// The QUIC connection, for opening and accepting application streams. After a borrowing call, a reference to
    /// the caller's connection: it dangles once that connection is moved or destroyed.
    [[nodiscard]] transport_connection& transport() noexcept
    {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): without a borrowed connection it owns one
        return borrowed_ ? *borrowed_ : *transport_;
    }

    /// The QUIC connection.
    [[nodiscard]] const transport_connection& transport() const noexcept
    {
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access): without a borrowed connection it owns one
        return borrowed_ ? *borrowed_ : *transport_;
    }

private:
    std::optional<transport_connection> transport_;
    transport_connection* borrowed_ = nullptr;
    std::vector<quic::stream> retained_;
    handed_off_connection(transport_connection, std::vector<quic::stream>);
    handed_off_connection(transport_connection*, std::vector<quic::stream>);
    friend struct detail::handoff_access;
};

namespace detail
{
// The borrowing implementations behind the basic_connection<Policies>& overloads.
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection& transport,
    std::string authority,
    http::request outgoing,
    limits bounds
);
task<std::optional<handed_off_connection>> serve_for_handoff(
    transport_connection& transport,
    http::handler handle,
    server_options options
);
task<std::optional<handed_off_connection>> serve_until_handoff(
    transport_connection& transport,
    http::handler handle,
    server_options options
);
task<void> serve_connection(transport_connection& transport, http::handler handle, server_options options);
} // namespace detail

/// Perform one HTTP/3 request on a fresh connection. A 2xx response returns the same
/// connection for application streams. Other responses are returned with an empty handoff.
/// Both peers must agree on the switch. The client opens application streams after this returns. QUIC DATAGRAMs
/// that arrive meanwhile are left in the connection's queue for the application.
/// The handoff does not advertise SETTINGS_H3_DATAGRAM.
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection transport,
    std::string authority,
    http::request outgoing,
    limits bounds = {}
);

/// exchange_for_handoff() on a borrowed connection, which keeps its type: the caller can feed it with inject() while
/// the exchange runs and reach congestion() afterwards. `transport` must outlive the call and the returned
/// handed_off_connection, and must not be moved meanwhile: handed_off_connection::transport() refers to it. The
/// handed_off_connection may be destroyed first; the connection stays usable. A non-2xx response still closes it.
template <class Policies>
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    quic::basic_connection<Policies>& transport,
    std::string authority,
    http::request outgoing,
    limits bounds = {}
)
{
    return detail::exchange_for_handoff(transport, std::move(authority), std::move(outgoing), bounds);
}

/// Serve one request. After a 2xx response has been acknowledged, return the connection
/// to the application. A non-2xx response closes the connection and returns nullopt, and so does a response whose
/// stream the peer resets or stops, or send_timeout resets, before acknowledging it. QUIC DATAGRAMs are left in the
/// connection's queue for the application.
/// The handoff does not advertise SETTINGS_H3_DATAGRAM.
task<std::optional<handed_off_connection>> serve_for_handoff(
    transport_connection transport,
    http::handler handle,
    server_options options = {}
);

/// serve_for_handoff() on a borrowed connection; see exchange_for_handoff(quic::basic_connection<Policies>&, ...).
template <class Policies>
task<std::optional<handed_off_connection>> serve_for_handoff(
    quic::basic_connection<Policies>& transport,
    http::handler handle,
    server_options options = {}
)
{
    return detail::serve_for_handoff(transport, std::move(handle), options);
}

/// Serves `transport` like serve_connection(), with any number of concurrent requests and the usual handler
/// semantics, until a buffered handler returns a 2xx response with http::response::handoff set; unmarked 2xx
/// responses are ordinary. Once that response has been acknowledged, returns the connection to the application;
/// if its stream is reset or stopped first, the connection is closed and the call returns nullopt. The switch takes
/// effect after the batch of handler results that holds the marked response. Then the server stops reading, except
/// for the peer's resets and STOP_SENDINGs: request streams the client opens later, and QUIC DATAGRAMs that have not
/// been read yet, stay in the connection's queues for the application. This server omits SETTINGS_H3_DATAGRAM,
/// so datagram tunnels before the switch use capsules. Requests that are still in progress are
/// cancelled, their handlers too, and their streams reset with H3_REQUEST_CANCELLED; responses already complete
/// are still delivered before the call returns, which also waits for the cancelled handlers. No GOAWAY is sent: once
/// max_requests_per_connection requests have been accepted, the GOAWAY that drains the connection waits until no
/// buffered request that may still switch is in progress, and is sent only if none did; until then further requests
/// are refused with H3_REQUEST_REJECTED. Returns nullopt when the connection ends without a switch: the peer closed
/// it, or it stayed idle past idle_timeout (then it is closed with GOAWAY first). Errors propagate as from
/// serve_connection(). Throws std::invalid_argument when options.webtransport is set.
task<std::optional<handed_off_connection>> serve_until_handoff(
    transport_connection transport,
    http::handler handle,
    server_options options = {}
);

/// serve_until_handoff() on a borrowed connection; see exchange_for_handoff(quic::basic_connection<Policies>&, ...).
template <class Policies>
task<std::optional<handed_off_connection>> serve_until_handoff(
    quic::basic_connection<Policies>& transport,
    http::handler handle,
    server_options options = {}
)
{
    return detail::serve_until_handoff(transport, std::move(handle), options);
}

/// Sends `requests` as one batch of request streams over an established QUIC connection that negotiated ALPN
/// "h3" and returns the responses in request order. Owns `transport` and closes it after the batch. Bodies are
/// buffered. Throws std::invalid_argument for another ALPN, an empty authority, an empty or oversized batch, or
/// an invalid request (including CONNECT); throws if any stream is refused, reset, truncated or malformed.
task<std::vector<http::response>> async_exchange(
    transport_connection transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds = {}
);
/// Serves one established connection that negotiated ALPN "h3" (else std::invalid_argument) until the peer
/// finishes or it fails. A handler exception becomes a 500 response; returns when the peer ends the connection or it
/// stays idle past idle_timeout. Transport and peer protocol errors and cancellation propagate.
task<void> serve_connection(transport_connection transport, http::handler handle, server_options options = {});

/// serve_connection() on a borrowed connection, which keeps its type; `transport` must outlive the call and must not
/// be moved meanwhile.
template <class Policies>
task<void> serve_connection(
    quic::basic_connection<Policies>& transport,
    http::handler handle,
    server_options options = {}
)
{
    return detail::serve_connection(transport, std::move(handle), options);
}

/// Accepts connections on `listener` and serves each one until the listener is closed or the call is cancelled.
/// The listener's server context needs a certificate and ALPN {"h3"}. A failed handshake or connection ends
/// only itself. Returns after cancelling and joining every accepted connection; an expired deadline on the call
/// ends it the same way and then throws std::errc::timed_out. `listener` must outlive the call.
task<void> serve(transport_listener& listener, http::handler handle, server_options options = {});

/// One GET of `target` over an owned connection; a batch of one for async_exchange().
inline task<http::response> async_get(
    transport_connection transport,
    std::string authority,
    std::string target = "/",
    limits bounds = {}
)
{
    std::vector<http::request> requests(1);
    requests.front().method = "GET";
    requests.front().target = std::move(target);
    auto replies = co_await async_exchange(std::move(transport), std::move(authority), std::move(requests), bounds);
    co_return std::move(replies.front());
}

/// Sends `outgoing` to an `https://` `url` over a new QUIC connection (ALPN "h3") and returns the
/// response. Direct connections to a hostname race QUIC handshakes across resolved addresses when DNS is enabled.
/// Uses `client_options::tls` or system trust. Throws std::invalid_argument for another scheme.
/// The URL supplies the target and authority; the request must not set Host or pseudo-headers. `io` must outlive
/// the task.
task<http::response> async_fetch(
    io_context& io,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);

/// GET `url`; see async_fetch().
inline task<http::response> async_get(io_context& io, std::string url, limits bounds = {}, client_options options = {})
{
    return http3::async_fetch(io, std::move(url), http::detail::get_request(), bounds, options);
}

/// POST `body` with `content_type` to `url`; see async_fetch().
inline task<http::response> async_post(
    io_context& io,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
)
{
    return http3::async_fetch(
        io,
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        bounds,
        options
    );
}

/// async_fetch() on the current context.
task<http::response> async_fetch(
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);

/// async_get() on the current context.
inline task<http::response> async_get(std::string url, limits bounds = {}, client_options options = {})
{
    return http3::async_fetch(std::move(url), http::detail::get_request(), bounds, options);
}

/// async_post() on the current context.
inline task<http::response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
)
{
    return http3::async_fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        bounds,
        options
    );
}

/// Runs async_fetch() on a fresh context on this thread. `wait` bounds the whole call (30 s by default); expiry
/// throws std::system_error with timed_out. Throws std::logic_error inside a running PACE context.
[[nodiscard]] http::response fetch(
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);

/// Blocking async_get(); see fetch().
[[nodiscard]] inline http::response get(
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http3::fetch(std::move(url), http::detail::get_request(), std::move(wait), bounds, options);
}

/// Blocking async_post(); see fetch().
[[nodiscard]] inline http::response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http3::fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        std::move(wait),
        bounds,
        options
    );
}

/// async_fetch() with a native TLS configuration: trust, pins, verification callback, ECH, tickets and key
/// log all apply, and ALPN is set to {"h3"}. `configuration` must outlive the task.
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);

/// GET with a native TLS configuration; see async_fetch(io_context&, const tls::config&, ...).
inline task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    limits bounds = {},
    client_options options = {}
)
{
    return http3::async_fetch(io, configuration, std::move(url), http::detail::get_request(), bounds, options);
}

/// Blocking fetch with a native TLS configuration, which must outlive the call.
[[nodiscard]] http::response fetch(
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);

/// Blocking GET with a native TLS configuration.
[[nodiscard]] inline http::response get(
    const tls::config& configuration,
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http3::fetch(configuration, std::move(url), http::detail::get_request(), std::move(wait), bounds, options);
}
} // namespace pace::http3
#endif
