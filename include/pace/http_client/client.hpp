#pragma once

#ifdef PACE_HAS_HTTP_CLIENT
#include <pace/http/url_calls.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif
#include <pace/net/tcp.hpp>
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

namespace pace::http
{
enum class protocol
{
    http1,
    http2,
    http3
};

struct pool_options
{
#ifdef PACE_HAS_HTTP1
    protocol version = protocol::http1;
#elif defined(PACE_HAS_HTTP2)
    protocol version = protocol::http2;
#else
    protocol version = protocol::http3;
#endif
#ifdef PACE_HAS_HTTP1
    http::limits h1{};
    http::client_options close{};
#endif
#ifdef PACE_HAS_HTTP2
    http2::limits h2{};
#endif
#ifdef PACE_HAS_HTTP3
    http3::limits h3{};
    /// TLS configuration for HTTP/3, including trust and optional ECH.
    std::optional<tls::config> http3_tls{};
    /// Origin transport settings for direct, upgraded, and proxied HTTP/3 connections.
    quic::transport_options http3_transport{};
#endif
#ifdef PACE_HAS_TLS
    std::optional<tls::config> tls_config{};
#endif
    /// Retire a connection after this much continuous idle time. Zero disables the timer.
    std::chrono::milliseconds idle_timeout{30000};
    /// Maximum idle connections across all origins in this client. Zero disables idle retention.
    std::size_t max_idle_connections = 16;
    /// Allow automatic protocol upgrades.
    bool auto_upgrade = true;
    /// Allow ALPN to select HTTP/2 when both HTTP/1 and HTTP/2 are enabled.
    bool auto_upgrade_http2 = true;
#ifdef PACE_HAS_PROXY
    /// An explicit route, including an empty chain for direct connections, overrides the environment.
    std::optional<proxy::chain> proxy{};
    /// Consult HTTP_PROXY, HTTPS_PROXY, ALL_PROXY and NO_PROXY for each origin.
    bool use_environment_proxy = false;
#endif
#ifdef PACE_HAS_HTTP3
    /// Allow HTTPS to use HTTP/3 discovered through Alt-Svc or DNS.
    bool auto_upgrade_http3 = true;
    /// Delay before starting TCP while HTTP/3 connects and opens its control streams.
    std::chrono::milliseconds http3_race_delay{250};
    /// Initial period for bypassing an unreachable HTTP/3 service.
    std::chrono::milliseconds http3_retry_delay{30000};
#endif
#ifdef PACE_HAS_DNS
    /// Resolver settings for direct origin and service discovery.
    dns::resolver_options dns_config{};
#endif
};

/// Context-local pool. A call borrows the client and context through completion.
/// The URL supplies scheme, authority and target. Connection failures and HTTP/3 421 responses
/// can retry idempotent requests.
class client
{
public:
    explicit client(io_context& io, pool_options options = {});
    ~client();
    client(const client&) = delete;
    client& operator=(const client&) = delete;

#ifdef PACE_HAS_HTTP3
    /// Discard non-persistent Alt-Svc routes and reset HTTP/3 backoff for the runtime.
    /// Call on the owning context when the application detects a network change.
    void notify_network_change();
#endif

    task<response> fetch(std::string url, request outgoing);
    task<response> get(std::string url);
    task<response> post(std::string url, std::string body, std::string content_type = "application/octet-stream");

private:
    struct impl;
    std::shared_ptr<impl> state_;
};

inline namespace url_client
{
task<response> async_fetch(protocol version, std::string url, request outgoing);
task<response> async_get(protocol version, std::string url);
task<response> async_post(
    protocol version,
    std::string url,
    std::string body,
    std::string type = "application/octet-stream"
);
response fetch(protocol version, std::string url, request outgoing, blocking_options wait = {});
response get(protocol version, std::string url, blocking_options wait = {});
response post(
    protocol version,
    std::string url,
    std::string body,
    std::string type = "application/octet-stream",
    blocking_options wait = {}
);
#ifndef PACE_HAS_HTTP1
// The HTTP/1 module supplies these short forms when it is enabled.
inline task<response> async_fetch(std::string url, request outgoing)
{
    return async_fetch(pool_options{}.version, std::move(url), std::move(outgoing));
}

inline task<response> async_get(std::string url)
{
    return async_get(pool_options{}.version, std::move(url));
}

inline task<response> async_post(std::string url, std::string body, std::string type = "application/octet-stream")
{
    return async_post(pool_options{}.version, std::move(url), std::move(body), std::move(type));
}

inline response fetch(std::string url, request outgoing, blocking_options wait = {})
{
    return fetch(pool_options{}.version, std::move(url), std::move(outgoing), std::move(wait));
}

inline response get(std::string url, blocking_options wait = {})
{
    return get(pool_options{}.version, std::move(url), std::move(wait));
}

inline response post(
    std::string url,
    std::string body,
    std::string type = "application/octet-stream",
    blocking_options wait = {}
)
{
    return post(pool_options{}.version, std::move(url), std::move(body), std::move(type), std::move(wait));
}
#endif
} // namespace url_client
} // namespace pace::http
#endif
