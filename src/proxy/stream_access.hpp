#pragma once
#include <pace/proxy/stream.hpp>

namespace pace::proxy::detail
{
// Internals of proxy::stream for the rest of the module: RFC 1961 datagram protection of a control stream (for the
// SOCKS server and PACE's own tests), and the replay and tunnel construction of the HTTP CONNECT client.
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

    // Puts bytes read past a handshake back in front of the stream's input.
    static void replay(stream& transport, std::string_view bytes)
    {
        transport.replay(bytes);
    }

    // A stream over an HTTP/2 CONNECT tunnel, reporting the endpoints of the connection that carries it.
    static stream tunnel(http::tunnel inner, tcp::endpoint local, tcp::endpoint peer)
    {
        return {std::move(inner), std::move(local), std::move(peer)};
    }
};
} // namespace pace::proxy::detail
