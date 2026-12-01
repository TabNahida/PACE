#pragma once
#ifdef PACE_QUIC_NATIVE
#include <pace/crypto/provider.hpp>

#include <chrono>
#include <map>
#include <optional>
#include <utility>

namespace pace::quic::testing
{
// Each send supplies its simulated transit time. A missing delay drops the datagram.
// Equal arrival times preserve send order. No wall-clock sleeps or sockets are involved.
class simulator
{
public:
    using time = std::chrono::microseconds;

    void send(time now, crypto::buffer packet, std::optional<time> delay)
    {
        if (delay)
        {
            packets_.emplace(now + *delay, std::move(packet));
        }
    }

    std::optional<crypto::buffer> receive(time now)
    {
        if (packets_.empty() || packets_.begin()->first > now)
        {
            return {};
        }
        auto node = packets_.extract(packets_.begin());
        return std::move(node.mapped());
    }

private:
    std::multimap<time, crypto::buffer> packets_;
};
} // namespace pace::quic::testing
#endif
