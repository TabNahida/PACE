#pragma once

#include <pace/net/tcp.hpp>
#if defined(__linux__)
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "runtime/socket_io.hpp"
#endif

namespace pace::tcp
{
// Borrow both spans until the single, exclusive write operation completes.
struct gather_write
{
#if defined(__linux__)
    // Post one small, contiguous send from the protocol writer's own frame.
    // Release the exclusive writer before retrying an unaccepted suffix.
    struct single_send
    {
        stream& socket;
        net::pending_operation guard;

        explicit single_send(stream& target)
            : socket(target)
            , guard(target.writing_, "another TCP write is pending")
        {
            if (auto error = net::socket_state(*socket.context_, socket.fd_))
            {
                throw std::system_error(error.code(), "TCP write_all");
            }
        }

        socket_io post(std::span<const std::byte> bytes) const
        {
            return {
                .context = *socket.context_,
                .fd = socket.fd_,
                .opcode = socket_opcode::send,
                .data = const_cast<std::byte*>(bytes.data()),
                .size = static_cast<unsigned>(bytes.size()),
                .flags = MSG_NOSIGNAL,
                .allow_zero_copy = !socket.adopted_
            };
        }

        std::size_t sent(const socket_io_result& result) const
        {
            if (!socket.is_open())
            {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled), "TCP write_all");
            }
            if (!result.supported || net::would_block(result.error.value()) || net::interrupted(result.error.value()))
            {
                return 0;
            }
            if (result.error)
            {
                throw std::system_error(result.error.code(), "send");
            }
            if (result.value <= 0)
            {
                throw std::system_error(std::make_error_code(std::errc::broken_pipe), "TCP write_all");
            }
            return static_cast<std::size_t>(result.value);
        }
    };
#endif
#ifndef _WIN32
    // Optional counter is borrowed with the spans. Count successful partial
    // completions even if a later write fails or the operation is cancelled.
    static task<void> send(
        stream& socket,
        std::span<const std::byte> first,
        std::span<const std::byte> second,
        std::size_t* progress = nullptr
    );
#endif
};
} // namespace pace::tcp
