#pragma once

#ifdef PACE_HAS_HTTP_CLIENT
#include <pace/http/types.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/blocking.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif
#ifdef PACE_HAS_DNS
#include <pace/dns/resolver.hpp>
#endif
#ifdef PACE_HAS_HTTP1
#include <pace/http1/protocol.hpp>
#endif
#ifdef PACE_HAS_HTTP2
#include <pace/http2/protocol.hpp>
#endif
#ifdef PACE_HAS_HTTP3
#include <pace/http3/protocol.hpp>
#endif

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>

namespace pace::http
{
/// An HTTP version.
enum class protocol
{
    http1,
    http2,
    http3
};

/// The newer versions a client may switch to on its own for an https origin: HTTP/2 through ALPN when the pool
/// speaks HTTP/1.1, HTTP/3 through Alt-Svc or DNS HTTPS records.
enum class upgrade_policy
{
    /// Always use pool_options::version.
    none,
    /// HTTP/2 only.
    http2,
    /// HTTP/3 only.
    http3,
    /// HTTP/2 and HTTP/3.
    any
};

/// Configuration of a client. The client copies it, and owns its TLS, QUIC, proxy and DNS settings. Members for a
/// feature the build lacks are absent, so naming one fails to compile; the order of the others is fixed.
struct pool_options
{
    /// The version to start with: HTTP/1.1 when the build has it, else HTTP/2, else HTTP/3.
#ifdef PACE_HAS_HTTP1
    protocol version = protocol::http1;
#elif defined(PACE_HAS_HTTP2)
    protocol version = protocol::http2;
#else
    protocol version = protocol::http3;
#endif
    /// Automatic switches to newer versions.
    upgrade_policy upgrades = upgrade_policy::any;
#ifdef PACE_HAS_HTTP1
    /// HTTP/1 receive limits.
    http1::limits h1{};
    /// How an HTTP/1 connection closes after a response that ends it.
    http1::client_close_policy h1_close_policy = http1::client_close_policy::no_wait;
    /// Nonnegative wait of the graceful HTTP/1 close policy.
    std::chrono::milliseconds h1_close_timeout{100};
#endif
#ifdef PACE_HAS_HTTP2
    /// HTTP/2 receive limits.
    http2::limits h2{};
#endif
#ifdef PACE_HAS_HTTP3
    /// HTTP/3 receive limits.
    http3::limits h3{};
#endif
    /// Retire a connection after this much continuous idle time. Empty: keep idle connections until the client
    /// closes. A set value must be positive.
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(30);
    /// Maximum idle connections across all origins in this client; zero keeps none.
    std::size_t max_idle_connections = 16;
#ifdef PACE_HAS_TLS
    /// TLS configuration for https over TCP (trust, verification, client certificates); empty uses system trust.
    std::optional<pace::tls::config> tls{};
#endif
#ifdef PACE_HAS_HTTP3
    /// TLS configuration for HTTP/3, including trust and optional ECH; empty uses `tls` or system trust.
    std::optional<pace::tls::config> http3_tls{};
    /// QUIC settings for direct, upgraded and proxied HTTP/3 connections.
    quic::transport_options http3_transport{};
    /// Delay before starting TCP while HTTP/3 connects and opens its control streams.
    std::chrono::milliseconds http3_race_delay{250};
    /// Initial period for bypassing an unreachable HTTP/3 service.
    std::chrono::milliseconds http3_retry_delay{30000};
#endif
#ifdef PACE_HAS_PROXY
    /// An explicit route, including an empty chain for direct connections; overrides the environment.
    std::optional<proxy::chain> proxy{};
    /// Consult HTTP_PROXY, HTTPS_PROXY, ALL_PROXY and NO_PROXY for each origin when `proxy` is empty.
    bool use_environment_proxy = false;
#endif
#ifdef PACE_HAS_DNS
    /// Resolver settings for origins and service discovery.
    pace::dns::resolver_options dns{};
#endif
};

/// A context-local pool of connections, shared by origin. A call borrows the client and its context through
/// completion. The URL supplies scheme, authority and target. Connection failures and HTTP/3 421 responses can retry
/// idempotent requests. Bodies are buffered: for streaming, tunnels or datagrams use a version's connection. Move
/// only while no call runs; a moved-from client may be destroyed, assigned to, or asked is_open() and close().
class client
{
public:
    /// Throws std::invalid_argument for invalid options.
    explicit client(io_context& io, pool_options options = {});
    /// Closes the client.
    ~client();
    client(client&& other) noexcept;
    client& operator=(client&& other) noexcept;
    client(const client&) = delete;
    client& operator=(const client&) = delete;

#ifdef PACE_HAS_HTTP3
    /// Discard non-persistent Alt-Svc routes and reset HTTP/3 backoff for the runtime.
    /// Call on the owning context when the application detects a network change.
    void notify_network_change();
#endif

