#pragma once

#include <pace/runtime/io_context.hpp>
#include "runtime/active_context.hpp"
#include "runtime/inline.hpp"

namespace pace::net
{
// Use the same poller registration and cancellation path as a public readiness wait. Only for sockets PACE closes
// itself: the wait is marked owned, so the reactor reuses the registration it recorded.
struct socket_wait : io_context::io_awaiter
{
    socket_wait(io_context& context, native_socket_type fd, bool writable) noexcept
        : io_awaiter{context, fd, writable, {}, {}, false, true}
    {
    }

    explicit socket_wait(io_context::io_awaiter&& wait) noexcept
        : io_awaiter(std::move(wait))
    {
        owned = true;
    }

    // Hides the base's throwing await_resume on purpose: co_await on a socket_wait yields the error instead.
    detail::error_slot await_resume() noexcept // NOLINT(bugprone-derived-method-shadowing-base-method)
    {
        return resume_error();
    }
};

// Kept out of line so that socket_state stays small enough to inline.
[[noreturn]] void throw_foreign_context();

// Whether `fd` on `io` can be used now: the context runs, the descriptor exists, and the caller is on the context's
// thread (or, unless `require_owner`, on no context's thread). Throws std::logic_error from another context. The
// error is empty when usable; creating it then costs no error-category lookup.
PACE_ALWAYS_INLINE detail::error_slot socket_state(
    const io_context& io,
    native_socket_type fd,
    bool require_owner = false
)
{
    if (io.stopped())
    {
        return std::make_error_code(std::errc::operation_canceled);
    }
    if (fd == invalid_socket)
    {
        return std::make_error_code(std::errc::bad_file_descriptor);
    }
    auto* const running = active_context;
    if ((require_owner || running) && running != &io)
    {
        throw_foreign_context();
    }
    return {};
}
} // namespace pace::net
