#pragma once

#include <array>
#include <memory>
#include <type_traits>

namespace pace::quic::detail
{
// Containers and shared_ptr destroy their objects before returning this storage.
// Cache raw storage per worker and rebound type. Connections allocate no pool of their own.
template <class T>
struct send_allocator
{
    using value_type = T;
    using propagate_on_container_move_assignment = std::true_type;
    send_allocator() = default;

    template <class U>
    send_allocator(const send_allocator<U>&) noexcept
    {
    }

    T* allocate(std::size_t count)
    {
        if (retired)
        {
            return std::allocator<T>{}.allocate(count);
        }
        auto& pool = cache();
        if (count == 1 && pool.count)
        {
            return pool.nodes[--pool.count];
        }
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* storage, std::size_t count) noexcept
    {
        if (retired)
        {
            std::allocator<T>{}.deallocate(storage, count);
            return;
        }
        auto& pool = cache();
        if (count == 1 && pool.count < pool.nodes.size())
        {
            pool.nodes[pool.count++] = storage;
            return;
        }
        std::allocator<T>{}.deallocate(storage, count);
    }

    bool operator==(const send_allocator&) const noexcept = default;

private:
    // A thread-local connection may outlive this worker's cache during thread teardown.
    static inline thread_local bool retired{};

    struct free_list
    {
        std::array<T*, 512> nodes{};
        std::size_t count{};

        free_list() = default;
        free_list(const free_list&) = delete;
        free_list& operator=(const free_list&) = delete;

        ~free_list()
        {
            retired = true;
            while (count)
            {
                std::allocator<T>{}.deallocate(nodes[--count], 1);
            }
        }
    };

    static free_list& cache()
    {
        static thread_local free_list pool;
        return pool;
    }
};
} // namespace pace::quic::detail
