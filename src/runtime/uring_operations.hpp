#pragma once

#include "runtime/socket_io.hpp"

#include <array>
#include <cstdint>
#include <unordered_map>

namespace pace
{
// Index consecutive operation IDs directly. A long-lived operation can still occupy its slot when the index
// wraps, so keep colliding operations in the map and check the full ID on delivery.
class uring_operations
{
public:
    static constexpr unsigned batch_size = 256;

    void insert(socket_io& operation)
    {
        auto& slot = slots_[operation.native_id % batch_size];
        if (slot)
        {
            overflow_.emplace(operation.native_id, &operation);
        }
        else
        {
            slot = &operation;
        }
    }

    socket_io* find(std::uint64_t id) const noexcept
    {
        auto* slot = slots_[id % batch_size];
        if (slot && slot->native_id == id)
        {
            return slot;
        }
        const auto found = overflow_.find(id);
        return found == overflow_.end() ? nullptr : found->second;
    }

    void erase(const socket_io& operation) noexcept
    {
        auto& slot = slots_[operation.native_id % batch_size];
        if (slot == &operation)
        {
            slot = nullptr;
        }
        else
        {
            overflow_.erase(operation.native_id);
        }
    }

private:
    std::array<socket_io*, batch_size> slots_{};
    std::unordered_map<std::uint64_t, socket_io*> overflow_;
};
} // namespace pace
