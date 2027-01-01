#pragma once

#include <pace/runtime/io_backend.hpp>
#include <pace/runtime/platform.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>

namespace pace
{
struct socket_io;

// Millisecond backends need a ceiling. Keep the part introduced by
// rounding so timespec backends can still wait for the actual deadline.
struct poll_timeout
{
    int milliseconds = -1;
    int rounding_ns = 0;

    static constexpr poll_timeout after(std::chrono::steady_clock::duration remaining) noexcept
    {
        if (remaining <= std::chrono::steady_clock::duration::zero())
        {
            return {0};
        }
        constexpr int limit = std::numeric_limits<int>::max();
        if (remaining >= std::chrono::milliseconds(limit))
        {
            return {limit};
        }
        const auto rounded = std::chrono::ceil<std::chrono::milliseconds>(remaining);
        const auto excess = std::chrono::duration_cast<std::chrono::nanoseconds>(rounded - remaining);
        return {static_cast<int>(rounded.count()), static_cast<int>(excess.count())};
    }

    [[nodiscard]] constexpr int seconds() const noexcept
    {
        return milliseconds > 0 ? (milliseconds - (rounding_ns ? 1 : 0)) / 1000 : 0;
    }

    [[nodiscard]] constexpr int nanoseconds() const noexcept
    {
        return milliseconds > 0 ? (milliseconds - 1000 * seconds()) * 1000000 - rounding_ns : 0;
    }
};

struct poll_event
{
    std::uint64_t token;
    bool readable;
    bool writable;
    bool error;
};

// What the caller recorded about a descriptor's registration. Only the reactor knows; epoll uses it to choose its
// first control operation and to keep its subscription count from drifting.
enum class poll_registration : std::uint8_t
{
    unknown, // No record: modify first, add if the kernel has none.
    absent,  // Never registered, or removed since.
    present  // Registered earlier; the kernel drops it on its own when the descriptor is closed.
};

// All operations except wake() belong to the owning reactor thread.
// In the default one-shot mode, delivery disarms the entire descriptor,
// including its other direction. Persistent mode retains explicit interests.
// UINT64_MAX is reserved for the internal wakeup notification.
class poller
{
public:
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
    static constexpr bool supports_persistent = true;
#else
    static constexpr bool supports_persistent = false;
#endif
    // Persistent level-triggered subscriptions are an internal reactor
    // mode. The default retains the one-shot contract for standalone callers.
    explicit poller(bool persistent = false, io_backend selected = io_backend::automatic);
    bool persistent() const noexcept;
    io_backend backend() const noexcept;
    ~poller();
    poller(const poller&) = delete;
    poller& operator=(const poller&) = delete;

    void update(
        native_socket_type fd,
        bool readable,
        bool writable,
        std::uint64_t token,
        poll_registration known = poll_registration::unknown
    );
    void remove(native_socket_type fd, poll_registration known = poll_registration::unknown) noexcept;
    void forget(native_socket_type fd) noexcept; // Owner is about to close the native socket.
    std::size_t wait(std::span<poll_event> events, poll_timeout timeout);

    std::size_t wait(std::span<poll_event> events, int timeout_ms)
    {
        return wait(events, poll_timeout{timeout_ms});
    }

    void wake() noexcept;
    void check_process() const;
    void start_drain() noexcept;
    bool completion_io() const noexcept;
    bool submit(socket_io& operation);
    void cancel(socket_io& operation) noexcept;

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace pace
