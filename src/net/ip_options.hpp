#pragma once

#include "net/socket_address.hpp"
#include "net/socket_ops.hpp"

namespace pace::net
{
template <typename T>
void set_native_option(native_socket_type fd, int level, int name, T value, const char* label)
{
    if (::setsockopt(fd, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) != 0)
    {
        throw_socket_error(label);
    }
}

[[noreturn]] inline void unsupported_option(const char* name)
{
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), name);
}

struct ipv4_fragment_option
{
    int name;
    int value;
    const char* label;
};

inline ipv4_fragment_option ipv4_fragmentation(bool enabled)
{
#if defined(IP_MTU_DISCOVER) && (defined(IP_PMTUDISC_DO) || defined(_WIN32))
    return {IP_MTU_DISCOVER, enabled ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT, "IP_MTU_DISCOVER"};
#elif defined(IP_DONTFRAG)
    return {IP_DONTFRAG, int(enabled), "IP_DONTFRAG"};
#elif defined(IP_DONTFRAGMENT)
    return {IP_DONTFRAGMENT, int(enabled), "IP_DONTFRAGMENT"};
#else
    (void)enabled;
    unsupported_option("IPv4 DF");
#endif
}

inline void set_dont_fragment(native_socket_type fd, address_family family, bool enabled)
{
    if (family == address_family::ipv4)
    {
        const auto option = ipv4_fragmentation(enabled);
        set_native_option(fd, IPPROTO_IP, option.name, option.value, option.label);
        return;
    }
    const int df = enabled ? 1 : 0;
#if defined(IPV6_MTU_DISCOVER) && defined(IPV6_PMTUDISC_DO)
    set_native_option(
        fd,
        IPPROTO_IPV6,
        IPV6_MTU_DISCOVER,
        df ? IPV6_PMTUDISC_DO : IPV6_PMTUDISC_DONT,
        "IPV6_MTU_DISCOVER"
    );
#elif defined(_WIN32) && defined(IPV6_MTU_DISCOVER)
    set_native_option(fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, df ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT, "IPV6_MTU_DISCOVER");
#elif defined(IPV6_DONTFRAG)
    set_native_option(fd, IPPROTO_IPV6, IPV6_DONTFRAG, df, "IPV6_DONTFRAG");
    // BSD kernels can accept this datagram option on TCP but leave it disabled.
    int applied = 0;
    socket_length size = sizeof(applied);
    if (::getsockopt(fd, IPPROTO_IPV6, IPV6_DONTFRAG, reinterpret_cast<char*>(&applied), &size) != 0)
    {
        throw_socket_error("getsockopt(IPV6_DONTFRAG)");
    }
    if (df && !applied)
    {
        unsupported_option("IPv6 DF");
    }
#else
    unsupported_option("IPv6 DF");
#endif
}
} // namespace pace::net
