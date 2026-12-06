#pragma once

#include <pace/net/udp.hpp>

#if defined(__linux__)
#include "net/udp_message.hpp"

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

// The receive loop keeps its slots and their storage in place until the socket closes.
struct receive_batch
{
    explicit receive_batch(std::span<batch_input> inputs);
    ~receive_batch() = default;
    receive_batch(receive_batch&&) = delete;
    receive_batch& operator=(receive_batch&&) = delete;
    receive_batch(const receive_batch&) = delete;
    receive_batch& operator=(const receive_batch&) = delete;

    std::span<batch_input> slots;
    std::array<net::socket_address, native_batch_size> peers{};
    std::array<message_io::message_buffer, native_batch_size> messages{};
    std::array<mmsghdr, native_batch_size> headers{};
};

struct batch_output
{
    std::span<const std::byte> bytes;
    const endpoint* peer{};
    const packet_info* source{};
    bool ect0{};
    bool segmentable{};
    const void* storage{}; // Groups adjacent slices only when they share one allocation.
};

struct batch_access
{
    static batch_mode mode();
    static unsigned interface_mtu(const socket& port, const endpoint& peer, const packet_info* source);
    static bool enable_ring_receives(socket& port);
    static bool enable_gro(socket& port);
    static task<void> wait_readable(socket& port);
    static std::size_t try_receive(socket& port, receive_batch& batch, bool local_address = true);
    static std::size_t segment_count(std::span<const batch_output> packets);
    static std::size_t try_send(socket& port, std::span<const batch_output> packets, bool gso);
};
} // namespace pace::udp
#endif
