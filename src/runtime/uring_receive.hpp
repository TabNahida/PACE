#pragma once

#if defined(__linux__) && defined(PACE_HAS_IO_URING)
#include "runtime/socket_io.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#include <liburing.h>

namespace pace
{
// A bounded batch uses the kernel ring until the first notification, then cancels and drains.
// Unconsumed completions stay in order for the reader's next call.
class uring_receive
{
    static constexpr unsigned slots = 4;
    static constexpr unsigned max_datagram = 65536 + sizeof(io_uring_recvmsg_out) + sizeof(sockaddr_storage) + 256;

    struct chunk
    {
        unsigned index;
        unsigned size;
    };

    io_uring& owner_;
    const unsigned group_;
    const unsigned capacity_;
    std::unique_ptr<std::byte[]> storage_;
    io_uring_buf_ring* ring_ = nullptr;
    std::array<chunk, slots> ready_{};
    unsigned read_ = 0;
    unsigned write_ = 0;
    unsigned offset_ = 0;
    int terminal_error_ = 0;
    msghdr header_{};

    std::byte* buffer(unsigned index) noexcept
    {
        return storage_.get() + std::size_t{index} * capacity_;
    }

    void supply(unsigned index, unsigned offset) noexcept
    {
        io_uring_buf_ring_add(
            ring_,
            buffer(index),
            capacity_,
            static_cast<unsigned short>(index),
            slots - 1,
            static_cast<int>(offset)
        );
    }

    void recycle(unsigned index) noexcept
    {
        supply(index, 0);
        io_uring_buf_ring_advance(ring_, 1);
        ++read_;
        offset_ = 0;
    }

    socket_io_result message(socket_io& operation, const chunk& packet)
    {
        auto& target = *static_cast<msghdr*>(operation.data);
        auto* top = buffer(packet.index);
        auto* output = io_uring_recvmsg_validate(top, static_cast<int>(packet.size), &header_);
        if (!output)
        {
            return {.error = std::make_error_code(std::errc::io_error)};
        }
        const auto payload = io_uring_recvmsg_payload_length(output, static_cast<int>(packet.size), &header_);
        const auto count = std::min<std::size_t>(payload, target.msg_iov->iov_len);
        std::memcpy(target.msg_iov->iov_base, io_uring_recvmsg_payload(output, &header_), count);
        const auto name = std::min<socklen_t>(output->namelen, target.msg_namelen);
        std::memcpy(target.msg_name, io_uring_recvmsg_name(output), name);
        target.msg_namelen = name;
        const auto control = std::min<std::size_t>(output->controllen, target.msg_controllen);
        if (control)
        {
            std::memcpy(target.msg_control, top + sizeof(*output) + header_.msg_namelen, control);
        }
        target.msg_controllen = control;
        target.msg_flags = static_cast<int>(output->flags);
        if (count != output->payloadlen)
        {
            target.msg_flags |= MSG_TRUNC;
        }
        return {.value = static_cast<int>(count)};
    }

public:
    bool active = false;

    uring_receive(io_uring& owner, unsigned group, bool messages)
        : owner_(owner)
        , group_(group)
        , capacity_(messages ? max_datagram : 16384)
        , storage_(std::make_unique_for_overwrite<std::byte[]>(std::size_t{slots} * capacity_))
    {
        int error = 0;
        ring_ = io_uring_setup_buf_ring(&owner_, slots, static_cast<int>(group_), 0, &error);
        if (ring_)
        {
            for (unsigned i = 0; i < slots; ++i)
            {
                supply(i, i);
            }
            io_uring_buf_ring_advance(ring_, slots);
        }
    }

    uring_receive(const uring_receive&) = delete;
    uring_receive& operator=(const uring_receive&) = delete;

    ~uring_receive()
    {
        if (ring_)
        {
            io_uring_free_buf_ring(&owner_, ring_, slots, static_cast<int>(group_));
        }
    }

    void discard_inherited() noexcept
    {
        // Unregistering the group here would unregister it in the parent too.
        ring_ = nullptr;
    }

    explicit operator bool() const noexcept
    {
        return ring_ != nullptr;
    }

    unsigned group() const noexcept
    {
        return group_;
    }

    void prepare(io_uring_sqe& entry, const socket_io& operation)
    {
        if (operation.opcode == socket_opcode::receive_message)
        {
            const auto& message = *static_cast<const msghdr*>(operation.data);
            header_.msg_namelen = message.msg_namelen;
            header_.msg_controllen = message.msg_controllen;
            io_uring_prep_recvmsg_multishot(&entry, operation.fd, &header_, operation.flags);
        }
        else
        {
            io_uring_prep_recv_multishot(&entry, operation.fd, nullptr, 0, operation.flags);
        }
        entry.flags |= IOSQE_BUFFER_SELECT;
        entry.buf_group = static_cast<decltype(entry.buf_group)>(group_);
        active = true;
    }

    bool cached() const noexcept
    {
        return read_ != write_ || terminal_error_ != 0;
    }

    void save(int length, unsigned flags) noexcept
    {
        if (length >= 0 && (flags & IORING_CQE_F_BUFFER))
        {
            ready_[write_++ % slots] = {flags >> IORING_CQE_BUFFER_SHIFT, static_cast<unsigned>(length)};
        }
    }

    void remember_error(int error) noexcept
    {
        terminal_error_ = error;
    }

    socket_io_result next(socket_io& operation)
    {
        if (read_ == write_)
        {
            return {.error = {std::exchange(terminal_error_, 0), std::generic_category()}};
        }
        const auto& packet = ready_[read_ % slots];
        if (operation.opcode == socket_opcode::receive_message)
        {
            const auto result = message(operation, packet);
            recycle(packet.index);
            return result;
        }
        const auto count = std::min(operation.size, packet.size - offset_);
        std::memcpy(operation.data, buffer(packet.index) + offset_, count);
        offset_ += count;
        if (offset_ == packet.size)
        {
            recycle(packet.index);
        }
        return {.value = static_cast<int>(count)};
    }
};
} // namespace pace
#endif
