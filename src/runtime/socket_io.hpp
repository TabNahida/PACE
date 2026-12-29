#pragma once

#include <pace/runtime/io_context.hpp>
#include "runtime/active_context.hpp"

#if defined(_WIN32)
#include <mswsock.h>
#elif defined(__linux__)
#include <sys/socket.h>
#endif

namespace pace
{
enum class socket_opcode
{
    receive,
    send,
    receive_message,
    send_message,
    accept,
    connect
};

struct socket_io_result
{
    native_socket_type value = 0;
    detail::error_slot error{};
    bool supported = true;
};

// The awaiter and all native arguments remain in the coroutine frame through the terminal completion.
struct socket_io
{
    io_context& context;
    native_socket_type fd;
    socket_opcode opcode;
    void* data = nullptr;
    unsigned size = 0;
    int flags = 0;
#if defined(__linux__) || defined(_WIN32)
    sockaddr* address = nullptr;
#endif
#if defined(_WIN32)
    int address_size = 0;
    OVERLAPPED overlapped{};
    WSABUF buffer{};
    DWORD receive_flags = 0;
    int* received_address_size = nullptr;
    bool* truncated = nullptr;
    native_socket_type accepted = invalid_socket;
    alignas(sockaddr_storage) char accept_addresses[2 * (sizeof(sockaddr_storage) + 16)]{};
    LPFN_WSARECVMSG receive_message = nullptr;
    LPFN_WSASENDMSG send_message = nullptr;
#endif
    bool prefetch = false;
    bool allow_zero_copy = false;
    socket_io_result result{.supported = false};
    std::coroutine_handle<> continuation{};
    io_context::cancellation_handle registration{};
    detail::error_slot cancelled_with{};
    bool pending = false;
    bool closing = false;
    bool zero_copy = false;
    bool multishot_accept = false;
    bool multishot_receive = false;
    bool has_first_result = false;
    int first_result = 0;
    std::uint64_t native_id = 0;
    socket_io** cancel_link = nullptr;
    bool cancel_submitted = false;
    socket_io* next_cancel = nullptr;
    socket_io* next_ready = nullptr;
    // The reactor's list of the submitted operations on `fd`.
    socket_io* previous_on_descriptor = nullptr;
    socket_io* next_on_descriptor = nullptr;

    ~socket_io();

    bool await_ready() const noexcept
    {
        return false;
    }

    template <class Promise>
    bool await_suspend(std::coroutine_handle<Promise> waiting)
    {
        if constexpr (requires { waiting.promise().cancellation; })
        {
            const auto& token = waiting.promise().cancellation;
            if (token.can_be_cancelled())
            {
                if (auto error = token.error())
                {
                    result = {.error = error};
                    return false;
                }
                registration = context.on_cancel(token, [this](std::error_code error) { cancel(error); });
            }
        }
        return submit(waiting);
    }

    socket_io_result await_resume() noexcept
    {
        return std::exchange(result, {.supported = false});
    }

    bool submit(std::coroutine_handle<> waiting);
    void cancel(std::error_code error) noexcept;
    void complete(socket_io_result outcome) noexcept;
};

struct socket_completion_access
{
    // Whether socket operations on `io` go through its completion backend (io_uring or IOCP) from this thread.
    static bool enabled(const io_context& io, [[maybe_unused]] bool adopted) noexcept
    {
#if defined(_WIN32)
        // The caller can configure an adopted handle to suppress completion packets on immediate success.
        if (adopted)
        {
            return false;
        }
#endif
        return io.completion_io_ && active_context == &io;
    }

    static void close(io_context& io, native_socket_type fd) noexcept;

    // Interrupt the parked reader of an owned protocol driver on its context
    // thread. The socket stays live and the driver will read it again.
    static void interrupt_reader(io_context& io, native_socket_type fd) noexcept;
};
} // namespace pace
