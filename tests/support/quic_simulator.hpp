#pragma once
// A deterministic datagram network for QUIC transport tests.
#include <chrono>
#include <cstddef>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace pace::test
{
// Each send supplies its simulated transit time. A missing delay drops the datagram.
// Equal arrival times preserve send order. No wall-clock sleeps or sockets are involved.
class simulator
{
public:
    using time = std::chrono::microseconds;

    void send(time now, std::vector<std::byte> packet, std::optional<time> delay)
    {
        if (delay)
        {
            packets_.emplace(now + *delay, std::move(packet));
        }
    }

    std::optional<std::vector<std::byte>> receive(time now)
    {
        if (packets_.empty() || packets_.begin()->first > now)
        {
            return {};
        }
        auto node = packets_.extract(packets_.begin());
        return std::move(node.mapped());
    }

private:
    std::multimap<time, std::vector<std::byte>> packets_;
};
} // namespace pace::test
