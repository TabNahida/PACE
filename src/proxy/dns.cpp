#include <pace/proxy/connect_udp.hpp>
#include "dns/transport.hpp"

namespace pace::proxy
{
namespace
{
task<std::optional<dns::wire::message>> query_udp(
    const chain& route,
    const tcp::endpoint& server,
    const dns::wire::question& question,
    bool strict
)
{
    if (server.scope_id)
    {
        throw std::invalid_argument("proxied DNS requires an unscoped UDP endpoint");
    }
    const address target{server.address, server.port};
    auto session = co_await route.associate(target);
    co_await session.send_to(as_bytes(question.packet), target);
    for (;;)
    {
        const auto reply = co_await session.receive_from();
        if (reply.target != target || reply.data.size() < 2
            || as_string_view(reply.data).compare(0, 2, question.packet, 0, 2) != 0)
        {
            continue;
        }
        if (auto message = dns::wire::decode_reply(as_string_view(reply.data), question, strict, false))
        {
            co_return message;
        }
    }
}
} // namespace

std::shared_ptr<const dns::transport> udp_dns_transport(chain route)
{
    if (route.empty())
    {
        throw std::invalid_argument("proxied DNS requires a proxy hop");
    }
    auto owner = std::make_shared<chain>(std::move(route));
    return std::make_shared<dns::transport>(dns::transport{
        .default_port = 53,
        .fallback_port = {},
        .create = [owner]() -> dns::transport::driver
        {
            return [owner](
                       const tcp::endpoint& server,
                       const dns::wire::question& question,
                       bool strict,
                       std::chrono::milliseconds,
                       deadline
                   ) { return query_udp(*owner, server, question, strict); };
        },
        .plaintext = true
    });
}
} // namespace pace::proxy
