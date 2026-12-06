#pragma once

#include <pace/net/udp.hpp>

#if defined(__linux__)
namespace pace::udp
{
inline constexpr std::size_t native_batch_size = 8;
inline constexpr std::size_t max_gso_segments = 64;

enum class batch_mode
{
    single,
    mmsg,
    offload
};

struct batch_input
{
    std::span<std::byte> storage;
    datagram received{};
    packet_info info{};
};

struct batch_output
{
    std::span<const std::byte> bytes;
    const endpoint* peer;
    const packet_info* source;
    bool ect0;
    bool segmentable{};
};

struct batch_access
{
    static batch_mode mode();
    static bool enable_ring_receives(socket& port);
    static bool enable_gro(socket& port);
    static task<void> wait_readable(socket& port);
    static std::size_t try_receive(socket& port, std::span<batch_input> slots);
    static std::size_t segment_count(std::span<const batch_output> packets);
    static std::size_t try_send(socket& port, std::span<const batch_output> packets, bool gso);
};
} // namespace pace::udp
#endif
