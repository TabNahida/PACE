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
} // namespace pace::dns
#endif
