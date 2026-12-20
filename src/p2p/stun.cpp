#include "p2p/stun.hpp"

#include <pace/crypto/primitives.hpp>
#include "net/socket_address.hpp"
#include "p2p/stun_wire.hpp"

#include <array>
#include <system_error>

namespace pace::p2p
{
namespace
{
using namespace stun_wire;

std::string random_bytes(std::size_t length)
{
    std::string out(length, '\0');
    crypto::random_bytes(std::as_writable_bytes(std::span(out)));
    return out;
}

std::string response(const udp::endpoint& peer, view transaction, view password)
{
    auto packet = header(success, transaction);
    attribute(packet, mapped, xor_address(peer, packet));
    finish(packet, password);
    return packet;
}

std::optional<udp::endpoint> decode(view value, view packet)
{
    if (value.size() != 8 && value.size() != 20)
    {
        return {};
    }
    const bool ipv6 = value.size() == 20;
    const auto port = static_cast<std::uint16_t>(get(value, 2) ^ (cookie >> 16));
    if (!port || get(value, 0) != (ipv6 ? 2u : 1u))
    {
        return {};
    }
    std::array<unsigned char, 16> raw{};
    for (std::size_t i = 4; i < value.size(); ++i)
    {
        raw[i - 4] = static_cast<unsigned char>(value[i] ^ packet[i]);
    }
    char text[INET6_ADDRSTRLEN]{};
    if (!::inet_ntop(ipv6 ? AF_INET6 : AF_INET, raw.data(), text, sizeof(text)))
    {
        return {};
    }
    if (view(text) == "::" || view(text) == "0.0.0.0")
    {
        return {};
    }
    return udp::endpoint{text, port, ipv6 ? address_family::ipv6 : address_family::ipv4};
}
} // namespace

std::optional<detail::binding> detail::authenticate(view packet, view password)
{
    if (packet.size() < 52 || packet.size() > 2048 || get(packet, 2) != packet.size() - 20
        || get(packet, 4, 4) != cookie)
    {
        return {};
    }
    const auto type = get(packet, 0);
    const auto end = packet.size() - 32;
    if ((type != request && type != success && type != failure) || get(packet, end) != integrity
        || get(packet, end + 2) != 20 || get(packet, end + 24) != fingerprint || get(packet, end + 26) != 4
        || get(packet, end + 28, 4) != crc(packet.substr(0, end + 24)))
    {
        return {};
    }
    std::string signed_data(packet.substr(0, end));
    length(signed_data, 24);
    if (!crypto::legacy::verify_hmac_sha1(
            as_bytes(password),
            as_bytes(signed_data),
            as_bytes(packet.substr(end + 4, 20)),
            20
        ))
    {
        return {};
    }
    binding result{};
    result.transaction = packet.substr(8, 12);

    for (std::size_t i = 20; i < end;)
    {
        if (end - i < 4)
        {
            return {};
        }
        const auto kind = get(packet, i);
        const auto n = get(packet, i + 2);
        i += 4;
        const auto padded = (n + 3u) & ~3u;
        if (padded > end - i)
        {
            return {};
        }
        const auto data = packet.substr(i, n);
        i += padded;
        switch (kind)
        {
            case username:
                if (!result.username.empty() || !n)
                {
                    return {};
                }
                result.username = data;
                break;
            case priority:
                if (result.priority || n != 4 || !get(data, 0, 4) || get(data, 0, 4) > 0x7fffffff)
                {
                    return {};
                }
                result.priority = get(data, 0, 4);
                break;
            case use_candidate:
                if (n || result.nominate)
                {
                    return {};
                }
                result.nominate = true;
                break;
            case error_code:
                if (result.conflict || result.forbidden || n < 4)
                {
                    return {};
                }
                result.conflict = get(data, 0, 4) == 0x00000457;
                result.forbidden = get(data, 0, 4) == 0x00000403;
                if (!result.conflict && !result.forbidden)
                {
                    return {};
                }
                break;
            case controlled:
            case controlling:
                if (result.role || n != 8)
                {
                    return {};
                }
                result.tie = data;
                result.role = kind == controlled ? ice_role::controlled : ice_role::controlling;
                break;
            case mapped:
                if (!result.mapped.empty() || !n)
                {
                    return {};
                }
                result.mapped = data;
                break;
            default:
                if (kind < 0x8000 || kind == fingerprint)
                {
                    return {};
                }
        }
    }
    if (type == request)
    {
        if (!result.role || !result.priority || result.username.empty() || !result.mapped.empty() || result.conflict
            || result.forbidden || (result.nominate && result.role != ice_role::controlling))
        {
            return {};
        }
    }
    else if (
        result.role || result.priority || result.nominate || !result.username.empty()
        || (result.conflict || result.forbidden) != (type == failure) || result.mapped.empty() != (type == failure)
    )
    {
        return {};
    }
    return result;
}

std::string detail::random_id(std::size_t size)
{
    return random_bytes(size);
}

std::string detail::probe(
    view id,
    const credentials& local,
    const credentials& remote,
    ice_role role,
    view tie,
    bool nominate
)
{
    auto packet = header(request, id);
    attribute(packet, username, remote.ufrag + ":" + local.ufrag);
    attribute(packet, priority, "\x6e\xff\xff\xff");
    attribute(packet, role == ice_role::controlling ? controlling : controlled, tie);
    if (nominate)
    {
        attribute(packet, use_candidate, {});
    }
    finish(packet, remote.password);
    return packet;
}

std::string detail::reply(const udp::endpoint& peer, view id, view password, bool conflict)
{
    if (!conflict)
    {
        return response(peer, id, password);
    }
    auto packet = header(failure, id);
    attribute(packet, error_code, view("\0\0\x04\x57Role Conflict", 17));
    finish(packet, password);
    return packet;
}

std::string detail::discovery(view id)
{
    auto packet = header(request, id);
    length(packet, 8);
    const auto sum = crc(packet);
    put(packet, fingerprint);
    put(packet, 4);
    put(packet, sum, 4);
    return packet;
}

std::optional<udp::endpoint> detail::peer_mapping(view value, view transaction)
{
    return decode(value, header(success, transaction));
}

// Public STUN Binding servers need no short-term credentials. Match the server and
// random transaction separately from authenticated peer checks. FINGERPRINT is optional.
std::optional<udp::endpoint> detail::mapping(view packet, view id)
{
    if (packet.size() < 20 || get(packet, 0) != success || get(packet, 2) != packet.size() - 20
        || get(packet, 4, 4) != cookie || packet.substr(8, 12) != id)
    {
        return {};
    }
    view value;
    for (std::size_t i = 20; i < packet.size();)
    {
        if (packet.size() - i < 4)
        {
            return {};
        }
        const auto kind = get(packet, i);
        const auto n = get(packet, i + 2);
        const auto padded = (n + 3u) & ~3u;
        if (padded > packet.size() - i - 4)
        {
            return {};
        }
        if (kind == mapped)
        {
            if (!value.empty() || !n)
            {
                return {};
            }
            value = packet.substr(i + 4, n);
        }
        else if (kind == fingerprint)
        {
            if (n != 4 || i + 8 != packet.size() || get(packet, i + 4, 4) != crc(packet.substr(0, i)))
            {
                return {};
            }
        }
        else if (kind < 0x8000 && kind != 0x0001)
        {
            return {};
        }
        i += 4 + padded;
    }
    return decode(value, packet);
}
} // namespace pace::p2p
