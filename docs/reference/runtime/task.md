# `pace::task`

[简体中文](task.zh.md) · [Runtime](README.md)

## Overview

`pace::task<T>` is a lazy, move-only coroutine with one consumer. It produces a value of type `T` or,
for `task<void>`, signals completion.

| Header | Target | Build option |
|:--|:--|:--|
| `<pace/runtime/task.hpp>` (also `<pace/runtime.hpp>`) | `pace_runtime` | always included |

Calling a coroutine evaluates its arguments and creates the task. Its body starts only when a consumer
awaits it or a context runs it. Choose how to start it based on who needs the result.

| Call | What happens |
|:--|:--|
| `co_await std::move(work)` | Runs a child on the caller's context and delivers its result to the awaiting coroutine. |
| `io.spawn(std::move(work))` | Schedules a `task<void>` as a root owned by `io`. The body never runs inline in `spawn`. |
| `pace::run(std::move(work))` | Runs the entry on a fresh context and returns its result to the synchronous caller. |
| `group.spawn(std::move(work))` | Schedules a child with the group's token and returns a `join_handle<T>`. |

## Synopsis

```cpp
#include <pace/runtime.hpp>

#include <chrono>
#include <cstddef>
#include <string>
#include <utility>

using namespace std::chrono_literals;

pace::task<std::string> greet(std::string name) // The frame owns name.
{
    co_await pace::sleep_for(5ms);
    co_return "Hello, " + name;
}

pace::task<std::size_t> entry()
{
    auto pending = greet("PACE"); // The timer has not started yet.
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

Both forms expose the following members. For a value task, `co_return` constructs a `T` in the frame and
`co_await` moves it out. For `task<void>`, use `co_return;` or let the coroutine body reach its end.

```cpp
struct promise_type;
struct [[nodiscard]] awaiter;
using handle_type = std::coroutine_handle<promise_type>;

task() noexcept = default;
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
| `task()` | Creates an empty task with no coroutine frame. |
| Move constructor | Takes the frame and leaves the source empty. |
| Move assignment | Destroys the destination's previous frame and takes the source's frame. Self-assignment has no effect. |
| `~task()` | Destroys any frame it still owns. It never starts the body or waits for completion. |
| `release()` | Returns the raw handle, possibly empty, and empties the task. For a nonempty handle the caller assumes responsibility for running the coroutine to completion and destroying the frame exactly once. This call does no scheduling. |
| `operator co_await() &&` | Transfers the frame to the awaiter. Await a temporary directly or move a named task with `co_await std::move(work)`. |

There is no lvalue await, `get()`, `result()`, `done()` or conversion to `bool`.

### `task<T>::awaiter`

The awaiter owns the child frame for one `co_await`. Its only supported use is through the await expression.

1. The child inherits the parent's cancellation token unless an operation boundary has bound its own token.
   If the token is already cancelled, the body never starts.
2. The awaiting coroutine becomes the child's continuation. Control transfers directly to the child.
3. When the child reaches its final suspension, control returns to the parent. The awaiter rethrows a stored
   exception first, then checks cancellation before delivering a value or completing a `void` await.
4. The temporary awaiter destroys the child frame at the end of the full expression containing `co_await`.

