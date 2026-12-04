#pragma once
#include <pace/proxy/protocol.hpp>
#include <pace/runtime/io_context.hpp>

namespace pace::proxy
{
/// Own the reactor timer alongside the queue so an idle peer cannot retain an expired fragment.
struct fragment_queue
{
    socks5::wire::reassembler assembly{};
    io_context::timer_handle expiry;

    std::optional<datagram> push(io_context& io, const socks5::wire::udp_fragment& fragment)
    {
        auto now = socks5::wire::reassembler::clock::now();
        auto result = assembly.push(fragment, now);
        if ((fragment.sequence & 127U) == 1U && !result)
        {
            expiry = io.call_at(now + std::chrono::seconds(5), [this] { assembly.expire(); });
        }
        else if (result || fragment.sequence == 0)
        {
            expiry.cancel();
        }
        return result;
    }
};
} // namespace pace::proxy
