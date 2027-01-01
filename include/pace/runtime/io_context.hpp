#pragma once

#include <pace/runtime/io_backend.hpp>
#include <pace/runtime/platform.hpp>
#include <pace/runtime/resource_profile.hpp>
#include <pace/runtime/task.hpp>
#include <pace/runtime/unique_function.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <system_error>
#include <utility>

namespace pace
{
struct scheduler_access;
struct remote_access;
struct sync_access;
class io_context;
class runtime;

namespace detail
{
std::size_t inbox_wake_count(io_context& io);

/// The error of a runtime awaiter. Unlike std::error_code, an empty one is created without looking up
/// std::system_category(), which is an out-of-line library call; the category is read only when an error is stored.
/// Converts to and from std::error_code. Not part of the API.
class error_slot
{
public:
    error_slot() noexcept = default;

    // NOLINTNEXTLINE(google-explicit-constructor): stores any std::error_code
    error_slot(std::error_code code) noexcept
        : category_(code ? &code.category() : nullptr)
        , value_(code.value())
    {
    }

    /// As std::error_code(value, category).
    error_slot(int value, const std::error_category& category) noexcept
        : category_(value != 0 ? &category : nullptr)
        , value_(value)
    {
    }

    /// Whether an error is stored.
    explicit operator bool() const noexcept
    {
        return category_ != nullptr;
    }

    /// The stored code's value; 0 when empty.
    [[nodiscard]] int value() const noexcept
    {
        return value_;
    }

    /// The stored code; an empty std::error_code when none is stored.
    [[nodiscard]] std::error_code code() const noexcept
    {
        return category_ ? std::error_code(value_, *category_) : std::error_code();
    }

    // NOLINTNEXTLINE(google-explicit-constructor): passes to every API that takes std::error_code
    operator std::error_code() const noexcept
    {
        return code();
    }

    /// Compares the stored code, as std::error_code does.
    friend bool operator==(const error_slot& slot, const std::error_code& other) noexcept
    {
        return slot.code() == other;
    }

    /// Compares the stored code with a generic condition, as std::error_code does.
    friend bool operator==(const error_slot& slot, std::errc condition) noexcept
    {
        return slot.code() == condition;
    }

private:
    const std::error_category* category_ = nullptr;
    int value_ = 0;
};
} // namespace detail

/// One reactor run by one thread. spawn, post, stop and stopped are thread-safe; sockets, timers and waits are used
/// only from the thread running the context. Single-use: it cannot be restarted.
class io_context
{
    struct callback_timers;
    struct cancellation_records;

public:
    /// Creates the poller. A Linux io_uring build falls back to epoll when ring setup fails.
    /// Throws std::system_error if the poller cannot be created or `selected` is unavailable in this build, and
    /// std::invalid_argument for an unknown PACE_IO_BACKEND.
    explicit io_context(io_backend selected = io_backend::automatic);
    /// Overrides the build's resource profile for this context. Throws std::invalid_argument for an unknown profile.
    io_context(io_backend selected, resource_profile profile);

    /// Owning worker runtime, or nullptr for a standalone context.
    [[nodiscard]] runtime* worker_runtime() const noexcept
    {
        return runtime_;
    }

    /// The backend in use; never automatic.
    [[nodiscard]] io_backend backend() const noexcept;
    /// The immutable resource profile used by this context.
    [[nodiscard]] resource_profile profile() const noexcept;
    /// Optional allocator maintenance on the running worker after its idle caches drain.
    /// Replaces the previous function. Pass nullptr to disable. Throws std::logic_error
    /// outside this context. The function runs inline and must be brief and nonblocking.
    void set_idle_reclaimer(void (*reclaim)() noexcept);
    /// Stops, cancels waits and destroys queued work, owned roots and services. run() must have returned.
    ~io_context();
    io_context(const io_context&) = delete;
    io_context& operator=(const io_context&) = delete;

