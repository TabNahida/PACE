#pragma once

// Internal: per-descriptor records of a reactor or poller.
#include <pace/runtime/platform.hpp>

#include <array>
#include <bitset>
#include <cstddef>
#include <memory>
#include <unordered_map>
#include <vector>

namespace pace
{
// Maps a native descriptor to a value; Value{} means "no entry". POSIX hands out the lowest free descriptor number,
// so numbers stay dense and a direct index replaces a hash lookup (and its division) on every wait and event.
//
// Descriptor numbers are shared by every context of the process, so one context may see only a sparse subset of a
// large range. The direct part is therefore paged: pages of `page_size` entries are allocated on demand, freed when
// their last entry goes, and limited to about `page_budget` allocated entries per live entry. A descriptor whose new
// page would exceed that budget, or whose number is at least `direct_limit` (including large Windows handle values),
// goes to a hash map instead. Memory stays proportional to the live entries, plus one empty page kept for reuse.
template <class Value>
class descriptor_map
{
public:
    static constexpr std::size_t page_bits = 8;
    static constexpr std::size_t page_size = std::size_t{1} << page_bits;
    static constexpr std::size_t direct_limit = std::size_t{1} << 20;
    // Allocated direct entries per live entry, beyond one page.
    static constexpr std::size_t page_budget = 4;

    // The entry for `fd`, or nullptr.
    [[nodiscard]] Value* find(native_socket_type fd) noexcept
    {
        const auto index = static_cast<std::size_t>(fd);
        if (const auto number = index >> page_bits; number < directory_.size())
        {
            if (auto* const page = directory_[number].get())
            {
                auto& value = page->values[index & (page_size - 1)];
                if (!(value == Value{}))
                {
                    return &value;
                }
            }
        }
        if (overflow_.empty())
        {
            return nullptr;
        }
        const auto found = overflow_.find(fd);
        return found == overflow_.end() || found->second == Value{} ? nullptr : &found->second;
    }

    // The entry for `fd`, Value{} if it had none; the caller fills it, or erases it again. Throws std::bad_alloc;
    // the map is unchanged then.
    [[nodiscard]] Value& slot(native_socket_type fd)
    {
        const auto index = static_cast<std::size_t>(fd);
        const auto number = index >> page_bits;
        const auto offset = index & (page_size - 1);
        page* existing = number < directory_.size() ? directory_[number].get() : nullptr;
        if (existing && existing->claimed[offset])
        {
            return existing->values[offset];
        }
        if (!overflow_.empty())
        {
            if (const auto found = overflow_.find(fd); found != overflow_.end())
            {
                return found->second;
            }
        }
        if (index < direct_limit && (existing || (pages_ + 1) * page_size <= page_budget * (live_ + 1) + page_size))
        {
            if (!existing)
            {
                if (number >= directory_.size())
                {
                    directory_.resize(number + 1);
                }
                directory_[number] = spare_ ? std::move(spare_) : std::make_unique<page>();
                existing = directory_[number].get();
                ++pages_;
            }
            existing->claimed.set(offset);
            ++existing->used;
            ++live_;
            return existing->values[offset];
        }
        auto& value = overflow_[fd];
        ++live_;
        return value;
    }

    // Removes the entry for `fd`, if any, and frees its page once the page holds no entry.
    void erase(native_socket_type fd) noexcept
    {
        const auto index = static_cast<std::size_t>(fd);
        const auto offset = index & (page_size - 1);
        if (const auto number = index >> page_bits; number < directory_.size())
        {
            if (auto* const page = directory_[number].get(); page && page->claimed[offset])
            {
                page->values[offset] = Value{};
                page->claimed.reset(offset);
                --live_;
                if (--page->used == 0)
                {
                    // Keep one empty page, so that a descriptor that closes and another that opens do not allocate.
                    if (spare_)
                    {
                        directory_[number].reset();
                    }
                    else
                    {
                        spare_ = std::move(directory_[number]);
                    }
                    --pages_;
                }
                return;
            }
        }
        if (!overflow_.empty() && overflow_.erase(fd))
        {
            --live_;
        }
    }

    // Calls `visit(fd, value)` for every entry. `visit` must not add or remove entries.
    template <class Visit>
    void for_each(Visit visit)
    {
        for (std::size_t number = 0; number < directory_.size(); ++number)
        {
            if (auto* const page = directory_[number].get())
            {
                for (std::size_t offset = 0; offset < page_size; ++offset)
                {
                    if (!(page->values[offset] == Value{}))
                    {
                        visit(static_cast<native_socket_type>((number << page_bits) | offset), page->values[offset]);
                    }
                }
            }
        }
        for (auto& [fd, value] : overflow_)
        {
            if (!(value == Value{}))
            {
                visit(fd, value);
            }
        }
    }

    void clear() noexcept
    {
        spare_.reset();
        directory_.clear();
        overflow_.clear();
        pages_ = 0;
        live_ = 0;
    }

    // Entries held (filled or not yet filled), the pages allocated, and the entries in the hash map.
    [[nodiscard]] std::size_t size() const noexcept
    {
        return live_;
    }

    [[nodiscard]] std::size_t pages() const noexcept
    {
        return pages_;
    }

    [[nodiscard]] std::size_t overflow_size() const noexcept
    {
        return overflow_.size();
    }

private:
    struct page
    {
        std::array<Value, page_size> values{};
        std::bitset<page_size> claimed;
        std::size_t used = 0;
    };

    std::vector<std::unique_ptr<page>> directory_;
    std::unique_ptr<page> spare_;
    std::unordered_map<native_socket_type, Value> overflow_;
    std::size_t pages_ = 0;
    std::size_t live_ = 0;
};
} // namespace pace
