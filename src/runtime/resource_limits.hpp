#pragma once

#include <pace/runtime/resource_profile.hpp>

#include <cstddef>
#include <stdexcept>

namespace pace::detail
{
struct resource_limits
{
    std::size_t frame_cache_bytes = std::size_t{128} * 1024;
    std::size_t quic_receive_slots = 8;
    bool compact_udp_payloads = false;
    bool share_http2_read_buffer = false;
    bool wake_only_when_waiting = false;
    bool cancel_idle_http_timers = false;
};

[[nodiscard]] constexpr resource_limits limits_for(resource_profile profile)
{
    switch (profile)
    {
        case resource_profile::throughput:
            return {};
        case resource_profile::low_memory:
            return {
                .frame_cache_bytes = std::size_t{32} * 1024,
                .quic_receive_slots = 2,
                .compact_udp_payloads = true,
                .share_http2_read_buffer = true,
            };
        case resource_profile::low_power:
            return {.wake_only_when_waiting = true, .cancel_idle_http_timers = true};
    }
    throw std::invalid_argument("unknown PACE resource profile");
}

// Internal counters for tests and benchmarks. No allocation is needed to sample them.
[[nodiscard]] std::size_t retained_frame_bytes() noexcept;
} // namespace pace::detail
