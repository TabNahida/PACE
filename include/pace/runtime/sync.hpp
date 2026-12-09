#pragma once

#include <pace/runtime/io_context.hpp>

#include <coroutine>
#include <mutex>
#include <system_error>
#include <utility>

namespace pace
{
class async_mutex;
class async_event;

/// Implementation support for async_mutex and async_event: the waiter they queue, which lives in the awaiting
/// coroutine's frame, and the steps both share. Not part of the API.
struct sync_access
{
    /// Where a waiter is.
    enum class phase : unsigned char
    {
        idle,     ///< Not suspended: completed at once, or not awaited yet.
        queued,   ///< Linked into its primitive, waiting.
        granted,  ///< Handed the mutex or the event's signal; its resumption is queued on the context.
        finished, ///< Settled apart from its primitive: cancelled, or the primitive was destroyed.
    };

    /// A suspended lock() or wait(). Its token registration is held only while it is queued.
    struct waiter
    {
        waiter() noexcept = default;
        waiter(const waiter&) = delete;
        waiter& operator=(const waiter&) = delete;
        ~waiter() = default;

        waiter* previous = nullptr;
        waiter* next = nullptr;
        std::coroutine_handle<> continuation;
        cancellation_token token;
        io_context::cancellation_handle registration;
        detail::error_slot error;
        phase state = phase::idle;
    };

    /// The awaiting frame's cancellation token; none for a coroutine that is not a task.
    template <class P>
    static cancellation_token token_of(std::coroutine_handle<P> handle) noexcept
    {
        if constexpr (requires { handle.promise().cancellation; })
        {
            return handle.promise().cancellation;
        }
        else
        {
            return {};
        }
    }

    /// Throws std::logic_error off the owning context and operation_canceled once it stopped.
    static void check(io_context& owner, const char* what);
    /// Registers the waiter's token: false, with the token's error stored, when it is already cancelled.
    static bool arm(io_context& owner, waiter& entry, unique_function<void(std::error_code)> cancel);
    /// Queues `handle` on `owner` when its thread runs here; otherwise nothing runs the context now, and the
    /// suspended frame is destroyed with it. Terminates if the ready queue cannot grow.
    static void wake(io_context& owner, std::coroutine_handle<> handle) noexcept;
    /// Whether this thread may use an object of `owner`: it runs `owner`, or no thread does.
    static bool on_owner(const io_context& owner) noexcept;
};

/// A FIFO mutex for coroutines on one io_context. lock() completes with the mutex held; unlock() hands it to the
/// oldest waiter, whose resumption is queued on the context, never run inline. A waiter cancelled while queued
/// leaves the queue and throws its token's error; waiters throw operation_canceled once the context stops. Use it
/// on the owning context's thread only (or while no thread runs the context); it is not thread-safe, and a call from
/// another thread while the context runs is undefined (a waiter it should wake may never resume).
class async_mutex
{
public:
    class guard;
    class lock_awaiter;
    class scoped_lock_awaiter;

    /// An unlocked mutex for tasks on `owner`.
    explicit async_mutex(io_context& owner) noexcept
        : owner_(&owner)
    {
    }

    /// Resumes every waiter with operation_canceled, a waiter it was handed to included. It must not be held by a
    /// task otherwise: unlocking it afterwards is undefined.
    ~async_mutex();
    async_mutex(const async_mutex&) = delete;
    async_mutex& operator=(const async_mutex&) = delete;

    /// co_await: completes with the mutex held. Throws std::logic_error off the owning context, operation_canceled
    /// once it stopped, and, if it must wait, the token's error when cancelled before it runs again; a mutex handed
    /// to it by then passes to the next waiter.
    [[nodiscard]] lock_awaiter lock() noexcept;
    /// co_await: as lock(), returning a guard that unlocks it.
    [[nodiscard]] scoped_lock_awaiter scoped_lock() noexcept;
    /// Takes the mutex if nobody holds it; never waits.
    [[nodiscard]] bool try_lock() noexcept;
    /// Hands the mutex to the oldest waiter or frees it. Unlocking a mutex that is not held is undefined; debug
    /// builds assert.
    void unlock() noexcept;

private:
    bool acquire();
    bool suspend(sync_access::waiter& entry, std::coroutine_handle<> handle);
    void take(sync_access::waiter& entry);
    void abandon(sync_access::waiter& entry) noexcept;
    void cancel(sync_access::waiter& entry, std::error_code reason) noexcept;
    void unlink(sync_access::waiter& entry) noexcept;

    io_context* owner_;
    sync_access::waiter* first_ = nullptr;
    sync_access::waiter* last_ = nullptr;
    sync_access::waiter* handed_ = nullptr;
    io_context::cancellation_handle stop_;
    bool locked_ = false;
    bool watching_ = false;
};

/// Owns a lock of an async_mutex and unlocks it when destroyed. Move-only; an empty guard owns nothing.
class [[nodiscard]] async_mutex::guard
{
public:
    /// Owns nothing.
    guard() noexcept = default;

    /// Adopts a lock the caller holds, from try_lock() or lock().
    guard(async_mutex& mutex, std::adopt_lock_t) noexcept
        : mutex_(&mutex)
    {
    }

    guard(guard&& other) noexcept
        : mutex_(std::exchange(other.mutex_, nullptr))
    {
    }

    /// Unlocks what this guard owned, then takes `other`'s lock.
    guard& operator=(guard&& other) noexcept
    {
        if (this != &other)
        {
            unlock();
            mutex_ = std::exchange(other.mutex_, nullptr);
        }
        return *this;
    }

    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;

