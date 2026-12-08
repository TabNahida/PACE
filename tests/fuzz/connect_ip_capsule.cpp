// CONNECT-IP (RFC 9484): the ADDRESS_ASSIGN, ADDRESS_REQUEST and ROUTE_ADVERTISEMENT parsers, the IP header reader
// and ICMP error builder, and the URI template.
#include <pace/proxy/connect_ip.hpp>
#include "proxy/ip_wire.hpp"

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::string_view bytes(reinterpret_cast<const char*>(data), size);
    if (bytes.empty())
    {
        return 0;
    }
    const auto mode = static_cast<unsigned char>(bytes.front()) % 5;
    bytes.remove_prefix(1);
    switch (mode)
    {
        case 0:
            if (const auto entries = ip_wire::parse_assign(bytes))
            {
                // Request IDs may use a longer varint than needed, so compare decoded values.
                if (ip_wire::parse_assign(ip_wire::encode_assign(*entries)) != entries)
                {
                    std::abort();
                }
            }
            break;
        case 1:
            if (const auto entries = ip_wire::parse_request(bytes))
            {
                if (entries->empty() || ip_wire::parse_request(ip_wire::encode_request(*entries)) != entries)
                {
                    std::abort();
                }
            }
            break;
        case 2:
            if (const auto routes = ip_wire::parse_routes(bytes))
            {
                if (ip_wire::encode_routes(*routes) != bytes || !ip_wire::ordered_routes(*routes))
                {
                    std::abort();
                }
            }
            break;
        case 3:
        {
            const auto packet = std::as_bytes(std::span(bytes.data(), bytes.size()));
            if (const auto info = ip_wire::parse_packet(packet))
            {
                const auto mtu = info->version == 6 ? std::optional<std::uint32_t>(1280) : std::nullopt;
                const auto error = ip_wire::icmp_error(*info, packet, info->destination, 0, mtu);
                const auto reply = ip_wire::parse_packet(error);
                if (!reply || !reply->icmp_error || reply->destination != info->source)
                {
                    std::abort();
                }
            }
            break;
        }
        default:
        {
            const connect_ip_template uri;
            if (const auto scope = uri.parse(bytes))
            {
                if (uri.parse(uri.expand(*scope)) != scope)
                {
                    std::abort();
                }
            }
            (void)ip_prefix::parse(bytes);
            break;
        }
    }
    return 0;
}
