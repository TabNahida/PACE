#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace pace::http::detail
{
// Shared bodies often alternate across streams. Length is only a hint:
// callers still check every field and the compression state before reuse.
// Bound the cost of collisions without retaining bodies or growing the table.
template <class Head>
class shared_head_cache
{
public:
    template <class Compatible>
    Head& candidate(std::uint64_t length, Compatible compatible)
    {
        if (!slots_)
        {
            slots_ = std::make_unique<slots>();
        }
        auto& table = *slots_;
        const auto home = static_cast<std::size_t>(length % table.size());
        auto index = home;
        for (unsigned probe = 0; probe < 8; ++probe)
        {
            auto& entry = table[index];
            if (!entry)
            {
                entry = std::make_unique<Head>();
                return *entry;
            }
            if (compatible(*entry))
            {
                return *entry;
            }
            if (++index == table.size())
            {
                index = 0;
            }
        }
        return *table[home];
    }

private:
    // A prime number of slots spreads aligned body sizes.
    using slots = std::array<std::unique_ptr<Head>, 31>;
    std::unique_ptr<slots> slots_;
};
} // namespace pace::http::detail
