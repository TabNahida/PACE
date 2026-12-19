#include "webrtc/stun.hpp"

#include <pace/crypto/primitives.hpp>
#include <pace/runtime/operation.hpp>
#include "net/socket_address.hpp"
#include "webrtc/checks.hpp"

#include <array>
#include <system_error>

namespace pace::webrtc
{
namespace
{
using namespace std::chrono_literals;
using view = std::string_view;
constexpr std::uint32_t cookie = 0x2112a442;
constexpr unsigned request = 0x0001, success = 0x0101;
constexpr unsigned username = 0x0006, integrity = 0x0008, mapped = 0x0020, priority = 0x0024;
constexpr unsigned fingerprint = 0x8028, controlled = 0x8029, controlling = 0x802a;

void put(std::string& out, std::uint32_t value, unsigned bytes = 2)
{
    while (bytes)
    {
        out.push_back(static_cast<char>(value >> (8 * --bytes)));
    }
}

std::uint32_t get(view in, std::size_t offset, unsigned bytes = 2)
{
    std::uint32_t value = 0;
    for (unsigned i = 0; i < bytes; ++i)
    {
        value = (value << 8) | static_cast<unsigned char>(in[offset + i]);
    }
    return value;
}

std::string random_bytes(std::size_t length)
{
    std::string out(length, '\0');
    crypto::random_bytes(std::as_writable_bytes(std::span(out)));
    return out;
}

std::uint32_t crc(view input)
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

std::string header(unsigned type, view transaction)
{
    std::string out;
    put(out, type);
    put(out, 0);
    put(out, cookie, 4);
    out += transaction;
    return out;
}

void attribute(std::string& out, unsigned kind, view data)
{
    put(out, kind);
    put(out, static_cast<unsigned>(data.size()));
    out += data;
    while (out.size() % 4)
    {
        out.push_back('\0');
    }
}

void length(std::string& out, std::size_t extra)
{
    const auto size = out.size() + extra - 20;
    out[2] = static_cast<char>(size >> 8);
    out[3] = static_cast<char>(size);
}

void finish(std::string& packet, view password)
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

std::string response(const udp::endpoint& peer, view transaction, view password)
{
    auto packet = header(success, transaction);
    const bool ipv6 = peer.family == address_family::ipv6;
    std::string address(ipv6 ? 16 : 4, '\0');
    if (::inet_pton(ipv6 ? AF_INET6 : AF_INET, peer.address.c_str(), address.data()) != 1)
    {
        throw std::invalid_argument("invalid STUN peer");
    }
    for (std::size_t i = 0; i < address.size(); ++i)
    {
        address[i] ^= packet[4 + i];
    }
    std::string value;
    put(value, ipv6 ? 2 : 1);
    put(value, peer.port ^ (cookie >> 16));
    attribute(packet, mapped, value + address);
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
    if ((type != request && type != success) || get(packet, end) != integrity || get(packet, end + 2) != 20
        || get(packet, end + 24) != fingerprint || get(packet, end + 26) != 4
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
    bool has_priority = false;
    for (std::size_t i = 20; i < end;)
    {
        if (end - i < 4)
        {
            return {};
        }
        const auto kind = get(packet, i), n = get(packet, i + 2);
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
                if (has_priority || n != 4 || !get(data, 0, 4))
                {
                    return {};
                }
                has_priority = true;
                break;
            case controlled:
            case controlling:
                if (result.role || n != 8)
                {
                    return {};
                }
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
    if (type == request ? (!result.role || !has_priority || result.username.empty() || !result.mapped.empty())
                        : (result.mapped.empty() || result.role || has_priority || !result.username.empty()))
    {
        return {};
    }
    return result;
}

task<udp::endpoint> check_pair(
    udp::socket& socket,
    udp::endpoint peer,
    credentials local,
    credentials remote,
    ice_role role,
    std::chrono::milliseconds timeout
)
{
    detail::validate(local);
    detail::validate(remote);
    if (!peer.port || timeout <= 0ms || timeout > 60s
        || (role != ice_role::controlling && role != ice_role::controlled))
    {
        throw std::invalid_argument("invalid UDP connectivity check");
    }
    const auto address = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
    peer = net::socket_endpoint<udp::endpoint>(address.data(), address.length);
    const auto id = random_bytes(12);
    auto probe = header(request, id);
    attribute(probe, username, remote.ufrag + ":" + local.ufrag);
    attribute(probe, priority, "\x6e\xff\xff\xff");
    attribute(probe, role == ice_role::controlling ? controlling : controlled, random_bytes(8));
    finish(probe, remote.password);

    const auto expires = deadline::after(timeout);
    auto retry = deadline::after(0ms);
    auto delay = 500ms;
    bool answered = false;
    std::optional<udp::endpoint> observed;
    std::array<std::byte, 2048> buffer{};
    while (!expires.expired())
    {
        if (retry.expired())
        {
            co_await with_deadline(expires, socket.send_to(as_bytes(probe), peer));
            retry = deadline::after(delay);
            delay = std::min(delay * 2, 4000ms);
        }
        udp::datagram datagram;
        try
        {
            datagram = co_await with_deadline(earlier(retry, expires), socket.receive_from(buffer));
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::timed_out || !retry.expired())
            {
                throw;
            }
            continue;
        }
        if (datagram.truncated || datagram.size < 20 || datagram.sender.address != peer.address
            || datagram.sender.port != peer.port || datagram.sender.scope_id != peer.scope_id)
        {
            continue;
        }
        const auto packet = as_string_view(std::span(buffer).first(datagram.size));
        const auto incoming = get(packet, 0) == request;
        const auto message = detail::authenticate(packet, incoming ? local.password : remote.password);
        if (!message)
        {
            continue;
        }
        if (incoming)
        {
            if (message->username != local.ufrag + ":" + remote.ufrag || message->role == role)
            {
                continue;
            }
            const auto reply = response(peer, message->transaction, local.password);
            co_await with_deadline(expires, socket.send_to(as_bytes(reply), peer));
            answered = true;
        }
        else if (message->transaction == id)
        {
            observed = decode(message->mapped, packet);
        }
        if (answered && observed)
        {
            co_return *observed;
        }
    }
    throw std::system_error(std::make_error_code(std::errc::timed_out), "UDP connectivity check");
}
} // namespace pace::webrtc
