#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace pace
{
/// Native socket options for TCP listeners, outbound TCP connections and UDP sockets. Unset fields keep the OS
/// defaults. The keepalive fields, user_timeout and fast_open apply to TCP only; setting one for a UDP socket throws
/// std::invalid_argument. A non-positive duration or count throws std::invalid_argument. An option the platform
/// lacks throws std::system_error(operation_not_supported); kernel and permission errors propagate.
struct socket_options
{
    /// Interface index (zero clears the binding). FreeBSD routing tables use routing_table instead.
    std::optional<unsigned> interface_index{};
    /// Linux SO_MARK or FreeBSD SO_USER_COOKIE.
    std::optional<std::uint32_t> mark{};
    /// FreeBSD SO_SETFIB.
    std::optional<unsigned> routing_table{};
    /// DF/PMTU discovery. Unset keeps the kernel's policy.
    std::optional<bool> dont_fragment{};
    /// Linux IP_TRANSPARENT / IPV6_TRANSPARENT for nonlocal binds. A UDP socket also receives original destinations.
    bool transparent = false;
    /// SO_KEEPALIVE. TCP only.
    std::optional<bool> keepalive{};
    /// Idle time before the first keepalive probe (TCP_KEEPIDLE, TCP_KEEPALIVE on Apple). TCP only.
    std::optional<std::chrono::seconds> keepalive_idle{};
    /// Time between keepalive probes (TCP_KEEPINTVL). TCP only.
    std::optional<std::chrono::seconds> keepalive_interval{};
    /// Unanswered probes before the connection drops (TCP_KEEPCNT). TCP only.
    std::optional<int> keepalive_count{};
    /// Linux TCP_USER_TIMEOUT. TCP only.
    std::optional<std::chrono::milliseconds> user_timeout{};
    /// Allow replayable TCP Fast Open data. TCP exchange supplies its request during connection setup. TCP only.
    bool fast_open = false;
};
} // namespace pace
