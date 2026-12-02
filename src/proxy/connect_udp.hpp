#pragma once

#include <pace/http/datagram.hpp>
#include <pace/proxy/connect_udp.hpp>
#include "http/capsule.hpp"

namespace pace::proxy
{
bool has_connect_udp_upgrade(const http::header_map& headers);

inline constexpr std::size_t udp_payload_limit = 65507;

inline std::optional<std::string_view> udp_payload(std::string_view datagram)
{
    const auto context = http::take_varint(datagram);
    if (!context || *context != 0)
    {
        return {};
    }
    if (datagram.size() > 65527)
    {
        throw http::protocol_error("oversized CONNECT-UDP payload");
    }
    return datagram;
}

inline std::size_t udp_limit(const http::datagram_tunnel& tunnel)
{
    const auto limit = tunnel.max_payload_size();
    return limit ? std::min(udp_payload_limit, limit - 1) : 0;
}

inline task<bool> send_udp(http::datagram_tunnel& tunnel, std::span<const std::byte> bytes)
{
    std::string datagram(1, '\0');
    if (!bytes.empty())
    {
        datagram.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    co_return co_await tunnel.send(as_bytes(datagram));
}
} // namespace pace::proxy

namespace pace::proxy
{
struct udp_association::masque_state
{
    std::shared_ptr<void> session;
    http::datagram_tunnel tunnel;
    address target;
    udp::endpoint local;

    task<datagram> receive()
    {
        while (auto datagram = co_await tunnel.receive())
        {
            if (const auto payload = udp_payload(*datagram))
            {
                co_return proxy::datagram{target, std::string(*payload)};
            }
        }
        throw std::system_error(std::make_error_code(std::errc::connection_aborted), "CONNECT-UDP stream closed");
    }
};
} // namespace pace::proxy
