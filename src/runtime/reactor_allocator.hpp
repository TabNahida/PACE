#pragma once

#include <pace/runtime/task.hpp>

namespace pace
{
// Single-node STL allocations use the same size classes and per-reactor byte budget as coroutine frames.
// A node freed off-reactor goes back to the heap, including shared control blocks with surviving weak owners.
template <class T>
struct reactor_allocator
{
    using value_type = T;

    reactor_allocator() = default;

    template <class U>
    reactor_allocator(const reactor_allocator<U>&) noexcept
    {
    }

    [[nodiscard]] T* allocate(std::size_t count)
    {
        if (count == 1 && alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        {
            return static_cast<T*>(detail::promise_base::operator new(sizeof(T)));
        }
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* memory, std::size_t count) noexcept
    {
        if (count == 1 && alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        {
            detail::promise_base::operator delete(memory, sizeof(T));
        }
        else
        {
            std::allocator<T>{}.deallocate(memory, count);
        }
    }

    template <class U>
    bool operator==(const reactor_allocator<U>&) const noexcept
    {
        return true;
    }
};
} // namespace pace
