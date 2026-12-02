#pragma once

#ifdef PACE_HAS_PROXY

#include <pace/dns/resolver.hpp>
#include <pace/http/router.hpp>
#include <pace/proxy/chain.hpp>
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
    std::chrono::milliseconds idle_timeout{120000};
    std::chrono::milliseconds setup_timeout{30000};
    std::size_t max_sessions = 256;
    /// An empty callback denies all requests. The callback may rewrite the requested target.
    std::function<access_decision(const access_request&)> authorize{};
    /// An optional second authorization check on each resolved numeric target.
    std::function<bool(const access_request&)> authorize_endpoint{};
    /// Extract and authenticate the caller. An empty result causes a 407 response.
    std::function<std::optional<std::string>(const http::request&)> authenticate{};
};

/// Build a streaming handler for CONNECT-UDP on HTTP/1.1, HTTP/2 and HTTP/3.
/// Mount it on the URI template's literal prefix or use it as a dedicated server handler.
http::handler connect_udp(connect_udp_options options);

/// Configure a DNS resolver to query an explicitly configured UDP server through a proxy chain.
/// Use with dns::options::servers and dns::options::upstream.
std::shared_ptr<const dns::transport> udp_dns_transport(chain route);
} // namespace pace::proxy
#endif
