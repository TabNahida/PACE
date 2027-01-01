#pragma once
#include "runtime/poller.hpp"

namespace pace
{
struct poller_backend
{
    virtual ~poller_backend() = default;
    virtual void update(native_socket_type, bool, bool, std::uint64_t) = 0;
    virtual void remove(native_socket_type) noexcept = 0;

    // The reactor's entry points. A backend that keeps its own record of registrations ignores the hint.
    virtual void update_known(
        native_socket_type fd,
        bool readable,
        bool writable,
        std::uint64_t token,
        poll_registration
    )
    {
        update(fd, readable, writable, token);
    }

    virtual void remove_known(native_socket_type fd, poll_registration) noexcept
    {
        remove(fd);
    }

    virtual void forget(native_socket_type fd) noexcept
    {
        remove(fd);
    }

    virtual std::size_t wait(std::span<poll_event>, poll_timeout) = 0;
    virtual void wake() noexcept = 0;

    virtual void check_process() const
    {
    }

    virtual void start_drain() noexcept
    {
    }

    virtual bool completion_io() const noexcept
    {
        return false;
    }

    virtual bool submit(socket_io&)
    {
        return false;
    }

    virtual void cancel(socket_io&) noexcept
    {
    }

    virtual bool persistent() const noexcept = 0;
    virtual io_backend backend() const noexcept = 0;
};

std::unique_ptr<poller_backend> make_native_poller(bool persistent);
std::unique_ptr<poller_backend> make_uring_poller();
std::unique_ptr<poller_backend> make_iocp_poller();
} // namespace pace
