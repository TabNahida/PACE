#pragma once
#ifdef PACE_HAS_SOCKS5_GSSAPI
#include <pace/proxy/auth.hpp>

namespace pace::proxy
{
enum class protection : std::uint8_t
{
    authentication,
    integrity,
    confidentiality,
    selective
};

struct gss_method
{
    static constexpr std::uint8_t id = 1;
    /// GSS host-based service name (e.g. socks@proxy.example). Default acceptor credentials on the server.
    std::string service;
    protection level = protection::confidentiality;
    /// With selective protection, choose encryption for each outgoing application record.
    std::function<bool(std::span<const std::byte>)> encrypt{};
    task<std::string> authenticate(stream& conn, side role, std::size_t maximum, command cmd = command::connect) const;
};
} // namespace pace::proxy
#endif
