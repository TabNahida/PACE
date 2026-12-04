#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>
#include "dns/configuration.hpp"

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

struct accept_address
{
    bool operator()(const std::string&) const noexcept
    {
        return true;
    }
};

template <class Stream, class Connect, class Filter = accept_address>
struct address_race
{
    io_context& io;
    const std::string& hostname;
    resolver& lookup;
    Connect& connect;
    Filter filter;
    deadline expires;
    channel<int> changed{io, 1};
    std::deque<std::string> addresses[2]; // IPv6 then IPv4, preserving order within each family.
    bool resolved[2]{};
    bool rejected = false;
    unsigned connecting = 0;
    std::optional<Stream> winner;
    std::exception_ptr resolution_error, connect_error;
    clock_type::time_point first_v4{}, last_attempt{};
    unsigned preferred = 0;

    address_race(resolver& source, const std::string& name, Connect& dial, deadline budget, Filter accept = {})
        : io(source.context())
        , hostname(name)
        , lookup(source)
        , connect(dial)
        , filter(std::move(accept))
        , expires(budget)
    {
    }

    // A filter may answer at once or as a coroutine (the SOCKS server's authorization policies).
    static constexpr bool async_filter = std::same_as<std::invoke_result_t<Filter&, std::string&>, task<bool>>;

    void admit(std::string address, unsigned index, bool accepted)
    {
        if (accepted)
        {
            addresses[index].push_back(std::move(address));
        }
        else
        {
            rejected = true;
        }
    }

    // Queues an address through a plain filter.
    void queue(std::string address, unsigned index)
    requires(!async_filter)
    {
        const bool accepted = filter(address);
        admit(std::move(address), index, accepted);
    }

    // Queues an address through a coroutine filter.
    task<void> queue_checked(std::string address, unsigned index)
    {
        const bool accepted = co_await filter(address);
        admit(std::move(address), index, accepted);
    }

    task<void> resolve(unsigned index)
    {
        try
        {
            auto response =
                co_await with_deadline(expires, lookup.query(hostname, index ? record_type::a : record_type::aaaa));
            auto result = address_records(std::move(response), index ? family::ipv4 : family::ipv6);
            for (auto& address : result.addresses)
            {
                if constexpr (async_filter)
                {
                    co_await queue_checked(std::move(address.text), index);
                }
                else
                {
                    queue(std::move(address.text), index);
                }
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
            if (!resolution_error || !missing(error.code()))
            {
                resolution_error = std::current_exception();
            }
        }
        resolved[index] = true;
        (void)changed.try_send(1);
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
        (void)changed.try_send(1);
    }

    io_context::timer_handle notify_at(clock_type::time_point when)
    {
        return io.call_at(when, [this] { (void)changed.try_send(1); });
    }

    task<Stream> run(task_group& group, const resolution* local = nullptr)
    {
        if (local)
        {
            for (const auto& address : local->addresses)
            {
                const unsigned index = address.type == family::ipv4 ? 1 : 0;
                if constexpr (async_filter)
                {
                    co_await queue_checked(address.text, index);
                }
                else
                {
                    queue(address.text, index);
                }
            }
            resolved[0] = resolved[1] = true;
        }
        else
        {
            (void)group.spawn(resolve(0));
            (void)group.spawn(resolve(1));
        }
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
                timer = notify_at(when);
            }
            else if (resolved[0] && resolved[1] && !connecting)
            {
                if (connect_error)
                {
                    std::rethrow_exception(connect_error);
                }
                if (rejected)
                {
                    throw std::system_error(std::make_error_code(std::errc::permission_denied));
                }
                if (resolution_error)
                {
                    std::rethrow_exception(resolution_error);
                }
                throw std::system_error(std::make_error_code(std::errc::host_unreachable));
            }
            co_await changed.receive();
        }
    }
};

template <class Stream, class Connect, class Filter = accept_address>
task<Stream> connect_candidates(
    resolver& lookup,
    const std::string& hostname,
    address_search search,
    Connect& connect,
    Filter filter = {}
)
{
    std::error_code last = std::make_error_code(std::errc::host_unreachable);
    for (const auto& name : search.names)
    {
        auto absolute = name.ends_with('.') ? name : name + ".";
        address_race<Stream, Connect, Filter> state{lookup, absolute, connect, search.expires, filter};
        try
        {
            if (!search.local)
            {
                search.local = candidate_hosts(name, hostname, family::any);
            }
            const auto* local = search.local ? &*search.local : nullptr;
            co_return co_await with_task_group([&](task_group& group) { return state.run(group, local); });
        }
        catch (const std::system_error& e)
        {
            if (state.connect_error || !missing(e.code()))
            {
                throw;
            }
            last = e.code();
        }
    }
    throw std::system_error(last);
}

template <class Stream, class Connect, class Filter = accept_address>
task<Stream> connect_hostname(resolver& lookup, const std::string& hostname, Connect connect, Filter filter = {})
{
    co_return co_await connect_candidates<Stream>(
        lookup,
        hostname,
        resolver_access::connection_search(lookup, hostname),
        connect,
        filter
    );
}
} // namespace pace::dns::detail