    /// Returns the service stored under `key.get()`, creating it with `create` the first time. Keys and values live
    /// until the context is destroyed. Call on the running context's thread (std::logic_error otherwise); throws
    /// std::invalid_argument for a null key, empty `create` or null result, operation_canceled once stopped.
    [[nodiscard]] std::shared_ptr<void> local_state(
        std::shared_ptr<const void> key,
        unique_function<std::shared_ptr<void>()> create
    );
    /// Borrows the service stored under `key`, or nullptr. Valid until the context is destroyed. Call on the running
    /// context's thread; throws operation_canceled once stopped.
    [[nodiscard]] void* find_local_state(const void* key);
    /// Takes ownership of a root task and schedules it; never runs it inline. Empty tasks are ignored. Thread-safe.
    /// Throws std::system_error(operation_canceled) once stopped.
    void spawn(task<void> work);
    /// Queues `work` to run on this context, never inline. Thread-safe. Throws std::invalid_argument for an empty
    /// function and std::system_error(operation_canceled) once stopped.
    void post(unique_function<void()> work);
    /// Runs on the calling thread until stop() and the drain finish, then rethrows the first unhandled error of a
    /// root, callback or the poller. Throws std::logic_error for a nested, concurrent or repeated run.
    void run();
    /// Requests a permanent stop: pending waits resume with operation_canceled. Thread-safe, idempotent, no wait.
    void stop() noexcept;

    /// Whether stop was requested. Thread-safe.
    [[nodiscard]] bool stopped() const noexcept
    {
        return stopping_.load(std::memory_order_acquire);
    }

    /// The context running on the calling thread, or nullptr.
    [[nodiscard]] static io_context* current() noexcept;
    /// cancel(fd), then drops the backend registration and the context's record of the number. Accepts any awaited
    /// descriptor, not only sockets. Call immediately before closing one yourself. A descriptor closed without it
    /// is still awaited correctly once its number is reused: wait_* register with the backend on every call.
    /// Must run on the owning thread, or while no thread runs the context. Like cancel(), terminates if memory for
    /// queuing the resumed waits cannot be allocated.
    void release_socket(native_socket_type fd) noexcept;
    /// Resumes the descriptor's pending waits with operation_canceled; the descriptor stays open and usable.
    /// Must run on the owning thread, or while no thread runs the context. Meant for close and destructor paths, so
    /// it does not throw: if memory for queuing the resumed waits cannot be allocated, std::terminate is called.
    void cancel(native_socket_type fd) noexcept;

    /// Owns one callback timer: it stays armed while the handle exists. cancel(), destruction and move assignment
    /// release the callback at once. Use on the owning thread, or while no thread runs the context. A handle may
    /// outlive its io_context.
    class [[nodiscard]] timer_handle
    {
    public:
        timer_handle() noexcept = default;
        ~timer_handle();
        timer_handle(timer_handle&&) noexcept;
        timer_handle& operator=(timer_handle&&) noexcept;
        timer_handle(const timer_handle&) = delete;
        timer_handle& operator=(const timer_handle&) = delete;
        /// Disarms the timer and destroys its callback now; does nothing if it already ran or was released.
        void cancel() noexcept;

    private:
        friend class io_context;
        std::weak_ptr<callback_timers> timers_;
        std::chrono::steady_clock::time_point deadline_{};
        std::uint64_t id_ = 0;
    };

    /// Runs `callback` once on this context at `deadline`; never inline. Register on the owning thread or before
    /// run(). Throws std::invalid_argument for an empty callback, operation_canceled once stopped. Stop discards
    /// pending callbacks.
    [[nodiscard]] timer_handle call_at(
        std::chrono::steady_clock::time_point deadline,
        unique_function<void()> callback
    );

    /// call_at(now + duration, callback), with the deadline computed like sleep_for.
    template <class Rep, class Period>
    [[nodiscard]] timer_handle call_after(std::chrono::duration<Rep, Period> duration, unique_function<void()> callback)
    {
        return call_at(sleep_for(duration).deadline, std::move(callback));
    }

    /// Owns one on_cancel registration; cancel(), destruction and move assignment unregister it. Use on the owning
    /// thread, or while no thread runs the context. A handle may outlive its io_context.
    class [[nodiscard]] cancellation_handle
    {
    public:
        cancellation_handle() noexcept = default;

        ~cancellation_handle()
        {
            cancel();
        }

        cancellation_handle(cancellation_handle&&) noexcept;
        cancellation_handle& operator=(cancellation_handle&&) noexcept;
        cancellation_handle(const cancellation_handle&) = delete;
        cancellation_handle& operator=(const cancellation_handle&) = delete;

        /// Unregisters the callback and destroys it now; does nothing if it already ran or was released.
        void cancel() noexcept
        {
            // Every wait owns a handle and most hold no registration: keep that case free of a call.
            if (id_ != 0)
            {
                unregister();
            }
        }

