# `pace::task`

[简体中文](task.zh.md) · [Runtime](README.md)

## Overview

`task<T>` is the coroutine type of every PACE asynchronous call: a lazy, move-only result with exactly one
consumer.

| Header | Package config |
|:--|:--|
| `<pace/runtime/task.hpp>` (also `<pace/runtime.hpp>`) | always included |

A task does nothing when it is created. Its body starts when it is awaited (`co_await std::move(work)`) or handed
to a context as a root (`io_context::spawn`, `pace::run`, `task_group::spawn`). It carries no executor of its own:
it runs on the context of whoever starts it.

## Synopsis

```cpp
#include <pace/runtime.hpp>

#include <chrono>
#include <string>

using namespace std::chrono_literals;

pace::task<std::string> greet(std::string name) // name is owned by the frame
{
    co_await pace::sleep_for(5ms);
    co_return "Hello, " + name;
}

pace::task<std::size_t> entry()
{
    auto pending = greet("PACE"); // lazy: nothing has run yet
    const auto text = co_await std::move(pending);
    co_return text.size();
}

int main()
{
    return pace::run(entry) == 11 ? 0 : 1;
}
```

## Types

### `task<T>` and `task<void>`

```cpp
template <class T = void>
class [[nodiscard]] task;
template <>
class [[nodiscard]] task<void>;
```

`T` is stored in a `std::optional<T>`, so it must be an object type that `std::optional` accepts; references are
not supported. Both specializations have the same members:

```cpp
using handle_type = std::coroutine_handle<promise_type>;
task() noexcept;
task(task&& other) noexcept;
task& operator=(task&& other) noexcept;
task(const task&) = delete;
task& operator=(const task&) = delete;
~task();
[[nodiscard]] handle_type release() noexcept;
awaiter operator co_await() && noexcept;
```

| Member | Behaviour |
|:--|:--|
| `task()` | An empty task: no coroutine frame. Awaiting it throws `std::logic_error`. |
| move constructor | Takes the frame; the source becomes empty. |
| move assignment | Destroys the frame the destination owned, then takes the source's. |
| `~task()` | Destroys a frame it still owns, with its parameters and locals, without running an unstarted body. It does not wait for anything. |
| `release()` | Empties the task and returns its raw handle (possibly empty). The caller must then resume, complete and destroy the frame exactly once. It neither schedules nor safely detaches the task. |
| `operator co_await() &&` | Moves the frame into an owning `awaiter`. Only an rvalue can be awaited: write `co_await std::move(work)` for a named task. |

There is no lvalue await, `get()`, `result()`, `done()` or conversion to `bool`.

### `task<T>::awaiter`

```cpp
struct [[nodiscard]] awaiter;   // opaque; owns the frame for one co_await
```

The awaiter owns the frame and destroys it when the `co_await` expression ends. It is opaque: its members,
constructors and layout are not part of the API. Awaiting a task:

- completes at once for an empty or already finished frame;
- gives the child the parent's cancellation token (unless the child was bound to its own token by an operation
  boundary), throws `std::system_error` if that token is already cancelled, so the child body never starts, and
  otherwise transfers control to the child (symmetric transfer);
- on resumption throws `std::logic_error` for an empty task, rethrows an exception that escaped the child body,
  throws `std::system_error` if the child's token was cancelled by the time it finished, and otherwise moves the
  result out.

The last rule means a cancellation observed when a child finishes wins over the value it returned, except for result
tasks, below.

### Result tasks

