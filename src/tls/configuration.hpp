#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS

namespace pace::tls
{
std::string_view client_sni(const config& configuration, const std::string& peer_name);
bool peer_name_required(const config& configuration) noexcept;
// Returns the selected server settings, or null when the default applies.
const config* select_server_name(const config& configuration, std::string_view name);
} // namespace pace::tls
#endif
