#include <pace/dns/resolver.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>
#include "net/client_operation.hpp"

#include <deque>

namespace pace::tcp
{
namespace
{
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;

struct race
{
    io_context& io;
    const std::string& hostname;
    std::uint16_t port;
    connect_options& options;
    dns::resolver resolver{io};
    channel<int> changed{io, 1};
    std::deque<std::string> addresses[2]; // IPv6 then IPv4, preserving order within each family.
    bool resolved[2]{};
    unsigned connecting = 0;
    std::optional<stream> winner;
    std::exception_ptr resolution_error, connect_error;
    clock_type::time_point first_v4{}, last_attempt{};
    unsigned preferred = 0;

    race(io_context& context, const std::string& name, std::uint16_t service, connect_options& settings)
        : io(context)
        , hostname(name)
        , port(service)
        , options(settings)
    {
    }

    task<void> resolve(unsigned index)
    {
        try
        {
            auto result = co_await resolver.resolve(hostname, index ? dns::family::ipv4 : dns::family::ipv6);
            for (auto& address : result.addresses)
            {
                addresses[index].push_back(std::move(address.text));
            }
            if (index == 1)
            {
                first_v4 = clock_type::now();
            }
        }
        catch (const std::system_error& error)
        {
            if (error.code() == std::errc::operation_canceled)
            {
                throw;
            }
            resolution_error = std::current_exception();
        }
        resolved[index] = true;
        changed.try_send(1);
    }

    task<void> attempt(std::string address)
    {
        try
        {
            stream candidate(io);
            connect_options attempt_options{.socket = options.socket};
            if (options.pre_connect)
            {
                attempt_options.pre_connect = [this](native_socket_type fd) { options.pre_connect(fd); };
            }
            co_await candidate.connect({std::move(address), port}, std::move(attempt_options));
            if (!winner)
            {
                winner.emplace(std::move(candidate));
            }
        }
        catch (const std::system_error& error)
        {
            if (error.code() == std::errc::operation_canceled)
            {
                throw;
            }
            connect_error = std::current_exception();
        }
        --connecting;
        changed.try_send(1);
    }

    task<stream> run(task_group& group)
    {
        (void)group.spawn(resolve(0));
        (void)group.spawn(resolve(1));
        for (;;)
        {
            if (winner)
            {
                group.cancel();
                co_return std::move(*winner);
            }
            io_context::timer_handle timer;
            unsigned next = addresses[preferred].empty() ? 1 - preferred : preferred;
            if (!addresses[next].empty())
            {
                auto when = last_attempt + (connecting ? 250ms : 10ms);
                if (last_attempt == clock_type::time_point{})
                {
                    // Give the outstanding AAAA query the RFC 8305 resolution delay.
                    when = next == 1 && !resolved[0] ? first_v4 + 50ms : clock_type::time_point::min();
                }
                if (clock_type::now() >= when)
                {
                    auto addr = std::move(addresses[next].front());
                    addresses[next].pop_front();
                    ++connecting;
                    preferred = 1 - next;
                    last_attempt = clock_type::now();
                    (void)group.spawn(attempt(std::move(addr)));
                    continue;
                }
                timer = io.call_at(when, [this] { changed.try_send(1); });
            }
            else if (resolved[0] && resolved[1] && !connecting)
            {
                std::rethrow_exception(connect_error ? connect_error : resolution_error);
            }
            co_await changed.receive();
        }
    }
};

task<stream> connect_host(std::string hostname, std::uint16_t port, connect_options& options)
{
    race state{this_context(), hostname, port, options};
    co_return co_await with_task_group([&](task_group& group) { return state.run(group); });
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
