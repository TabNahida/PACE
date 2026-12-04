#pragma once

#ifdef PACE_HAS_PROXY

#include <pace/dns/resolver.hpp>
#include <pace/http/router.hpp>
#include <pace/proxy/chain.hpp>
#include <pace/proxy/policy_callback.hpp>
#include <pace/proxy/server.hpp>

namespace pace::proxy
{
inline constexpr std::string_view default_connect_udp_template = "/.well-known/masque/udp/{target_host}/{target_port}/";

/// The path and optional query of a CONNECT-UDP URI template, with RFC 6570 simple expansion.
class connect_udp_template
{
public:
    explicit connect_udp_template(std::string_view pattern = default_connect_udp_template);
    [[nodiscard]] std::string expand(const address& target) const;
    [[nodiscard]] std::optional<address> parse(std::string_view path) const;

private:
    std::string prefix_, delimiter_, suffix_;
    bool host_first_ = true;
};

struct connect_udp_options
{
    connect_udp_template uri{};
    /// A session without traffic in either direction ends.
    std::chrono::milliseconds idle_timeout{120000};
    /// Resolution and socket setup of a new session.
    std::chrono::milliseconds setup_timeout{30000};
    /// Concurrent sessions shared by every copy of the handler, at least 1. Beyond it requests get 503.
    std::size_t max_sessions = 256;
    /// Decides each request; may rewrite the target. May be a plain function or a coroutine. Empty: allow the
    /// requests of authenticated callers (`authenticate` set) and deny everything when `authenticate` is empty, as
    /// the SOCKS server does for an unauthenticated non-loopback listener.
    policy_callback<access_decision(const access_request&)> authorize{};
    /// A second check on each resolved numeric target. May be a plain function or a coroutine. Empty: the `allow`
    /// result of authorize.
    policy_callback<bool(const access_request&)> authorize_endpoint{};
    /// Extracts and authenticates the caller's identity. May be a plain function or a coroutine. An empty result
    /// answers 407.
    policy_callback<std::optional<std::string>(const http::request&)> authenticate{};
};

/// Builds a streaming handler for CONNECT-UDP on HTTP/1.1, HTTP/2 and HTTP/3.
/// Mount it on the URI template's literal prefix or use it as a dedicated server handler. Throws
/// std::invalid_argument for invalid options.
[[nodiscard]] http::handler connect_udp(connect_udp_options options);

/// A DNS transport that sends UDP queries to explicitly configured servers through a proxy chain. Use with
/// dns::resolver_options::servers and dns::resolver_options::upstream.
[[nodiscard]] std::shared_ptr<const dns::transport> udp_dns_transport(chain route);
} // namespace pace::proxy
#endif
