#pragma once

#include "quic/core/send_allocator.hpp"
#include "runtime/idle_cache.hpp"

#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>

namespace pace::quic::detail
{
// IDs advance by four within each QUIC stream type. Keep a bounded window
// for the latest arrivals and spill overlapping IDs into an ordered map.
// Stream ownership moves, but every live buffer stays at a stable address.
template <class Stream>
class stream_index
{
    using owner = std::shared_ptr<Stream>;
    using entry = std::pair<const std::uint64_t, owner>;
    static constexpr std::size_t initial = 8;
    static constexpr std::size_t maximum = 256;

    static std::size_t position(std::uint64_t id, std::size_t width) noexcept
    {
        // Stagger the four runs and fold in higher bits so a sparse stride
        // of a whole window does not always hit the same slot.
        const auto ordinal = id / 4;
        return static_cast<std::size_t>(ordinal + ordinal / 128 + ordinal / 16'384 + 3 * (id % 4)) & (width - 1);
    }

    // A worker can lend the empty array from a drained burst to the next
    // burst. Do not register a connection or its live owners for maintenance.
    struct spare_window final : pace::detail::idle_cache
    {
        static inline thread_local bool retired = false;
        std::unique_ptr<owner[]> slots;
        std::size_t width = 0;

        spare_window() noexcept
            : idle_cache(trim)
        {
        }

        spare_window(const spare_window&) = delete;
        spare_window& operator=(const spare_window&) = delete;

        ~spare_window()
        {
            retired = true;
        }

        static spare_window& local() noexcept
        {
            static thread_local spare_window cache;
            return cache;
        }

        static bool trim(idle_cache& entry) noexcept
        {
            auto& cache = static_cast<spare_window&>(entry);
            cache.slots.reset();
            cache.width = 0;
            return false;
        }

        void store(std::unique_ptr<owner[]> empty, std::size_t capacity) noexcept
        {
            slots = std::move(empty);
            width = capacity;
            watch();
        }
    };

    struct window
    {
        std::array<owner, initial> small;
        std::unique_ptr<owner[]> large;
        std::map<std::uint64_t, owner, std::less<>, send_allocator<entry>> sparse;
        std::uint16_t width = initial;
        std::uint16_t peak = 0;
        std::size_t count = 0;

        std::span<owner> slots() noexcept
        {
            return {large ? large.get() : small.data(), width};
        }

        void grow()
        {
            auto next = static_cast<std::uint16_t>(width * 2);
            std::unique_ptr<owner[]> expanded;
            // Only a connection that previously needed this capacity can
            // skip growth steps. One small burst consumes the hint.
            if (width == initial && peak && !spare_window::retired)
            {
                auto& cache = spare_window::local();
                if (cache.width == peak && cache.slots)
                {
                    next = peak;
                    expanded = std::move(cache.slots);
                }
            }
            if (!expanded)
            {
                expanded = std::make_unique<owner[]>(next);
            }
            peak = 0;
            // Growth by a power of two preserves distinct low-bit indices.
            for (auto& stream : slots())
            {
                if (stream)
                {
                    expanded[position(stream->id, next)] = std::move(stream);
                }
            }
            large = std::move(expanded);
            width = next;
        }

        void trim(bool reuse) noexcept
        {
            // Leave headroom after a contraction. If older streams alias a
            // slot, retry at a lower occupancy rather than allocating here.
            if (width <= 2 * initial || count > initial || !std::has_single_bit(count))
            {
                return;
            }
            std::size_t occupied = 0;
            for (const auto& stream : slots())
            {
                if (stream)
                {
                    const auto bit = std::size_t{1} << position(stream->id, initial);
                    if ((occupied & bit) != 0)
                    {
                        return;
                    }
                    occupied |= bit;
                }
            }
            for (auto& stream : slots())
            {
                if (stream)
                {
                    small[position(stream->id, initial)] = std::move(stream);
                }
            }
            if (reuse && peak && !spare_window::retired)
            {
                spare_window::local().store(std::move(large), width);
            }
            else
            {
                large.reset();
                peak = 0;
            }
            width = initial;
            // Reclaim the tree nodes of long-lived streams displaced by
            // the burst. Leave a collision in the tree, just as on insert.
            for (auto it = sparse.begin(); it != sparse.end();)
            {
                auto& slot = small[position(it->first, initial)];
                if (slot)
                {
                    ++it;
                }
                else
                {
                    slot = std::move(it->second);
                    it = sparse.erase(it);
                }
            }
        }
    };

    // Empty connections and a single live stream need no index allocation.
    owner single_;
    std::unique_ptr<window> table_;

public:
    const owner* find(std::uint64_t id) const noexcept
    {
        if (!table_)
        {
            return single_ && single_->id == id ? &single_ : nullptr;
        }
        const auto& stream = table_->slots()[position(id, table_->width)];
        if (stream && stream->id == id)
        {
            return &stream;
        }
        const auto it = table_->sparse.find(id);
        return it == table_->sparse.end() ? nullptr : &it->second;
    }

    bool contains(std::uint64_t id) const noexcept
    {
        return find(id) != nullptr;
    }

    const owner& at(std::uint64_t id) const
    {
        if (const auto* stream = find(id))
        {
            return *stream;
        }
        throw std::out_of_range("unknown QUIC stream");
    }

    std::size_t size() const noexcept
    {
        return table_ ? table_->count : static_cast<std::size_t>(single_ != nullptr);
    }

    std::size_t indexed_slots() const noexcept
    {
        return table_ ? table_->width : 0;
    }

    bool empty() const noexcept
    {
        return size() == 0;
    }

    void insert(const owner& stream)
    {
        assert(stream && !contains(stream->id));
        if (!table_)
        {
            if (!single_)
            {
                single_ = stream;
                return;
            }
            table_ = std::make_unique<window>();
            table_->small[position(single_->id, initial)] = std::move(single_);
            table_->count = 1;
        }
        // Grow only on active count, never on an untrusted stream number.
        if (table_->count == table_->width && table_->width < maximum)
        {
            table_->grow();
        }
        auto& slot = table_->slots()[position(stream->id, table_->width)];
        if (slot)
        {
            const auto displaced = slot->id;
            table_->sparse.emplace_hint(table_->sparse.end(), displaced, std::move(slot));
        }
        slot = stream;
        ++table_->count;
    }

    void erase(std::uint64_t id, bool reuse = false)
    {
        if (!table_)
        {
            if (single_ && single_->id == id)
            {
                single_.reset();
            }
            return;
        }
        // Releasing the last owner may run an application deleter. Finish
        // updating the index before a nested release can observe it.
        owner retired;
        auto& slot = table_->slots()[position(id, table_->width)];
        if (slot && slot->id == id)
        {
            retired = std::move(slot);
        }
        else
        {
            auto node = table_->sparse.extract(id);
            if (node.empty())
            {
                return;
            }
            retired = std::move(node.mapped());
        }
        if (--table_->count == 0)
        {
            table_.reset();
        }
        else if (table_->width > 2 * initial)
        {
            if (reuse && table_->count == table_->width / 2)
            {
                table_->peak = table_->width;
            }
            else
            {
                table_->trim(reuse);
            }
        }
    }

    // The visitor may update stream state, but not membership or IDs.
    template <class Visit>
    void for_each(Visit visit)
    {
        if (!table_)
        {
            if (single_)
            {
                visit(*single_);
            }
            return;
        }
        for (const auto& stream : table_->slots())
        {
            if (stream)
            {
                visit(*stream);
            }
        }
        for (const auto& [id, stream] : table_->sparse)
        {
            visit(*stream);
        }
    }

    void clear() noexcept
    {
        single_.reset();
        table_.reset();
    }
};
} // namespace pace::quic::detail
