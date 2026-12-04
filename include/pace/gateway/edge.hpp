#pragma once

#include <pace/http1/protocol.hpp>
#ifdef PACE_HAS_HTTP2
#include <pace/http2/protocol.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy/server.hpp>
#endif
#ifdef PACE_HAS_TLS
#include <pace/net/proxy_protocol.hpp>
#include <pace/net/relay.hpp>
#include <pace/tls/ech.hpp>
#endif

namespace pace::gateway
{
#ifdef PACE_HAS_TLS
/// A TLS backend for a split-mode ECH frontend.
struct ech_backend_route
{
    /// Virtual-host pattern, matched at port 443. An empty pattern is the default.
    std::string host{};
    /// Numeric address of a TLS listener, local or remote.
    tcp::endpoint endpoint{};
    /// Send this PROXY header before the ClientHello. The backend must trust this frontend.
    std::optional<proxy_protocol::version> proxy_protocol{};
};

/// The frontend routes on a separate table with the same pattern rules as HTTP virtual hosts.
struct ech_frontend_options
{
    tls::ech_keys keys{};
    std::vector<ech_backend_route> backends{};
    /// The established client-backend relay: idle for 5 minutes ends it; an empty idle_timeout disables that.
    relay_options relay{.idle_timeout = std::chrono::minutes(5)};
};
#endif

/// Settings for a TCP listener that dispatches HTTP and optionally SOCKS5.
struct gateway_options
{
    /// Time from TCP acceptance through classification, TLS negotiation and the first HTTP request head.
    /// On split ECH routes this also bounds the wait for the backend handshake.
    /// A listener's PROXY deadline can shorten it. Must be positive.
    std::chrono::milliseconds accept_timeout{5000};
    pace::http1::server_options http1{};
#ifdef PACE_HAS_HTTP2
    pace::http2::server_options http2{};
#endif
#ifdef PACE_HAS_TLS
    /// Borrowed server configuration. Offer "h2" and "http/1.1" in ALPN to serve both versions.
    const tls::config* tls = nullptr;
    /// Forward TLS to a split-mode ECH backend. Mutually exclusive with local TLS termination.
    std::optional<ech_frontend_options> ech{};
#endif
};

/// Accepts HTTP/1.1, HTTP/2 prior knowledge and configured TLS on one TCP port.
/// The listener and any borrowed TLS configuration must outlive the task.
task<void> serve_gateway(tcp::listener& listener, http::handler handle, gateway_options options = {});

#ifdef PACE_HAS_PROXY
namespace detail
{
task<void> serve_gateway(
    tcp::listener& listener,
    http::handler handle,
    gateway_options options,
    proxy::server_options socks,
    proxy::detail::server_authenticator auth
);
} // namespace detail

/// Also accepts SOCKS5 on the same port with a SOCKS5 authentication policy (a proxy::authentication_policy, no
/// authentication by default); the policy type decides whether the open-relay check applies. The SOCKS5 admission
/// limit counts all accepted connections.
template <class Auth = proxy::authentication<proxy::no_auth>>
task<void> serve_gateway(
    tcp::listener& listener,
    http::handler handle,
    gateway_options options,
    proxy::server_options socks,
    Auth auth = Auth(proxy::no_auth{})
)
{
    return detail::serve_gateway(
        listener,
        std::move(handle),
        std::move(options),
        std::move(socks),
        proxy::detail::make_server_authenticator(std::move(auth))
    );
}
#endif
} // namespace pace::gateway