For an empty task the await fails immediately. [Result tasks](#result-tasks) report cancellation and certain
failures through their return value.

### `promise_type`

The compiler creates a `promise_type` in the coroutine frame. Initial suspension makes the task lazy.
The promise records the outcome and stays alive through final suspension until the owner destroys the frame.
Its members and layout are internal.

A root passed to [`io_context::spawn`](io-context.md#io_context) has no awaiting parent. At final suspension
it notifies its context. The context processes completed roots after dispatch, checks for exceptions and
destroys their frames. It also destroys any roots it still owns when the context itself is destroyed.

[`pace::run`](run.md) and [`task_group::spawn`](structured-concurrency.md#task_group) use a `task<void>`
root to await the supplied task and record its outcome. This lets the supplied task return a value to
`run` or a join handle.

### Result tasks

A `task<result<U>>` returns a [`result<U>`](../errors.md#result-returning-io) on success or a recognised
failure. If the token is cancelled before the body starts or at the final cancellation check, the await
returns `result<U>::failure(token.error())`. That check takes precedence over a stored value, including
a failure value. An exception outside the mapping below still propagates.

| Exception escaping the coroutine body | Error in the result |
|:--|:--|
| `std::system_error` | Its code and category |
| `std::bad_alloc` | `std::errc::not_enough_memory` |
| `std::length_error` | `std::errc::message_size` |
| `std::invalid_argument` | `std::errc::invalid_argument` |
| Other `std::runtime_error` | `std::errc::io_error` |

## Functions

### `pace::as_result`

```cpp
// Member of pace::as_result_t
template <class T>
task<result<T>> operator()(task<T> operation) const;
```

Use `co_await pace::as_result(std::move(work))` to consume an existing `task<T>` and receive a `result<T>`.
This also works for `task<void>`. The adapter is lazy. Argument evaluation and task creation can still throw
before there is a task to await.

### `this_task::cancellation`

```cpp
namespace pace::this_task
{
detail::cancellation_awaiter cancellation() noexcept;
}
```

`co_await pace::this_task::cancellation()` returns a copy of the current task's `cancellation_token` without
suspending or throwing, even during cancellation. Use `cancelled()` during cleanup or pass the token to
a custom wait. A coroutine whose promise has no PACE token receives an empty token. The awaiter is opaque.

Use [`with_cancellation` or `shield`](structured-concurrency.md) to change how an operation observes
cancellation. The runtime handles token binding and task group completion internally.

## Errors

| Situation | Outcome |
|:--|:--|
| Awaiting an empty or moved-from task | `std::logic_error`, including for a result task |
| An exception escapes a child | `co_await` rethrows it unless a [result task](#result-tasks) converts it to an error code. |
| The child's token is cancelled | `std::system_error` or a failed result with `std::errc::operation_canceled`, or `std::errc::timed_out` for a deadline |

An exception escaping a root normally stops the context. [`io_context::run`](io-context.md#errors) rethrows
the first recorded error after draining. During shutdown the context ignores `operation_canceled` from
a root. [`pace::run`](run.md) still reports cancellation of its entry to the caller.

## Threads and concurrency

A task has no executor of its own. Awaiting it does not switch threads or guarantee a scheduler turn.
A child that completes without suspending transfers control straight back to its parent. Operations bound
to an `io_context` must run on that context.

Awaiting a task consumes it. Use a [task group](structured-concurrency.md#task_group) to run independent
tasks concurrently.

## Lifetime and ownership

- The coroutine frame owns its by-value parameters until the frame is destroyed.
- References, pointers, `std::span` and `std::string_view` borrow their targets. Keep the referenced objects
  alive for as long as the task uses them, including across suspensions.
- A coroutine lambda keeps its captures in the closure. Calling a temporary capturing lambda and saving its
  task can leave a dangling reference to the closure. Pass the lambda itself to `pace::run`, `with_options`
  or `task_group::spawn`, or pass values to a named coroutine function.
- An unstarted task can be discarded safely. To stop a task suspended in a registered wait, request cancellation
  and let it finish.

A running context can reuse storage for small coroutine frames. Its [resource profile](io-context.md#resource-profiles)
sets the cache budget shared with eligible allocator nodes. The run thread releases cached storage when
`run()` exits. Larger frames and frames requiring extended alignment bypass the cache. Sanitizer builds disable it.

## Limits and defaults

| Item | Value |
|:--|:--|
| Default `T` | `void` |
| Consumers per task | 1 |
| Non-`void` result | An object type accepted by `std::optional<T>` and implicitly constructible from `T&&`. References are unsupported. |
| Largest cacheable frame | 4 KiB |
| Frame cache budget per reactor | 32 KiB for `low_memory`, 128 KiB for the other profiles |

## See also

- [`io_context`](io-context.md) for running root tasks, timers and readiness waits
- [`pace::run`](run.md) for running a task to completion from `main`
- [Structured concurrency](structured-concurrency.md) for tokens, deadlines and task groups
- [Tasks and timers tutorial](../../tutorial/04-tasks-and-timers.md)
- [Ownership](../../explanation/ownership.md)
