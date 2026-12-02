#pragma once
#ifdef PACE_HAS_DNS_ENCRYPTED
#include <pace/dns/resolver.hpp>
#include <pace/tls/handshake.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace pace::dns
{
enum class dot_profile
{
    strict,       ///< Require an encrypted and authenticated connection.
    opportunistic ///< Prefer verified TLS, but allow unverified TLS or plaintext DNS.
};

/// DNS over TLS. Supply numeric bootstrap servers in options::servers. An omitted port selects 853.
/// Uses the strict profile, authenticating the TLS peer using server_name and configuration.
std::shared_ptr<const transport> dns_over_tls(std::string server_name, tls::config configuration = {});

/// An empty server_name in the opportunistic profile selects TLS without authentication or SNI.
/// If TLS cannot be established, opportunistic DNS uses the same server address at plaintext_port.
std::shared_ptr<const transport> dns_over_tls(
    std::string server_name,
    tls::config configuration,
    dot_profile profile,
    std::uint16_t plaintext_port = 53
);
#ifdef PACE_HAS_DOH
enum class doh_method
{
    get,
    post
};

struct doh_options
{
    doh_method method = doh_method::post;
    dot_profile profile = dot_profile::strict;
    std::uint16_t plaintext_port = 53;
    /// Race HTTP/3 against HTTP/2 when both are available. Reuse either protocol.
    bool prefer_http3 = true;
};

/// DNS over HTTPS, authenticated against the template's HTTPS host.
/// Without numeric options::servers, the system resolves this host once per transport configuration.
std::shared_ptr<const transport> dns_over_https(
    std::string uri_template,
    tls::config configuration = {},
    doh_options options = {}
);
#endif

#ifdef PACE_HAS_DOQ
struct doq_options
{
    dot_profile profile = dot_profile::strict;
    std::uint16_t plaintext_port = 53;
    /// Permit standard replay-safe DNS queries in 0-RTT with a suitable native TLS ticket.
    bool allow_early_data = false;
};

/// DNS over QUIC. Supply numeric bootstrap servers in options::servers. An omitted port selects 853.
std::shared_ptr<const transport> dns_over_quic(
    std::string server_name,
    tls::config configuration = {},
    doq_options options = {}
);
#endif
} // namespace pace::dns
#endif
