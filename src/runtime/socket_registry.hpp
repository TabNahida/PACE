#pragma once

#include "runtime/idle_cache.hpp"
#include "runtime/socket_io.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>

namespace pace::detail
{
// Only close and cancellation need a descriptor lookup. Submission and
// completion already have the operation, including its two intrusive links.
// Size the index for this reactor, even when workers share a sparse fd range.
class socket_registry final : private idle_cache
{
public:
    socket_registry() noexcept
        : idle_cache(trim)
    {
    }

    bool empty() const noexcept
    {
        return count_ == 0;
    }

    std::size_t capacity() const noexcept
    {
        return buckets_ ? std::size_t{1} << bits_ : 0;
    }

    void insert(socket_io& operation)
    {
        if (!buckets_)
        {
            resize(minimum);
        }
        else if (count_ == 2 * capacity() && bits_ < maximum)
        {
            resize(bits_ + 1);
        }
        link(operation);
        ++count_;
    }

    void erase(socket_io& operation) noexcept
    {
        auto** slot = std::exchange(operation.descriptor_link, nullptr);
        auto* next = std::exchange(operation.next, nullptr);
        *slot = next;
        if (next)
        {
            next->descriptor_link = slot;
        }
        if (--count_ == capacity() / 4 && bits_ > minimum)
        {
            watch();
        }
    }

    bool contains(native_socket_type fd) const noexcept
    {
        for (auto* op = first(fd); op; op = op->next)
        {
            if (op->fd == fd)
            {
                return true;
            }
        }
        return false;
    }

    // The visitor may retire the current operation. Its next link may
    // immediately be reused by the completion batch.
    template <class Visit>
    void for_each(native_socket_type fd, Visit visit)
    {
        for (auto* op = first(fd); op;)
        {
            auto* next = op->next;
            if (op->fd == fd)
            {
                visit(*op);
            }
            op = next;
        }
    }

    // For reactor shutdown. The visitor must not retire operations.
    template <class Visit>
    void for_each(Visit visit)
    {
        for (std::size_t i = 0; i < capacity(); ++i)
        {
            for (auto* op = buckets_[i]; op; op = op->next)
            {
                visit(*op);
            }
        }
    }

private:
    // Power-of-two bucket counts. Mix the low bits as handle allocation
    // strides and SO_REUSEPORT worker counts may also be powers of two.
    static constexpr unsigned minimum = 6;
    static constexpr unsigned maximum = 18;
    std::unique_ptr<socket_io*[]> buckets_;
    std::size_t count_{};
    unsigned bits_{};

    std::size_t index(native_socket_type fd) const noexcept
    {
        constexpr std::uint64_t multiplier = 0x9e3779b97f4a7c15ULL;
        return static_cast<std::size_t>((static_cast<std::uint64_t>(fd) * multiplier) >> (64 - bits_));
    }

    socket_io* first(native_socket_type fd) const noexcept
    {
        return buckets_ ? buckets_[index(fd)] : nullptr;
    }

    void link(socket_io& operation) noexcept
    {
        auto& head = buckets_[index(operation.fd)];
        if (head)
        {
            head->descriptor_link = &operation.next;
        }
        operation.next = head;
        operation.descriptor_link = &head;
        head = &operation;
    }

    void resize(unsigned bits)
    {
        // Allocate before touching any links. Reverse twice so operations
        // on one descriptor keep their original cancellation order.
        auto entries = std::make_unique<socket_io*[]>(std::size_t{1} << bits);
        socket_io* chain = nullptr;
        for (std::size_t i = 0; i < capacity(); ++i)
        {
            auto* op = buckets_[i];
            while (op)
            {
                auto* next = op->next;
                op->next = chain;
                chain = op;
                op = next;
            }
        }
        buckets_ = std::move(entries);
        bits_ = bits;
        while (chain)
        {
            auto* op = chain;
            chain = op->next;
            link(*op);
        }
    }

    static bool trim(idle_cache& entry) noexcept
    {
        auto& table = static_cast<socket_registry&>(entry);
        auto bits = table.bits_;
        while (bits > minimum && table.count_ <= (std::size_t{1} << bits) / 4)
        {
            --bits;
        }
        if (bits < table.bits_)
        {
            try
            {
                table.resize(bits);
            }
            catch (const std::bad_alloc&)
            {
                return true;
            }
        }
        return false;
    }
};
} // namespace pace::detail
