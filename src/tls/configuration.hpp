#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS

namespace pace::tls
{
std::string_view client_sni(const config& configuration, const std::string& peer_name);
bool peer_name_required(const config& configuration) noexcept;
// Returns the selected server settings, or null when the default applies.
// Throws std::invalid_argument when the configuration asks clients for a certificate without saying how to verify
// one: a server never falls back to the system roots, which would admit any publicly issued certificate.
void validate_client_authentication(const config& configuration);
// Throws std::invalid_argument for a server_names table that add_server_name did not build, and for a listener or
// virtual host that fails validate_client_authentication.
void validate_server(const config& configuration);
const config* select_server_name(const config& configuration, std::string_view name);
const config* select_hello_host(const config& configuration, std::span<const std::byte> message);
config server_host_settings(const config& listener, const config& host);
} // namespace pace::tls
#endif
