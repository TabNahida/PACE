#pragma once

#ifdef PACE_HAS_PROXY

#include <pace/http/router.hpp>
#include <pace/net/tcp.hpp>
#include <pace/proxy/chain.hpp>
#include <pace/proxy/ip.hpp>
#include <pace/proxy/policy_callback.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::proxy
{
inline constexpr std::string_view default_connect_ip_template = "/.well-known/masque/ip/{target}/{ipproto}/";

/// The path and optional query of a CONNECT-IP URI template (RFC 9484 section 3) with RFC 6570 simple expansion of
/// {target} and {ipproto}. Either variable may be absent; an absent one means "*". A template with both needs a
/// separator between them that an expanded value never contains (such as '/'). Throws std::invalid_argument for an
/// invalid template.
class connect_ip_template
{
public:
    explicit connect_ip_template(std::string_view pattern = default_connect_ip_template);
    /// The request path for `scope`; IPv6 colons and the prefix slash are percent-encoded. Throws
    /// std::invalid_argument for an invalid scope, or one the template cannot express.
    [[nodiscard]] std::string expand(const ip_scope& scope) const;
    /// The scope of a request path, or empty when the path does not match or a value is invalid: a target that is
    /// not "*", a DNS name or an IP prefix with zero host bits, or an ipproto that is not "*" or 0 to 255.
    [[nodiscard]] std::optional<ip_scope> parse(std::string_view path) const;

private:
    std::string prefix_, delimiter_, suffix_;
    bool has_target_ = true, has_protocol_ = true, target_first_ = true;
};

/// A CONNECT-IP request as the authorize callback sees it.
struct ip_access_request
{
    /// The client's address, when the server knows it.
    tcp::endpoint peer{"", 0};
    /// The identity `authenticate` returned, or empty.
    std::string user{};
    /// The requested scope.
    ip_scope scope{};
};

/// A CONNECT-IP server. Without `authorize` and `authenticate` it answers every request 403, as the SOCKS server does
/// for an unauthenticated listener.
struct connect_ip_options
{
    connect_ip_template uri{};
    /// Runs one accepted tunnel: assign the client its addresses, advertise routes and move packets. The tunnel ends
    /// when this returns, when the client ends it, or after idle_timeout without packets in either direction.
    /// Required.
    std::function<task<void>(ip_tunnel&)> handle{};
    /// A tunnel without packets in either direction ends.
    std::chrono::milliseconds idle_timeout{120000};
    /// Resolution of a DNS name target; on failure the request gets 502 with Proxy-Status dns_error.
    std::chrono::milliseconds setup_timeout{30000};
    /// Concurrent tunnels shared by every copy of the handler, at least 1. Beyond it requests get 503.
    std::size_t max_sessions = 256;
    /// Decides each request after authentication. May be a plain function or a coroutine. Empty: allow the requests
    /// of authenticated callers (`authenticate` set) and deny everything when `authenticate` is empty.
    policy_callback<bool(const ip_access_request&)> authorize{};
    /// Extracts and authenticates the caller's identity. May be a plain function or a coroutine. An empty result
    /// answers 407.
    policy_callback<std::optional<std::string>(const http::request&)> authenticate{};
    /// Decides whether the routes a client advertises (ROUTE_ADVERTISEMENT, a site-to-site client) may be the sources
    /// of its packets and the destinations of packets sent to it. Called with each advertisement on the tunnel's
    /// context; it must not block or throw. Empty: never; the routes are only reported by ip_tunnel::routes().
    std::function<bool(const std::vector<ip_route>&)> approve_client_routes{};
    /// Decides whether the addresses a client assigns to the proxy (ADDRESS_ASSIGN) may be the destinations of its
    /// packets. Called like approve_client_routes. Empty: never; they are only reported by
    /// ip_tunnel::local_addresses().
    std::function<bool(const std::vector<ip_assignment>&)> approve_client_addresses{};
};

/// Builds a streaming handler for CONNECT-IP on HTTP/1.1 (Upgrade: connect-ip), HTTP/2 and HTTP/3 (extended
/// CONNECT with :protocol connect-ip). Mount it on the URI template's literal prefix or use it as a dedicated server
/// handler. An invalid target or ipproto answers 400. Over QUIC DATAGRAM frames the tunnel must be able to carry
/// 1280-byte packets (the IPv6 minimum link MTU), or the request stream is reset. Throws std::invalid_argument for
/// invalid options.
[[nodiscard]] http::handler connect_ip(connect_ip_options options);
} // namespace pace::proxy
#endif