    /// Sends `outgoing` to `url` on a pooled or new connection and returns the response. Throws std::logic_error on
    /// another context or after close().
    task<response> fetch(std::string url, request outgoing);
    /// fetch with GET.
    task<response> get(std::string url);
    /// fetch with POST, `body` and a Content-Type of `content_type`.
    task<response> post(std::string url, std::string body, std::string content_type = "application/octet-stream");

    /// Closes every pooled connection at once and fails the calls in progress; idempotent. Call it on the owning
    /// context.
    void close() noexcept;
    /// False after close() and on a moved-from client.
    [[nodiscard]] bool is_open() const noexcept;

private:
    struct impl;
    std::shared_ptr<impl> state_;
};

/// Sends `outgoing` to an absolute http or https URL over a new connection of `version` and returns the
/// response; the URL sets the target and Host. One exchange: no redirects, retries, cookies or decompression.
/// Uses the protocol's default limits; call http1::, http2:: or http3:: async_fetch to set them. HTTP/1.1 offers
/// HTTP/2 through ALPN on https when HTTP/2 is built. A protocol the build lacks throws std::system_error with
/// not_supported from the task. Runs on the context that runs the task.
task<response> async_fetch(protocol version, std::string url, request outgoing);
/// async_fetch with GET.
task<response> async_get(protocol version, std::string url);
/// async_fetch with POST, `body` and a Content-Type of `content_type`.
task<response> async_post(
    protocol version,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream"
);
/// Runs async_fetch on a fresh context on this thread. `wait` bounds the whole call (30 s by default); expiry
/// throws std::system_error with timed_out. Throws std::logic_error inside a running PACE context.
[[nodiscard]] response fetch(protocol version, std::string url, request outgoing, blocking_options wait = {});
/// Blocking GET; see fetch.
[[nodiscard]] response get(protocol version, std::string url, blocking_options wait = {});
/// Blocking POST of `body` with a Content-Type of `content_type`; see fetch.
[[nodiscard]] response post(
    protocol version,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {}
);

/// async_fetch with `pool_options{}.version`: HTTP/1.1 when it is built (offering HTTP/2 through ALPN on https when
/// that is built too), else HTTP/2, else HTTP/3. The same declaration in every build that has the unified client.
task<response> async_fetch(std::string url, request outgoing);
/// async_get with `pool_options{}.version`.
task<response> async_get(std::string url);
/// async_post with `pool_options{}.version`.
task<response> async_post(std::string url, std::string body, std::string content_type = "application/octet-stream");
/// fetch with `pool_options{}.version`.
[[nodiscard]] response fetch(std::string url, request outgoing, blocking_options wait = {});
/// get with `pool_options{}.version`.
[[nodiscard]] response get(std::string url, blocking_options wait = {});
/// post with `pool_options{}.version`.
[[nodiscard]] response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {}
);
} // namespace pace::http
#endif
