#pragma once
#include <pace/proxy/stream.hpp>

namespace pace::proxy::detail
{
// RFC 1961 datagram protection of a control stream, for the SOCKS server and PACE's own tests.
struct stream_access
{
    static std::size_t packet_capacity(const stream& control, std::size_t mtu)
    {
        return control.packet_capacity(mtu);
    }

    static std::vector<std::byte> protect_packet(stream& control, std::span<const std::byte> plain)
    {
        return control.protect_packet(plain);
    }

    static std::vector<std::byte> unprotect_packet(stream& control, std::span<const std::byte> wire)
    {
        return control.unprotect_packet(wire);
    }
};
} // namespace pace::proxy::detail
