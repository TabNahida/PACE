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
#if defined(__linux__)
    poll_read,
#endif
    accept,
    connect,
};

struct socket_io_result
{
    native_socket_type value = 0;
    bool supported = true;
    detail::error_slot error{};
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
    bool pending = false;
    bool closing = false;
    bool zero_copy = false;
    bool multishot_accept = false;
    bool multishot_receive = false;
    bool has_first_result = false;
    bool cancel_submitted = false;
    int first_result = 0;
    socket_io_result result{.supported = false};
    std::coroutine_handle<> continuation{};
    io_context::cancellation_handle registration{};
    detail::error_slot cancelled_with{};
    std::uint64_t native_id = 0;
    socket_io** cancel_link = nullptr;
    socket_io* next_cancel = nullptr;
    // The link to this operation is either a bucket head or a predecessor's
    // next. Completion unlinks both pointers before the ready batch reuses next.
    socket_io** descriptor_link = nullptr;
    socket_io* next = nullptr;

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
    // Use only behind a cancellation watch that closes the owned socket.
    struct watched_read : io_context::readiness_operation
    {
        watched_read(io_context& io, native_socket_type descriptor) noexcept
            : readiness_operation(io, descriptor, false, {}, {}, false, true)
        {
        }

        bool await_suspend(std::coroutine_handle<> waiting)
        {
            return context.arm(*this, waiting);
        }

        detail::error_slot await_resume() const noexcept
        {
            return result();
        }
    };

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

    // Let already-dispatched continuations finish before a protocol writer
    // builds its batch. A full or sealed tail falls back to immediate output.
    static bool can_defer(const io_context& io) noexcept;
    static bool defer(io_context& io, std::coroutine_handle<> continuation) noexcept;

    struct after_ready : io_context::yield_awaiter
    {
        template <class P>
        bool await_suspend(std::coroutine_handle<P> handle) noexcept
        {
            token = handle.promise().cancellation;
            return defer(context, handle);
        }
    };

    // Interrupt the parked reader of an owned protocol driver on its context
    // thread. The socket stays live and the driver will read it again.
    static void interrupt_reader(io_context& io, native_socket_type fd) noexcept;
};
} // namespace pace
