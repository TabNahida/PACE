#pragma once
#include <pace/crypto/primitives.hpp>
#include <pace/p2p.hpp>
#include "net/socket_address.hpp"

namespace pace::p2p::stun_wire
{
using view = std::string_view;
constexpr std::uint32_t cookie = 0x2112a442;
constexpr unsigned request = 0x0001, success = 0x0101, failure = 0x0111;
constexpr unsigned use_candidate = 0x0025, error_code = 0x0009;
constexpr unsigned username = 0x0006, integrity = 0x0008, mapped = 0x0020, priority = 0x0024;
constexpr unsigned fingerprint = 0x8028, controlled = 0x8029, controlling = 0x802a;

inline void put(std::string& out, std::uint32_t value, unsigned bytes = 2)
{
    while (bytes)
    {
        out.push_back(static_cast<char>(value >> (8 * --bytes)));
    }
}

inline std::uint32_t get(view in, std::size_t offset, unsigned bytes = 2)
{
    std::uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
    {
        value = (value << 8) | static_cast<unsigned char>(in[offset + i]);
    }
    return value;
}

inline std::uint32_t crc(view input)
{
    std::uint32_t value = 0xffffffff;
    for (unsigned char c : input)
    {
        value ^= c;
        for (int i = 0; i < 8; ++i)
        {
            value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0u);
        }
    }
    return ~value ^ 0x5354554e;
}

inline std::string header(unsigned type, view transaction)
{
    std::string out;
    put(out, type);
    put(out, 0);
    put(out, cookie, 4);
    out += transaction;
    return out;
}

inline void attribute(std::string& out, unsigned kind, view data)
{
    put(out, kind);
    put(out, static_cast<unsigned>(data.size()));
    out += data;
    while (out.size() % 4)
    {
        out.push_back('\0');
    }
}

inline void length(std::string& out, std::size_t extra)
{
    const auto size = out.size() + extra - 20;
    out[2] = static_cast<char>(size >> 8);
    out[3] = static_cast<char>(size);
}

inline void finish(std::string& packet, view password)
{
    // RFC 8489 §14.5 covers the preceding attributes with the length through MESSAGE-INTEGRITY.
    length(packet, 24);
    const auto mac = crypto::legacy::hmac_sha1(as_bytes(password), as_bytes(packet));
    attribute(packet, integrity, as_string_view(mac));
    length(packet, 8);
    const auto sum = crc(packet);
    put(packet, fingerprint);
    put(packet, 4);
    put(packet, sum, 4);
}

inline std::string xor_address(const udp::endpoint& peer, view packet)
{
    const bool ipv6 = peer.family == address_family::ipv6;
    std::string address(ipv6 ? 16 : 4, '\0');
    if (::inet_pton(ipv6 ? AF_INET6 : AF_INET, peer.address.c_str(), address.data()) != 1)
    {
        throw std::invalid_argument("invalid STUN peer");
    }
    for (std::size_t i = 0; i < address.size(); ++i)
    {
        address[i] = static_cast<char>(address[i] ^ packet[4 + i]);
    }
    std::string value;
    put(value, ipv6 ? 2 : 1);
    put(value, peer.port ^ (cookie >> 16));
    return value + address;
}
} // namespace pace::p2p::stun_wire
