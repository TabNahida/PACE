#pragma once

#include "http3/stream_nodes.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace pace::http3
{
struct no_stream_hint
{
};

// QUIC assigns stream IDs four apart within a type. Most requests open in
// order and retire in small batches. Keep the rows stable for the scheduler
// and deferred close queue, and move only the compact index on an erase.
template <class State, class Hint = no_stream_hint>
class stream_table
{
    using stream_id = std::int64_t;
    using entry = std::pair<const stream_id, State>;
    using storage = std::list<entry, stream_allocator<entry>>;

public:
    using iterator = storage::iterator;
    using const_iterator = storage::const_iterator;

    explicit stream_table(stream_nodes& cache)
        : rows_(stream_allocator<entry>{cache})
    {
    }

    ~stream_table() = default;
    stream_table(const stream_table&) = delete;
    stream_table& operator=(const stream_table&) = delete;

    auto begin() noexcept
    {
        return rows_.begin();
    }

    auto begin() const noexcept
    {
        return rows_.begin();
    }

    auto end() noexcept
    {
        return rows_.end();
    }

    auto end() const noexcept
    {
        return rows_.end();
    }

    bool empty() const noexcept
    {
        return rows_.empty();
    }

    std::size_t size() const noexcept
    {
        return rows_.size();
    }

    iterator find(stream_id id)
    {
        return locate(*this, id);
    }

    const_iterator find(stream_id id) const
    {
        return locate(*this, id);
    }

    bool contains(stream_id id) const
    {
        return find(id) != end();
    }

    iterator lower_bound(stream_id id)
    {
        if (tree_)
        {
            const auto pos = tree_->lower_bound(id);
            return pos == tree_->end() ? end() : pos->second;
        }
        const auto i = position(id);
        return i == slots_.size() ? end() : slots_[i].row;
    }

    // Skip runs of inactive rows in the compact index without visiting the
    // list nodes. An erase can shift the current offset and a burst can move
    // the table to a tree. Always fall back to the stable row in those cases.
    template <class Predicate>
    iterator skip_while(
        iterator first,
        std::size_t& offset,
        Predicate skip,
        stream_id quiet_from = std::numeric_limits<stream_id>::max()
    )
    {
        const auto live = std::span(slots_).subspan(first_);
        if (offset >= live.size() || live[offset].row != first)
        {
            return first;
        }
        // A suffix of the watched run may be known quiet. Inspect the
        // older rows normally, including any out-of-order end signals.
        if constexpr (has_hints)
        {
            const auto start = std::max(quiet_from, watched_.first);
            if (start <= watched_.last)
            {
                while (offset < live.size() && live[offset].id < start)
                {
                    if (!skip(live[offset].row, live[offset].hint))
                    {
                        return live[offset].row;
                    }
                    ++offset;
                }
                if (offset < live.size() && live[offset].id <= watched_.last)
                {
                    const auto pos = position(watched_.last);
                    offset = pos - first_ + (pos < slots_.size() && slots_[pos].id == watched_.last);
                }
            }
        }
        while (offset < live.size() && skip(live[offset].row, live[offset].hint))
        {
            ++offset;
        }
        return offset == live.size() ? end() : live[offset].row;
    }

    void set_hint(iterator row, std::size_t offset, Hint hint)
    {
        const auto live = std::span(slots_).subspan(first_);
        if (offset < live.size() && live[offset].row == row)
        {
            live[offset].hint = hint;
            // Only extend through an already marked predecessor. Removing
            // rows preserves coverage, even if either endpoint disappears.
            if constexpr (has_hints)
            {
                if (!offset || live[offset - 1].id < watched_.first || live[offset - 1].id > watched_.last)
                {
                    watched_.first = live[offset].id;
                }
                watched_.last = live[offset].id;
            }
        }
    }

    State& at(stream_id id)
    {
        return checked(*this, id);
    }

    const State& at(stream_id id) const
    {
        return checked(*this, id);
    }

    State& operator[](stream_id id)
    {
        return try_emplace(id).first->second;
    }

    template <class... Args>
    std::pair<iterator, bool> try_emplace(stream_id id, Args&&... args)
    {
        if (!tree_)
        {
            auto i = position(id);
            if (i != slots_.size() && slots_[i].id == id)
            {
                return {slots_[i].row, false};
            }
            if (first_ && slots_.size() == std::min(limit, slots_.capacity()))
            {
                // Reclaim the whole prefix in one move before growing or promoting the index.
                slots_.erase(slots_.begin(), slots_.begin() + static_cast<std::ptrdiff_t>(first_));
                i -= first_;
                first_ = 0;
            }
            if (slots_.size() < limit)
            {
                if (slots_.size() == slots_.capacity())
                {
                    slots_.reserve(std::clamp<std::size_t>(2 * slots_.size(), 4, limit));
                }
                const auto next = i == slots_.size() ? end() : slots_[i].row;
                const auto added = insert(next, id, std::forward<Args>(args)...);
                if constexpr (has_hints)
                {
                    if (id <= watched_.last)
                    {
                        watched_ = {};
                    }
                }
                if (i == slots_.size())
                {
                    slots_.push_back({id, added});
                }
                else
                {
                    slots_.insert(slots_.begin() + static_cast<std::ptrdiff_t>(i), slot{id, added});
                }
                return {added, true};
            }
            auto tree = std::make_unique<index>();
            for (const auto& item : slots_)
            {
                tree->emplace_hint(tree->end(), item.id, item.row);
            }
            slots_.clear();
            if constexpr (has_hints)
            {
                watched_ = {};
            }
            tree_ = std::move(tree);
        }

        auto [pos, added] = tree_->try_emplace(id, end());
        if (added)
        {
            try
            {
                const auto next = std::next(pos);
                pos->second = insert(next == tree_->end() ? end() : next->second, id, std::forward<Args>(args)...);
            }
            catch (...)
            {
                tree_->erase(pos);
                throw;
            }
        }
        return {pos->second, added};
    }

    void erase(stream_id id)
    {
        if (auto pos = find(id); pos != end())
        {
            erase(pos);
        }
    }

    // Rows are distinct live iterators. A contiguous batch needs one
    // index shift. Gaps and tree promotion retain the ordinary erase path.
    void erase_batch(std::span<const iterator> batch)
    {
        if (!tree_ && !batch.empty())
        {
            const auto offset = position(batch.front()->first);
            const auto tail = std::span(slots_).subspan(offset);
            if (batch.size() <= tail.size() && std::ranges::equal(tail.first(batch.size()), batch, {}, &slot::row))
            {
                const auto first = slots_.begin() + static_cast<std::ptrdiff_t>(offset);
                slots_.erase(first, first + static_cast<std::ptrdiff_t>(batch.size()));
                for (auto row : batch)
                {
                    rows_.erase(row);
                }
                return;
            }
        }
        for (auto row : batch)
        {
            erase(row);
        }
    }

    void erase(iterator pos)
    {
        if (!tree_ && slots_.back().row == pos)
        {
            slots_.pop_back();
        }
        else if (!tree_ && slots_[first_].row == pos)
        {
            // Completed responses usually leave the request table in order.
            // Defer compaction to the next append instead of shifting every tail.
            slots_[first_++] = {};
        }
        else if (!tree_)
        {
            const auto i = position(pos->first);
            const auto erased = slots_.begin() + static_cast<std::ptrdiff_t>(i);
            // Older requests often retire just past the control streams. Move
            // those few slots instead of the remaining requests. Leave enough
            // headroom to amortize compaction across multiple appends.
            if (i - first_ + 1 < slots_.size() - i - 1 && slots_.capacity() - rows_.size() >= 8)
            {
                std::move_backward(slots_.begin() + static_cast<std::ptrdiff_t>(first_), erased, erased + 1);
                slots_[first_++] = {};
            }
            else
            {
                slots_.erase(erased);
            }
        }
        else
        {
            tree_->erase(pos->first);
            // The vector retained its capacity. Leave room between thresholds
            // so opening and closing one stream cannot keep rebuilding the tree.
            if (tree_->size() <= limit / 4)
            {
                for (const auto& [id, row] : *tree_)
                {
                    slots_.push_back({id, row});
                }
                tree_.reset();
            }
        }
        rows_.erase(pos);
    }

private:
    // Bound the work of moving slots, even for large, reverse-ordered bursts.
    // Neither representation allocates according to the highest peer ID.
    static constexpr std::size_t limit = 192;

    struct slot
    {
        stream_id id{};
        iterator row;
        [[no_unique_address]] Hint hint{};
    };

    using index = std::map<stream_id, iterator>;
    storage rows_;
    std::vector<slot> slots_;
    std::size_t first_ = 0;

    // IDs of one consecutive set of explicitly hinted rows. Never
    // infer a hint from the stream type, ID spacing or arrival order.
    struct hint_run
    {
        stream_id first = 0, last = -1;
    };

    static constexpr bool has_hints = !std::is_same_v<Hint, no_stream_hint>;
    [[no_unique_address]] std::conditional_t<has_hints, hint_run, no_stream_hint> watched_{};
    std::unique_ptr<index> tree_;

    template <class Self>
    static auto locate(Self& self, stream_id id) -> decltype(self.end())
    {
        if (self.tree_)
        {
            const auto pos = self.tree_->find(id);
            if (pos != self.tree_->end())
            {
                return pos->second;
            }
        }
        else
        {
            const auto i = self.position(id);
            if (i != self.slots_.size() && self.slots_[i].id == id)
            {
                return self.slots_[i].row;
            }
        }
        return self.end();
    }

    template <class Self>
    static auto& checked(Self& self, stream_id id)
    {
        const auto pos = self.find(id);
        if (pos == self.end())
        {
            throw std::out_of_range("unknown HTTP/3 stream");
        }
        return pos->second;
    }

    template <class... Args>
    iterator insert(iterator pos, stream_id id, Args&&... args)
    {
        return rows_.emplace(
            pos,
            std::piecewise_construct,
            std::forward_as_tuple(id),
            std::forward_as_tuple(std::forward<Args>(args)...)
        );
    }

    std::size_t position(stream_id id) const noexcept
    {
        const auto n = slots_.size();
        if (n == first_ || id > slots_.back().id)
        {
            return n;
        }
        // Gaps, control streams and out-of-order arrivals can invalidate the
        // stride. Only trust an exact ID match, including its two type bits.
        const auto delta = (static_cast<std::uint64_t>(slots_.back().id) - static_cast<std::uint64_t>(id)) / 4;
        if (delta < n - first_)
        {
            const auto i = n - 1 - static_cast<std::size_t>(delta);
            if (slots_[i].id == id)
            {
                return i;
            }
        }
        const auto it = std::lower_bound(
            slots_.begin() + static_cast<std::ptrdiff_t>(first_),
            slots_.end(),
            id,
            [](const slot& item, stream_id value) { return item.id < value; }
        );
        return static_cast<std::size_t>(it - slots_.begin());
    }
};
} // namespace pace::http3
