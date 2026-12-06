#if defined(__linux__)
#include "net/udp_batch.hpp"

#include <array>
#include <cstring>
#include <utility>

#include <arpa/inet.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace pace::udp
{
namespace
{
// RTM_GETROUTE accepts the UDP flow tuple, including the ports used by multipath routing.
struct route_request
{
    nlmsghdr header{sizeof(nlmsghdr) + sizeof(rtmsg), RTM_GETROUTE, NLM_F_REQUEST, 1, 0};
    rtmsg route{};
    std::array<std::byte, 128> attributes{};
    std::size_t used{};

    void add(unsigned short type, const void* value, std::size_t size)
    {
        const rtattr attribute{static_cast<unsigned short>(sizeof(rtattr) + size), type};
        const auto aligned = RTA_ALIGN(attribute.rta_len);
        std::memcpy(attributes.data() + used, &attribute, sizeof(attribute));
        std::memcpy(attributes.data() + used + sizeof(attribute), value, size);
        used += aligned;
        header.nlmsg_len += aligned;
    }
};

unsigned route_interface(const route_request& request)
{
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0)
    {
        return 0;
    }
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    alignas(nlmsghdr) std::array<std::byte, 8192> reply{};
    const auto sent =
        ::sendto(fd, &request, request.header.nlmsg_len, 0, reinterpret_cast<const sockaddr*>(&kernel), sizeof(kernel));
    socklen_t length = sizeof(kernel);
    const auto count =
        sent < 0 ? -1
                 : ::recvfrom(fd, reply.data(), reply.size(), MSG_TRUNC, reinterpret_cast<sockaddr*>(&kernel), &length);
    ::close(fd);
    if (std::cmp_less(count, NLMSG_LENGTH(sizeof(rtmsg))) || std::cmp_greater(count, reply.size())
        || kernel.nl_pid != 0)
    {
        return 0;
    }
    nlmsghdr header{};
    std::memcpy(&header, reply.data(), sizeof(header));
    auto pos = static_cast<std::size_t>(NLMSG_LENGTH(sizeof(rtmsg)));
    if (header.nlmsg_type != RTM_NEWROUTE || std::cmp_greater(header.nlmsg_len, count))
    {
        return 0;
    }
    while (pos + sizeof(rtattr) <= header.nlmsg_len)
    {
        rtattr attribute{};
        std::memcpy(&attribute, reply.data() + pos, sizeof(attribute));
        if (attribute.rta_len < sizeof(attribute) || pos + attribute.rta_len > header.nlmsg_len)
        {
            return 0;
        }
        if (attribute.rta_type == RTA_OIF && attribute.rta_len == RTA_LENGTH(sizeof(unsigned)))
        {
            unsigned index{};
            std::memcpy(&index, reply.data() + pos + sizeof(attribute), sizeof(index));
            return index;
        }
        pos += RTA_ALIGN(attribute.rta_len);
    }
    return 0;
}
} // namespace

unsigned batch_access::interface_mtu(const socket& port, const endpoint& peer, const packet_info* source)
{
    const auto local = port.local_endpoint();
    const auto& address = source && !source->local_address.empty() ? source->local_address : local.address;
    route_request request;
    const bool v6 = peer.family == address_family::ipv6;
    const auto family = v6 ? AF_INET6 : AF_INET;
    const auto size = v6 ? sizeof(in6_addr) : sizeof(in_addr);
    request.route.rtm_family = static_cast<unsigned char>(family);
    request.route.rtm_dst_len = static_cast<unsigned char>(size * 8);
    std::array<std::byte, sizeof(in6_addr)> binary{};
    if (::inet_pton(family, peer.address.c_str(), binary.data()) != 1)
    {
        return 0;
    }
    request.add(RTA_DST, binary.data(), size);
    if (address != "::" && address != "0.0.0.0")
    {
        if (::inet_pton(family, address.c_str(), binary.data()) != 1)
        {
            return 0;
        }
        request.route.rtm_src_len = request.route.rtm_dst_len;
        request.add(RTA_SRC, binary.data(), size);
    }
    const unsigned char protocol = IPPROTO_UDP;
    const auto sport = htons(local.port);
    const auto dport = htons(peer.port);
    request.add(RTA_IP_PROTO, &protocol, sizeof(protocol));
    request.add(RTA_SPORT, &sport, sizeof(sport));
    request.add(RTA_DPORT, &dport, sizeof(dport));
    ifreq device{};
    socklen_t length = sizeof(device.ifr_name);
    if (::getsockopt(port.native_handle(), SOL_SOCKET, SO_BINDTODEVICE, device.ifr_name, &length) != 0)
    {
        return 0;
    }
    // A wildcard reply selects the received local address. Its ingress interface need not be the egress interface.
    unsigned index = peer.scope_id;
    if (length && device.ifr_name[0] != '\0')
    {
        const auto bound = ::if_nametoindex(device.ifr_name);
        if (!bound || (index && bound != index))
        {
            return 0;
        }
        index = bound;
    }
    if (index)
    {
        request.add(RTA_OIF, &index, sizeof(index));
    }
    index = route_interface(request);
    if (!index || !::if_indextoname(index, device.ifr_name) || ::ioctl(port.native_handle(), SIOCGIFMTU, &device) != 0
        || device.ifr_mtu <= 0)
    {
        return 0;
    }
    return static_cast<unsigned>(device.ifr_mtu);
}
} // namespace pace::udp
#endif
