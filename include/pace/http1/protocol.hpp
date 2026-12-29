#pragma once

#include <pace/http/body.hpp>
#include <pace/http/datagram.hpp>
#include <pace/http/router.hpp>
#include <pace/http/url_calls.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/blocking.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pace::proxy
{
class chain;
class stream;
} // namespace pace::proxy

namespace pace::http1
{
/// Bounds on what an HTTP/1 server or client receives. Zero allows none of a resource, not "unlimited".
struct limits
{
    /// Start line and header fields, including the final empty line.
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    /// De-framed bytes in a buffered body; a larger Content-Length is rejected before reading.
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    /// Server only: requests served on one connection; the last permitted response closes it.
    std::size_t max_requests_per_connection = 1000;
    /// Number of header fields.
    std::size_t max_header_fields = 100;
    /// Trailer field lines and the final empty line.
    std::size_t max_trailer_bytes = std::size_t{8} * 1024;
    /// Number of trailer fields.
    std::size_t max_trailer_fields = 32;
    /// One chunk-size line, including extensions and CRLF.
    std::size_t max_chunk_line_bytes = 1024;
    /// Chunks per message, including the terminating zero-size chunk.
    std::size_t max_chunks = 65536;
    /// Client only: maximum number of 1xx responses before the final response.
    std::size_t max_informational_responses = 8;
    /// Optional total bytes per streamed body and direction. Empty leaves the total unlimited.
    std::optional<std::size_t> max_streamed_body_bytes{};
};

/// How a client closes a connection after the final response on it.
enum class client_close_policy
{
    /// Send the local FIN or TLS close_notify without waiting for the peer.
    no_wait,
    /// Wait for the peer to close, at most client_options::close_linger.
    graceful
};

/// A persistent connection uses the close fields. URL calls also accept origin TLS settings.
/// Invalid values throw std::invalid_argument.
struct client_options
{
    /// How to close after a complete response ends the connection. A response framed by the end of the connection
    /// still needs that EOF first.
    client_close_policy close_policy = client_close_policy::no_wait;
    /// Nonnegative wait of the graceful policy; zero sends the close notification once without waiting.
    std::chrono::milliseconds close_linger{100};
    /// Let the https URL calls offer HTTP/2 through ALPN and answer over it when the build has HTTP/2.
    bool allow_http2 = true;
    /// Route of the one-shot and URL calls through a proxy chain; null connects directly. Borrowed: it must outlive
    /// the call. Needs the proxy module.
    const proxy::chain* proxy = nullptr;
    /// Origin TLS configuration for https URLs. Null selects verified system trust. The call sets ALPN.
    /// Borrowed until completion. Combining it with http or another configuration throws std::invalid_argument.
    /// Endpoint calls and connections over an existing transport reject a non-null pointer.
    const tls::config* tls = nullptr;
};

/// The validated head of a request, passed to server_options::admit before the body is read.
/// Every view and the span are valid only during that call.
struct request_head
{
    /// Method token.
    std::string_view method{};
    /// Request target, not decoded.
    std::string_view target{};
    /// "HTTP/1.0" or "HTTP/1.1".
    std::string_view version{};
    /// Header fields.
    std::span<const http::header_field> headers{};
    /// Declared Content-Length; empty for a chunked request or one without a length.
    std::optional<std::size_t> content_length{};
    /// The body uses chunked transfer coding.
    bool chunked = false;
    /// The client asked to keep the connection open.
    bool keep_alive = true;
    /// Transport metadata borrowed for this admission call.
    const http::connection_info* connection = nullptr;
    /// The first header whose name matches ignoring ASCII case, or an empty view.
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
    /// The form the request-target arrived in; an absolute-form target is already `target` in origin form plus Host.
    http::target_form form = http::target_form::origin;
};

/// The decision of server_options::admit for one request.
struct admission
{
    /// Body limit for this request only, replacing limits::max_body_bytes; empty keeps it, zero allows no body.
    std::optional<std::size_t> max_body_bytes{};
    /// When set, this response is sent instead of reading the body and running the handler.
    std::optional<http::response> rejection{};