    private:
        friend class io_context;
        void unregister() noexcept;
        std::weak_ptr<cancellation_records> records_;
        std::uint64_t id_ = 0;
    };

    /// Runs `callback` on this context with the token's error when `token` is cancelled (by a request, not merely a
    /// passed deadline) or when the context stops. An empty token registers nothing. Otherwise call on the owning
    /// thread; throws operation_canceled once stopped, std::invalid_argument for an empty callback, and the token's
    /// error if it is already cancelled.
    [[nodiscard]] cancellation_handle on_cancel(cancellation_token, unique_function<void(std::error_code)>);

private:
    // Keep the descriptor wait separate from the optional task cancellation registration.
    // A protocol which already watches its socket can use just the wait.
    struct [[nodiscard]] readiness_operation
    {
        // A constructor rather than aggregate initialization: GCC clears a braced aggregate of this size with
        // `rep stos`, which costs more than the rest of a socket wait.
        readiness_operation(
            io_context& owner,
            native_socket_type descriptor,
            bool for_writing,
            detail::error_slot initial_error = {},
            std::coroutine_handle<> waiting = {},
            bool both = false,
            bool owned_socket = false
        ) noexcept
            : context(owner)
            , fd(descriptor)
            , writable(for_writing)
            , error(initial_error)
            , continuation(waiting)
            , either(both)
            , owned(owned_socket)
        {
        }

        io_context& context;
        native_socket_type fd;
        bool writable;
        detail::error_slot error;
        std::coroutine_handle<> continuation;
        bool either = false;
        /// Set only by PACE, for a socket it closes itself: the wait may reuse the registration the reactor recorded
        /// for the descriptor. A wait from wait_* leaves it false and registers with the backend every time, so a
        /// descriptor that was closed and whose number was reused is picked up again.
        bool owned = false;

        bool await_ready() noexcept
        {
            if (context.stopped())
            {
                error = std::make_error_code(std::errc::operation_canceled);
                return true;
            }
            return false;
        }

        detail::error_slot result() const noexcept
        {
            if (!error && context.stopped())
            {
                return std::make_error_code(std::errc::operation_canceled);
            }
            return error;
        }
    };

public:
    /// A readiness wait: create with wait_*, await once, immediately, on the owning context; do not move or modify
    /// it while suspended. Fails with the task token's error, operation_canceled on stop or cancel(fd), or
    /// bad_file_descriptor for invalid_socket. Opaque: only co_await on it is supported; its members are not part
    /// of the API.
    struct [[nodiscard]] io_awaiter : readiness_operation
    {
        using readiness_operation::readiness_operation;
        cancellation_token token{};
        cancellation_handle registration{};

        template <class P>
        bool await_suspend(std::coroutine_handle<P> handle)
        {
            if constexpr (requires { handle.promise().cancellation; })
            {
                if (handle.promise().cancellation.can_be_cancelled())
                {
                    token = handle.promise().cancellation;
                }
            }
            if (token.can_be_cancelled())
            {
                if (auto e = token.error())
                {
                    error = e;
                    return false;
                }
                registration = context.on_cancel(token, [this](std::error_code e) { context.cancel_wait(*this, e); });
            }
            return context.arm(*this, handle);
        }

        /// The wait's outcome: the token's reason, the recorded error, or operation_canceled once stopped.
        detail::error_slot resume_error() noexcept
        {
            if (token.can_be_cancelled())
            {
                registration.cancel();
                if (auto reason = token.error())
                {
                    return reason;
                }
            }
            return result();
        }

        void await_resume()
        {
            if (auto reason = resume_error())
            {
                throw std::system_error(reason.code());
            }
        }
    };

    /// Suspends until `fd` is readable, at end of stream or in error. Transfers no bytes; retry the nonblocking
    /// call afterwards. One pending wait per descriptor and direction (std::logic_error otherwise). On POSIX `fd`
    /// may be any descriptor the backend can poll (socket, pipe, terminal, TUN device, eventfd); a descriptor the
    /// poller rejects throws std::system_error. On Windows it must be a Winsock socket; see wait_handle.
    io_awaiter wait_readable(native_socket_type fd) noexcept
    {
        return {*this, fd, false, {}, {}};
    }

    /// Suspends until `fd` is writable or in error. One pending wait per descriptor and direction.
    io_awaiter wait_writable(native_socket_type fd) noexcept
    {
        return {*this, fd, true, {}, {}};
    }

