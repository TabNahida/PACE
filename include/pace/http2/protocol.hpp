#pragma once

#include <pace/http/datagram.hpp>
#include <pace/http/router.hpp>
#include <pace/http/url_calls.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/blocking.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace pace::proxy
{
class chain;
} // namespace pace::proxy

#ifdef PACE_HAS_HTTP2
namespace pace::http2
{
/// Per-connection bounds on what a client or server receives. Header byte and field limits and
/// max_requests_per_connection must be nonzero, the two concurrency limits 1-10000, the timing values positive;
/// otherwise the call that receives them throws std::invalid_argument. A peer over a limit fails its stream or
/// connection with http::protocol_error.
struct limits
{
    /// Decoded header bytes per stream (name + value + 32 per field), counting the request or final head,
    /// informational heads and trailers together.
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    /// Header fields per stream, counted the same way.
    std::size_t max_header_fields = 100;
    /// Trailer bytes per stream, counted like max_header_bytes (to which they also count).
    std::size_t max_trailer_bytes = std::size_t{8} * 1024;
    /// Trailer fields per stream (they also count toward max_header_fields).
    std::size_t max_trailer_fields = 32;
    /// Buffered body bytes received per stream; 0 allows only empty bodies.
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    /// Optional total bytes received per streamed body. Empty leaves the total unlimited.
    std::optional<std::size_t> max_streamed_body_bytes{};
    /// Server: aggregate budget for buffered request bodies on one connection, raised to at least max_body_bytes.
    std::size_t max_buffered_body_bytes = std::size_t{8} * 1024 * 1024;
    /// Streams open at once; also the largest client batch.
    std::size_t max_concurrent_streams = 100;
    /// Requests over the life of one connection. Servers refuse excess requests and drain accepted streams.
    std::size_t max_requests_per_connection = 1000;
    /// Cooperative handler tasks per server connection; 1 serializes handlers.
    /// The effective cap is min(this value, max_concurrent_streams).
    std::size_t max_concurrent_handlers = 100;
    /// Informational (1xx) responses received per stream.
    std::size_t max_informational_responses = 8;
    /// Compressed bytes in one field section, including its HEADERS frame.
    std::size_t max_header_block_bytes = std::size_t{64} * 1024;
    /// Frames (HEADERS and CONTINUATION) in one field section.
    std::size_t max_header_block_frames = 16;
    /// Decoded name and value bytes in one field section.
    std::size_t max_decoded_header_bytes = std::size_t{16} * 1024;
    /// HPACK dynamic table storage the peer may use.
    std::size_t max_dynamic_table_bytes = 4096;
    /// Receive flow-control window of each stream.
    std::uint32_t initial_stream_receive_window = 1024U * 1024;
    /// Receive flow-control window of the connection; at least 65535.
    std::uint32_t connection_receive_window = 8U * 1024 * 1024;
    /// RST_STREAM frames received in each abuse_window.
    std::size_t max_resets_per_window = 100;
    /// SETTINGS frames received in each abuse_window.
    std::size_t max_settings_per_window = 32;
    /// PING frames outside the DATA progress allowance per abuse_window. Zero rejects every PING.
    std::size_t max_pings_per_window = 32;
    /// Empty DATA and other zero-length frames received in each abuse_window.
    std::size_t max_empty_frames_per_window = 100;
    /// The window of the four rate limits above.
    std::chrono::milliseconds abuse_window{1000};
    /// Time the peer has to acknowledge our SETTINGS.
    std::chrono::milliseconds settings_ack_timeout{10000};
    /// Control replies (PING and SETTINGS acknowledgements) the peer may make us queue.
    std::size_t max_queued_control_frames = 1024;
    /// Serialized output bytes the peer may make us queue by not reading.
    std::size_t max_queued_output_bytes = std::size_t{256} * 1024;
    /// Total PING ceiling during active transfers. One probe after 16 KiB of outbound DATA or
    /// nonempty DATA in both directions can bypass the ordinary budget. Credit never accumulates.
    /// Set to max_pings_per_window or below for a single strict limit.
    std::size_t max_active_pings_per_window = 4096;
};

/// Behaviour of the one-shot and URL calls. Invalid values throw std::invalid_argument.
struct client_options
{
    /// Route through a proxy chain; null connects directly. Borrowed: it must outlive the call. Needs the proxy
    /// module.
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
    /// Close a connection gracefully (GOAWAY) once it has had no open stream for this long. Empty: no limit.
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(60);
    /// Reset a request stream whose request has not completely arrived this long after it opened; a CONNECT request
    /// is complete with its head. A streaming handler's body_reader then fails with http::protocol_error.
    /// Empty: no limit.
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    /// Longest time a response may make no progress because the peer does not read. A stream that has response data
    /// to send while its own flow-control window stays closed for this long is reset (RST_STREAM CANCEL). A
    /// connection whose window stays closed for this long while data waits ends with GOAWAY, and the waiting streams
    /// are reset; one whose transport takes no queued output is closed. Streams that take turns behind a connection
    /// window that keeps opening are not stalled. Expiry is found about a quarter of the timeout late at most.
    /// Empty: no limit.
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    /// Called on a handler failure. An empty callback keeps the built-in error handling.
    http::handler_error_callback on_error{};
};

/// A client session over an owned, connected transport. All operations belong to its I/O context. Move only while
/// idle; a moved-from connection may be destroyed, assigned to, or asked is_open() and close().
class connection
{
public:
    explicit connection(tcp::stream transport, std::string authority, limits bounds = {});
    /// HTTP/2 over an owned full-duplex byte tunnel. `scheme` is https when the tunnel carries a TLS session that
    /// already negotiated h2, and sets the :scheme of the requests.
    connection(http::tunnel transport, std::string authority, http::scheme scheme, limits bounds = {});
#ifdef PACE_HAS_TLS
    /// Requires a completed TLS handshake with ALPN "h2"; throws std::invalid_argument otherwise.
    explicit connection(tls::stream transport, std::string authority, limits bounds = {});
#endif
    connection(connection&& other) noexcept;
    connection& operator=(connection&& other) noexcept;
    ~connection();

