#pragma once

#include <pace/quic/connection.hpp>

#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace pace::quic::detail
{
// The core owns complete messages even when a read is suspended. Cancellation
// and a short output buffer never leave a pointer into a caller's coroutine here.
// Grow on demand so connections that only use streams allocate no receive slots.
class datagram_queue
{
    using payload = std::vector<std::byte>;
    std::vector<payload> slots_;
    std::size_t first_{}, count_{}, bytes_{};

    std::size_t index(std::size_t offset) const noexcept
    {
        const auto position = first_ + offset;
        return position < slots_.size() ? position : position - slots_.size();
    }

    void pop() noexcept
    {
        auto& slot = slots_[first_];
        bytes_ -= slot.size();
        // Reuse a small burst of ordinary MTU-sized buffers. Release large
        // payloads and the tail of a past backlog as soon as they drain.
        if (first_ >= 8 || slot.capacity() > 2048)
        {
            payload{}.swap(slot);
        }
        else
        {
            slot.clear();
        }
        --count_;
        first_ = count_ ? index(1) : 0;
    }

public:
    [[nodiscard]] std::size_t size() const noexcept
    {
        return count_;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return !count_;
    }

    [[nodiscard]] const payload& operator[](std::size_t offset) const noexcept
    {
        return slots_[index(offset)];
    }

    void clear() noexcept
    {
        while (count_)
        {
            pop();
        }
    }

    // Return the number dropped, including the arrival if it cannot fit alone.
    std::size_t push(
        std::span<const std::byte> data,
        std::size_t limit,
        std::size_t byte_limit,
        datagram_overflow policy
    )
    {
        if (data.size() > byte_limit)
        {
            return 1;
        }
        std::size_t dropped = 0;
        while (count_ == limit || bytes_ > byte_limit - data.size())
        {
            if (policy == datagram_overflow::drop_newest)
            {
                return 1;
            }
            pop();
            ++dropped;
        }
        if (count_ == slots_.size())
        {
            std::vector<payload> next(std::min(limit, std::max<std::size_t>(1, count_ * 2)));
            for (std::size_t i = 0; i < count_; ++i)
            {
                next[i] = std::move(slots_[index(i)]);
            }
            slots_ = std::move(next);
            first_ = 0;
        }
        auto& slot = slots_[index(count_)];
        slot.assign(data.begin(), data.end());
        bytes_ += data.size();
        ++count_;
        return dropped;
    }

    payload take()
    {
        auto& slot = slots_[first_];
        bytes_ -= slot.size();
        auto value = std::move(slot);
        --count_;
        first_ = count_ ? index(1) : 0;
        return value;
    }

    datagram_receipt take(std::span<std::byte> output)
    {
        const auto& slot = slots_[first_];
        const auto size = std::min(slot.size(), output.size());
        const bool truncated = size != slot.size();
        if (size)
        {
            std::copy_n(slot.begin(), size, output.begin());
        }
        pop();
        return {size, truncated};
    }
};
} // namespace pace::quic::detail
