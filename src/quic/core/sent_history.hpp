#pragma once

#include "quic/core/send_allocator.hpp"
#include "runtime/idle_cache.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pace::quic::detail
{
// The ring indexes the normal sliding packet-number window. The ordered list walks live
// records only and keeps references stable across sends made by a controller or trace hook.
template <class Packet>
class sent_history
{
    using entry = std::pair<const std::uint64_t, Packet>;
    using records = std::list<entry, send_allocator<entry, 2048>>;
    using position = records::iterator;
    using iterator = records::const_iterator;
    static constexpr std::size_t direct_slots = 8;
    static constexpr std::size_t cached_slots = 1024;
    static constexpr std::size_t max_slots = 4096;
    using ring = std::vector<std::optional<position>>;

    // A worker may reuse the empty index of a recently drained flight.
    // The connection itself retains no slots after its last outstanding ACK.
    struct ring_cache final : pace::detail::idle_cache
    {
        static inline thread_local bool retired = false;
        ring spare;

        ring_cache()
            : idle_cache(trim)
        {
        }

        ring_cache(const ring_cache&) = delete;
        ring_cache& operator=(const ring_cache&) = delete;

        ~ring_cache()
        {
            retired = true;
        }

        static ring_cache& local()
        {
            static thread_local ring_cache cache;
            return cache;
        }

        static bool trim(idle_cache& entry) noexcept
        {
            ring{}.swap(static_cast<ring_cache&>(entry).spare);
            return false;
        }

        static ring acquire(std::size_t capacity)
        {
            if (!retired)
            {
                auto& slots = local().spare;
                // Skip at most three growth steps. Don't give a tiny
                // exchange the index left by a long, high-bandwidth flight.
                if (slots.size() >= capacity && slots.size() <= 8 * capacity)
                {
                    return std::exchange(slots, {});
                }
            }
            return ring(capacity);
        }

        static void release(ring slots) noexcept
        {
            // erase() has disengaged every iterator. Sparse transitions
            // and clear() discard their index instead of donating it.
            if (!retired)
            {
                auto& cache = local();
                cache.spare.swap(slots);
                cache.watch();
            }
        }
    };

    records ordered_;
    ring ring_;
    // Share a bounded worker cache for the extra nodes of wide flights.
    using sparse_entry = std::pair<const std::uint64_t, position>;
    using sparse_index = std::map<std::uint64_t, position, std::less<>, send_allocator<sparse_entry, 128>>;
    std::unique_ptr<sparse_index> sparse_;

    template <class Self>
    static auto locate(Self& self, std::uint64_t number) -> decltype(self.ordered_.begin())
    {
        // A const history returns const_iterator; convert the stored position so both branches share that type.
        using result = decltype(self.ordered_.begin());
        if (!self.ring_.empty())
        {
            const auto& pos = self.ring_[number & (self.ring_.size() - 1)];
            return pos && (*pos)->first == number ? result{*pos} : self.ordered_.end();
        }
        if (self.sparse_)
        {
            const auto it = self.sparse_->find(number);
            return it != self.sparse_->end() ? result{it->second} : self.ordered_.end();
        }
        // Earlier erases can leave holes even in a short flight.
        return std::ranges::find(self.ordered_, number, &entry::first);
    }

    void grow(position pos, std::uint64_t distance)
    {
        if (sparse_)
        {
            sparse_->emplace_hint(sparse_->end(), pos->first, pos);
            return;
        }
        // A large, dense flight can keep direct lookup without a second
        // allocation per packet. Only widen an index beyond the cache limit
        // if at least three quarters of the packet numbers are present.
        if (distance >= cached_slots
            && (distance >= max_slots || ordered_.size() < (distance + 1) - (distance + 1) / 4))
        {
            // Do not size the ring to a gap in packet numbers. Preserve the complete sparse flight.
            auto replacement = std::make_unique<sparse_index>();
            for (auto it = ordered_.begin(); it != ordered_.end(); ++it)
            {
                replacement->emplace_hint(replacement->end(), it->first, it);
            }
            sparse_.swap(replacement);
            decltype(ring_){}.swap(ring_);
        }
        else
        {
            auto replacement = ring_cache::acquire(std::bit_ceil(static_cast<std::size_t>(distance + 1)));
            const auto capacity = replacement.size();
            for (auto it = ordered_.begin(); it != ordered_.end(); ++it)
            {
                replacement[it->first & (capacity - 1)] = it;
            }
            ring_.swap(replacement);
        }
    }

    void index(position pos)
    {
        if (ordered_.size() == 1)
        {
            return;
        }
        const auto distance = ordered_.back().first - ordered_.front().first;
        if (distance < ring_.size())
        {
            ring_[pos->first & (ring_.size() - 1)] = pos;
            return;
        }
        // Delay indexing a short contiguous flight. The ninth packet can
        // reuse a spare up to 128 slots without first allocating tiny rings.
        if (distance < direct_slots && !sparse_ && ring_.empty() && ordered_.size() == distance + 1)
        {
            return;
        }
        grow(pos, distance);
    }

    template <class Value>
    Packet& insert(iterator next, std::uint64_t number, Value&& packet)
    {
        auto added = ordered_.emplace(next, number, std::forward<Value>(packet));
        try
        {
            index(added);
        }
        catch (...)
        {
            ordered_.erase(added);
            throw;
        }
        return added->second;
    }

public:
    using const_iterator = iterator;

    std::size_t indexed_slots() const noexcept
    {
        return ring_.size();
    }

    static std::size_t retained_slots() noexcept
    {
        return ring_cache::retired ? 0 : ring_cache::local().spare.size();
    }

    sent_history() = default;
    ~sent_history() = default;
    sent_history(const sent_history&) = delete;
    sent_history& operator=(const sent_history&) = delete;
    sent_history(sent_history&&) = default;
    sent_history& operator=(sent_history&&) = default;

    auto begin() const
    {
        return ordered_.begin();
    }

    auto end() const
    {
        return ordered_.end();
    }

    auto rbegin() const
    {
        return ordered_.rbegin();
    }

    auto rend() const
    {
        return ordered_.rend();
    }

    bool empty() const
    {
        return ordered_.empty();
    }

    auto size() const
    {
        return ordered_.size();
    }

    iterator lower_bound(std::uint64_t number) const
    {
        if (empty() || number <= ordered_.front().first)
        {
            return begin();
        }
        if (number > ordered_.back().first)
        {
            return end();
        }
        if (sparse_)
        {
            return sparse_->lower_bound(number)->second;
        }
        if (ring_.empty())
        {
            return std::ranges::find_if(ordered_, [number](const entry& e) { return e.first >= number; });
        }
        for (;; ++number)
        {
            if (const auto& pos = ring_[number & (ring_.size() - 1)])
            {
                return *pos;
            }
        }
    }

    iterator upper_bound(std::uint64_t number) const
    {
        // QUIC packet numbers use at most 62 bits.
        return lower_bound(number + 1);
    }

    iterator find(std::uint64_t number) const
    {
        return locate(*this, number);
    }

    bool contains(std::uint64_t number) const
    {
        return find(number) != end();
    }

    Packet& operator[](std::uint64_t number)
    {
        auto next = end();
        if (!empty() && number <= ordered_.back().first)
        {
            if (const auto pos = locate(*this, number); pos != end())
            {
                return pos->second;
            }
            next = lower_bound(number);
        }
        return insert(next, number, Packet{});
    }

    // A new transmission normally appends a complete record. Construct it
    // directly rather than clearing a record and immediately overwriting it.
    Packet& insert_or_assign(std::uint64_t number, Packet&& packet)
    {
        if (empty() || number > ordered_.back().first)
        {
            return insert(end(), number, std::move(packet));
        }
        auto& existing = (*this)[number];
        existing = std::move(packet);
        return existing;
    }

    // Construct a fresh send in its final list node. A factory here only
    // builds the packet. Controller and trace callbacks run after publication.
    template <class Make>
    Packet& emplace_or_assign(std::uint64_t number, Make make)
    {
        if (!empty() && number <= ordered_.back().first)
        {
            return insert_or_assign(number, make());
        }

        // The conversion initializes pair::second directly by copy elision.
        struct initializer
        {
            Make& build;

            explicit operator Packet() const
            {
                return build();
            }
        };

        return insert(end(), number, initializer{make});
    }

    Packet& at(std::uint64_t number)
    {
        if (const auto pos = locate(*this, number); pos != end())
        {
            return pos->second;
        }
        throw std::out_of_range("unknown QUIC sent packet");
    }

    void emplace(std::uint64_t number, const Packet& packet)
    {
        if (!contains(number))
        {
            (*this)[number] = packet;
        }
    }

    iterator erase(iterator pos)
    {
        if (!ring_.empty())
        {
            ring_[pos->first & (ring_.size() - 1)].reset();
        }
        else if (sparse_)
        {
            // Skip a tree search for ordered ACKs even in a sparse flight.
            if (const auto first = sparse_->begin(); first->first == pos->first)
            {
                sparse_->erase(first);
            }
            else
            {
                sparse_->erase(pos->first);
            }
            if (sparse_->empty())
            {
                sparse_.reset();
            }
        }
        auto next = ordered_.erase(pos);
        if (size() <= direct_slots && ring_.size() > cached_slots)
        {
            // A few delayed packets should neither pin a large index nor
            // leave it in the worker cache. Their list handles gaps too.
            decltype(ring_){}.swap(ring_);
        }
        else if (empty() && !ring_.empty())
        {
            ring_cache::release(std::exchange(ring_, {}));
        }
        return next;
    }

    void clear()
    {
        sparse_.reset();
        decltype(ring_){}.swap(ring_);
        ordered_.clear();
    }
};
} // namespace pace::quic::detail
