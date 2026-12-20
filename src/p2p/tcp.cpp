#include "p2p/checks.hpp"
#include "p2p/stun.hpp"

#include <array>
#include <system_error>

namespace pace::p2p
{
namespace
{
void verify(bool ok)
{
    if (!ok)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "P2P TCP handshake");
    }
}

// RFC 4571 framing during the checks only. read_exact never consumes the first application byte.
task<void> send_frame(tcp::stream& stream, std::string packet)
{
    verify(packet.size() <= 2048);
    const auto n = packet.size();
    packet.insert(0, 2, '\0');
    packet[0] = static_cast<char>(n >> 8);
    packet[1] = static_cast<char>(n & 255);
    co_await stream.write_all(as_bytes(packet));
}

task<std::string> read_frame(tcp::stream& stream)
{
    std::array<std::byte, 2> prefix{};
    co_await stream.read_exact(prefix);
    const auto n = std::to_integer<unsigned>(prefix[0]) * 256 + std::to_integer<unsigned>(prefix[1]);
    verify(n >= 20 && n <= 2048);
    std::string packet(n, '\0');
    co_await stream.read_exact(std::as_writable_bytes(std::span(packet)));
    co_return packet;
}

struct handshake
{
    tcp::stream& stream;
    const credentials& local;
    const credentials& remote;
    ice_role role;
    std::string tie = detail::random_id(8);

    task<void> probe(bool nominate)
    {
        const auto id = detail::random_id(12);
        co_await send_frame(stream, detail::probe(id, local, remote, role, tie, nominate));
        const auto packet = co_await read_frame(stream);
        const auto reply = detail::authenticate(packet, remote.password);
        verify(reply && reply->transaction == id && detail::peer_mapping(reply->mapped, id).has_value());
    }

    task<void> respond(bool nominate)
    {
        const auto packet = co_await read_frame(stream);
        const auto request = detail::authenticate(packet, local.password);
        if (!request || !request->role || request->role == role || request->nominate != nominate
            || request->username != local.ufrag + ":" + remote.ufrag)
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "P2P TCP handshake");
        }
        const auto peer = stream.remote_endpoint();
        const udp::endpoint observed{peer.address, peer.port, peer.family, peer.scope_id};
        co_await send_frame(stream, detail::reply(observed, request->transaction, local.password, false));
    }
};
} // namespace

task<tcp::stream> dial_tcp(tcp::endpoint peer, credentials local, credentials remote, std::chrono::milliseconds timeout)
{
    detail::validate(local);
    detail::validate(remote);
    const auto expires = detail::limit(timeout);
    tcp::stream stream(this_context());
    co_await with_deadline(expires, stream.connect(std::move(peer)));
    handshake checks{stream, local, remote, ice_role::controlling};
    co_await with_deadline(expires, checks.probe(false));
    co_await with_deadline(expires, checks.respond(false));
    co_await with_deadline(expires, checks.probe(true));
    co_return std::move(stream);
}

task<tcp::stream> accept_tcp(
    tcp::listener& listener,
    credentials local,
    credentials remote,
    std::chrono::milliseconds timeout
)
{
    detail::validate(local);
    detail::validate(remote);
    const auto expires = detail::limit(timeout);
    auto stream = co_await with_deadline(expires, listener.accept());
    handshake checks{stream, local, remote, ice_role::controlled};
    co_await with_deadline(expires, checks.respond(false));
    co_await with_deadline(expires, checks.probe(false));
    co_await with_deadline(expires, checks.respond(true));
    co_return std::move(stream);
}
} // namespace pace::p2p
