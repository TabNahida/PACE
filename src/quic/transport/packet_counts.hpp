#pragma once
#include <cstdint>

namespace pace::quic::native
{
struct packet_counts
{
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};

    bool operator==(const packet_counts&) const = default;

    packet_counts& operator+=(const packet_counts& other)
    {
        packets_sent += other.packets_sent;
        packets_received += other.packets_received;
        packets_lost += other.packets_lost;
        bytes_sent += other.bytes_sent;
        bytes_received += other.bytes_received;
        return *this;
    }
};
} // namespace pace::quic::native