    ~guard()
    {
        unlock();
    }

    /// Unlocks now; does nothing for an empty guard.
    void unlock() noexcept
    {
        if (auto* held = std::exchange(mutex_, nullptr))
        {
            held->unlock();
        }
    }

    /// Whether the guard holds a lock.
    [[nodiscard]] bool owns_lock() const noexcept
    {
        return mutex_ != nullptr;
    }

private:
    async_mutex* mutex_ = nullptr;
};

/// The awaiter of async_mutex::lock(): await once, immediately, on the owning context. Opaque: only co_await on it
/// is supported.
class [[nodiscard]] async_mutex::lock_awaiter : private sync_access::waiter
{
public:
    explicit lock_awaiter(async_mutex& mutex) noexcept
        : mutex_(&mutex)
    {
    }

    lock_awaiter(const lock_awaiter&) = delete;
    lock_awaiter& operator=(const lock_awaiter&) = delete;

    /// A frame destroyed while it waits leaves the queue, and passes on a mutex it was handed.
    ~lock_awaiter()
    {
        if (state == sync_access::phase::queued || state == sync_access::phase::granted)
        {
            mutex_->abandon(*this);
        }
    }

    bool await_ready()
    {
        return mutex_->acquire();
    }

    template <class P>
    bool await_suspend(std::coroutine_handle<P> handle)
    {
        token = sync_access::token_of(handle);
        return mutex_->suspend(*this, handle);
    }

    void await_resume()
    {
        if (state == sync_access::phase::granted)
        {
            mutex_->take(*this);
            return;
        }
        if (error)
        {
            throw std::system_error(error.code());
        }
    }

protected:
    async_mutex* mutex_;
};

/// The awaiter of async_mutex::scoped_lock(). Opaque: only co_await on it is supported.
class [[nodiscard]] async_mutex::scoped_lock_awaiter : public async_mutex::lock_awaiter
{
public:
    explicit scoped_lock_awaiter(async_mutex& mutex) noexcept
        : lock_awaiter(mutex)
    {
    }

    // NOLINTNEXTLINE(bugprone-derived-method-shadowing-base-method): the same wait, returning a guard
    guard await_resume()
    {
        lock_awaiter::await_resume();
        return {*mutex_, std::adopt_lock};
    }
};

inline async_mutex::lock_awaiter async_mutex::lock() noexcept
{
    return lock_awaiter(*this);
}

inline async_mutex::scoped_lock_awaiter async_mutex::scoped_lock() noexcept
{
    return scoped_lock_awaiter(*this);
}

/// An auto-reset event for one waiting coroutine on one io_context. set() wakes the waiter, through the context's
/// queue and never inline, or is remembered until the next wait() consumes it. A wait cancelled before it is woken
/// throws its token's error; it throws operation_canceled once the context stops. Use it on the owning context's
/// thread only (or while no thread runs the context); it is not thread-safe, and a call from another thread while the
/// context runs is undefined (the waiter may never resume).
class async_event
{
public:
    class wait_awaiter;

    /// An event that is not set, for a task on `owner`.
    explicit async_event(io_context& owner) noexcept
        : owner_(&owner)
    {
    }

    /// Resumes a waiter with operation_canceled, one already woken but not yet running included.
    ~async_event();
    async_event(const async_event&) = delete;
    async_event& operator=(const async_event&) = delete;

    /// co_await: completes once the event is set, consuming the signal. Throws std::logic_error off the owning
    /// context or while another wait is pending (one that set() woke counts until it runs), operation_canceled once
    /// it stopped, and, if it must wait, the token's error when cancelled before it runs again; a signal that woke it
    /// by then is kept for the next wait.
    [[nodiscard]] wait_awaiter wait() noexcept;
    /// Wakes the waiter, or sets the event for the next wait(); setting a set event changes nothing.
    void set() noexcept;

private:
    bool consume();
    bool suspend(sync_access::waiter& entry, std::coroutine_handle<> handle);
    void take(sync_access::waiter& entry);
    void abandon(sync_access::waiter& entry) noexcept;
    void cancel(sync_access::waiter& entry, std::error_code reason) noexcept;

    io_context* owner_;
    sync_access::waiter* waiting_ = nullptr;
    sync_access::waiter* handed_ = nullptr;
    io_context::cancellation_handle stop_;
    bool set_ = false;
    bool watching_ = false;
};

/// The awaiter of async_event::wait(): await once, immediately, on the owning context. Opaque: only co_await on it
/// is supported.
class [[nodiscard]] async_event::wait_awaiter : private sync_access::waiter
{
public:
    explicit wait_awaiter(async_event& event) noexcept
        : event_(&event)
    {
    }

    wait_awaiter(const wait_awaiter&) = delete;
    wait_awaiter& operator=(const wait_awaiter&) = delete;

    /// A frame destroyed while it waits withdraws, and sets the event again if it had been woken.
    ~wait_awaiter()
    {
        if (state == sync_access::phase::queued || state == sync_access::phase::granted)
        {
            event_->abandon(*this);
        }
    }

    bool await_ready()
    {
        return event_->consume();
    }

    template <class P>
    bool await_suspend(std::coroutine_handle<P> handle)
    {
        token = sync_access::token_of(handle);
        return event_->suspend(*this, handle);
    }

    void await_resume()
    {
        if (state == sync_access::phase::granted)
        {
            event_->take(*this);
            return;
        }
        if (error)
        {
            throw std::system_error(error.code());
        }
    }

private:
    async_event* event_;
};

inline async_event::wait_awaiter async_event::wait() noexcept
{
    return wait_awaiter(*this);
}
} // namespace pace
