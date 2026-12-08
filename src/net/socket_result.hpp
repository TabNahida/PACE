#pragma once

#include <pace/runtime/io_context.hpp>

namespace pace::net
{
// Use the same poller registration and cancellation path as a public readiness wait. Only for sockets PACE closes
// itself: the wait is marked owned, so the reactor reuses the registration it recorded.
struct socket_wait : io_context::io_awaiter
{
    explicit socket_wait(io_context::io_awaiter&& wait) noexcept
        : io_awaiter(std::move(wait))
    {
        owned = true;
    }

    // Hides the base's throwing await_resume on purpose: co_await on a socket_wait yields the error instead.
    std::error_code await_resume() noexcept // NOLINT(bugprone-derived-method-shadowing-base-method)
    {
        return resume_error();
    }
};

inline std::error_code socket_state(const io_context& io, native_socket_type fd, bool require_owner = false)
{
    if (io.stopped())
    {
        return std::make_error_code(std::errc::operation_canceled);
    }
    if (fd == invalid_socket)
    {
        return std::make_error_code(std::errc::bad_file_descriptor);
    }
    auto* running = io_context::current();
    if ((require_owner || running) && running != &io)
    {
        throw std::logic_error("socket operation used from a different io_context");
    }
    return {};
}
} // namespace pace::net
