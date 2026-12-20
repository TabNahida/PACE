#include "webrtc/mdns.hpp"

#include <pace/runtime/operation.hpp>
#include <pace/webrtc.hpp>
#include "dns/wire.hpp"
#include "net/ip_options.hpp"

#include <array>
#include <chrono>
#include <system_error>

namespace pace::webrtc
{
namespace
{
using namespace std::chrono_literals;

udp::endpoint join(udp::socket& socket, const udp::endpoint& local)
{
    const auto fd = socket.native_handle();
    net::set_native_option(fd, SOL_SOCKET, SO_REUSEADDR, 1, "mDNS reuse");
#if defined(SO_REUSEPORT) && (defined(__APPLE__) || defined(__FreeBSD__))
    net::set_native_option(fd, SOL_SOCKET, SO_REUSEPORT, 1, "mDNS share port");
#endif
    if (local.family == address_family::ipv4)
    {
        ip_mreq membership{};
        ::inet_pton(AF_INET, "224.0.0.251", &membership.imr_multiaddr);
        ::inet_pton(AF_INET, local.address.c_str(), &membership.imr_interface);
        socket.bind({"0.0.0.0", 5353});
#ifdef IP_MULTICAST_ALL
        net::set_native_option(fd, IPPROTO_IP, IP_MULTICAST_ALL, 0, "mDNS filter memberships");
#endif
        net::set_native_option(fd, IPPROTO_IP, IP_MULTICAST_IF, membership.imr_interface, "mDNS IPv4 interface");
        net::set_native_option(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, membership, "mDNS IPv4 membership");
        return {"224.0.0.251", 5353};
    }
    ipv6_mreq membership{};
    ::inet_pton(AF_INET6, "ff02::fb", &membership.ipv6mr_multiaddr);
    membership.ipv6mr_interface = local.scope_id;
    socket.bind({"::", 5353});
    net::set_native_option(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, local.scope_id, "mDNS IPv6 interface");
    net::set_native_option(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, membership, "mDNS IPv6 membership");
    return {"ff02::fb", 5353, address_family::ipv6, local.scope_id};
}
} // namespace

task<std::optional<candidate>> resolve_mdns(
    candidate value,
    udp::endpoint interface_address,
    std::chrono::milliseconds timeout
)
{
    if (!detail::mdns_name(value.address) || value.type != "host" || !value.port || timeout <= 0ms || timeout > 10s)
    {
        throw std::invalid_argument("invalid mDNS host candidate or timeout");
    }
    const auto address =
        net::parse_socket_address(interface_address.address, 0, interface_address.family, interface_address.scope_id);
    const auto local = net::socket_endpoint<udp::endpoint>(address.data(), address.length);
    const bool ipv4 = local.family == address_family::ipv4;
    if (local.address == "0.0.0.0" || local.address == "::" || (!ipv4 && !local.scope_id))
    {
        throw std::invalid_argument("mDNS requires a concrete interface");
    }
    udp::socket socket(this_context(), local.family);
    const auto group = join(socket, local);
    auto query = dns::wire::encode(value.address, ipv4 ? dns::record_type::a : dns::record_type::aaaa, false, false);
    // Multicast queries have a zero ID, no recursion and no EDNS.
    query.packet[0] = query.packet[1] = query.packet[2] = 0;
    const auto parent = co_await this_task::cancellation();
    const auto expires = deadline::after(timeout);
    auto next = deadline::after(0ms);
    auto delay = 1s;
    std::array<std::byte, 9000> buffer{};
    while (!expires.expired())
    {
        if (next.expired())
        {
            co_await with_deadline(expires, socket.send_to(as_bytes(query.packet), group));
            next = deadline::after(delay);
            delay *= 2;
        }
        const auto wake = earlier(next, expires);
        udp::datagram data;
        try
        {
            data = co_await with_deadline(wake, socket.receive_from(buffer));
        }
        catch (const std::system_error& error)
        {
            parent.throw_if_cancelled();
            if (error.code() == std::errc::timed_out && wake.expired())
            {
                continue;
            }
            throw;
        }
        if (data.truncated || data.sender.port != 5353 || data.sender.scope_id)
        {
            continue;
        }
        auto result = dns::wire::mdns_address(as_string_view(std::span(buffer).first(data.size)), query);
        // Only accept an address claimed directly by its owner. Never follow aliases or use a DNS fallback.
        if (result && *result == data.sender.address)
        {
            value.address = std::move(*result);
            co_return value;
        }
    }
    co_return std::nullopt;
}
} // namespace pace::webrtc