    /// Starts a stream. Independent calls can be awaited concurrently.
    task<http::response> request(http::request outgoing);
    /// Upload and response callbacks can run concurrently. The returned response has an empty body.
    task<http::response> request(http::request outgoing, http::request_stream body);
    /// Open a classic or extended CONNECT stream. The connection must stay open until the returned tunnel closes.
    task<http::tunnel> open_tunnel(http::request outgoing);
    /// Open an extended CONNECT carrying HTTP datagrams.
    task<http::datagram_tunnel> open_datagrams(http::request outgoing);

    /// Decline new requests and finish outstanding streams before sending GOAWAY, then close the transport
    /// gracefully, waiting at most `linger` for its peer (as tcp::stream::close_gracefully; zero sends the local close
    /// only, negative throws std::invalid_argument).
    task<void> close_gracefully(std::chrono::milliseconds linger = std::chrono::milliseconds(100));
    /// Cancel outstanding streams and close the transport.
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;

private:
    friend struct connection_access;
    struct impl;
    std::shared_ptr<impl> state_;
};

/// Sends `requests` as one batch of streams over HTTP/2 prior knowledge on cleartext TCP and returns the
/// responses in request order. Owns `transport` and closes it after the batch. `authority` becomes `:authority`.
/// Bodies are buffered and stream openings honor the peer's concurrent stream limit.
/// Throws std::invalid_argument for an empty authority, an empty or oversized batch, or an
/// invalid request (including CONNECT); throws if any stream fails, is reset or is incomplete (no partial batch).
task<std::vector<http::response>> async_exchange(
    tcp::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds = {}
);
/// Serves one cleartext prior-knowledge connection until the peer finishes or it fails. Owns `transport`.
/// A handler exception becomes a 500 response; returns when the peer ends the connection or it stays idle past
/// idle_timeout. Transport and peer protocol errors and cancellation propagate.
task<void> serve_connection(tcp::stream transport, http::handler handle, server_options options = {});
/// Accepts cleartext connections and serves each one until `listener` is closed or the call is cancelled.
/// A failing connection ends only itself. Returns after cancelling and joining every accepted connection.
/// `listener` must outlive the call.
task<void> serve(tcp::listener& listener, http::handler handle, server_options options = {});

#ifdef PACE_HAS_TLS
/// TLS form of async_exchange(). `transport` must have completed a verified handshake that negotiated ALPN "h2";
/// throws std::invalid_argument otherwise.
task<std::vector<http::response>> async_exchange(
    tls::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds = {}
);
/// TLS form of serve_connection(). `transport` must have completed a handshake that negotiated ALPN "h2"; throws
/// std::invalid_argument otherwise.
task<void> serve_connection(tls::stream transport, http::handler handle, server_options options = {});
/// Accepts TCP connections, performs each TLS handshake and serves the connection. Configure certificates and
/// ALPN {"h2"} before the call; `configuration` and `listener` must outlive it. A failed handshake ends only
/// that connection.
task<void> serve(
    tcp::listener& listener,
    const tls::config& configuration,
    http::handler handle,
    server_options options = {}
);
#endif
/// One GET of `target` over an owned TCP or TLS connection; a batch of one for async_exchange().
template <class Transport>
requires(
    std::is_same_v<Transport, tcp::stream>
#ifdef PACE_HAS_TLS
    || std::is_same_v<Transport, tls::stream>
#endif
)
task<http::response> async_get(Transport transport, std::string authority, std::string target = "/", limits bounds = {})
{
    std::vector<http::request> requests(1);
    requests.front().method = "GET";
    requests.front().target = std::move(target);
    auto replies = co_await async_exchange(std::move(transport), std::move(authority), std::move(requests), bounds);
    co_return std::move(replies.front());
}

/// Sends `outgoing` to `url` over a new connection and returns the response. `http://` uses prior knowledge;
/// `https://` uses ALPN "h2" and `client_options::tls` or system trust (needs --tls=y, otherwise it throws
/// std::system_error(not_supported)). The URL supplies the target and authority; the request must not set Host
/// or pseudo-headers. Same contract as the HTTP/1 URL calls. `io` must outlive the task.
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
    return http2::async_fetch(io, std::move(url), http::detail::get_request(), bounds, options);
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
    return http2::async_fetch(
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
    return http2::async_fetch(std::move(url), http::detail::get_request(), bounds, options);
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
    return http2::async_fetch(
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
    return http2::fetch(std::move(url), http::detail::get_request(), std::move(wait), bounds, options);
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
    return http2::fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        std::move(wait),
        bounds,
        options
    );
}
#ifdef PACE_HAS_TLS
/// async_fetch() with a TLS configuration borrowed for the call. The client offers ALPN {"h2"}.
/// Requires an `https://` URL; throws std::invalid_argument otherwise.
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);

/// GET with the caller's TLS configuration; see async_fetch(io_context&, const tls::config&, ...).
inline task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    limits bounds = {},
    client_options options = {}
)
{
    return http2::async_fetch(io, configuration, std::move(url), http::detail::get_request(), bounds, options);
}

/// Blocking fetch with the caller's TLS configuration, which must outlive the call.
[[nodiscard]] http::response fetch(
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);

/// Blocking GET with the caller's TLS configuration.
[[nodiscard]] inline http::response get(
    const tls::config& configuration,
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http2::fetch(configuration, std::move(url), http::detail::get_request(), std::move(wait), bounds, options);
}
#endif
} // namespace pace::http2
#endif
