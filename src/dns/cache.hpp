#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/runtime/snapshot.hpp>

#include <map>
#include <tuple>

namespace pace::dns
{
struct cache_key
{
    std::string servers, name;
    record_type type;
    std::shared_ptr<const transport> upstream;
    bool strict_case;
    auto operator<=>(const cache_key&) const = default;
};

struct cache_entry
{
    answer value;
    int error = 0;
    std::uint32_t ttl = 0;
    std::chrono::steady_clock::time_point inserted{};
};

struct cache::implementation
{
    using table = std::map<cache_key, std::shared_ptr<const cache_entry>>;
    snapshot<table> entries;
    std::mutex writer;

    explicit implementation(runtime& workers)
        : entries(workers)
    {
    }

    explicit implementation(io_context& io)
        : entries(std::vector<io_context*>{&io})
    {
    }

    std::optional<cache_entry> get(const cache_key& key, std::chrono::seconds cap) const;
    void put(cache_key key, cache_entry entry);
};
} // namespace pace::dns
