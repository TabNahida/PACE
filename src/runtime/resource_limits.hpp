#pragma once

#include <pace/runtime/resource_profile.hpp>

#include <chrono>
#include <cstddef>
#include <stdexcept>

namespace pace::detail
{
struct resource_limits
{
    std::size_t frame_cache_bytes = std::size_t{128} * 1024;
    std::size_t quic_receive_slots = 8;
    std::size_t quic_sent_buffers = 64;
    std::size_t http3_idle_nodes = 16;
    std::size_t websocket_initial_bytes = 8192;
    std::size_t websocket_shrink_frames = 16;
    std::size_t dns_write_batch = 1;
    std::size_t dns_read_ahead_bytes = 0;
    std::size_t udp_compact_divisor = 0;
    bool reuse_udp_window = false;
    bool trim_websocket_buffers = false;
    bool bound_websocket_buffers = false;
    bool share_http2_read_buffer = false;
    bool trim_http2_buffers = false;
    bool release_tls_input = false;
    bool wake_only_when_waiting = false;
    bool cancel_idle_http_timers = false;
    std::chrono::milliseconds cache_interval{2000};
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
                .quic_sent_buffers = 8,
                .http3_idle_nodes = 2,
                .websocket_initial_bytes = 2048,
                .websocket_shrink_frames = 1,
                .udp_compact_divisor = 4,
                .reuse_udp_window = true,
                .trim_websocket_buffers = true,
                .bound_websocket_buffers = true,
                .share_http2_read_buffer = true,
                .trim_http2_buffers = true,
                .release_tls_input = true,
                .cache_interval = std::chrono::milliseconds{500},
            };
        case resource_profile::low_cpu:
            return {
                .dns_write_batch = 8,
                .dns_read_ahead_bytes = 4096,
                .reuse_udp_window = true,
                .wake_only_when_waiting = true,
                .cancel_idle_http_timers = true,
                .cache_interval = std::chrono::milliseconds{4000},
            };
        case resource_profile::balanced:
            // Keep frequently reused task frames and compact only disproportionately small datagrams.
            return {
                .quic_receive_slots = 4,
                .quic_sent_buffers = 32,
                .http3_idle_nodes = 8,
                .websocket_initial_bytes = 4096,
                .websocket_shrink_frames = 4,
                .dns_write_batch = 4,
                .udp_compact_divisor = 16,
                .trim_websocket_buffers = true,
                .share_http2_read_buffer = true,
                .release_tls_input = true,
                .cache_interval = std::chrono::milliseconds{1000},
            };
    }
    throw std::invalid_argument("unknown PACE resource profile");
}

// Internal counters for tests and benchmarks. No allocation is needed to sample them.
[[nodiscard]] std::size_t retained_frame_bytes() noexcept;
} // namespace pace::detail