    /// Accept the request, reading its body with `maximum` (or the default limit when empty).
    [[nodiscard]] static admission accept(std::optional<std::size_t> maximum = {})
    {
        return {maximum, {}};
    }

    /// Send `result` without reading the body or running the handler, then close the connection.
    [[nodiscard]] static admission reject(http::response result)
    {
        return {{}, std::move(result)};
    }
};

/// Server behaviour. A set timeout must be positive; otherwise serving throws std::invalid_argument.
struct server_options
{
    /// Receive limits.
    limits bounds{};
    /// Called synchronously for every request after its head is validated and before its body is read.
    /// Empty accepts every request. Throwing yields a 500 and closes the connection.
    std::function<admission(const request_head&)> admit{};
    /// Wait for each request head, from the start of the connection or the end of the previous response until the
    /// head is complete, so also the idle limit of a keep-alive connection. A connection idle past it closes; one
    /// that sent part of a head fails with std::errc::timed_out. Empty: no limit.
    std::optional<std::chrono::milliseconds> header_timeout = std::chrono::seconds(60);
    /// Absolute budget for receiving one request (the wait for it, head, admission, body). On streaming routes it is
    /// enforced during reads from body_reader, with the same absolute deadline as the head, until a tunnel is
    /// accepted. Expiry closes the connection. Empty: no limit.
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    /// Longest time a response write may make no progress because the client does not read. Over TCP every byte the
    /// socket accepts is progress; over TLS and other transports, 64 KiB of the response must be accepted in each
    /// such period. It runs only while a write is in flight, so neither a slow handler nor the pauses of a streamed
    /// response count. Expiry closes the connection, about a quarter of the timeout late at most. Empty: no limit.
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    /// Called on a handler failure. An empty callback keeps the built-in error handling.
    http::handler_error_callback on_error{};
};

/// Serves HTTP/1.0 and HTTP/1.1 requests on one connection, one at a time, until it closes. Owns the stream and
/// the handler. A handler exception becomes a 500 and closes the connection; a malformed or over-limit request is
/// answered (400, 413, 431, …) and closes it. Returns when the peer closes, the connection stays idle past
/// header_timeout or a response closes it. Transport errors, expired timeouts and cancellation propagate.
task<void> serve_connection(tcp::stream stream, http::handler handle, server_options options = {});
/// serve_connection that first replays `pre_read`, bytes already read from the connection (such as the prefix of a
/// proxy::server_options::handoff), before reading the socket. Copies `pre_read` before returning.
task<void> serve_connection(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::span<const std::byte> pre_read
);
/// Accepts connections and serves each in its own task with a copy of the handler, which may run concurrently on
/// other worker contexts; a failing connection ends only itself. Returns when the listener is closed or the task
/// cancelled, after cancelling and joining every accepted connection; other accept errors are thrown. The listener
/// and its context must outlive the task.
task<void> serve(tcp::listener& listener, http::handler handle, server_options options = {});
/// Like the listener overload, but creates and owns a listener bound to `endpoint` when the task starts; bind
/// errors are thrown from the task.
task<void> serve(io_context& io, tcp::endpoint endpoint, http::handler handle, server_options options = {});

namespace detail
{
// The transports of basic_connection's explicit instantiations.
template <class Transport>
inline constexpr bool connection_transport = std::is_same_v<Transport, tcp::stream>
#ifdef PACE_HAS_TLS
                                             || std::is_same_v<Transport, tls::stream>
#endif
#ifdef PACE_HAS_PROXY
                                             || std::is_same_v<Transport, proxy::stream>
#endif
                                             || std::is_same_v<Transport, any_stream>;
} // namespace detail

/// The ordinary HTTP response or the accepted 101 and its independently owned byte stream.
struct upgrade_result
{
    http::response response;
    std::optional<http::tunnel> tunnel;
};

/// Recognizes a canonical RFC 6455 nonce (16 bytes encoded as base64).
[[nodiscard]] bool valid_websocket_key(std::string_view key) noexcept;
/// The Sec-WebSocket-Accept value for a valid key. Throws std::invalid_argument for a malformed key.
[[nodiscard]] std::string websocket_accept(std::string_view key);
/// Check a comma-separated offer and an optional, case-sensitive subprotocol selection (empty means absent).
[[nodiscard]] bool valid_websocket_protocol(std::string_view offered, std::string_view selected) noexcept;

/// A persistent HTTP/1 client connection: one exchange at a time, on the stream's context. The connection, its stream
/// and that context must stay alive and unmoved until request() completes. Only the tcp::stream, tls::stream,
/// proxy::stream and any_stream instantiations exist; another transport is rejected at compile time, and any other
/// byte_stream runs through basic_connection<any_stream>. Move only while idle; a moved-from connection may be
/// destroyed, assigned to, or asked is_open() and close().
template <class Transport>
class basic_connection
{
    static_assert(
        detail::connection_transport<Transport>,
        "http1::basic_connection: the transport must be tcp::stream, tls::stream, proxy::stream or any_stream (the "
        "instantiations PACE builds); wrap another byte_stream in pace::any_stream"
    );

public:
    /// Takes a connected stream (a TLS stream after its handshake). Uses the close fields of `options`. Throws
    /// std::invalid_argument for bad options.
    explicit basic_connection(Transport stream, limits bounds = {}, client_options options = {});
    basic_connection(basic_connection&&) noexcept = default;
    basic_connection& operator=(basic_connection&&) noexcept = default;
    basic_connection(const basic_connection&) = delete;
    basic_connection& operator=(const basic_connection&) = delete;
    /// Closes the connection.
    ~basic_connection() = default;
    /// Writes `outgoing` and reads one final response. Throws std::invalid_argument for an invalid request before
    /// writing, std::logic_error when another exchange runs, the connection is closed or the caller is on another
    /// context, http::protocol_error for a bad response and std::system_error for transport errors; the last two
    /// close the connection.
    task<http::response> request(http::request outgoing);
    /// Invoke the callback for each 1xx head before the final response.
    task<http::response> request(http::request outgoing, http::response_head_handler informational);

