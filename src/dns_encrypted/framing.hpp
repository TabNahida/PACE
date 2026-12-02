#pragma once
#include "dns/wire.hpp"

namespace pace::dns
{
inline wire::message encrypted_reply(std::string_view packet, const wire::question& q, bool strict_case)
{
    constexpr std::size_t max_dns_message = 65535;
    if (packet.size() > max_dns_message)
    {
        wire::malformed();
    }
    auto msg = wire::decode_reply(packet, q, strict_case, false);
    if (!msg || (msg->flags & 0x0200))
    {
        wire::malformed();
    }
    return std::move(*msg);
}

inline std::size_t doq_size(std::string_view header)
{
    if (header.size() != 2)
    {
        wire::malformed();
    }
    const auto size = static_cast<unsigned char>(header[0]) * 256u + static_cast<unsigned char>(header[1]);
    if (size < 12)
    {
        wire::malformed();
    }
    return size;
}

inline wire::message doq_reply(std::string_view packet, const wire::question& q, bool strict_case)
{
    auto msg = encrypted_reply(packet, q, strict_case);
    if (msg.extension && msg.extension->has_keepalive)
    {
        wire::malformed();
    }
    return msg;
}
} // namespace pace::dns
