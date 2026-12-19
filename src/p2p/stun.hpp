#pragma once
#include <pace/p2p.hpp>

namespace pace::p2p::detail
{
// A validated STUN Binding request or response. Views borrow the datagram.
struct binding
{
    std::string_view transaction, username, mapped;
    std::optional<ice_role> role;
    std::string_view tie;
    std::uint32_t priority = 0;
    bool nominate = false, conflict = false, forbidden = false;
};

[[nodiscard]] std::optional<binding> authenticate(std::string_view packet, std::string_view password);
std::string random_id(std::size_t size);
std::string probe(
    std::string_view id,
    const credentials& local,
    const credentials& remote,
    ice_role role,
    std::string_view tie,
    bool nominate
);
std::string reply(const udp::endpoint& peer, std::string_view id, std::string_view password, bool conflict);
std::optional<udp::endpoint> mapping(std::string_view packet, std::string_view id);
std::optional<udp::endpoint> peer_mapping(std::string_view value, std::string_view transaction);
std::string discovery(std::string_view id);
} // namespace pace::p2p::detail
