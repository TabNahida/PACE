#pragma once
#include <pace/http/header_map.hpp>
#include <pace/http/types.hpp>
#include <pace/runtime/resource_profile.hpp>
#include "http/request_cache.hpp"
#include "runtime/idle_cache.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pace::http::detail
{
// Transfer ownership without exposing storage mutators on the public container.
struct header_storage
{
    // Both views refer to the protocol decoder, never to the destination.
    static void append(header_map& fields, std::string_view name, std::string_view value)
    {
        if (std::holds_alternative<header_field>(fields.storage_))
        {
            fields.reserve(4);
        }
        auto& field = std::holds_alternative<std::monostate>(fields.storage_)
                          ? fields.storage_.emplace<header_field>()
                          : std::get<header_map::overflow>(fields.storage_).emplace_back();
        field.name = name;
        field.value = value;
    }

    // An active parser may refill a descriptor array it already owns.
    static std::vector<header_field>* descriptors(header_map& fields) noexcept
    {
        return std::get_if<header_map::overflow>(&fields.storage_);
    }

    static std::vector<header_field>& take(header_map& fields, std::vector<header_field>& buffer) noexcept
    {
        return fields.storage_.emplace<header_map::overflow>(std::move(buffer));
    }

    static void resize(header_map& fields, std::size_t size)
    {
        fields.storage_.emplace<header_map::overflow>(size);
    }

    // Preserve the descriptor array and each string allocation. Recycling
    // rejects never-indexed fields before any strings are cleared.
    static void clear_fields(std::vector<header_field>& fields) noexcept
    {
        for (auto& field : fields)
        {
            field.name.clear();
            field.value.clear();
        }
    }

    // Return the storage charged against the budget, or zero on rejection.
    static std::size_t recycle(
        header_map& fields,
        std::vector<header_field>& buffer,
        std::size_t budget = std::size_t{24} * 1024
    ) noexcept
    {
        // Charge the reserved descriptor array as well as both strings. A
        // large number of small fields can fit within the same worker budget.
        // Fit one 16 KiB head plus descriptors, even with a large Cookie field.
        if (auto* entries = std::get_if<header_map::overflow>(&fields.storage_);
            entries && entries->capacity() <= budget / sizeof(header_field))
        {
            std::size_t remaining = budget - entries->capacity() * sizeof(header_field);
            for (const auto& field : *entries)
            {
                if (field.never_index || field.name.capacity() > remaining
                    || field.value.capacity() > remaining - field.name.capacity())
                {
                    return 0;
                }
                remaining -= field.name.capacity() + field.value.capacity();
            }
            buffer.swap(*entries);
            return budget - remaining;
        }
        return 0;
    }
};

// Static handlers often add a representation or Vary after copying the
// cached metadata. Keep one small scratch array for that mutable copy.
// Every response owns its array until the protocol has consumed it.
struct idle_file_headers final : pace::detail::idle_cache
{
    static constexpr std::size_t bytes = 2048;
    static constexpr std::size_t type_limit = 128;
    std::vector<header_field> spare;
    std::string spare_type;

    idle_file_headers() noexcept
        : idle_cache(trim)
    {
    }

    static idle_file_headers& local()
    {
        static thread_local idle_file_headers pool;
        return pool;
    }

    void copy(response& destination, const response& snapshot)
    {
        auto& type = destination.content_type;
        const auto& original = snapshot.content_type;
        const auto& metadata = snapshot.headers;
        // Representation negotiation may replace a long fallback type with
        // a short one. Reuse its capacity only for an independent owner.
        if (original.size() > type.capacity() && original.size() <= spare_type.capacity())
        {
            type.swap(spare_type);
        }
        type.assign(original);
        // Move out first so allocation failure cannot leave a partial
        // response registered as spare capacity.
        auto storage = std::move(spare);
        storage.reserve(std::max<std::size_t>(8, metadata.size()));
        storage.assign(metadata.begin(), metadata.end());
        header_storage::take(destination.headers, storage);
    }

    void put(response& message) noexcept
    {
        auto& type = message.content_type;
        const bool keep = type.capacity() > spare_type.capacity() && type.capacity() <= type_limit;
        const auto budget = bytes - (keep ? type : spare_type).capacity();
        if (spare.capacity() || !header_storage::recycle(message.headers, spare, budget))
        {
            return;
        }
        if (keep)
        {
            type.clear();
            spare_type.swap(type);
        }
        header_storage::clear_fields(spare);
        watch();
    }

    static bool trim(idle_cache& entry) noexcept
    {
        auto& pool = static_cast<idle_file_headers&>(entry);
        std::string().swap(pool.spare_type);
        std::vector<header_field>().swap(pool.spare);
        return false;
    }
};

// The minimum spare count over a whole maintenance interval is the
// excess over peak demand. Drop only those buffers, even during bursts.
template <class Storage, std::size_t extent, std::size_t budget = 0>
struct idle_slots : pace::detail::idle_cache
{
    static constexpr std::size_t slots = extent;
    std::array<Storage, slots> buffers;
    std::size_t count{};
    std::size_t cold{};
    // A prefix sum keeps the charge for a pop constant-time. Omit the
    // accounting when the per-slot limit alone bounds retained storage.
    static constexpr auto capacity_bytes = budget;
    std::array<std::size_t, budget ? slots + 1 : 0> charged{};

    idle_slots() noexcept
        : idle_cache(trim)
    {
    }

    bool full(resource_profile profile) const noexcept
    {
        return count >= (profile == resource_profile::low_memory ? 8U : slots);
    }

    void stored(std::size_t bytes = 0) noexcept
    {
        if constexpr (budget != 0)
        {
            charged[count + 1] = charged[count] + bytes;
        }
        ++count;
        watch();
    }

    void taken() noexcept
    {
        cold = std::min(cold, --count);
    }

    static bool trim(idle_cache& entry) noexcept
    {
        auto& pool = static_cast<idle_slots&>(entry);
        // The untouched entries are at the bottom of this LIFO stack.
        // Keep the buffers that fitted this worker's most recent requests.
        if (const auto remove = pool.cold)
        {
            for (std::size_t i = 0; i < remove; ++i)
            {
                Storage{}.swap(pool.buffers[i]);
            }
            pool.count -= remove;
            for (std::size_t i = 0; i < pool.count; ++i)
            {
                pool.buffers[i].swap(pool.buffers[i + remove]);
            }
            if constexpr (budget != 0)
            {
                const auto retired = pool.charged[remove];
                for (std::size_t i = 1; i <= pool.count; ++i)
                {
                    pool.charged[i] = pool.charged[i + remove] - retired;
                }
            }
        }
        pool.cold = pool.count;
        return pool.count != 0;
    }
};

// Borrowed HPACK fields still become owned strings. Refill a small worker
// stack of vectors from retired streams. Each live request owns its array.
struct idle_headers final : idle_slots<std::vector<header_field>, 128, std::size_t{128} * 1024>
{
    static constexpr std::size_t bytes = 2048;

    static idle_headers& local()
    {
        static thread_local idle_headers pool;
        return pool;
    }

    void put(header_map& headers, resource_profile profile) noexcept
    {
        if (full(profile))
        {
            return;
        }
        // Fit wider stream batches without increasing the original worker
        // budget of 64 arrays at 2 KiB each.
        const auto available = std::min(bytes, capacity_bytes - charged[count]);
        if (const auto used = header_storage::recycle(headers, buffers[count], available))
        {
            if constexpr (!cache_request_fields)
            {
                header_storage::clear_fields(buffers[count]);
            }
            stored(used);
        }
    }

    // The decoder must fill every slot before publishing the header map.
    void take(header_map& headers, std::size_t size)
    {
        if (count && size <= bytes / sizeof(header_field))
        {
            auto& fields = buffers[count - 1];
            fields.resize(size);
            header_storage::take(headers, fields);
            taken();
        }
        else
        {
            header_storage::resize(headers, size);
        }
    }
};

// A borrowed :path still needs an owned target. Recycle only its empty
// allocation, after the request leaves the protocol. Short targets avoid
// touching worker storage entirely.
struct idle_targets final : idle_slots<std::string, 128>
{
    static constexpr std::size_t bytes = 512;

    static idle_targets& local()
    {
        static thread_local idle_targets pool;
        return pool;
    }

    static void release(std::string& target, resource_profile profile) noexcept
    {
        if (target.capacity() > std::string{}.capacity() && target.capacity() <= bytes)
        {
            auto& pool = local();
            if (!pool.full(profile))
            {
                target.clear();
                pool.buffers[pool.count] = std::move(target);
                pool.stored();
            }
        }
    }

    static void assign(std::string& target, std::string_view value)
    {
        if (value.size() > target.capacity() && value.size() <= bytes)
        {
            auto& pool = local();
            if (pool.count)
            {
                target = std::move(pool.buffers[pool.count - 1]);
                pool.taken();
            }
        }
        target.assign(value);
    }
};

} // namespace pace::http::detail