    /// Send a bodyless HTTP/1.1 request offering one Upgrade protocol. Supply Host and Upgrade, omit
    /// Connection. A valid 101 transfers the stream and all read-ahead to the tunnel. A refusal follows
    /// normal HTTP response and reuse rules. Apply with_deadline to this task to bound only the handshake.
    task<upgrade_result> request_upgrade(http::request outgoing, http::response_head_handler informational = {});

    /// Stream both directions. An unknown upload length uses HTTP/1.1 chunks. Read through the final chunk
    /// in receive to reuse the connection. Keep request(req, {}) bound to the informational overload.
    template <std::same_as<http::request_stream> Stream = http::request_stream>
    task<http::response> request(http::request outgoing, Stream body)
    {
        return request_streamed(std::move(outgoing), std::move(body));
    }

    /// The owned stream, for configuration while no exchange runs; do not read or write it directly.
    [[nodiscard]] Transport& transport() noexcept
    {
        return stream_;
    }

    /// Whether the stream is open and may be reused; does not probe the peer.
    [[nodiscard]] bool is_open() const noexcept
    {
        return stream_.is_open() && reusable_;
    }

    /// Closes the connection at once; idempotent. Call it on the owning context.
    void close() noexcept
    {
        reusable_ = false;
        stream_.close();
    }

private:
    friend struct client_access;
    task<http::response> request_streamed(http::request outgoing, http::request_stream body);
    Transport stream_;
    limits bounds_;
    client_options options_;
    std::string pending_;
    std::string read_window_;
    bool busy_ = false;
    bool reusable_ = true;
};

/// A persistent HTTP/1 client over TCP.
using connection = basic_connection<tcp::stream>;
extern template class basic_connection<tcp::stream>;
/// A persistent HTTP/1 client over any byte stream the application holds, wrapped in an any_stream: a proxy tunnel,
/// a stream from another protocol layer, or a tls::stream over one of those for https. When the stream reports
/// supports_concurrent_io() false, a request body is sent completely before the response is read.
extern template class basic_connection<any_stream>;

/// Connects to a numeric endpoint, sends `outgoing` with keep_alive forced off, returns the response and closes.
/// A missing Host is set from the endpoint. No DNS, redirects or retries. `io` must outlive the task.
task<http::response> async_fetch(
    io_context& io,
    tcp::endpoint endpoint,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
/// async_fetch with a GET of `target`.
task<http::response> async_get(
    io_context& io,
    tcp::endpoint endpoint,
    std::string target = "/",
    limits bounds = {},
    client_options options = {}
);

/// Sends `outgoing` to an absolute http or https URL on one new connection and returns the response. The URL sets
/// the target and Host; a Host in `outgoing` throws std::invalid_argument. Host names need DNS support and https
/// needs TLS support (else std::system_error with not_supported). Everything happens when the task runs. No
/// redirects, retries, cookies or decompression. For https, `client_options::tls` overrides system trust.
/// `client_options::allow_http2` lets direct connections offer HTTP/2. `io` must outlive the task.
task<http::response> async_fetch(
    io_context& io,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
/// URL async_fetch with GET.
task<http::response> async_get(io_context& io, std::string url, limits bounds = {}, client_options options = {});
/// URL async_fetch with POST, `body` and a Content-Type of `content_type`.
task<http::response> async_post(
    io_context& io,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
/// URL async_fetch on the context that runs the task.
task<http::response> async_fetch(
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
/// URL async_get on the context that runs the task.
task<http::response> async_get(std::string url, limits bounds = {}, client_options options = {});
/// URL async_post on the context that runs the task.
task<http::response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);

/// Runs URL async_fetch on a fresh context on this thread and returns the response. `wait` bounds the whole call
/// (30 s by default); expiry throws std::system_error with timed_out. Throws std::logic_error inside a running
/// PACE context.
[[nodiscard]] http::response fetch(
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);

/// Blocking URL GET; see fetch.
[[nodiscard]] inline http::response get(
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http1::fetch(std::move(url), http::detail::get_request(), std::move(wait), bounds, options);
}

/// Blocking URL POST of `body` with a Content-Type of `content_type`; see fetch.
[[nodiscard]] inline http::response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http1::fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(content_type)),
        std::move(wait),
        bounds,
        options
    );
}

#ifdef PACE_HAS_TLS
/// A persistent HTTP/1 client over TLS; the negotiated ALPN protocol must be http/1.1 or none.
using secure_connection = basic_connection<tls::stream>;
extern template class basic_connection<tls::stream>;
/// URL async_fetch over https with your TLS configuration (trust, verification, client certificate) instead of the
/// default. The call sets the ALPN offer itself (h2 and http/1.1, or http/1.1 alone through a proxy,
/// without `client_options::allow_http2` or without HTTP/2 support). The URL must be https and still sets the
/// certificate name and Host. `configuration` must outlive the task.
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
/// URL async_get over https with your TLS configuration.
task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    limits bounds = {},
    client_options options = {}
);

