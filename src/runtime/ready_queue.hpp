#pragma once

#include <array>
#include <coroutine>
#include <cstddef>
#include <deque>

namespace pace
{
// Keep short repeating readiness batches in a ring. A deque alone can continually
// allocate and discard blocks as its front advances, even with a fixed queue depth.
class ready_queue
{
public:
    void push_back(std::coroutine_handle<> handle)
    {
        if (count_ == ring_.size())
        {
            overflow_.push_back(handle);
            ++size_;
            return;
        }
        ring_[(first_ + count_) % ring_.size()] = handle;
        ++count_;
        ++size_;
    }

    [[nodiscard]] std::coroutine_handle<> front() const noexcept
    {
        return ring_[first_];
    }

    void pop_front() noexcept
    {
        --size_;
        if (size_ < count_)
        {
            --count_;
        }
        else
        {
            // The ring is full. The vacated slot becomes its new tail.
            ring_[first_] = overflow_.front();
            overflow_.pop_front();
        }
        first_ = (first_ + 1) % ring_.size();
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return count_ == 0;
    }

    // Read on every turn of the reactor: kept as a count, since a deque computes its size from its iterators.
    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_;
    }

    void clear() noexcept
    {
        overflow_.clear();
        count_ = 0;
        first_ = 0;
        size_ = 0;
    }

private:
    std::array<std::coroutine_handle<>, 64> ring_{};
    std::deque<std::coroutine_handle<>> overflow_;
    std::size_t first_ = 0;
    std::size_t count_ = 0;
    std::size_t size_ = 0;
};
} // namespace pace