    /// Suspends until either direction can make progress; resumes once. Occupies both directions.
    io_awaiter wait_ready(native_socket_type fd) noexcept
    {
        return {*this, fd, false, {}, {}, true};
    }

#ifdef _WIN32
    /// A wait for a Windows kernel object, from wait_handle: await once, immediately, on the owning context; do not
    /// move or modify it while suspended. Fails with the task token's error, operation_canceled on stop, or
    /// bad_file_descriptor for a null or INVALID_HANDLE_VALUE handle. Opaque: only co_await on it is supported.
    struct [[nodiscard]] handle_awaiter
    {
        io_context& context;
        HANDLE object;
        detail::error_slot error;
        std::coroutine_handle<> continuation;
        cancellation_token token{};
        cancellation_handle registration{};
        /// The thread-pool wait (a PTP_WAIT) and its reactor key while suspended.
        void* wait = nullptr;
        std::uint64_t id = 0;
        bool await_ready() noexcept;

        template <class P>
        bool await_suspend(std::coroutine_handle<P> waiting)
        {
            if constexpr (requires { waiting.promise().cancellation; })
            {
                if (waiting.promise().cancellation.can_be_cancelled())
                {
                    token = waiting.promise().cancellation;
                }
            }
            if (token.can_be_cancelled())
            {
                if (auto e = token.error())
                {
                    error = e;
                    return false;
                }
                registration = context.on_cancel(token, [this](std::error_code e) { context.cancel_wait(*this, e); });
            }
            return context.arm(*this, waiting);
        }

        void await_resume();
    };

    /// Suspends until `object` (an event, semaphore, process, thread, waitable timer or similar kernel object; not a
    /// mutex) is signaled, consuming an auto-reset signal like WaitForSingleObject. A thread-pool wait observes the
    /// handle and wakes the reactor; any number of waits may target one handle. The handle must stay open until the
    /// wait ends. Windows only: on POSIX, wait_readable on a descriptor (eventfd, pidfd, pipe) is the equivalent.
    handle_awaiter wait_handle(HANDLE object) noexcept
    {
        return {*this, object, {}, {}};
    }
#endif

    /// A timer wait from sleep_for: await once, immediately, on the owning context. Fails with the task token's
    /// error or operation_canceled on stop. Opaque: only co_await on it is supported.
    struct [[nodiscard]] timer_awaiter
    {
        io_context& context;
        std::chrono::steady_clock::time_point deadline;
        detail::error_slot error;
        std::coroutine_handle<> continuation;
        cancellation_token token{};
        cancellation_handle registration{};
        /// Position in the owning reactor's deadline heap while suspended.
        std::size_t heap_index = static_cast<std::size_t>(-1);
        bool await_ready() noexcept;

        template <class P>
        bool await_suspend(std::coroutine_handle<P> handle)
        {
            if constexpr (requires { handle.promise().cancellation; })
            {
                if (handle.promise().cancellation.can_be_cancelled())
                {
                    token = handle.promise().cancellation;
                }
            }
            if (token.can_be_cancelled())
            {
                if (auto e = token.error())
                {
                    error = e;
                    return false;
                }
                registration = context.on_cancel(token, [this](std::error_code e) { context.cancel_wait(*this, e); });
            }
            return context.arm(*this, handle);
        }

        void await_resume();
    };

    /// Suspends for `duration`, computed when called (not when awaited). Durations <= 0 still suspend one turn;
    /// durations too large for the clock saturate. Timers never fire early and may fire late.
    template <class Rep, class Period>
    timer_awaiter sleep_for(std::chrono::duration<Rep, Period> duration) noexcept
    {
        using clock = std::chrono::steady_clock;
        using ticks = std::chrono::duration<long double, clock::period>;
        const auto now = clock::now();
        const auto requested = ticks(duration).count();
        const auto maximum = static_cast<long double>(clock::time_point::max().time_since_epoch().count());
        const auto absolute = static_cast<long double>(now.time_since_epoch().count()) + requested;
        auto deadline = now;
        if (requested > 0)
        {
            deadline = absolute >= maximum ? clock::time_point::max()
                                           : clock::time_point(clock::duration(static_cast<clock::rep>(absolute)));
        }
        return {*this, deadline, {}, {}};
    }

    /// Requeues the coroutine behind other ready work. Throws on resume if the token is cancelled or the context
    /// stopped. Opaque: only co_await on it is supported.
    struct [[nodiscard]] yield_awaiter
    {
        io_context& context;

