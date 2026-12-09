# Synchronization

[简体中文](sync.zh.md) · [Runtime](README.md)

## Overview

Coroutine synchronization for tasks on one context: `async_mutex`, a FIFO mutex that a task can hold across
suspensions, and `async_event`, an auto-reset event for one waiting task. Both suspend the waiting coroutine instead
of blocking the thread, resume it through the context's ready queue, never inline, and follow the runtime's
cancellation rules: a waiter ends with its token's error or with `operation_canceled` once the context stops.

| Header | Package config |
|:--|:--|
| `<pace/runtime/sync.hpp>` (also `<pace/runtime.hpp>`) | always included |

They are for state that one context owns, such as a multiplexed connection: many tasks write frames to one
transport and each frame must leave in one piece, or a stream's reader waits for the data that the connection's
frame reader delivers. Neither is thread-safe; between contexts use a [`channel`](cross-context.md#channel).

| Need | Use |
|:--|:--|
| Tasks take turns at a resource across `co_await`s (one writer at a time on a shared transport) | `async_mutex` |
| One task waits until another tells it to look again (data arrived, room was made) | `async_event` |
| Values pass from producers to one consumer, possibly on other threads | [`channel<T>`](cross-context.md#channel) |

## Synopsis

```cpp
#include <pace/runtime.hpp>

#include <chrono>
#include <iostream>
#include <string>

using namespace std::chrono_literals;

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::async_mutex mutex(io);
            pace::async_event done(io);
            std::string order;
            int left = 3;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    for (const char name : {'a', 'b', 'c'})
                    {
                        (void)group.spawn(
                            [&, name]() -> pace::task<void>
                            {
                                auto held = co_await mutex.scoped_lock(); // turns in arrival order
                                order += name;
                                co_await pace::sleep_for(1ms); // still held while suspended
                                order += name;
                                if (--left == 0)
                                {
                                    done.set();
                                }
                            }
                        );
                    }
                    co_await done.wait(); // a set() that came first would be remembered
                }
            );
            std::cout << order << '\n'; // aabbcc
        }
    );
}
```

## Types

### `async_mutex`

```cpp
class async_mutex
{
public:
    class guard;
    class lock_awaiter;        // co_await: void, with the mutex held
    class scoped_lock_awaiter; // co_await: guard

    explicit async_mutex(io_context& owner) noexcept;
    ~async_mutex();
    async_mutex(const async_mutex&) = delete;
    async_mutex& operator=(const async_mutex&) = delete;

    [[nodiscard]] lock_awaiter lock() noexcept;
    [[nodiscard]] scoped_lock_awaiter scoped_lock() noexcept;
    [[nodiscard]] bool try_lock() noexcept;
    void unlock() noexcept;
};
```

A mutex for coroutines on `owner`. A task may hold it across any number of suspensions; others that want it wait in
a queue, in the order in which they called `co_await lock()`. The awaiters are opaque and `[[nodiscard]]`: await
the returned object at once.

| Member | Behaviour |
|:--|:--|
| `async_mutex(owner)` | An unlocked mutex. Allocates nothing. |
| `co_await lock()` | Completes with the mutex held. A free mutex is taken at once, without suspending. Otherwise the task joins the back of the queue and resumes once the mutex was handed to it. Throws `std::logic_error` on a thread that does not run `owner`, `operation_canceled` once `owner` stopped (even for a free mutex), and, for a task that waits, the task token's error when it is cancelled first. |
| `co_await scoped_lock()` | As `lock()`, returning a `guard` that unlocks the mutex. |
| `try_lock()` | Takes the mutex if nobody holds it and returns whether it did. Never waits, and never overtakes a waiter: while one is queued or has been handed the mutex, it returns `false`. |
| `unlock()` | Hands the mutex to the oldest waiter, or frees it when nobody waits. The waiter holds the mutex from here on and its resumption is queued on `owner`: it runs on a later turn, never inside `unlock()`. Unlocking a mutex that is not held is undefined; debug builds assert. |
| `~async_mutex()` | Resumes every waiter with `operation_canceled`, the waiter it was just handed to included, which then does not touch the destroyed mutex. Destroying a mutex that a running task holds is undefined: unlocking it afterwards uses a destroyed object. |

**Cancellation.** A waiter whose token is cancelled leaves the queue and its `co_await` throws the token's error
(`operation_canceled`, or `timed_out` for a deadline); the mutex and the other waiters are unaffected. A waiter that
was handed the mutex but is cancelled before it resumes passes the mutex on to the next waiter and throws, so a
cancellation never leaves the mutex held by a task that gave up. When `owner` stops, every waiter resumes with
`operation_canceled`. A task whose token is already cancelled still takes a free mutex, like any operation that can
complete without suspending; only a wait observes the token.

### `async_mutex::guard`

```cpp
class [[nodiscard]] async_mutex::guard
{
public:
    guard() noexcept;
    guard(async_mutex& mutex, std::adopt_lock_t) noexcept;
    guard(guard&& other) noexcept;
    guard& operator=(guard&& other) noexcept;
    ~guard();

    void unlock() noexcept;
    [[nodiscard]] bool owns_lock() const noexcept;
};
```

Owns one lock of an `async_mutex` and unlocks it when destroyed, also while an exception unwinds. Move-only. A
default-constructed or moved-from guard owns nothing; `guard(mutex, std::adopt_lock)` adopts a lock that
`try_lock()` or `lock()` took. Move assignment unlocks the mutex the guard owned first. `unlock()` releases early and
does nothing for an empty guard; `owns_lock()` says whether it still holds the lock.

### `async_event`

```cpp
class async_event
{
public:
    class wait_awaiter; // co_await: void

    explicit async_event(io_context& owner) noexcept;
    ~async_event();
    async_event(const async_event&) = delete;
    async_event& operator=(const async_event&) = delete;

    [[nodiscard]] wait_awaiter wait() noexcept;
    void set() noexcept;
};
```

An auto-reset event for one waiting coroutine on `owner`: a flag that `set()` raises and a completed `wait()` lowers.
It suits a single consumer that re-checks its condition after each wake-up (`while (!ready()) co_await
event.wait();`), so a stale signal costs one extra check and a missed one cannot happen.

| Member | Behaviour |
|:--|:--|
| `async_event(owner)` | An event that is not set. Allocates nothing. |
| `co_await wait()` | Completes at once, without suspending, if the event is set, and clears it. Otherwise it suspends until `set()`. Throws `std::logic_error` on a thread that does not run `owner` or while another `wait()` is pending (one that `set()` woke counts until it runs), `operation_canceled` once `owner` stopped (even for a set event), and, for a task that waits, the task token's error when it is cancelled first. |
| `set()` | Wakes the pending `wait()`, whose resumption is queued on `owner` and never runs inside `set()`, or sets the event for the next `wait()`. Setting a set event changes nothing: two sets before a wait are one signal. |
| `~async_event()` | Resumes a pending waiter with `operation_canceled`, one that `set()` already woke but that has not run yet included. |

**Cancellation.** A cancelled wait throws its token's error and leaves the event as it was. A wait that `set()` woke
but that is cancelled before it resumes throws and sets the event again, so the signal goes to the next `wait()`
instead of being lost. When `owner` stops, a pending wait resumes with `operation_canceled`.

## Example: frames from many tasks on one stream

A multiplexed protocol (smux, yamux, HTTP/2-style framing) writes each frame as a header and a payload. Two
`write_all` calls are two suspensions, and another task's frame must not land between them. The stream here can be
a `tcp::stream`, a `tls::stream` or any type with `write_all(std::span<const std::byte>)` and `context()`; the test
that runs this snippet uses a stream that accepts one byte per turn and checks that every frame arrives whole.

<!-- snippet: sync-frame-writer -->
```cpp
// Many tasks send frames over one stream. A frame is a header and a payload written separately; the mutex keeps
// another task's frame from landing between them while a write_all is suspended.
template <class Stream>
class frame_writer
{
public:
    explicit frame_writer(Stream& stream)
        : stream_(stream)
        , sending_(stream.context())
    {
    }

    pace::task<void> send(std::uint8_t channel, std::span<const std::byte> payload)
    {
        if (payload.size() > 0xffff)
        {
            throw std::length_error("frame payload too long");
        }
        const std::array header{
            static_cast<std::byte>(channel),
            static_cast<std::byte>(payload.size() >> 8),
            static_cast<std::byte>(payload.size() & 0xff),
        };
        auto held = co_await sending_.scoped_lock(); // senders take turns in the order they arrive
        co_await stream_.write_all(header);
        co_await stream_.write_all(payload);
    }

private:
    Stream& stream_;
    pace::async_mutex sending_;
};
```

## Errors

| Error | When |
|:--|:--|
| `std::logic_error` | `lock()`, `scoped_lock()` or `wait()` awaited on a thread that does not run the owner; a second `wait()` while one is pending or woken but not yet running |
| `std::system_error`, `operation_canceled` | The owner stopped (a wait in progress, or one started afterwards); a waiting task's token was cancelled; the mutex or event was destroyed while the task waited |
| `std::system_error`, `timed_out` | A waiting task's deadline passed |

`try_lock()`, `unlock()` and `set()` do not throw. Like `io_context::cancel`, they call `std::terminate` if the
context's ready queue cannot grow to queue a waiter's resumption.

## Threads and concurrency

| Call | From |
|:--|:--|
| constructors | any thread |
| `co_await lock()`, `co_await scoped_lock()`, `co_await wait()` | a coroutine on the owner's thread |
| `try_lock()`, `unlock()`, `set()`, `guard` members, destructors | the owner's thread, or any thread while no thread runs the owner |

Neither type is thread-safe: they have no internal lock, and the owner's single thread is what makes them correct.
A call from another thread while the owner runs is undefined: among other things, the resumption of the waiter it
should wake is dropped, and that task never runs again. Debug builds assert that the non-awaiting members run on
the owner's thread or while no thread runs the owner.
To wake a task from another thread, send it a value through a [`channel`](cross-context.md#channel), or
[`post`](io-context.md) a callback to the owner that calls `set()`.

## Lifetime and ownership

- **Waiters live in their own frames.** The queue links the awaiters in the waiting coroutines' frames; the queue
  itself allocates nothing. A task whose token can be cancelled (every `task_group` child, every task under a
  deadline) registers with the owner's `on_cancel` while it waits, as every runtime wait does, and that
  registration allocates; it also delivers the owner's stop. For waiters without such a token, a mutex or event
  registers once, the first time one waits, and keeps that registration for the owner's stop until it is destroyed.
- **The object must outlive its users.** A task that holds the mutex, or a guard, must not outlive it. Destroying a
  mutex or an event with waiters is allowed: they resume with `operation_canceled`.
- **A context that is destroyed takes its waiters with it.** A frame destroyed while it waits (its context is torn
  down without resuming it) leaves the queue; one that had been handed the mutex passes it on, and one that `set()`
  had woken sets the event again.

## Limits and defaults

| Item | Value |
|:--|:--|
| Waiters per `async_mutex` | unbounded, served first in, first out |
| Waiters per `async_event` | 1 |
| Signals an `async_event` remembers | 1 (auto-reset) |
| Fairness | strict FIFO; `unlock()` hands over, so no later `lock()` or `try_lock()` overtakes a waiter |

## See also

- [Structured concurrency](structured-concurrency.md): tokens, deadlines and task groups, which cancel waiters
- [Cross-context communication](cross-context.md): `channel`, for values and wake-ups between threads
- [`io_context`](io-context.md): the ready queue and `stop()`
