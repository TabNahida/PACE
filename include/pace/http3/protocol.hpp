#pragma once

namespace pace::proxy
{
class chain;
} // namespace pace::proxy

#include <pace/http/datagram.hpp>
#include <pace/http/url_calls.hpp>
#include <pace/quic/connection.hpp>

#ifdef PACE_HAS_HTTP3
namespace pace::http3
{
// The native transport keeps the selected policies in its per-connection state.
#ifdef PACE_QUIC_NATIVE
using transport_connection = quic::native::connection;
using transport_listener = quic::native::listener;
#else
using transport_connection = quic::connection;
using transport_listener = quic::listener;
#endif

/// Per-connection bounds for clients and servers, applied to incoming and outgoing messages.
/// Header byte and field limits and max_requests_per_connection must be nonzero; the two concurrency limits must
/// be 1-10000. Otherwise the call that receives them throws std::invalid_argument.
struct limits
{
    /// Decoded header bytes per stream (name + value + 32 per field), initial headers and trailers together.
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    /// Header fields per stream.
    std::size_t max_header_fields = 100;
    /// Buffered body bytes per stream and direction; 0 allows only empty bodies.
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    /// Request streams open at once; also the largest client batch.
    std::size_t max_concurrent_streams = 32;
    /// Requests over the life of one connection.
    std::size_t max_requests_per_connection = 1000;
    /// Cooperative handler tasks per server connection; 1 serializes handlers.
    /// The effective cap is min(this value, max_concurrent_streams).
    std::size_t max_concurrent_handlers = 32;
    /// Optional total bytes per streamed body and direction. Empty leaves the total unlimited.
    std::optional<std::size_t> max_streamed_body_bytes{};
    /// Borrowed through each URL or endpoint client operation when proxy support is enabled.
    const proxy::chain* proxy = nullptr;
    /// Connection-wide limit on incoming buffered request or response bodies.
    std::size_t max_buffered_body_bytes = std::size_t{32} * 1024 * 1024;
    /// Dynamic table capacity in each QPACK direction. Zero disables dynamic compression.
    std::size_t max_qpack_table_bytes = 4096;
    /// Maximum number of streams awaiting peer QPACK insertions.
    std::size_t max_qpack_blocked_streams = 16;
    /// Maximum bytes retained across streams awaiting QPACK insertions.
    std::size_t max_qpack_blocked_bytes = std::size_t{256} * 1024;
    /// Bound per critical input buffer and for queued critical output.
    std::size_t max_control_bytes = std::size_t{64} * 1024;
    /// Maximum peer-induced resets and refused streams per second.
    std::size_t max_peer_resets_per_second = 100;
    /// Enable HTTP/3 Datagrams when the QUIC transport negotiates DATAGRAM.
    bool enable_datagrams = true;
};

/// Upload and response callbacks run concurrently on the owning context. An empty upload chunk ends input.
struct request_stream
{
    std::function<task<std::string>()> upload;
    std::function<task<void>(const http::response&, http::body_reader&)> receive;
    std::optional<std::size_t> content_length;
};

/// A client HTTP/3 session over an owned QUIC transport that negotiated ALPN "h3".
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
    task<http::response> request(http::request outgoing, request_stream body);
    /// Opens a classic or extended CONNECT byte stream.
    task<http::tunnel> open_tunnel(http::request outgoing);
    /// Open an extended CONNECT carrying HTTP datagrams.
    task<http::datagram_tunnel> open_datagrams(http::request outgoing);

    /// Declines new requests, finishes the active streams, sends GOAWAY and closes.
    task<void> close_gracefully();
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;

private:
    struct impl;
    std::shared_ptr<impl> state_;
};

/// Owns the negotiated QUIC connection and keeps HTTP/3's critical streams open during
/// the application protocol. New client-initiated bidirectional streams use application framing.
class handed_off_connection
{
public:
    transport_connection transport;

private:
    std::vector<quic::stream> retained_;
    handed_off_connection(transport_connection, std::vector<quic::stream>);
    friend task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
        transport_connection,
        std::string,
        http::request,
        limits
    );
    friend task<std::optional<handed_off_connection>> serve_for_handoff(transport_connection, http::handler, limits);
};

/// Perform one HTTP/3 request on a fresh connection. A 2xx response returns the same
/// connection for application streams. Other responses are returned with an empty handoff.
/// Both peers must agree on the switch. The client opens application streams after this returns.
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection transport,
    std::string authority,
    http::request request,
    limits bounds = {}
);
/// Serve one request. After a 2xx response has been acknowledged, return the connection
/// to the application. A non-2xx response closes the connection and returns nullopt.
task<std::optional<handed_off_connection>> serve_for_handoff(
    transport_connection transport,
    http::handler handle,
    limits bounds = {}
);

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
/// Serves one established connection that negotiated ALPN "h3" until the peer finishes or it fails.
/// A handler exception becomes a 500 response; connection errors and cancellation propagate.
task<void> serve_connection(transport_connection transport, http::handler handle, limits bounds = {});
/// Accepts connections on `listener` and serves each one until the listener is closed or the call is canceled.
/// The listener's server context needs a certificate and ALPN {"h3"}. A failed handshake or connection ends
/// only itself. Returns after cancelling and joining every accepted connection. `listener` must outlive the call.
task<void> serve(transport_listener& listener, http::handler handle, limits bounds = {});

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

