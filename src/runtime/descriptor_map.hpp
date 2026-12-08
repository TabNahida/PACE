#pragma once

// Internal: per-descriptor records of a reactor or poller.
#include <pace/runtime/platform.hpp>

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <vector>

namespace pace
{
// Maps a native descriptor to a value; Value{} means "no entry". POSIX hands out the lowest free descriptor number,
// so numbers stay dense and a direct index replaces a hash lookup (and its division) on every wait and event.
// Numbers from `direct_limit` on, including large Windows handle values, go to a hash map instead.
template <class Value>
class descriptor_map
{
public:
    static constexpr std::size_t direct_limit = std::size_t{1} << 20;

    // The entry for `fd`, or nullptr.
    [[nodiscard]] Value* find(native_socket_type fd) noexcept
    {
        const auto index = static_cast<std::size_t>(fd);
        if (index < direct_.size())
        {
            auto& value = direct_[index];
            return value == Value{} ? nullptr : &value;
        }
        if (overflow_.empty())
        {
            return nullptr;
        }
        const auto found = overflow_.find(fd);
        return found == overflow_.end() || found->second == Value{} ? nullptr : &found->second;
    }

    // The entry for `fd`, Value{} if it had none. Throws std::bad_alloc; the map is unchanged then.
    [[nodiscard]] Value& slot(native_socket_type fd)
    {
        const auto index = static_cast<std::size_t>(fd);
        if (index < direct_.size())
        {
            return direct_[index];
        }
        if (index < direct_limit)
        {
            direct_.resize(std::min(direct_limit, std::max({index + 1, direct_.size() * 2, std::size_t{64}})));
            return direct_[index];
        }
        return overflow_[fd];
    }

    // Removes the entry for `fd`, if any.
    void erase(native_socket_type fd) noexcept
    {
        const auto index = static_cast<std::size_t>(fd);
        if (index < direct_.size())
        {
            direct_[index] = Value{};
        }
        else if (!overflow_.empty())
        {
            overflow_.erase(fd);
        }
    }

    // Calls `visit(fd, value)` for every entry. `visit` must not add or remove entries.
    template <class Visit>
    void for_each(Visit visit)
    {
        for (std::size_t index = 0; index < direct_.size(); ++index)
        {
            if (!(direct_[index] == Value{}))
            {
                visit(static_cast<native_socket_type>(index), direct_[index]);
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
        std::fill(direct_.begin(), direct_.end(), Value{});
        overflow_.clear();
    }

private:
    std::vector<Value> direct_;
    std::unordered_map<native_socket_type, Value> overflow_;
};
} // namespace pace