A `task<result<U>>` (see [`result`](../errors.md#result-returning-io)) reports failures through its value instead of
throwing:

- an exception that escapes its body is stored as `result<U>::failure(code)` when it describes the run: a
  `std::system_error` keeps its code, `std::bad_alloc` becomes `not_enough_memory`, `std::length_error`
  `message_size`, `std::invalid_argument` `invalid_argument` and another `std::runtime_error` `io_error`. Any other
  `std::logic_error` and exceptions of other types are rethrown from `co_await`;
- a token already cancelled when it is awaited, or cancelled by the time it finishes, gives
  `result<U>::failure(token error)` instead of throwing.

`co_await pace::as_result(work)` turns any task into such a task.

### `promise_type`

```cpp
// task<T>::promise_type
struct promise_type : detail::promise_base
{
    std::optional<T> value;
    task get_return_object() noexcept;
    template <class U>
    void return_value(U&& result);
};

// task<void>::promise_type
struct promise_type : detail::promise_base
{
    std::size_t root_index = 0; // used only while io_context::spawn owns the frame
    task get_return_object() noexcept;
    void return_void() const noexcept;
};
```

The compiler uses these to build the coroutine. `return_value` constructs `value` from the operand of
`co_return`; a result task's promise also overrides `unhandled_exception` (see [Result tasks](#result-tasks)). The
members of promise types are not part of the API.

### `detail::promise_base`

```cpp
namespace pace::detail
{
struct promise_base
{
    cancellation_token cancellation;
    bool cancellation_bound = false;
    std::coroutine_handle<> continuation = std::noop_coroutine();
    std::exception_ptr exception;
    std::coroutine_handle<> completed_next{};
    void* completion_context = nullptr;
    void (*on_completion)(void*, std::coroutine_handle<>) noexcept = nullptr;
    std::suspend_always initial_suspend() const noexcept;
    void unhandled_exception() noexcept;
    struct final_awaiter;
    final_awaiter final_suspend() const noexcept;
};
} // namespace pace::detail
```

The shared promise base. `initial_suspend` makes every task lazy; `unhandled_exception` stores the escaping
exception for `await_resume`; `final_suspend` resumes `continuation` (the awaiting parent, or nothing for a root).
`cancellation` is the token the frame observes; `this_task::cancellation()` reads it. The other fields are
bookkeeping for `io_context` roots. None of these members is part of the API, and application code does not touch
them: read the token with `this_task::cancellation()`.

### `task_access`

```cpp
struct task_access
{
    template <class T>
    static task<T> bind(task<T> work, cancellation_token token);
    template <class T>
    struct settled;                // an awaiter
    template <class T>
    static settled<T> settle(task<T> work);
};
```

Implementation support for operation boundaries and task groups: `bind` gives an unstarted task its own token,
which it then keeps instead of inheriting its parent's. `settle` awaits a task like `co_await` but keeps the result
it produced even if its token was cancelled by then; a task group uses it so that its own `cancel()` does not
discard the body's value. Use [`with_cancellation`](structured-concurrency.md) or
[`shield`](structured-concurrency.md) instead.

## Functions

### `this_task::cancellation`

```cpp
namespace pace::this_task
{
detail::cancellation_awaiter cancellation() noexcept;
}
```

`co_await pace::this_task::cancellation()` returns a copy of the current task's `cancellation_token` without
suspending and without throwing, even if the token is cancelled. Use it to check `cancelled()` during cleanup
or to pass the token to a custom wait. In a coroutine whose promise has no PACE token the result is an empty token.
The awaiter type `detail::cancellation_awaiter` is opaque and `[[nodiscard]]`.

## Errors

| Situation | Thrown by |
|:--|:--|
| Awaiting an empty or moved-from task | `std::logic_error` from `co_await` |
| The child body throws | The same exception, rethrown from `co_await` |
| The inherited token is cancelled before the child starts, or by the time it finishes | `std::system_error` with the token's code (`std::errc::operation_canceled`, or `std::errc::timed_out` for a deadline) |

An exception escaping a root task (one given to `io_context::spawn`) is not lost: the context records it and stops,
see [`io_context`](io-context.md#errors).

A running context can reuse heap-allocated coroutine frames up to 4 KiB. Its run thread retains at most
128 KiB of frames and releases them when `run()` returns. Frames that the compiler requests with
extended alignment use the standard aligned allocator. The pool is disabled in PACE's sanitizer builds and when
the compiler reports enabled AddressSanitizer, UndefinedBehaviorSanitizer or MemorySanitizer instrumentation.
The frame ownership rules apply when tasks are created or destroyed across threads.

## Threads and concurrency

A task is not tied to a thread until it starts; from then on it runs on the context that resumed it. Awaiting a
task does not switch threads and does not promise a scheduler turn: a child that finishes without suspending
continues straight into its parent. Everything a task awaits must belong to the context it runs on.

A task has one consumer. Awaiting it consumes it; there is no way to await the same task twice or from two
coroutines.

## Lifetime and ownership

- Arguments passed by value (`std::string`, `tcp::stream`, …) are moved into the coroutine frame and live until the
  task finishes or is destroyed.
- References, pointers, `std::span` and `std::string_view` parameters are borrowed: the frame does not keep the
  object alive, so the referenced object must outlive the task.
- A lambda coroutine's captures live in the closure object, not in the frame. Calling a temporary capturing lambda
  (`[x] () -> task<void> { … }()`) leaves the task pointing at a destroyed closure. Pass the lambda itself to an API
  that owns it (`pace::run`, `with_options`, `task_group::spawn`), or use a named coroutine function with value
  parameters.
- Destroying a task that has not started is safe. Destroying a frame that is suspended inside a registered wait is
  not a way to cancel it: request cancellation and let it finish instead.

## Limits and defaults

| Item | Value |
|:--|:--|
| Default `T` | `void` |
| Consumers per task | 1 |
| Supported `T` | object types accepted by `std::optional<T>` |

## See also

- [`io_context`](io-context.md): running root tasks, timers and readiness waits
- [`pace::run`](run.md): run one task to completion from `main`
- [Structured concurrency](structured-concurrency.md): tokens, deadlines and task groups
- [Tutorial: tasks and timers](../../tutorial/04-tasks-and-timers.md)
- [Ownership](../../explanation/ownership.md)
