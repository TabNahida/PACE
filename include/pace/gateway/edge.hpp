#pragma once

#include <pace/http1/protocol.hpp>
#ifdef PACE_HAS_HTTP2
#include <pace/http2/protocol.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy/server.hpp>
#endif
#ifdef PACE_HAS_NATIVE_TLS
#include <pace/tls/ech.hpp>
#endif

namespace pace::http
{
#ifdef PACE_HAS_NATIVE_TLS
/// A TLS backend for a split-mode ECH frontend.
struct ech_backend
{
    /// Virtual-host pattern, matched at port 443. An empty pattern is the default.
    std::string host;
    /// Numeric address of a TLS listener, local or remote.
    tcp::endpoint endpoint;
    /// Send this PROXY header before the ClientHello. The backend must trust this frontend.
    std::optional<proxy_protocol::version> proxy_protocol{};
};

/// The frontend routes on a separate table with the same pattern rules as HTTP virtual hosts.
struct ech_frontend_options
{
    tls::ech_keys keys;
    std::vector<ech_backend> backends;
    relay_options relay{};
};
#endif

/// Settings for a TCP listener that dispatches HTTP and optionally SOCKS5.
struct gateway_options
{
    /// Time from TCP acceptance through classification, TLS negotiation and the first HTTP request head.
    /// On split ECH routes this also bounds the wait for the backend handshake.
    /// A listener's PROXY deadline can shorten it. Must be positive.
    std::chrono::milliseconds accept_timeout{5000};
    server_options http1{};
#ifdef PACE_HAS_HTTP2
    http2::limits http2{};
#endif
#ifdef PACE_HAS_TLS
    /// Borrowed server context. Offer "h2" and "http/1.1" in ALPN to serve both versions.
    const tls::context* tls = nullptr;
#endif
#ifdef PACE_HAS_NATIVE_TLS
    /// Native TLS HTTP/1.1 server configuration, including for a trusted ECH backend.
    const tls::config* native_tls = nullptr;
    /// Forward TLS to a split-mode ECH backend. Mutually exclusive with local TLS termination.
    std::optional<ech_frontend_options> ech{};
#endif
};

/// Accepts HTTP/1.1, HTTP/2 prior knowledge and configured TLS on one TCP port.
/// The listener and any borrowed TLS configuration must outlive the task.
task<void> serve_gateway(tcp::listener& listener, handler handle, gateway_options options = {});

#ifdef PACE_HAS_PROXY
/// Also accepts SOCKS5 on the same port. The SOCKS5 admission limit counts all accepted connections.
/// The authentication flag must be true only when the supplied policy excludes unauthenticated access.
task<void> serve_gateway(
    tcp::listener& listener,
    handler handle,
    gateway_options options,
    proxy::server_options socks,
    proxy::authenticator auth,
    bool requires_authentication
);

/// Shared listener with a SOCKS5 authentication policy. Uses no authentication by default.
template <class Auth = proxy::authentication<proxy::no_auth>>
task<void> serve_gateway(
    tcp::listener& listener,
    handler handle,
    gateway_options options,
    proxy::server_options socks,
    Auth auth = Auth(proxy::no_auth{})
)
{
    constexpr bool requires_authentication = []
    {
        if constexpr (requires { std::bool_constant<Auth::requires_authentication>{}; })
        {
            return Auth::requires_authentication;
        }
        return false;
    }();
    return serve_gateway(
        listener,
        std::move(handle),
        std::move(options),
        std::move(socks),
        [auth = std::move(auth)](proxy::stream& conn, proxy::side role, proxy::handshake_limits limits)
        { return auth.negotiate(conn, role, limits); },
        requires_authentication
    );
}
#endif
} // namespace pace::http
