#pragma once

#include <pace/http/datagram.hpp>
#include <pace/proxy/connect_udp.hpp>
#include "http/datagram.hpp"

namespace pace::proxy
{
// Whether an HTTP/1.1 head upgrades to `token`: one Upgrade field with exactly that token, and Connection: upgrade.
bool has_upgrade_token(const http::header_map& headers, std::string_view token);

inline bool has_connect_udp_upgrade(const http::header_map& headers)
{
    return has_upgrade_token(headers, "connect-udp");
}

inline constexpr std::size_t udp_payload_limit = 65507;

// A received HTTP Datagram as characters, whatever container carries it.
template <class Bytes>
std::string_view datagram_view(const Bytes& bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

inline std::optional<std::string_view> udp_payload(std::string_view datagram)
{
    const auto context = http::take_varint(datagram);
    if (!context)
    {
        throw http::capsule_error("missing or truncated CONNECT-UDP Context ID");
    }
    if (*context != 0)
    {
        return {};
    }
    if (datagram.size() > 65527)
    {
        throw http::capsule_error("oversized CONNECT-UDP payload");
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

namespace pace::http3
{
class connection;
} // namespace pace::http3

namespace pace::proxy
{
struct udp_association::masque_state
{
    std::shared_ptr<void> session;
    http::datagram_tunnel tunnel;
    address target;
    udp::endpoint local;
    // The session again when it is an HTTP/3 connection, so that a call that owns the association can close it
    // gracefully: an abortive QUIC close is only queued and can be lost if the context stops.
    std::shared_ptr<http3::connection> http3_session;

    task<datagram> receive()
    {
        while (auto datagram = co_await tunnel.receive())
        {
            try
            {
                if (const auto payload = udp_payload(datagram_view(*datagram)))
                {
                    const auto bytes = as_bytes(*payload);
                    co_return proxy::datagram{target, {bytes.begin(), bytes.end()}};
                }
            }
            catch (const http::capsule_error&)
            {
                tunnel.close();
                throw;
            }
        }
        throw std::system_error(std::make_error_code(std::errc::connection_aborted), "CONNECT-UDP stream closed");
    }
};

struct udp_association_access
{
    static std::shared_ptr<http3::connection> http3_session(const udp_association& association)
    {
        return association.masque_ ? association.masque_->http3_session : nullptr;
    }

    static task<bool> wait_payload_size(const udp_association& association, std::size_t minimum)
    {
        return http::datagram_access::wait_payload_size(association.masque_->tunnel, minimum + 1);
    }

    static std::size_t max_receive_payload_size(const udp_association& association)
    {
        if (!association.masque_)
        {
            return udp_payload_limit;
        }
        const auto limit = http::datagram_access::max_receive_payload_size(association.masque_->tunnel);
        return limit ? std::min(udp_payload_limit, limit - 1) : 0;
    }
};
} // namespace pace::proxy
