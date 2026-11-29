#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>

#include <chrono>
#include <deque>
#include <exception>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace pace::dns::detail
{
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;

template <class Stream, class Connect>
struct address_race
{
    io_context& io;
    const std::string& hostname;
    resolver& lookup;
    Connect& connect;
    channel<int> changed{io, 1};
    std::deque<std::string> addresses[2]; // IPv6 then IPv4, preserving order within each family.
    bool resolved[2]{};
    unsigned connecting = 0;
    std::optional<Stream> winner;
    std::exception_ptr resolution_error, connect_error;
    clock_type::time_point first_v4{}, last_attempt{};
    unsigned preferred = 0;

    address_race(resolver& source, const std::string& name, Connect& dial)
        : io(source.context())
        , hostname(name)
        , lookup(source)
        , connect(dial)
    {
    }

    task<void> resolve(unsigned index)
    {
        try
        {
            auto result = co_await lookup.resolve(hostname, index ? dns::family::ipv4 : dns::family::ipv6);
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
            auto candidate = co_await connect(std::move(address));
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

    task<Stream> run(task_group& group)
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
                if (auto failure = connect_error ? connect_error : resolution_error)
                {
                    std::rethrow_exception(failure);
                }
                throw std::system_error(std::make_error_code(std::errc::host_unreachable));
            }
            co_await changed.receive();
        }
    }
};

template <class Stream, class Connect>
task<Stream> connect_hostname(resolver& lookup, const std::string& hostname, Connect connect)
{
    address_race<Stream, Connect> state{lookup, hostname, connect};
    co_return co_await with_task_group([&](task_group& group) { return state.run(group); });
}
} // namespace pace::dns::detail
