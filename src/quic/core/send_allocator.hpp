#pragma once

#include "runtime/idle_cache.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <type_traits>

namespace pace::quic::detail
{
// Containers and shared_ptr destroy their objects before returning this storage.
// Cache raw storage per worker and rebound type. Connections allocate no pool of their own.
template <class T, std::size_t capacity = 512>
struct send_allocator
{
    using value_type = T;
    using propagate_on_container_move_assignment = std::true_type;

    template <class U>
    struct rebind
    {
        using other = send_allocator<U, capacity>;
    };

    send_allocator() = default;

    template <class U>
    send_allocator(const send_allocator<U, capacity>&) noexcept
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
            --pool.count;
            pool.cold = std::min(pool.cold, pool.count);
            return pool.nodes[pool.count];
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
            pool.watch();
            pool.nodes[pool.count++] = storage;
            return;
        }
        std::allocator<T>{}.deallocate(storage, count);
    }

    [[nodiscard]] static std::size_t retained() noexcept
    {
        return retired ? 0 : cache().count;
    }

    bool operator==(const send_allocator&) const noexcept = default;

private:
    // A thread-local connection may outlive this worker's cache during thread teardown.
    static inline thread_local bool retired{};

    struct free_list : pace::detail::idle_cache
    {
        using idle_cache::watch;
        std::array<T*, capacity> nodes{};
        std::size_t count{};

        std::size_t cold{};

        free_list()
            : idle_cache(trim)
        {
        }

        free_list(const free_list&) = delete;
        free_list& operator=(const free_list&) = delete;

        ~free_list()
        {
            retired = true;
            reduce(0);
        }

        // Shrink by the minimum number of spare nodes across a whole
        // interval. Leave the working set in place even at high churn.
        static bool trim(idle_cache& entry) noexcept
        {
            auto& pool = static_cast<free_list&>(entry);
            pool.reduce(pool.count - pool.cold);
            pool.cold = pool.count;
            return pool.count != 0;
        }

        void reduce(std::size_t keep) noexcept
        {
            while (count > keep)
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
