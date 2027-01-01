#pragma once

#include <cstddef>
#include <vector>

namespace pace::detail
{
// Cancellation can remove any sleeper, including thousands at once. Keep
// its slot in the coroutine frame to avoid a scan and heap rebuild.
template <class Timer>
struct indexed_timer_queue
{
    std::vector<Timer*> heap;

    bool empty() const noexcept
    {
        return heap.empty();
    }

    Timer* top() const noexcept
    {
        return heap.front();
    }

    void place(std::size_t slot, Timer* timer) noexcept
    {
        heap[slot] = timer;
        timer->heap_index = slot;
    }

    void sift_up(std::size_t slot, Timer* timer) noexcept
    {
        while (slot)
        {
            const auto parent = (slot - 1) / 2;
            if (heap[parent]->deadline <= timer->deadline)
            {
                break;
            }
            place(slot, heap[parent]);
            slot = parent;
        }
        place(slot, timer);
    }

    void push(Timer* timer)
    {
        heap.push_back(timer);
        sift_up(heap.size() - 1, timer);
    }

    bool erase(Timer* timer) noexcept
    {
        auto slot = timer->heap_index;
        if (slot >= heap.size() || heap[slot] != timer)
        {
            return false;
        }
        auto* last = heap.back();
        heap.pop_back();
        timer->heap_index = static_cast<std::size_t>(-1);
        if (slot == heap.size())
        {
            return true;
        }
        if (slot && last->deadline < heap[(slot - 1) / 2]->deadline)
        {
            sift_up(slot, last);
            return true;
        }
        while (slot < heap.size() / 2)
        {
            auto child = 2 * slot + 1;
            if (child + 1 < heap.size() && heap[child + 1]->deadline < heap[child]->deadline)
            {
                ++child;
            }
            if (last->deadline <= heap[child]->deadline)
            {
                break;
            }
            place(slot, heap[child]);
            slot = child;
        }
        place(slot, last);
        return true;
    }

    void pop() noexcept
    {
        erase(top());
    }
};
} // namespace pace::detail
