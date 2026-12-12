#pragma once

#include <pace/runtime/requirements.hpp>

#include <string_view>

namespace pace
{
/// Resource policy for a context and its sockets. Selected once, independently of the I/O backend.
enum class resource_profile
{
    throughput, ///< The default cache and batch sizes.
    low_memory, ///< Smaller caches and receive batches, compact UDP replies and shared HTTP/2 scratch space.
    low_power,  ///< Avoid redundant inbox notifications and idle HTTP/1 write checks.
    balanced,   ///< Keep the throughput frame cache while reducing per-connection and per-port retention.
};

/// The default compiled into the linked PACE runtime.
[[nodiscard]] resource_profile default_resource_profile() noexcept;

/// The Xmake spelling of a resource profile.
[[nodiscard]] constexpr std::string_view to_string(resource_profile profile) noexcept
{
    switch (profile)
    {
        case resource_profile::throughput:
            return "throughput";
        case resource_profile::low_memory:
            return "low-memory";
        case resource_profile::low_power:
            return "low-power";
        case resource_profile::balanced:
            return "balanced";
    }
    return "unknown";
}
} // namespace pace