/// Blocking fetch over https with your TLS configuration, which must outlive the call.
[[nodiscard]] http::response fetch(
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);

/// Blocking GET over https with your TLS configuration, which must outlive the call.
[[nodiscard]] inline http::response get(
    const tls::config& configuration,
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
)
{
    return http1::fetch(configuration, std::move(url), http::detail::get_request(), std::move(wait), bounds, options);
}

/// serve_connection over a TLS stream whose handshake has completed; ALPN must be http/1.1 or none.
task<void> serve_connection(tls::stream stream, http::handler handle, server_options options = {});
/// serve over TLS: each accepted connection runs its handshake in its own task before HTTP, and a failed handshake
/// ends only that connection. `configuration` and the listener must outlive the task.
task<void> serve(
    tcp::listener& listener,
    const tls::config& configuration,
    http::handler handle,
    server_options options = {}
);
/// One-shot HTTPS exchange with a numeric endpoint. `peer_name` is the certificate name, SNI name and default
/// Host. `configuration` must outlive the task. When its `max_early_data` is nonzero and no proxy is set, the
/// exchange offers only ALPN http/1.1, sends a GET, HEAD or OPTIONS request as TLS early data when `resume` holds
/// an http/1.1 ticket, retries once on a fresh handshake without early data after a 425 reply, and retries once
/// with the server's ECH retry configurations.
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
/// One-shot HTTPS GET of `target`; see the async_fetch overload above.
task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    std::string target = "/",
    limits bounds = {},
    client_options options = {}
);
#endif
} // namespace pace::http1
