#pragma once

#include "runtime/idle_cache.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>

namespace pace::http3
{
// Keep a bounded number of empty nodes. The container destroys each stream and its payloads
// before returning the storage. A rebind to any other type falls back to its own allocator.
class stream_nodes : private pace::detail::idle_cache
{
public:
    static constexpr std::size_t max_cached = 16;

    explicit stream_nodes(std::size_t limit) noexcept
        : idle_cache(trim)
        , limit_(static_cast<std::uint8_t>(std::min(limit, max_cached)))
    {
    }

    stream_nodes(const stream_nodes&) = delete;
    stream_nodes& operator=(const stream_nodes&) = delete;

    ~stream_nodes()
    {
        reduce(0);
    }

    [[nodiscard]] std::size_t retained() const noexcept
    {
        return count_;
    }

    template <class T>
    T* allocate(std::size_t n)
    {
        if (n == 1 && count_ && release_ == release<T>)
        {
            --count_;
            cold_ = std::min(cold_, count_);
            return static_cast<T*>(nodes_[count_]);
        }
        return std::allocator<T>{}.allocate(n);
    }

    template <class T>
    void deallocate(T* block, std::size_t n) noexcept
    {
        if (n == 1 && count_ < limit_ && (!count_ || release_ == release<T>))
        {
            if (!count_)
            {
                watch();
                release_ = release<T>;
            }
            nodes_[count_++] = block;
            return;
        }
        std::allocator<T>{}.deallocate(block, n);
    }

private:
    void reduce(std::size_t keep) noexcept
    {
        while (count_ > keep)
        {
            release_(nodes_[--count_]);
        }
    }

    // The low-water mark counts spare slots never needed since the last
    // sweep. All free slots have the same type and are interchangeable.
    static bool trim(idle_cache& entry) noexcept
    {
        auto& pool = static_cast<stream_nodes&>(entry);
        pool.reduce(pool.count_ - pool.cold_);
        pool.cold_ = pool.count_;
        return pool.count_ != 0;
    }

    template <class T>
    static void release(void* block) noexcept
    {
        std::allocator<T>{}.deallocate(static_cast<T*>(block), 1);
    }

    std::array<void*, max_cached> nodes_{};
    const std::uint8_t limit_;
    std::uint8_t count_ = 0;
    std::uint8_t cold_ = 0;
    void (*release_)(void*) noexcept = nullptr;
};

template <class T>
struct stream_allocator
{
    using value_type = T;
    stream_nodes* nodes;

    explicit stream_allocator(stream_nodes& cache) noexcept
        : nodes(&cache)
    {
    }

    template <class U>
    stream_allocator(const stream_allocator<U>& other) noexcept
        : nodes(other.nodes)
    {
    }

    T* allocate(std::size_t count)
    {
        return nodes->allocate<T>(count);
    }

    void deallocate(T* block, std::size_t count) noexcept
    {
        nodes->deallocate(block, count);
    }

    template <class U>
    bool operator==(const stream_allocator<U>& other) const noexcept
    {
        return nodes == other.nodes;
    }
};

template <class Key, class Value>
using stream_map = std::map<Key, Value, std::less<Key>, stream_allocator<std::pair<const Key, Value>>>;
} // namespace pace::http3
