#pragma once
#ifdef PACE_HAS_DNS_ENCRYPTED
#include <pace/dns/resolver.hpp>
#include <pace/tls/handshake.hpp>

#include <cstdint>
#include <memory>
#include <string>

namespace pace::dns
{
/// Privacy profile of an encrypted DNS transport (RFC 8310).
enum class privacy_profile
{
    strict,       ///< Require an encrypted and authenticated connection.
    opportunistic ///< Prefer verified encryption, but allow unverified encryption or plaintext DNS.
};

struct dot_options
{
    privacy_profile profile = privacy_profile::strict;
    /// Opportunistic only: plaintext DNS port at the same address when TLS cannot be established.
    std::uint16_t plaintext_port = 53;
    /// Where the TCP streams come from: empty uses PACE's sockets; otherwise TLS runs over via.open_stream, which must
    /// be set, and the opportunistic plaintext fallback uses `via` as custom_dns_transport does.
    custom_transport via{};
};

/// DNS over TLS. Supply numeric bootstrap servers in resolver_options::servers. An omitted port selects 853.
/// The strict profile authenticates the TLS peer using server_name and configuration. In the opportunistic profile,
/// an empty server_name selects TLS without authentication or SNI, and if TLS cannot be established the resolver
/// uses the same server address at plaintext_port. Throws std::invalid_argument for invalid settings.
[[nodiscard]] std::shared_ptr<const transport> dns_over_tls(
    std::string server_name,
    tls::config configuration = {},
    dot_options options = {}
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
    privacy_profile profile = privacy_profile::strict;
    std::uint16_t plaintext_port = 53;
    /// Race HTTP/3 against HTTP/2 when both are available. Reuse either protocol.
    bool prefer_http3 = true;
    /// Where the TCP streams come from: empty uses PACE's sockets; otherwise HTTP/2 over TLS runs over
    /// via.open_stream, which must be set and must return a stream that allows one read and one write at once
    /// (another one fails the lookup with std::invalid_argument, without plaintext fallback). HTTP/3 is not used then
    /// (prefer_http3 is ignored), and a build without HTTP/2 throws std::invalid_argument.
    /// The opportunistic plaintext fallback uses `via` as custom_dns_transport does.
    custom_transport via{};
};

/// DNS over HTTPS, authenticated against the template's HTTPS host.
/// Without numeric resolver_options::servers, the system resolves this host once per transport configuration.
[[nodiscard]] std::shared_ptr<const transport> dns_over_https(
    std::string uri_template,
    tls::config configuration = {},
    doh_options options = {}
);
#endif

#ifdef PACE_HAS_DOQ
struct doq_options
{
    privacy_profile profile = privacy_profile::strict;
    std::uint16_t plaintext_port = 53;
    /// Permit standard replay-safe DNS queries in 0-RTT with a suitable native TLS ticket.
    bool allow_early_data = false;
    /// Where the UDP datagrams come from: empty uses PACE's sockets; otherwise each QUIC connection runs over one
    /// path from via.open_datagram, which must be set. The opportunistic plaintext fallback uses `via` as
    /// custom_dns_transport does.
    custom_transport via{};
};

/// DNS over QUIC. Supply numeric bootstrap servers in resolver_options::servers. An omitted port selects 853.
[[nodiscard]] std::shared_ptr<const transport> dns_over_quic(
    std::string server_name,
    tls::config configuration = {},
    doq_options options = {}
);
#endif
} // namespace pace::dns
#endif
