#pragma once

#include <pace/http/header_map.hpp>
#include <pace/runtime/ascii.hpp>
#include "runtime/idle_cache.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

namespace pace::http::detail
{
// A shared body alone does not make application fields reusable file metadata.
inline bool file_metadata_only(const header_map& supplied)
{
    static constexpr std::string_view metadata[]{
        "etag",
        "last-modified",
        "accept-ranges",
        "x-content-type-options",
        "cache-control",
        "content-encoding",
        "vary"
    };
    return !supplied.empty()
           && std::ranges::all_of(
               supplied,
               [](const auto& field)
               {
                   return !field.never_index
                          && std::ranges::any_of(metadata, [&](auto name) { return ascii::iequals(field.name, name); });
               }
           );
}

// Shared bodies often alternate across streams. Length is only a hint:
// callers still check every field and the compression state before reuse.
// Bound the cost of collisions without retaining bodies or growing the table.
template <class Head>
class shared_head_cache
{
public:
    // The encoder consumes the selected head synchronously on this reactor.
    template <class Compatible>
    Head& candidate(std::uint64_t length, Compatible compatible)
    {
        if (!slots_)
        {
            slots_ = std::make_unique<slots>();
        }
        auto& table = *slots_;
        const auto home = static_cast<std::size_t>(length % capacity);
        auto index = home;
        auto free = capacity;
        for (unsigned probe = 0; probe < 8; ++probe)
        {
            auto& entry = table.items[index];
            // Expiring a cold entry can leave a hole before a hot collision.
            if (entry)
            {
                if (compatible(*entry))
                {
                    return table.touch(index);
                }
            }
            else if (free == capacity)
            {
                free = index;
            }
            // Avoid clustering neighboring lengths into one linear run.
            // The first eight triangular offsets are distinct modulo 31.
            index += probe + 1;
            if (index >= capacity)
            {
                index -= capacity;
            }
        }
        if (free != capacity)
        {
            table.items[free] = std::make_unique<Head>();
            return table.touch(free);
        }
        return table.touch(home);
    }

private:
    // A prime number of slots spreads aligned body sizes.
    static constexpr std::size_t capacity = 31;

    struct slots final : pace::detail::idle_cache
    {
        std::array<std::unique_ptr<Head>, capacity> items;
        std::uint32_t recent = 0;

        slots()
            : idle_cache(trim)
        {
        }

        Head& touch(std::size_t index) noexcept
        {
            watch();
            recent |= std::uint32_t{1} << index;
            return *items[index];
        }

        static bool trim(idle_cache& entry) noexcept
        {
            auto& table = static_cast<slots&>(entry);
            const auto used = std::exchange(table.recent, 0U);
            for (std::size_t i = 0; i < capacity; ++i)
            {
                if (!(used & (std::uint32_t{1} << i)))
                {
                    table.items[i] = nullptr;
                }
            }
            return used != 0;
        }
    };

    std::unique_ptr<slots> slots_;
};
} // namespace pace::http::detail
