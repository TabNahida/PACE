#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include "dns/wire.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace pace::dns
{
udp::socket open_udp_query_socket(io_context& io, address_family family, std::uint16_t first_port);

inline std::string endpoint_key(const tcp::endpoint& ep)
{
    return "[" + ep.address + "%" + std::to_string(ep.scope_id) + "]:" + std::to_string(ep.port);
}

/// The encrypted module installs one context-affine driver per resolver. The immutable configuration
/// also identifies the upstream's trust policy and route in the cache key. Without `create`, the upstream is plaintext
/// DNS through `via`.
struct transport
{
    // An empty result means the transport opted into plaintext fallback and could not establish TLS.
    using driver = unique_function<task<std::optional<
        wire::message>>(const tcp::endpoint&, const wire::question&, bool, std::chrono::milliseconds, deadline)>;
    std::uint16_t default_port;
    std::optional<std::uint16_t> fallback_port;
    std::function<driver()> create;
    // Optional bootstrap, consulted only for an empty resolver_options::servers.
    std::function<task<std::vector<tcp::endpoint>>()> bootstrap{};
    // The application's route for the driver's connections and for plaintext DNS, including the fallback.
    std::shared_ptr<const custom_transport> via{};
    // Plaintext DNS itself (custom_dns_transport, proxy::udp_dns_transport), which may use port 53.
    bool plaintext = false;
};
} // namespace pace::dns
