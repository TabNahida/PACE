#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/snapshot.hpp>

#include <chrono>
#include <compare>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace pace::dns
{
/// Identifies an upstream configuration without owning it, so that cached entries never keep an application's
/// custom_transport alive or destroy it on another worker. Ordered by control block: while an entry holds the weak
/// reference, no other transport can reuse that identity.
struct upstream_identity
{
    std::weak_ptr<const transport> owner;

    upstream_identity() = default;

    upstream_identity(const std::shared_ptr<const transport>& upstream) // NOLINT(google-explicit-constructor)
        : owner(upstream)
    {
    }

    std::strong_ordering operator<=>(const upstream_identity& other) const noexcept
    {
        if (owner.owner_before(other.owner))
        {
            return std::strong_ordering::less;
        }
        return other.owner.owner_before(owner) ? std::strong_ordering::greater : std::strong_ordering::equal;
    }

    bool operator==(const upstream_identity& other) const noexcept
    {
        return (*this <=> other) == std::strong_ordering::equal;
    }
};

struct cache_key
{
    std::string servers, name;
    std::optional<record_type> type; // Empty only for a name-wide NXDOMAIN entry.
    upstream_identity upstream;
    bool strict_case = false;
    bool tcp_only = false;
    auto operator<=>(const cache_key&) const = default;
};

struct cache_entry
{
    answer value;
    int error = 0;
    std::chrono::steady_clock::time_point expires = std::chrono::steady_clock::time_point::max();
    std::chrono::steady_clock::time_point inserted{};
    std::string absent_name; // Terminal QNAME for an NXDOMAIN, including after a CNAME chain.
    std::chrono::seconds alias_ttl = std::chrono::seconds::max(); // Smallest TTL of the CNAMEs followed.
};

struct flight_key
{
    cache_key question;
    bool rotate = false;
    unsigned attempts = 0;
    std::chrono::milliseconds attempt_timeout{};
    auto operator<=>(const flight_key&) const = default;
};

/// Subscribers own their waits. The upstream operation owns its resolver and has an independent token.
struct flight
{
    flight_key key;
    cancellation_source stop;
    std::chrono::seconds retention{}; // Longest cap requested by a subscriber. Each reader also applies its own.
    std::map<const channel<bool>*, channel<bool>> subscribers;
    bool refresh = false; // The dual-stack grace expired while this cacheable fetch was outstanding.
    cache_entry result;
    std::exception_ptr error;
};

struct cache::implementation
{
    using table = std::map<cache_key, std::shared_ptr<const cache_entry>>;
    snapshot<table> entries;
    std::mutex writer;
    std::map<flight_key, std::shared_ptr<flight>> inflight;

    explicit implementation(runtime& workers)
        : entries(workers)
    {
    }

    explicit implementation(io_context& io)
        : entries(std::vector<io_context*>{&io})
    {
    }

    static std::optional<cache_entry> get(
        const std::shared_ptr<const table>& current,
        const cache_key& key,
        std::chrono::seconds cap
    );
    // Called under writer, including publication and removal of the corresponding in-flight query.
    void put(cache_key key, cache_entry entry);
    std::shared_ptr<flight> join(
        flight_key key,
        std::chrono::seconds cap,
        channel<bool>& waiter,
        bool& leader,
        std::optional<cache_entry>& hit
    );
    void leave(flight& work, channel<bool>& waiter, bool refresh, std::error_code reason);
    void finish(flight& work);
};
} // namespace pace::dns
