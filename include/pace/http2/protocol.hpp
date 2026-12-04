#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif

#include <pace/http/datagram.hpp>
#include <pace/http/url_calls.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/blocking.hpp>
#include <pace/tls/stream.hpp>

namespace pace::proxy
{
class chain;
} // namespace pace::proxy

#ifdef PACE_HAS_HTTP2
namespace pace::http2
{
/// Per-connection bounds for clients and servers.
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
    /// Streams open at once; also the largest client batch.
    std::size_t max_concurrent_streams = 100;
    /// Requests over the life of one connection. Servers refuse excess requests and drain accepted streams.
    std::size_t max_requests_per_connection = 1000;
    /// Cooperative handler tasks per server connection; 1 serializes handlers.
    /// The effective cap is min(this value, max_concurrent_streams).
    std::size_t max_concurrent_handlers = 100;
    /// Maximum compressed bytes and frames in one field section, including its HEADERS frame.
    std::size_t max_header_block_bytes = std::size_t{64} * 1024;
    std::size_t max_header_block_frames = 16;
    /// Maximum decoded name and value bytes in one field section and dynamic table storage.
    std::size_t max_decoded_header_bytes = std::size_t{16} * 1024;
    std::size_t max_dynamic_table_bytes = 4096;
    /// Maximum received control or empty DATA frames in each abuse_window.
    std::size_t max_resets_per_window = 100;
    std::size_t max_settings_per_window = 32;
    std::size_t max_pings_per_window = 32;
    std::size_t max_empty_frames_per_window = 100;
    std::chrono::milliseconds abuse_window{1000};
    std::chrono::milliseconds settings_ack_timeout{10000};
    /// Optional total bytes per streamed body and direction. Empty leaves the total unlimited.
    std::optional<std::size_t> max_streamed_body_bytes{};
    /// Receive flow-control windows. The connection window must be at least 65535.
    std::uint32_t initial_stream_receive_window = 1024U * 1024;
    std::uint32_t connection_receive_window = 8U * 1024 * 1024;
    /// Aggregate budget for buffered request bodies on a server connection, raised to at least max_body_bytes.
    std::size_t max_buffered_body_bytes = std::size_t{8} * 1024 * 1024;
    /// Outstanding native control replies and serialized native output bytes.
    std::size_t max_queued_control_frames = 1024;
    std::size_t max_queued_output_bytes = std::size_t{256} * 1024;
    /// Additional inbound trailer bounds, measured with the same accounting as fields.
    std::size_t max_trailer_bytes = SIZE_MAX;
    std::size_t max_trailer_fields = SIZE_MAX;
    /// Maximum number of informational responses per stream.
    std::size_t max_informational_responses = SIZE_MAX;
    /// Borrowed through each URL or endpoint client operation.
    const proxy::chain* proxy = nullptr;
    /// Client-side override for the buffered request body limit.
    std::optional<std::size_t> max_request_body_bytes{};
};

/// Streaming callbacks run on the connection context. Return an empty upload chunk to end the request.
struct request_stream
{
    std::function<task<std::string>()> upload;
    http::streamed_response_handler receive;
    std::optional<std::size_t> content_length;
    /// Called once after upload EOF to obtain request trailers.
    std::function<http::header_map()> trailers{};
    /// Receives informational heads in wire order, before receive.
    http::response_head_handler informational{};
};

/// A client session over an owned, connected transport. All operations belong to its I/O context.
class connection
{
public:
    explicit connection(tcp::stream transport, std::string authority, limits bounds = {});
    /// HTTP/2 over an owned full-duplex byte tunnel. Set secure for an already negotiated TLS tunnel.
    explicit connection(http::tunnel transport, std::string authority, limits bounds = {}, bool secure = false);
#ifdef PACE_HAS_TLS
    /// Requires a completed TLS handshake with ALPN "h2".
    explicit connection(tls::stream transport, std::string authority, limits bounds = {});
#endif
    connection(connection&& other) noexcept;
    connection& operator=(connection&& other) noexcept;
    ~connection();

    /// Starts a stream. Independent calls can be awaited concurrently.
    task<http::response> request(http::request outgoing);
    /// Upload and response callbacks can run concurrently. The returned response has an empty body.
    task<http::response> request(http::request outgoing, request_stream body);
    /// Open a classic or extended CONNECT stream. The connection must stay open until the returned tunnel closes.
    task<http::tunnel> open_tunnel(http::request outgoing);
    /// Open an extended CONNECT carrying HTTP datagrams.
    task<http::datagram_tunnel> open_datagrams(http::request outgoing);

