#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/runtime/task.hpp>

#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace pace::proxy
{
template <class Signature>
class policy_callback;

namespace detail
{
// What a policy_callback constructor template may take: anything but a callback or nullptr.
template <class Function, class Callback>
concept callback_argument = !std::same_as<std::remove_cvref_t<Function>, Callback>
                            && !std::same_as<std::remove_cvref_t<Function>, std::nullptr_t>;

template <class>
inline constexpr bool callable_matches_signature = false;
} // namespace detail

/// A policy callback that may answer at once or as a coroutine. It stores any callable that, given `Args...`,
/// returns `R` or `task<R>`, and is always called as a coroutine: `co_await callback(args...)`. Reference
/// arguments must stay valid until that task completes; the servers keep them alive. Copies share the stored
/// callable, which is never copied after construction. An empty callback converts to false.
template <class R, class... Args>
class policy_callback<R(Args...)>
{
public:
    policy_callback() noexcept = default;

    policy_callback(std::nullptr_t) noexcept // NOLINT(google-explicit-constructor): like std::function
    {
    }

    template <class Function>
    requires(
        detail::callback_argument<Function, policy_callback>
        && (std::same_as<std::invoke_result_t<const std::decay_t<Function>&, Args...>, task<R>>
            || std::is_invocable_r_v<R, const std::decay_t<Function>&, Args...>)
    )
    policy_callback(Function&& function) // NOLINT(google-explicit-constructor): assigned like std::function
    {
        using stored = std::decay_t<Function>;
        auto held = std::make_shared<const stored>(std::forward<Function>(function));
        if constexpr (std::same_as<std::invoke_result_t<const stored&, Args...>, task<R>>)
        {
            call_ = [held](Args... args) { return call_async(held, std::forward<Args>(args)...); };
        }
        else
        {
            call_ = [held](Args... args) { return call_sync(*held, std::forward<Args>(args)...); };
        }
    }

    /// Any other callable is rejected with one readable error rather than a failed conversion.
    template <class Function>
    requires detail::callback_argument<Function, policy_callback>
    policy_callback(Function&&) // NOLINT(google-explicit-constructor): as above
    {
        static_assert(
            detail::callable_matches_signature<Function>,
            "proxy::policy_callback<R(Args...)>: the callable must be invocable as const with Args... and return R or "
            "task<R> (see the policy_callback specialization in the instantiation note)"
        );
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return static_cast<bool>(call_);
    }

    /// Calls the stored callable. A plain callable runs before this returns, and the task is already complete.
    task<R> operator()(Args... args) const
    {
        return call_(std::forward<Args>(args)...);
    }

private:
    std::function<task<R>(Args...)> call_;

    // The coroutine keeps the callable alive until it completes, even if every copy of the callback is gone.
    template <class Stored>
    static task<R> call_async(std::shared_ptr<const Stored> held, Args... args)
    {
        co_return co_await std::invoke(*held, std::forward<Args>(args)...);
    }

    template <class Stored>
    static task<R> call_sync(const Stored& function, Args... args)
    {
        if constexpr (std::is_void_v<R>)
        {
            std::invoke(function, std::forward<Args>(args)...);
            return completed();
        }
        else
        {
            return completed<R>(std::invoke(function, std::forward<Args>(args)...));
        }
    }

    static task<void> completed()
    {
        co_return;
    }

    template <class Value>
    static task<Value> completed(Value value)
    {
        co_return value;
    }
};
} // namespace pace::proxy
#endif
