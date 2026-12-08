// Fuzz input: one selector byte, then QUIC bytes from a peer. Covers what quic_wire leaves out: Initial packets
// through header protection and AEAD (raw datagrams, and the input sealed as the payload of a valid client Initial
// so its frames are reached), frames at the Initial, 0-RTT and Handshake levels, Retry integrity tags, and
// transport parameters sent by a client, which must re-encode to something that decodes again.

#include "quic/native/frames.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <system_error>

namespace
{
namespace wire = pace::quic::wire;

constexpr std::array<std::byte, 8> client_destination{
    std::byte{0x83},
    std::byte{0x94},
    std::byte{0xc8},
    std::byte{0xf0},
    std::byte{0x3e},
    std::byte{0x51},
    std::byte{0x57},
    std::byte{0x08}
};
constexpr std::array<std::byte, 8> client_source{
    std::byte{1},
    std::byte{2},
    std::byte{3},
    std::byte{4},
    std::byte{5},
    std::byte{6},
    std::byte{7},
    std::byte{8}
};

void frames(wire::bytes payload, wire::kind level)
{
    try
    {
        wire::reader input{payload};
        while (!input.rest.empty())
        {
            (void)wire::read_frame(input, level);
        }
    }
    catch (const std::system_error&)
    {
    }
}

// What a server does with a datagram that starts with a long header: inspect, remove the Initial protection and
// parse the frames.
void receive_initial(wire::bytes datagram)
{
    try
    {
        const auto header = wire::inspect(datagram, 8);
        if (header.type != wire::kind::initial)
        {
            return;
        }
        auto keys =
            wire::protection::initial(header.version, header.destination, false, pace::crypto::direction::decrypt);
        const auto plain = keys.open(datagram.first(header.size), header.number_offset, 0);
        if (plain)
        {
            frames(plain->payload, wire::kind::initial);
        }
    }
    catch (const std::system_error&)
    {
    }
}

void sealed_initial(bool second_version, wire::bytes payload)
{
    const auto version = second_version ? wire::v2 : wire::v1;
    auto packet = wire::prefix(wire::kind::initial, version, client_destination, client_source);
    packet.front() |= std::byte{3};
    wire::vector(packet, {});
    wire::varint(packet, 4 + payload.size() + 16);
    wire::integer(packet, 4, 0);
    auto keys = wire::protection::initial(version, client_destination, false, pace::crypto::direction::encrypt);
    const auto sealed = keys.seal(std::move(packet), payload, 0);
    receive_initial(sealed);
}

void retry(wire::bytes packet)
{
    (void)wire::valid_retry(wire::v1, client_destination, packet);
    (void)wire::valid_retry(wire::v2, client_destination, packet);
}

void client_parameters(wire::bytes encoded)
{
    wire::parameters decoded;
    try
    {
        decoded = wire::parameters::decode(encoded, false);
    }
    catch (const std::system_error&)
    {
        return;
    }
    try
    {
        (void)wire::parameters::decode(decoded.encode(), false);
    }
    catch (const std::system_error&)
    {
        std::abort();
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0 || size > 4096)
    {
        return 0;
    }
    const wire::bytes rest(reinterpret_cast<const std::byte*>(data) + 1, size - 1);
    switch (data[0] % 5)
    {
        case 0:
            receive_initial(rest);
            break;
        case 1:
            sealed_initial((data[0] & 0x80) != 0, rest);
            break;
        case 2:
            retry(rest);
            break;
        case 3:
            client_parameters(rest);
            break;
        default:
            frames(rest, wire::kind::initial);
            frames(rest, wire::kind::early);
            frames(rest, wire::kind::handshake);
            break;
    }
    return 0;
}
