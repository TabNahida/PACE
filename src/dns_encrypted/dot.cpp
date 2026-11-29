#include <pace/dns/encrypted.hpp>
#include <pace/tls/native_stream.hpp>
#include "dns/stream_exchange.hpp"
#include "dns/transport.hpp"

namespace pace::dns
{
std::shared_ptr<const transport> dns_over_tls(std::string server_name, tls::config configuration)
{
    if (server_name.empty() || server_name.find('\0') != std::string::npos)
    {
        throw std::invalid_argument("DoT needs a TLS peer name");
    }
    using stream = tls::native_stream<tcp::stream>;
    auto connect = [name = std::move(server_name),
                    config = std::move(configuration)](const tcp::endpoint& peer) -> task<stream>
    {
        auto socket = co_await tcp::connect(peer);
        auto client = stream::client(std::move(socket), config, name);
        co_await client.handshake();
        co_return client;
    };
    return std::make_shared<transport>(transport{
        853,
        [connect]
        {
            return
                [connect,
                 pool =
                     stream_pool<stream>{}](const tcp::endpoint& server, const wire::question& q, bool strict) mutable
            { return pool.exchange(server, q, strict, std::cref(connect)); };
        }
    });
}
} // namespace pace::dns