        bool await_ready() const noexcept
        {
            return false;
        }

        cancellation_token token{};

        template <class P>
        void await_suspend(std::coroutine_handle<P> handle)
        {
            if constexpr (requires { handle.promise().cancellation; })
            {
                if (handle.promise().cancellation.can_be_cancelled())
                {
                    token = handle.promise().cancellation;
                }
            }
            context.schedule(handle, true);
        }

        void await_resume();
    };

    /// Lets other ready coroutines, callbacks and I/O run first. Await on the owning context.
    yield_awaiter yield() noexcept
    {
        return {*this};
    }

private:
    friend class runtime;
    friend std::size_t detail::inbox_wake_count(io_context& io);
    runtime* runtime_ = nullptr;
    // Read on every socket operation and wait, so it lives here, where stopped() can be inline.
    std::atomic<bool> stopping_{false};
    // The backend completes socket operations itself (io_uring, IOCP); fixed at construction.
    bool completion_io_ = false;
    friend struct socket_io;
    friend struct socket_completion_access;
    friend struct scheduler_access;
    friend struct remote_access;
    friend struct sync_access;
    friend struct task<void>::promise_type;
    void run_loop();
    void cancel_wait(io_awaiter&, std::error_code);
    void cancel_wait(timer_awaiter&, std::error_code);
    struct implementation;
    std::unique_ptr<implementation> impl_;
    bool arm(io_awaiter&, std::coroutine_handle<>);
    bool arm(readiness_operation&, std::coroutine_handle<>);
    bool arm(timer_awaiter&, std::coroutine_handle<>);
#ifdef _WIN32
    void cancel_wait(handle_awaiter&, std::error_code);
    bool arm(handle_awaiter&, std::coroutine_handle<>);
#endif
    void schedule(std::coroutine_handle<>, bool yielded = false);
};

/// Implementation support for task groups: queues a suspended coroutine on `io`. Call on the thread running `io`.
struct scheduler_access
{
    /// Starts a root immediately on its owning context. A suspended root stays owned until completion.
    static void start_inline(io_context& io, task<void> work);

    static void schedule(io_context& io, std::coroutine_handle<> handle)
    {
        io.schedule(handle);
    }
};

/// Implementation support for channel, snapshot and on(): a reference to a context that stays safe to use from any
/// thread after the context has stopped or been destroyed, and the hooks built on it. Not part of the API.
struct remote_access
{
    /// Shared between a context and everyone that holds its anchor; defined in the library.
    struct anchor;

    /// Notified once, on the context's thread, when the context starts its shutdown; or, for a context that never
    /// shut down, while it is destroyed. Held weakly: destroying the owner of a listener unregisters it.
    struct listener
    {
        void (*notify)(listener&) noexcept = nullptr;
    };

    /// The anchor of `io`. Thread-safe.
    static std::shared_ptr<anchor> anchor_of(io_context& io);

    /// The anchor of the context running on this thread, or nullptr. Comparing anchors, unlike context addresses,
    /// cannot mistake a new context for a destroyed one: a held anchor is never reused.
    static anchor* current() noexcept;

    /// Queues `work` on the anchored context from any thread. Unlike io_context::post it is still accepted after
    /// stop() (unless `while_stopping` is false), so a coroutine suspended there can be resumed while the context
    /// drains. Accepted work runs if run() is running or yet to run and has not finished its drain; otherwise it is
    /// destroyed unrun with the context, like the suspended frames it would resume. Returns false, without keeping
    /// `work`, once the context is destroyed.
    static bool post(anchor& target, unique_function<void()> work, bool while_stopping = true);

    /// Resumes `handle` on the anchored context: queued directly when called on its thread, otherwise posted.
    /// Returns false when the context can no longer run it.
    static bool resume(anchor& target, std::coroutine_handle<> handle);

    /// Registers `subscriber`. Returns false, registering nothing, once the context has shut down. Thread-safe.
    static bool listen(anchor& target, std::weak_ptr<listener> subscriber);

    /// io_context::on_cancel(token, callback) for a token that can be cancelled; for an empty token, a registration
    /// that only the context's stop triggers. Call on the thread running `io`.
    static io_context::cancellation_handle on_cancel_or_stop(
        io_context& io,
        const cancellation_token& token,
        unique_function<void(std::error_code)> callback
    );
};
} // namespace pace
