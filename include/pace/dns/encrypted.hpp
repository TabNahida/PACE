#pragma once
#ifdef PACE_HAS_DNS_ENCRYPTED
#include <pace/dns/resolver.hpp>
#include <pace/tls/handshake.hpp>

namespace pace::dns
{
/// DNS over TLS. Supply numeric bootstrap servers in options::servers. An omitted port selects 853.
/// The TLS peer is authenticated using server_name and configuration.
std::shared_ptr<const transport> dns_over_tls(std::string server_name, tls::config configuration = {});
} // namespace pace::dns
#endif
