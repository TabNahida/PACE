#pragma once

#include <pace/net/udp.hpp>

#if defined(__linux__)
#include "net/udp_message.hpp"

#include <algorithm>

namespace pace::udp
{
inline constexpr std::size_t native_batch_size = 8;
inline constexpr std::size_t max_gso_segments = 64;
inline constexpr std::size_t max_gso_payload = 65507;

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

// One sendmmsg can carry several independent UDP_SEGMENT messages. Keep the
// segment limit per message and the scatter limit per call. A run of adjacent
// slices from a send slab costs one iovec, not one per QUIC datagram.
// append() initializes every iovec used. Leave unused scatter slots untouched.
// NOLINTBEGIN(cppcoreguidelines-pro-type-member-init)
class send_batch
{
public:
    send_batch() noexcept = default;
    // NOLINTEND(cppcoreguidelines-pro-type-member-init)
    ~send_batch() = default;
    send_batch(const send_batch&) = delete;
    send_batch& operator=(const send_batch&) = delete;
    send_batch(send_batch&&) = delete;
    send_batch& operator=(send_batch&&) = delete;

    [[nodiscard]] bool append(const batch_output& packet, bool gso = true) noexcept;

    // Extend the last GSO message with full-size slices. The caller verifies
    // the same peer, source, mark and allocation at every proposed address.
    template <typename Next>
    void extend_contiguous(std::size_t limit, Next next) noexcept
    {
        if (!tail_ || short_tail_)
        {
            return;
        }
        auto& group = messages_[messages_used_ - 1];
        const auto size = group.first.bytes.size();
        if (!group.first.segmentable || !size)
        {
            return;
        }
        const auto capacity = std::min(max_gso_segments, max_gso_payload / size);
        const auto stop = std::min(limit, group.start + capacity);
        const auto* end = tail_;
        auto count = count_;
        while (count < stop && next(count, end, size))
        {
            end += size;
            ++count;
        }
        if (count != count_)
        {
            vectors_[vectors_used_ - 1].iov_len += size * (count - count_);
            tail_ = end;
            group.end = count;
            count_ = count;
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return count_;
    }

    [[nodiscard]] bool segmented() const noexcept
    {
        return count_ != messages_used_;
    }

private:
    friend struct batch_access;

    struct message
    {
        batch_output first;
        std::size_t start{};
        std::size_t end{};
        std::size_t vector{};
    };

    std::array<message, native_batch_size> messages_;
    // Every submitted element is set by append().
    std::array<iovec, max_gso_segments> vectors_;
    std::size_t messages_used_{};
    std::size_t vectors_used_{};
    std::size_t count_{};
    const void* storage_{};
    const std::byte* tail_{};
    bool short_tail_{};
    std::byte empty_{};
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
    static std::size_t try_send(socket& port, send_batch& batch);
    static std::size_t try_send(socket& port, std::span<const batch_output> packets, bool gso);
};
} // namespace pace::udp
#endif