/// Sends `request` to an `https://` `url` over a new QUIC connection (system trust, ALPN "h3") and returns the
/// response. Connects to the first resolved address only. Throws std::invalid_argument for another scheme.
/// The URL supplies the target and authority; the request must not set Host or pseudo-headers.
task<http::response> async_fetch(io_context&, std::string url, http::request, limits bounds = {});

/// GET `url`; see async_fetch().
inline task<http::response> async_get(io_context& io, std::string url, limits bounds = {})
{
    return async_fetch(io, std::move(url), http::url_calls::get_request(), bounds);
}

/// POST `body` with `content_type` to `url`; see async_fetch().
inline task<http::response> async_post(
    io_context& io,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {}
)
{
    return async_fetch(
        io,
        std::move(url),
        http::url_calls::post_request(std::move(body), std::move(content_type)),
        bounds
    );
}

/// async_fetch() on the current context.
inline task<http::response> async_fetch(std::string url, http::request request, limits bounds = {})
{
    return http::url_calls::current(std::move(url), std::move(request), bounds);
}

/// async_get() on the current context.
inline task<http::response> async_get(std::string url, limits bounds = {})
{
    return http::url_calls::current(std::move(url), http::url_calls::get_request(), bounds);
}

/// async_post() on the current context.
inline task<http::response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {}
)
{
    return http::url_calls::current(
        std::move(url),
        http::url_calls::post_request(std::move(body), std::move(content_type)),
        bounds
    );
}

/// Blocking async_fetch() on a private io_context. Throws std::logic_error if called inside a PACE context.
http::response fetch(std::string url, http::request request, blocking_options wait = {}, limits bounds = {});

/// Blocking async_get(); see fetch().
inline http::response get(std::string url, blocking_options wait = {}, limits bounds = {})
{
    return http3::fetch(std::move(url), http::url_calls::get_request(), std::move(wait), bounds);
}

/// Blocking async_post(); see fetch().
inline http::response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {}
)
{
    return http3::fetch(
        std::move(url),
        http::url_calls::post_request(std::move(body), std::move(content_type)),
        std::move(wait),
        bounds
    );
}

/// async_fetch() with the caller's QUIC client configuration, which must set ALPN {"h3"} and must outlive the
/// call.
task<http::response> async_fetch(io_context&, const quic::context&, std::string url, http::request, limits bounds = {});

/// GET with the caller's QUIC configuration; see async_fetch(io_context&, const quic::context&, ...).
inline task<http::response> async_get(io_context& io, const quic::context& trust, std::string url, limits bounds = {})
{
    return async_fetch(io, trust, std::move(url), http::url_calls::get_request(), bounds);
}

/// Blocking fetch with the caller's QUIC configuration.
http::response fetch(
    const quic::context& trust,
    std::string url,
    http::request request,
    blocking_options wait = {},
    limits bounds = {}
);

/// Blocking GET with the caller's QUIC configuration.
inline http::response get(const quic::context& trust, std::string url, blocking_options wait = {}, limits bounds = {})
{
    return http3::fetch(trust, std::move(url), http::url_calls::get_request(), std::move(wait), bounds);
}

#ifdef PACE_HAS_NATIVE_TLS
/// async_fetch() with a native TLS configuration: trust, pins, verification callback, ECH, tickets and key
/// log all apply. ALPN is set to {"h3"}. The configuration is copied.
task<http::response> async_fetch(
    io_context&,
    const tls::config& settings,
    std::string url,
    http::request,
    limits bounds = {}
);

/// GET with a native TLS configuration; see async_fetch(io_context&, const tls::config&, ...).
inline task<http::response> async_get(io_context& io, const tls::config& settings, std::string url, limits bounds = {})
{
    return async_fetch(io, settings, std::move(url), http::url_calls::get_request(), bounds);
}

/// Blocking fetch with a native TLS configuration.
http::response fetch(
    const tls::config& settings,
    std::string url,
    http::request request,
    blocking_options wait = {},
    limits bounds = {}
);

/// Blocking GET with a native TLS configuration.
inline http::response get(const tls::config& settings, std::string url, blocking_options wait = {}, limits bounds = {})
{
    return http3::fetch(settings, std::move(url), http::url_calls::get_request(), std::move(wait), bounds);
}
#endif
} // namespace pace::http3
#endif
