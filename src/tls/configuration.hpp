#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS
#include <algorithm>
#include <functional>

namespace pace::tls
{
// Visit the short local list once, even if the client repeats a suite. After a successful selection,
// only earlier client offers can improve it. This keeps the credential checks bounded by the local list.
template <class Suites, class Id, class Select>
void choose_cipher(
    cipher_preference order,
    const Suites& allowed,
    std::span<const std::uint16_t> offered,
    Id id,
    Select select
)
{
    for (const auto& candidate : allowed)
    {
        const auto match = std::ranges::find(offered, std::invoke(id, candidate));
        if (match == offered.end() || !select(candidate))
        {
            continue;
        }
        if (order != cipher_preference::client || match == offered.begin())
        {
            break;
        }
        offered = {offered.begin(), match};
    }
}

std::string_view client_sni(const config& configuration, const std::string& peer_name);
bool peer_name_required(const config& configuration) noexcept;
// Returns the selected server settings, or null when the default applies.
// Throws std::invalid_argument when the configuration asks clients for a certificate without saying how to verify
// one: a server never falls back to the system roots, which would admit any publicly issued certificate.
void validate_client_authentication(const config& configuration);
// Wire encoding of the DistinguishedName entries, excluding their enclosing vector's length.
std::vector<std::byte> encode_client_authorities(const config& configuration);
std::size_t tls13_authorities_limit();
// Throws std::invalid_argument for a server_names table that add_server_name did not build, and for a listener or
// virtual host that fails validate_client_authentication.
void validate_server(const config& configuration);
const config* select_server_name(const config& configuration, std::string_view name);
const config* select_hello_host(const config& configuration, std::span<const std::byte> message);
config server_host_settings(const config& listener, const config& host);
} // namespace pace::tls
#endif
