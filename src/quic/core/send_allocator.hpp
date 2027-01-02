#pragma once

#include "runtime/idle_cache.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>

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
        if (auto* pool = local.active; count == 1 && pool && pool->count)
        {
            auto* storage = pool->pop();
            pool->cold = std::min(pool->cold, pool->count);
            return storage;
        }
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* storage, std::size_t count) noexcept
    {
        if (count == 1)
        {
            auto* pool = local.active;
            if (!pool && !local.retired)
            {
                pool = &cache();
            }
            if (pool && pool->count < capacity)
            {
                pool->watch();
                pool->push(storage);
                return;
            }
        }
        std::allocator<T>{}.deallocate(storage, count);
    }

    [[nodiscard]] static std::size_t retained() noexcept
    {
        return local.active ? local.active->count : 0;
    }

    bool operator==(const send_allocator&) const noexcept = default;

private:
    // Publish the pool on the first release. An empty worker need not
    // initialize it, and a connection may outlive it during thread teardown.
    struct free_list;

    struct local_state
    {
        free_list* active{};
        bool retired{};
    };

    static inline constinit thread_local local_state local;

    struct free_list : pace::detail::idle_cache
    {
        using idle_cache::watch;
        // Keep a short worker-local stack. Large flights can link more
        // spare nodes through their raw storage, without a second allocation
        // or a larger per-thread table. No T is alive while a node is here.
        static constexpr auto slots = sizeof(T) < sizeof(T*) ? capacity : std::min<std::size_t>(capacity, 512);
        std::array<T*, slots> nodes{};
        std::size_t count{};

        std::size_t cold{};

        free_list()
            : idle_cache(trim)
        {
            local.active = this;
        }

        free_list(const free_list&) = delete;
        free_list& operator=(const free_list&) = delete;

        ~free_list()
        {
            local = {.retired = true};
            reduce(0);
        }

        void push(T* storage) noexcept
        {
            if constexpr (capacity > slots)
            {
                if (count >= slots)
                {
                    std::memcpy(static_cast<void*>(storage), static_cast<const void*>(&nodes.back()), sizeof(T*));
                    nodes.back() = storage;
                    ++count;
                    return;
                }
            }
            nodes[count++] = storage;
        }

        T* pop() noexcept
        {
            --count;
            if constexpr (capacity > slots)
            {
                if (count >= slots)
                {
                    auto* storage = nodes.back();
                    std::memcpy(static_cast<void*>(&nodes.back()), static_cast<const void*>(storage), sizeof(T*));
                    return storage;
                }
            }
            return nodes[count];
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
                std::allocator<T>{}.deallocate(pop(), 1);
            }
        }
    };

    static free_list& cache()
    {
        static thread_local free_list pool;
        return pool;
    }
};

// A full flight can retire many sent packets and their STREAM frames
// together. Let both pools reuse that burst with the same idle ceiling.
// Nodes past the inline stack use the released storage itself as links.
template <class T>
using flight_allocator = send_allocator<T, 2048>;

// Only the connection reactor owns these references. Each copy keeps a
// record alive independently of the queue that first published it. The
// count belongs to the allocation, so replacing the value cannot reset it.
template <class T, class Pool = send_allocator<std::remove_const_t<T>>>
class send_pin
{
    struct record
    {
        std::size_t references = 1;
        T value;

        template <class... Args>
        explicit record(Args&&... args)
            : value(std::forward<Args>(args)...)
        {
        }
    };

    using storage = std::allocator_traits<Pool>::template rebind_alloc<record>;
    record* owner_{};

public:
    send_pin() = default;

    template <class... Args>
    static send_pin make(Args&&... args)
    {
        send_pin result;
        auto* slot = storage{}.allocate(1);
        try
        {
            result.owner_ = std::construct_at(slot, std::forward<Args>(args)...);
        }
        catch (...)
        {
            storage{}.deallocate(slot, 1);
            throw;
        }
        return result;
    }

    send_pin(const send_pin& other) noexcept
        : owner_(other.owner_)
    {
        if (owner_)
        {
            ++owner_->references;
        }
    }

    send_pin(send_pin&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr))
    {
    }

    send_pin& operator=(const send_pin& other) noexcept
    {
        if (this != &other)
        {
            *this = send_pin(other);
        }
        return *this;
    }

    send_pin& operator=(send_pin&& other) noexcept
    {
        // Take the new reference first. It can be inside the old bundle.
        send_pin moved(std::move(other));
        std::swap(owner_, moved.owner_);
        return *this;
    }

    ~send_pin()
    {
        if (owner_ && !--owner_->references)
        {
            std::destroy_at(owner_);
            storage{}.deallocate(owner_, 1);
        }
    }

    void reset() noexcept
    {
        *this = send_pin{};
    }

    T* get() const noexcept
    {
        return owner_ ? &owner_->value : nullptr;
    }

    T* operator->() const noexcept
    {
        return get();
    }

    T& operator*() const noexcept
    {
        return owner_->value;
    }

    explicit operator bool() const noexcept
    {
        return owner_ != nullptr;
    }

    std::size_t use_count() const noexcept
    {
        return owner_ ? owner_->references : 0;
    }

    bool operator==(const send_pin&) const noexcept = default;
};
} // namespace pace::quic::detail
