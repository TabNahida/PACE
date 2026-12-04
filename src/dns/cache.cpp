#include "dns/cache.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <utility>

namespace pace::dns
{
cache::cache(runtime& workers)
    : impl_(std::make_shared<implementation>(workers))
{
}

cache::cache(io_context& context)
    : impl_(std::make_shared<implementation>(context))
{
}

std::optional<cache_entry> cache::implementation::get(
    const std::shared_ptr<const table>& current,
    const cache_key& key,
    std::chrono::seconds cap
)
{
    if (!current || cap.count() == 0)
    {
        return {};
    }
    auto it = current->find(key);
    if (it == current->end())
    {
        auto wildcard = key;
        wildcard.type.reset();
        it = current->find(wildcard);
    }
    if (it == current->end())
    {
        return {};
    }
    auto now = std::chrono::steady_clock::now();
    auto age = std::chrono::duration_cast<std::chrono::seconds>(now - it->second->inserted);
    if (age >= cap || now >= it->second->expires)
    {
        return {};
    }
    auto entry = *it->second;
    // The entry can expire before any terminal RR because of a CNAME or a subscriber's retention limit.
    const auto remaining = std::min(
        std::chrono::duration_cast<std::chrono::seconds>(entry.expires - now),
        cap - std::chrono::ceil<std::chrono::seconds>(now - entry.inserted)
    );
    for (auto& rr : entry.value.records)
    {
        rr.ttl = static_cast<std::uint32_t>(std::min(std::chrono::seconds(rr.ttl), remaining).count());
    }
    return entry;
}

void cache::implementation::put(cache_key key, cache_entry entry)
{
    auto now = std::chrono::steady_clock::now();
    auto current = entries.load();
    auto next = current ? std::make_shared<table>(*current) : std::make_shared<table>();
    std::erase_if(
        *next,
        [&](const auto& item)
        {
            const auto& existing = item.first;
            if (now >= item.second->expires)
            {
                return true;
            }
            return existing.servers == key.servers && existing.upstream == key.upstream
                   && existing.strict_case == key.strict_case && existing.tcp_only == key.tcp_only
                   && ((!existing.type && existing.name == key.name) || existing.name == entry.absent_name);
        }
    );
    entry.inserted = now;
    auto value = std::make_shared<const cache_entry>(std::move(entry));
    if (!value->absent_name.empty())
    {
        auto terminal = key;
        terminal.name = value->absent_name;
        terminal.type.reset();
        next->insert_or_assign(std::move(terminal), value);
    }
    if (value->absent_name != key.name)
    {
        next->insert_or_assign(std::move(key), value);
    }
    while (next->size() > 512)
    {
        next->erase(
            std::min_element(
                next->begin(),
                next->end(),
                [](const auto& a, const auto& b) { return a.second->inserted < b.second->inserted; }
            )
        );
    }
    entries.publish(std::move(next));
}

std::shared_ptr<flight> cache::implementation::join(
    flight_key key,
    std::chrono::seconds cap,
    channel<bool>& waiter,
    bool& leader,
    std::optional<cache_entry>& hit
)
{
    std::scoped_lock lock(writer);
    // A different worker may have published after our local snapshot was refreshed.
    hit = get(entries.load(), key.question, cap);
    if (hit)
    {
        return {};
    }
    auto it = inflight.find(key);
    if (it != inflight.end())
    {
        it->second->subscribers.emplace(&waiter, waiter);
        it->second->retention = std::max(it->second->retention, cap);
        return it->second;
    }
    auto work = std::make_shared<flight>();
    work->key = std::move(key);
    work->retention = cap;
    work->subscribers.emplace(&waiter, waiter);
    inflight.emplace(work->key, work);
    leader = true;
    return work;
}

void cache::implementation::leave(flight& work, channel<bool>& waiter, bool refresh, std::error_code reason)
{
    {
        std::scoped_lock lock(writer);
        if (!work.subscribers.erase(&waiter))
        {
            return;
        }
        work.refresh |= refresh && work.retention.count() > 0;
        if (work.refresh || !work.subscribers.empty())
        {
            return;
        }
        inflight.erase(work.key);
    }
    if (reason == std::errc::timed_out)
    {
        work.stop.request_timeout();
    }
    else
    {
        work.stop.request_cancellation();
    }
}

void cache::implementation::finish(flight& work)
{
    std::unique_lock lock(writer);
    if (work.subscribers.empty() && !work.refresh)
    {
        return; // Everyone left. A new flight may already own this key.
    }
    if (!work.error)
    {
        try
        {
            work.result.expires = std::min(work.result.expires, deadline::after(work.retention).time());
            if (work.result.expires > std::chrono::steady_clock::now())
            {
                put(work.key.question, work.result);
            }
        }
        catch (...)
        {
            work.error = std::current_exception();
        }
    }
    inflight.erase(work.key);
    decltype(work.subscribers) subscribers;
    subscribers.swap(work.subscribers);
    lock.unlock();
    for (auto& [identity, waiter] : subscribers)
    {
        (void)waiter.try_send(true);
    }
}
} // namespace pace::dns
