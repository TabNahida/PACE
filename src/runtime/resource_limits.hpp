#pragma once

#include <pace/runtime/resource_profile.hpp>

#include <cstddef>
#include <stdexcept>

namespace pace::detail
{
struct resource_limits
{
    std::size_t frame_cache_bytes;
    std::size_t quic_receive_slots;
    bool wake_only_when_waiting;
};

[[nodiscard]] constexpr resource_limits limits_for(resource_profile profile)
{
    switch (profile)
    {
        case resource_profile::throughput:
            return {std::size_t{128} * 1024, 8, false};
        case resource_profile::low_memory:
            return {std::size_t{32} * 1024, 2, false};
        case resource_profile::low_power:
            return {std::size_t{128} * 1024, 8, true};
    }
    throw std::invalid_argument("unknown PACE resource profile");
}

// Internal counters for tests and benchmarks. No allocation is needed to sample them.
[[nodiscard]] std::size_t retained_frame_bytes() noexcept;
} // namespace pace::detail
