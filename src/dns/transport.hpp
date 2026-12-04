#pragma once
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include "dns/wire.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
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
/// also identifies the upstream's trust policy in the cache key.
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
};
} // namespace pace::dns
