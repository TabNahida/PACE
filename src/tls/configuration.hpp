#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS

namespace pace::tls
{
std::string_view client_sni(const config& configuration, const std::string& peer_name);
bool peer_name_required(const config& configuration) noexcept;
// Returns the selected server settings, or null when the default applies.
// Throws std::invalid_argument for a server_names table that add_server_name did not build.
void validate_server_names(const config& configuration);
const config* select_server_name(const config& configuration, std::string_view name);
const config* select_hello_host(const config& configuration, std::span<const std::byte> message);
config server_host_settings(const config& listener, const config& host);
} // namespace pace::tls
#endif
