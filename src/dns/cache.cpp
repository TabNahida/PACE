#include "dns/cache.hpp"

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

std::optional<cache_entry> cache::implementation::get(const cache_key& key, std::chrono::seconds cap) const
{
    const auto& current = entries.get();
    if (!current)
    {
        return {};
    }
    auto it = current->find(key);
    if (it == current->end())
    {
        return {};
    }
    auto age =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - it->second->inserted);
    if (age >= cap || age.count() >= it->second->ttl)
    {
        return {};
    }
    auto entry = *it->second;
    for (auto& rr : entry.value.records)
    {
        rr.ttl -= static_cast<std::uint32_t>(age.count());
    }
    return entry;
}

void cache::implementation::put(cache_key key, cache_entry entry)
{
    if (!entry.ttl)
    {
        return;
    }
    auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock(writer);
    auto current = entries.load();
    auto next = current ? std::make_shared<table>(*current) : std::make_shared<table>();
    std::erase_if(
        *next,
        [&](const auto& item) { return now - item.second->inserted >= std::chrono::seconds(item.second->ttl); }
    );
    if (next->size() >= 512 && !next->contains(key))
    {
        next->erase(
            std::min_element(
                next->begin(),
                next->end(),
                [](const auto& a, const auto& b) { return a.second->inserted < b.second->inserted; }
            )
        );
    }
    entry.inserted = now;
    next->insert_or_assign(std::move(key), std::make_shared<const cache_entry>(std::move(entry)));
    entries.publish(std::move(next));
}
} // namespace pace::dns
