#pragma once

#include <pace/runtime/cancellation.hpp>
#include <pace/runtime/result.hpp>

#include <coroutine>
#include <cstddef>
#include <exception>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace pace
{
struct task_access;

namespace detail
{
/// The promise base of every task: lazy start, stored exception, continuation and the frame's cancellation token.
/// Used by the compiler and the runtime. Its members, and those of the promise types derived from it, are not part of
/// the API; read the current token with this_task::cancellation().
struct promise_base
{
    static void* operator new(std::size_t size);
    static void* operator new(std::size_t size, std::align_val_t alignment);
    static void operator delete(void* frame, std::size_t size) noexcept;
    static void operator delete(void* frame, std::size_t size, std::align_val_t alignment) noexcept;

    cancellation_token cancellation;
    bool cancellation_bound = false;
    std::coroutine_handle<> continuation = std::noop_coroutine();
    std::exception_ptr exception;

    /// Every task starts suspended.
    std::suspend_always initial_suspend() const noexcept
    {
        return {};
    }

    /// Stores the escaping exception; the awaiter rethrows it.
    void unhandled_exception() noexcept
    {
        exception = std::current_exception();
    }

    /// Notifies a root's owner, then resumes the continuation.
    struct final_awaiter
    {
        bool await_ready() const noexcept
        {
            return false;
        }

        template <class P>
        std::coroutine_handle<> await_suspend(std::coroutine_handle<P> h) const noexcept
        {
            auto& p = h.promise();
            // Only a task<void> can be a root; other frames skip the check.
            if constexpr (requires { p.on_completion; })
            {
                if (p.on_completion)
                {
                    p.on_completion(p.completion_context, h);
                }
            }
            return p.continuation;
        }

        void await_resume() const noexcept
        {
        }
    };

    /// Transfers control to the awaiting parent, if any.
    final_awaiter final_suspend() const noexcept
    {
        return {};
    }
};
} // namespace detail

/// Lazy, move-only, single-consumer coroutine. The body starts when the task is awaited or spawned.
/// `co_await std::move(task)` transfers ownership; parameters passed by value live in the frame, references do not.
template <class T = void>
class [[nodiscard]] task
{
public:
    /// The coroutine promise; used by the compiler.
    struct promise_type : detail::promise_base
    {
        std::optional<T> value;

        /// The task that owns the new frame.
        task get_return_object() noexcept
        {
            return task{handle_type::from_promise(*this)};
        }

        // NOLINTNEXTLINE(bugprone-derived-method-shadowing-base-method): a result task maps errors to its value
        void unhandled_exception() noexcept
        {
            if constexpr (result_access::is_result<T>)
            {
                if (auto code = result_access::current_error())
                {
                    value.emplace(T::failure(*code));
                    return;
                }
            }
            detail::promise_base::unhandled_exception();
        }

        /// Stores the operand of co_return.
        template <class U>
        void return_value(U&& result)
        {
            value.emplace(std::forward<U>(result));
        }
    };

    using handle_type = std::coroutine_handle<promise_type>;
    /// An empty task; awaiting it throws std::logic_error.
    task() noexcept = default;

    /// Takes the frame; `other` becomes empty.
    task(task&& other) noexcept
        : handle_(std::exchange(other.handle_, {}))
    {
    }

    /// Destroys the frame this task owned, then takes `other`'s.
    task& operator=(task&& other) noexcept
    {
        if (this != &other)
        {
            if (handle_)
            {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    task(const task&) = delete;
    task& operator=(const task&) = delete;

    /// Destroys an owned frame without running an unstarted body.
    ~task()
    {
        if (handle_)
        {
            handle_.destroy();
        }
    }

    /// Empties the task and returns its raw handle. The caller must resume, complete and destroy it exactly once.
    [[nodiscard]] handle_type release() noexcept
    {
        return std::exchange(handle_, {});
    }

    /// Owns the frame for one co_await and destroys it afterwards. Opaque: only co_await on it is supported.
    struct [[nodiscard]] awaiter
    {
        handle_type handle;

        explicit awaiter(handle_type h) noexcept
            : handle(h)
        {
        }

        awaiter(awaiter&& other) noexcept
            : handle(std::exchange(other.handle, {}))
        {
        }

        awaiter(const awaiter&) = delete;
        awaiter& operator=(const awaiter&) = delete;
        awaiter& operator=(awaiter&&) = delete;

        ~awaiter()
        {
            if (handle)
            {
                handle.destroy();
            }
        }

        /// True for an empty or finished frame.
        bool await_ready() const noexcept
        {
            return !handle || handle.done();
        }

        /// Inherits the parent token unless already bound. Cancellation before dispatch skips the body:
        /// result tasks return the code, other tasks throw std::system_error.
        template <class P>
        std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent)
        {
            auto& promise = handle.promise();
            if (!promise.cancellation_bound)
            {
                if constexpr (requires { parent.promise().cancellation; })
                {
                    // An unbound child's token is still empty: copy only a token that can be cancelled.
                    if (const auto& inherited = parent.promise().cancellation; inherited.can_be_cancelled())
                    {
                        promise.cancellation = inherited;
                    }
                }
            }
            if constexpr (result_access::is_result<T>)
            {
                if (auto error = promise.cancellation.error())
                {
                    promise.value.emplace(T::failure(error));
                    return parent;
                }
            }
            else
            {
                promise.cancellation.throw_if_cancelled();
            }
            handle.promise().continuation = parent;
            return handle;
        }

        /// Moves out the value. A result task reports run-time failures and cancellation through its error code
        /// and rethrows state misuse (std::logic_error) and unknown exceptions. Other tasks propagate exceptions
        /// and cancellation. Awaiting an empty task throws std::logic_error.
        T await_resume()
        {
            if (!handle)
            {
                throw std::logic_error("cannot await an empty task");
            }
            if (handle.promise().exception)
            {
                std::rethrow_exception(handle.promise().exception);
            }
            if constexpr (result_access::is_result<T>)
            {
                if (auto error = handle.promise().cancellation.error())
                {
                    return T::failure(error);
                }
            }
            else
            {
                handle.promise().cancellation.throw_if_cancelled();
            }
            // A task<T> that finished without an exception ran return_value. Checking again
            // would add a branch to every co_await.
            // NOLINTNEXTLINE(bugprone-unchecked-optional-access): set by return_value, see above
            return std::move(*handle.promise().value);
        }
    };

    /// Only an rvalue can be awaited: write `co_await std::move(work)`.
    awaiter operator co_await() && noexcept
    {
        return awaiter{release()};
    }

private:
    friend struct task_access;

    explicit task(handle_type handle) noexcept
        : handle_(handle)
    {
    }

    handle_type handle_{};
};

template <>
class [[nodiscard]] task<void>
{
public:
    /// The coroutine promise; used by the compiler.
    struct promise_type : detail::promise_base
    {
        // Used only while owned by io_context::spawn.
        std::size_t root_index = 0;
        std::coroutine_handle<> completed_next{};
        void* completion_context = nullptr;
        void (*on_completion)(void*, std::coroutine_handle<>) noexcept = nullptr;

        /// The task that owns the new frame.
        task get_return_object() noexcept
        {
            return task{handle_type::from_promise(*this)};
        }

        /// Completes a task<void>.
        void return_void() const noexcept
        {
        }
    };

    using handle_type = std::coroutine_handle<promise_type>;
    /// An empty task; awaiting it throws std::logic_error.
    task() noexcept = default;

    /// Takes the frame; `other` becomes empty.
    task(task&& other) noexcept
        : handle_(std::exchange(other.handle_, {}))
    {
    }

    /// Destroys the frame this task owned, then takes `other`'s.
    task& operator=(task&& other) noexcept
    {
        if (this != &other)
        {
            if (handle_)
            {
                handle_.destroy();
            }
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    task(const task&) = delete;
    task& operator=(const task&) = delete;

    /// Destroys an owned frame without running an unstarted body.
    ~task()
    {
        if (handle_)
        {
            handle_.destroy();
        }
    }

    /// Empties the task and returns its raw handle. The caller must resume, complete and destroy it exactly once.
    [[nodiscard]] handle_type release() noexcept
    {
        return std::exchange(handle_, {});
    }

    /// Owns the frame for one co_await and destroys it afterwards. Opaque: only co_await on it is supported.
    struct [[nodiscard]] awaiter
    {
        handle_type handle;

        explicit awaiter(handle_type h) noexcept
            : handle(h)
        {
        }

        awaiter(awaiter&& other) noexcept
            : handle(std::exchange(other.handle, {}))
        {
        }

        awaiter(const awaiter&) = delete;
        awaiter& operator=(const awaiter&) = delete;
        awaiter& operator=(awaiter&&) = delete;

        ~awaiter()
        {
            if (handle)
            {
                handle.destroy();
            }
        }

        /// True for an empty or finished frame.
        bool await_ready() const noexcept
        {
            return !handle || handle.done();
        }

        /// Passes the parent's token on (unless the child has a bound one), throws std::system_error if it is
        /// already cancelled, and transfers control to the child.
        template <class P>
        std::coroutine_handle<> await_suspend(std::coroutine_handle<P> parent)
        {
            auto& promise = handle.promise();
            if (!promise.cancellation_bound)
            {
                if constexpr (requires { parent.promise().cancellation; })
                {
                    // An unbound child's token is still empty: copy only a token that can be cancelled.
                    if (const auto& inherited = parent.promise().cancellation; inherited.can_be_cancelled())
                    {
                        promise.cancellation = inherited;
                    }
                }
            }
            promise.cancellation.throw_if_cancelled();
            handle.promise().continuation = parent;
            return handle;
        }

        /// Rethrows the child's exception, throws std::system_error if its token was cancelled by the time it
        /// finished. Throws std::logic_error for an empty task.
        void await_resume()
        {
            if (!handle)
            {
                throw std::logic_error("cannot await an empty task");
            }
            if (handle.promise().exception)
            {
                std::rethrow_exception(handle.promise().exception);
            }
            handle.promise().cancellation.throw_if_cancelled();
        }
    };

    /// Only an rvalue can be awaited: write `co_await std::move(work)`.
    awaiter operator co_await() && noexcept
    {
        return awaiter{release()};
    }

private:
    friend struct task_access;

    explicit task(handle_type handle) noexcept
        : handle_(handle)
    {
    }

    handle_type handle_{};
};

/// Implementation support for boundaries and groups; use with_cancellation or shield instead.
struct task_access
{
    /// Gives an unstarted task its own token, which it keeps instead of inheriting the awaiting parent's.
    template <class T>
    static task<T> bind(task<T> work, cancellation_token token)
    {
        if (work.handle_)
        {
            work.handle_.promise().cancellation = std::move(token);
            work.handle_.promise().cancellation_bound = true;
        }
        return work;
    }

    /// Awaits like co_await, but keeps a result the task produced even if its token was cancelled by then: only
    /// the task's own exception is rethrown. For a scope whose own cancellation must not discard its body's value.
    template <class T>
    struct [[nodiscard]] settled : task<T>::awaiter
    {
        using task<T>::awaiter::awaiter;

        T await_resume()
        {
            if (!this->handle)
            {
                throw std::logic_error("cannot await an empty task");
            }
            if (this->handle.promise().exception)
            {
                std::rethrow_exception(this->handle.promise().exception);
            }
            if constexpr (!std::is_void_v<T>)
            {
                // NOLINTNEXTLINE(bugprone-unchecked-optional-access): a task<T> without an exception has a value
                return std::move(*this->handle.promise().value);
            }
        }
    };

    template <class T>
    static settled<T> settle(task<T> work)
    {
        return settled<T>(work.release());
    }
};

template <class T>
task<result<T>> as_result_t::operator()(task<T> operation) const
{
    if constexpr (std::is_void_v<T>)
    {
        co_await std::move(operation);
        co_return result<void>{};
    }
    else
    {
        co_return co_await std::move(operation);
    }
}

namespace detail
{
/// Awaiter of this_task::cancellation(); never suspends. Opaque: only co_await on it is supported.
struct [[nodiscard]] cancellation_awaiter
{
    pace::cancellation_token value;

    bool await_ready() const noexcept
    {
        return false;
    }

    template <class P>
    bool await_suspend(std::coroutine_handle<P> h) noexcept
    {
        if constexpr (requires { h.promise().cancellation; })
        {
            value = h.promise().cancellation;
        }
        return false;
    }

    pace::cancellation_token await_resume() const noexcept
    {
        return value;
    }
};

} // namespace detail

namespace this_task
{
/// `co_await this_task::cancellation()` returns the current task's token without throwing.
inline detail::cancellation_awaiter cancellation() noexcept
{
    return {};
}
} // namespace this_task
} // namespace pace