    /// Decline new requests and finish outstanding streams before sending GOAWAY and closing.
    task<void> close_gracefully();
    /// Override the wait for the transport peer after sending GOAWAY. Zero sends the local close only.
    task<void> close_gracefully(std::chrono::milliseconds timeout);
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
#ifdef PACE_HAS_PROXY
task<std::vector<http::response>> async_exchange(
    proxy::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds,
    bool secure
);
#endif
/// Serves one cleartext prior-knowledge connection until the peer finishes or it fails. Owns `transport`.
/// A handler exception becomes a 500 response; connection errors and cancellation propagate.
task<void> serve_connection(tcp::stream transport, http::handler handle, limits bounds = {});
/// Accepts cleartext connections and serves each one until `listener` is closed or the call is canceled.
/// A failing connection ends only itself. Returns after cancelling and joining every accepted connection.
/// `listener` must outlive the call.
task<void> serve(tcp::listener& listener, http::handler handle, limits bounds = {});

#ifdef PACE_HAS_TLS
/// TLS form of async_exchange(). `transport` must have completed a verified handshake that negotiated ALPN "h2";
/// throws std::runtime_error otherwise.
task<std::vector<http::response>> async_exchange(
    tls::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds = {}
);
/// TLS form of serve_connection(). `transport` must have completed a handshake that negotiated ALPN "h2".
task<void> serve_connection(tls::stream transport, http::handler handle, limits bounds = {});
/// Accepts TCP connections, performs each TLS handshake and serves the connection. Configure certificates and
/// ALPN {"h2"} before the call; `configuration` and `listener` must outlive it. A failed handshake ends only
/// that connection.
task<void> serve(tcp::listener& listener, const tls::config& configuration, http::handler handle, limits bounds = {});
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

/// Sends `request` to `url` over a new connection and returns the response. `http://` uses prior knowledge;
/// `https://` uses TLS with system trust and ALPN "h2" (and needs --tls=y, otherwise it throws
/// std::system_error(not_supported)). The URL supplies the target and authority; the request must not set Host
/// or pseudo-headers. Same contract as the HTTP/1 URL client.
task<http::response> async_fetch(io_context&, std::string url, http::request, limits bounds = {});

/// GET `url`; see async_fetch().
inline task<http::response> async_get(io_context& io, std::string url, limits bounds = {})
{
    return async_fetch(io, std::move(url), http::detail::get_request(), bounds);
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
        http::detail::post_request(std::move(body), std::move(content_type)),
        bounds
    );
}

/// async_fetch() on the current context.
task<http::response> async_fetch(std::string url, http::request request, limits bounds = {});

/// async_get() on the current context.
inline task<http::response> async_get(std::string url, limits bounds = {})
{
    return http2::async_fetch(std::move(url), http::detail::get_request(), bounds);
}

/// async_post() on the current context.
inline task<http::response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {}
)
{
    return http2::async_fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        bounds
    );
}

/// Blocking async_fetch() on a private io_context. Throws std::logic_error if called inside a PACE context.
http::response fetch(std::string url, http::request request, blocking_options wait = {}, limits bounds = {});

/// Blocking async_get(); see fetch().
inline http::response get(std::string url, blocking_options wait = {}, limits bounds = {})
{
    return http2::fetch(std::move(url), http::detail::get_request(), std::move(wait), bounds);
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
    return http2::fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        std::move(wait),
        bounds
    );
}
#ifdef PACE_HAS_TLS
/// async_fetch() with the caller's TLS configuration, which must set ALPN {"h2"} and must outlive the call.
/// Requires an `https://` URL; throws std::invalid_argument otherwise.
task<http::response> async_fetch(io_context&, const tls::config&, std::string url, http::request, limits bounds = {});

/// GET with the caller's TLS configuration; see async_fetch(io_context&, const tls::config&, ...).
inline task<http::response> async_get(io_context& io, const tls::config& trust, std::string url, limits bounds = {})
{
    return async_fetch(io, trust, std::move(url), http::detail::get_request(), bounds);
}

/// Blocking fetch with the caller's TLS configuration.
http::response fetch(
    const tls::config& trust,
    std::string url,
    http::request request,
    blocking_options wait = {},
    limits bounds = {}
);

/// Blocking GET with the caller's TLS configuration.
inline http::response get(const tls::config& trust, std::string url, blocking_options wait = {}, limits bounds = {})
{
    return http2::fetch(trust, std::move(url), http::detail::get_request(), std::move(wait), bounds);
}
#endif
} // namespace pace::http2
#endif
