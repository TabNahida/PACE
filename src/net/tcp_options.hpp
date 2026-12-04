#pragma once

#include <pace/net/socket_options.hpp>
#include "net/ip_options.hpp"

#include <limits>
#include <stdexcept>
#include <string>

#if !defined(_WIN32)
#include <net/if.h>
#include <netinet/tcp.h>
#endif

namespace pace::net
{
inline void enable_listener_fast_open(native_socket_type fd, int backlog)
{
#if defined(TCP_FASTOPEN)
    // Linux takes a queue length. BSD and Winsock take a boolean.
#if !defined(__linux__)
    (void)backlog;
    constexpr int value = 1;
#else
    const int value = backlog;
#endif
    set_native_option(fd, IPPROTO_TCP, TCP_FASTOPEN, value, "listener TCP_FASTOPEN");
#else
    (void)fd;
    (void)backlog;
    unsupported_option("listener Fast Open");
#endif
}

inline void enable_client_fast_open(native_socket_type fd)
{
#if defined(TCP_FASTOPEN_CONNECT)
    set_native_option(fd, IPPROTO_TCP, TCP_FASTOPEN_CONNECT, 1, "TCP_FASTOPEN_CONNECT");
#elif defined(__APPLE__)
    // The client uses connectx. Darwin's TCP_FASTOPEN socket option is listener-only.
    (void)fd;
#elif defined(TCP_FASTOPEN)
    set_native_option(fd, IPPROTO_TCP, TCP_FASTOPEN, 1, "client TCP_FASTOPEN");
#else
    (void)fd;
    unsupported_option("client Fast Open");
#endif
}

// Positive whole units for the native option; std::invalid_argument otherwise.
template <class Duration>
int native_duration(Duration value, const char* name)
{
    if (value.count() <= 0 || value.count() > std::numeric_limits<int>::max())
    {
        throw std::invalid_argument(std::string(name) + " must be positive");
    }
    return static_cast<int>(value.count());
}

// Options both TCP and UDP sockets accept. Transparent binds differ by protocol and are applied by the caller.
inline void apply_ip_options(native_socket_type fd, address_family family, const socket_options& opts)
{
    if (opts.interface_index)
    {
        bind_interface(fd, family, *opts.interface_index);
    }
    if (opts.mark)
    {
#if defined(SO_MARK)
        set_native_option(fd, SOL_SOCKET, SO_MARK, *opts.mark, "SO_MARK");
#elif defined(SO_USER_COOKIE)
        set_native_option(fd, SOL_SOCKET, SO_USER_COOKIE, *opts.mark, "SO_USER_COOKIE");
#else
        unsupported_option("socket mark");
#endif
    }
    if (opts.routing_table)
    {
#if defined(SO_SETFIB)
        set_native_option(fd, SOL_SOCKET, SO_SETFIB, *opts.routing_table, "SO_SETFIB");
#else
        unsupported_option("routing_table");
#endif
    }
}

inline void reject_tcp_only_options(const socket_options& opts)
{
    if (opts.keepalive || opts.keepalive_idle || opts.keepalive_interval || opts.keepalive_count || opts.user_timeout
        || opts.fast_open)
    {
        throw std::invalid_argument("keepalive, user_timeout and fast_open are TCP socket options");
    }
}

inline void apply_tcp_options(native_socket_type fd, address_family family, const socket_options& opts)
{
    if (opts.keepalive_count && *opts.keepalive_count <= 0)
    {
        throw std::invalid_argument("keepalive_count must be positive");
    }
    const auto idle = opts.keepalive_idle ? native_duration(*opts.keepalive_idle, "keepalive_idle") : 0;
    const auto interval = opts.keepalive_interval ? native_duration(*opts.keepalive_interval, "keepalive_interval") : 0;
    const auto user_timeout = opts.user_timeout ? native_duration(*opts.user_timeout, "user_timeout") : 0;
    apply_ip_options(fd, family, opts);
    if (opts.keepalive)
    {
        set_native_option(fd, SOL_SOCKET, SO_KEEPALIVE, static_cast<int>(*opts.keepalive), "SO_KEEPALIVE");
    }
    if (opts.keepalive_idle)
    {
#if defined(TCP_KEEPIDLE)
        set_native_option(fd, IPPROTO_TCP, TCP_KEEPIDLE, idle, "TCP_KEEPIDLE");
#elif defined(__APPLE__) && defined(TCP_KEEPALIVE)
        set_native_option(fd, IPPROTO_TCP, TCP_KEEPALIVE, idle, "TCP_KEEPALIVE");
#else
        (void)idle;
        unsupported_option("keepalive_idle");
#endif
    }
    if (opts.keepalive_interval)
    {
#if defined(TCP_KEEPINTVL)
        set_native_option(fd, IPPROTO_TCP, TCP_KEEPINTVL, interval, "TCP_KEEPINTVL");
#else
        (void)interval;
        unsupported_option("keepalive_interval");
#endif
    }
    if (opts.keepalive_count)
    {
#if defined(TCP_KEEPCNT)
        set_native_option(fd, IPPROTO_TCP, TCP_KEEPCNT, *opts.keepalive_count, "TCP_KEEPCNT");
#else
        unsupported_option("keepalive_count");
#endif
    }
    if (opts.user_timeout)
    {
#if defined(TCP_USER_TIMEOUT)
        set_native_option(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, static_cast<unsigned>(user_timeout), "TCP_USER_TIMEOUT");
#else
        (void)user_timeout;
        unsupported_option("TCP_USER_TIMEOUT");
#endif
    }
    if (opts.dont_fragment)
    {
        set_dont_fragment(fd, family, *opts.dont_fragment);
    }
    if (opts.transparent)
    {
#if defined(IP_TRANSPARENT) && defined(IPV6_TRANSPARENT)
        if (family == address_family::ipv4)
        {
            set_native_option(fd, IPPROTO_IP, IP_TRANSPARENT, 1, "IP_TRANSPARENT");
        }
        else
        {
            set_native_option(fd, IPPROTO_IPV6, IPV6_TRANSPARENT, 1, "IPV6_TRANSPARENT");
        }
#else
        unsupported_option("transparent bind");
#endif
    }
}
} // namespace pace::net
