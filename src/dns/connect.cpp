#include <pace/dns/resolver.hpp>
#include "dns/happy_eyeballs.hpp"
#include "net/client_operation.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace pace::tcp
{
namespace
{
task<stream> connect_host(std::string hostname, std::uint16_t port, connect_options& options)
{
    dns::resolver lookup(this_context());
    auto connect = [&](std::string address) -> task<stream>
    {
        stream candidate(this_context());
        connect_options attempt_options{.socket = options.socket};
        if (options.pre_connect)
        {
            attempt_options.pre_connect = [&](native_socket_type fd) { options.pre_connect(fd); };
        }
        co_await candidate.connect({std::move(address), port}, std::move(attempt_options));
        co_return candidate;
    };
    co_return co_await dns::detail::connect_hostname<stream>(lookup, hostname, connect);
}
} // namespace

task<stream> connect(std::string hostname, std::uint16_t port, client_options options)
{
    co_return co_await net::client_operation(options, connect_host(std::move(hostname), port, options.transport));
}

task<result<stream>> connect(as_result_t, std::string hostname, std::uint16_t port, client_options options)
{
    co_return co_await connect(std::move(hostname), port, std::move(options));
}
} // namespace pace::tcp
