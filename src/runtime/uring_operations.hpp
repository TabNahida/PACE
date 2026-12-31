#pragma once

#include "runtime/inline.hpp"
#include "runtime/socket_io.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

namespace pace
{
// The SQ batch size limits submissions, not outstanding operations. Keep
// one batch inline and index subsequent collisions in lazily allocated
// pages. Long-lived operations can still span a full turn of the index.
class uring_operations
{
public:
    static constexpr unsigned batch_size = 256;

    PACE_ALWAYS_INLINE void insert(socket_io& operation)
    {
        const auto id = operation.native_id;
        auto& slot = slots_[id % batch_size];
        if (!slot)
        {
            slot = &operation;
            return;
        }

        insert_spill(operation);
    }

    PACE_ALWAYS_INLINE socket_io* find(std::uint64_t id) const noexcept
    {
        auto* slot = slots_[id % batch_size];
        if (slot && slot->native_id == id)
        {
            return slot;
        }
        return find_spill(id);
    }

    PACE_ALWAYS_INLINE void erase(const socket_io& operation) noexcept
    {
        const auto id = operation.native_id;
        auto& slot = slots_[id % batch_size];
        if (slot == &operation)
        {
            slot = nullptr;
            return;
        }
        erase_spill(operation);
    }

private:
    void insert_spill(socket_io& operation)
    {
        const auto id = operation.native_id;
        auto& page = pages_[page_index(id)];
        if (!page)
        {
            page = spare_ ? std::move(spare_) : std::make_unique<spill>();
        }
        auto& extra = page->slots[id % batch_size];
        if (!extra)
        {
            extra = &operation;
            ++page->used;
            return;
        }
        overflow_.emplace(id, &operation);
    }

    socket_io* find_spill(std::uint64_t id) const noexcept
    {
        if (const auto& page = pages_[page_index(id)])
        {
            auto* extra = page->slots[id % batch_size];
            if (extra && extra->native_id == id)
            {
                return extra;
            }
        }
        const auto found = overflow_.find(id);
        return found == overflow_.end() ? nullptr : found->second;
    }

    void erase_spill(const socket_io& operation) noexcept
    {
        const auto id = operation.native_id;
        auto& page = pages_[page_index(id)];
        if (page && page->slots[id % batch_size] == &operation)
        {
            page->slots[id % batch_size] = nullptr;
            // Consecutive IDs enter and leave a page at a time. Keep one
            // empty page to avoid allocating again on every batch.
            if (!--page->used)
            {
                spare_ = std::move(page);
            }
            return;
        }
        overflow_.erase(id);
    }

    static constexpr unsigned page_count = 16;

    static constexpr unsigned page_index(std::uint64_t id) noexcept
    {
        return (id / batch_size) % page_count;
    }

    struct spill
    {
        std::array<socket_io*, batch_size> slots{};
        unsigned used = 0;
    };

    std::array<socket_io*, batch_size> slots_{};
    std::array<std::unique_ptr<spill>, page_count> pages_;
    std::unique_ptr<spill> spare_;
    std::unordered_map<std::uint64_t, socket_io*> overflow_;
};
} // namespace pace
