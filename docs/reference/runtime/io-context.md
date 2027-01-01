# `pace::io_context`

[简体中文](io-context.zh.md) · [Runtime](README.md)

## Overview

An `io_context` is one reactor run by one thread: it owns a native I/O backend, the queues of ready coroutines
and posted callbacks, and the timers of the tasks it runs.

| Header | Package config |
|:--|:--|
| `<pace/runtime/io_context.hpp>` (also `<pace/runtime.hpp>`) | always included |
| `<pace/runtime/platform.hpp>` (also `<pace/runtime.hpp>`) | always included |
| `<pace/runtime/resource_profile.hpp>` (also `<pace/runtime.hpp>`) | always included |

Most programs never create one directly: [`pace::run`](run.md) makes a fresh context for one entry task, and
[`pace::runtime`](runtime.md) owns one per worker. Create an `io_context` yourself to control its thread and its
lifetime. Sockets, listeners, timers and waits all belong to exactly one context.

Posts, timers and cancellation callbacks can move-capture resources such as a `std::unique_ptr`. The queue owns each callback until dispatch or cancellation.

## Synopsis

```cpp
#include <pace/runtime.hpp>

#include <chrono>

using namespace std::chrono_literals;

pace::task<void> tick(pace::io_context& io)
{
    co_await io.sleep_for(10ms);
    io.stop(); // run() returns once the queues have drained
}

int main()
{
    pace::io_context io;
    auto guard = io.call_after(1s, [&io] { io.stop(); }); // keep the handle to keep the timer armed
    io.spawn(tick(io));
    io.run();
}
```

## Types

### Resource profiles

`resource_profile` selects budgets and wake behavior for one context. The choice is independent of the I/O backend.
`default_resource_profile()` returns the default compiled into the runtime library. Set it with
[`--resource_profile`](../build-options.md) or pass a profile when constructing a context or worker runtime.
`pace::run` uses the build default. `to_string(resource_profile)` gives the Xmake spelling.

| Profile | Xmake value | Behavior |
|:--|:--|:--|
| `resource_profile::throughput` | `throughput` (default) | Keeps the largest caches and batches for sustained traffic. |
| `resource_profile::balanced` | `balanced` | Keeps the throughput frame cache while limiting storage held by many connections and ports. Useful for bursts separated by short quiet periods. |
| `resource_profile::low_memory` | `low-memory` | Minimizes retained buffers. Repeated bursts may require extra copies and allocations. |
| `resource_profile::low_cpu` | `low-cpu` | For CPU-limited hosts. Reduces wakeups, timer operations, UDP allocation and DNS socket calls. |

| Resource | throughput | balanced | low-memory | low-cpu |
|:--|--:|--:|--:|--:|
| Frame cache per reactor | 128 KiB | 128 KiB | 32 KiB | 128 KiB |
| Cache inspection interval per worker | 2 s | 1 s | 500 ms | 4 s |
| Linux QUIC native batch receive slots, 64 KiB each | 8 | 4 | 2 | 8 |
| Additional QUIC send blocks per worker during bursts, 64 KiB each | 8 | 8 | 0 | 8 |
| Completed QUIC packet buffers per port, up to 2 KiB each | 64 | 32 | 8 | 64 |
| Idle HTTP/3 nodes per connection-local pool | 16 | 8 | 2 | 16 |
| Idle HTTP/3 nodes per shared server pool on each worker | 64 | 64 | 0 | 64 |
| Largest fraction of UDP capacity eligible for compaction | off | 1/16 | 1/4 | 1/4 for the default 64 KiB |
| Reuse the default UDP receive window per thread | no | no | yes | yes |
| Cleartext HTTP/2 read scratch, 64 KiB | per connection | shared | shared | per connection |
| Immediately release empty HTTP/2 buffers over 16 KiB once drained | no | no | yes | no |
| TLS input after a full copy | keep | return | return | keep |
| Initial WebSocket read-ahead | 8 KiB | 4 KiB | 2 KiB | 8 KiB |
| Consecutive small WebSocket data frames before shrinking read-ahead | 16 | 4 | fixed size | 16 |
| Queued DNS-over-TCP requests per write | 1 | 4 | 1 | 8 |
| DNS-over-TCP read-ahead for queued replies | off | off | off | 4 KiB |

Small coroutine frames and eligible allocator nodes share the frame cache. The cache uses 29 size classes
from 32 through 4,096 bytes, with four equal steps between consecutive powers of two. The budget
counts the rounded capacity of idle blocks. Larger allocations bypass the cache. Sanitizer builds disable it.
A worker grows the pool on demand up to its budget. A free block must remain unused for a full
inspection interval before the worker can release it. The worker spreads reclamation over multiple
turns and wakes even when open connections are quiet. Once the caches drain, the worker stops waking
for maintenance. The allocator decides when released pages leave the process's resident set.

Applications that manage their own allocator can call `this_context().set_idle_reclaimer(fn)` from
a worker startup callback. The function must be a brief, nonblocking `void() noexcept` function.
The worker calls it inline at most once when a sweep finishes draining all watched caches and
the worker can wait with an empty inbox. Ready work takes priority. A new cache registration,
replacement of the callback or disabling it cancels a pending call. Registration schedules no timer. The default is disabled. Measure latency on the next burst before enabling
a costly allocator purge.

The same worker clock ages reusable protocol storage. HTTP/1 retains at most one completed pipeline
batch per worker. On transports with posted reads, an isolated bodyless header of at most 192 bytes
can select a 240-byte receive window. Sustained pipelines grow the window again. A posted receive
owns its buffer until completion, even while the connection is quiet.

HTTP/2 can release empty parser and output storage after a quiet interval once all streams and writes
drain. HTTP/2 and HTTP/3 retire unused response metadata independently of each connection's
compression state. On the server, each worker shares three pools of empty HTTP/3 nodes across
connections, one each for requests, QUIC stream handles and HTTP/3 framing. The priority scheduler
keeps its own pool per connection. Clients and low-memory servers keep all four pools per connection.
Only storage from destroyed nodes is reused. The pools grow on demand.

HTTP/3 stream nodes and QUIC send nodes shrink according to the minimum spare
count observed over the interval. The QUIC packet history and frame pools each retain at most 2,048
vacant nodes per worker. Both grow on demand and release payloads before reusing the storage.
Native QUIC sends draw from four 64 KiB blocks per worker, up to
two per port. Deep queues of full-sized packets can draw on the shared burst reserve above. Blocks
are allocated on demand and remain live while any packet references them. In profiles with a burst
reserve, a sustained run of full-sized STREAM packets can share a temporary 64 KiB block when the
reserve is busy. At most one such block starts per 44 queued datagrams. These blocks are released
after the flight, outside the idle cache. Other packets can still use individual buffers. Queue
limits and pacing remain unchanged.

QUIC single-packet and multishot receive paths keep their own buffers. Idle pool budgets do not cap active
streams, queued packets or flow-control windows. Other allocations also contribute to process memory.

UDP `receive` and `async_exchange` can compact a returned payload when capacity is at least 4 KiB and the
length is within the fraction shown. With a 64 KiB window, low-memory and low-cpu copy up to 16 KiB into
a right-sized result and reuse one spare window per thread. A readiness wait can give the window back.
IOCP and io_uring keep submitted buffers until completion. Large packets take ownership of the window.
The receive limit, truncation flag and caller-provided buffers stay unchanged.

Balanced and low-memory return the HTTP/2 TCP scratch after each synchronous read batch. Low-memory
also releases large, empty parse and output buffers after the last stream and write have drained.
TLS `read_some` in both profiles returns a fully copied input record to a worker spare. Partial reads
and borrowed views keep their storage until consumed or invalidated by the next read.

WebSocket counts data frames that fit the initial size including a 14-byte header allowance. Control frames
do not count. Balanced trims its send buffer after four small writes. Low-memory keeps a 2 KiB read-ahead
for normal data frames, reads larger payloads directly into message storage and drops oversized send storage
when the write finishes. Repeated bursts can cost more allocations. DNS batches only requests already waiting,
with a 16 KiB cap on combined frames. A larger query travels alone. Low-cpu starts a TCP read with a
512-byte buffer or a 4 KiB window for multiple pending queries. It completes larger replies separately.

With low-cpu, cross-thread submissions wake the poller only as the reactor prepares to block or is blocked.
HTTP/1 cancels its send check after the last active write. Short plain TCP responses on readiness backends
can complete without arming a timer. Partial or blocked writes retain the send timeout. See the
[profile benchmarks](../../../benchmarks/components.md#resource-profiles) for CPU time per operation,
throughput, tail latency and resident memory. The profile sets no hard CPU quota.

### `io_context`

```cpp
class io_context
{
public:
    explicit io_context(io_backend selected = io_backend::automatic);
    io_context(io_backend selected, resource_profile profile);
    [[nodiscard]] runtime* worker_runtime() const noexcept;
    [[nodiscard]] io_backend backend() const noexcept;
    [[nodiscard]] resource_profile profile() const noexcept;
    void set_idle_reclaimer(void (*reclaim)() noexcept);
    ~io_context();
    io_context(const io_context&) = delete;
    io_context& operator=(const io_context&) = delete;

    [[nodiscard]] std::shared_ptr<void> local_state(
        std::shared_ptr<const void> key,
        pace::unique_function<std::shared_ptr<void>()> create
    );
    [[nodiscard]] void* find_local_state(const void* key);
    void spawn(task<void> work);
    void post(pace::unique_function<void()> work);
    void run();
    void stop() noexcept;
    [[nodiscard]] bool stopped() const noexcept;
    [[nodiscard]] static io_context* current() noexcept;
    void release_socket(native_socket_type fd) noexcept;
    void cancel(native_socket_type fd) noexcept;

    class timer_handle;
    [[nodiscard]] timer_handle call_at(std::chrono::steady_clock::time_point deadline, pace::unique_function<void()> callback);
    template <class Rep, class Period>
    [[nodiscard]] timer_handle call_after(std::chrono::duration<Rep, Period> duration, pace::unique_function<void()> callback);

    class cancellation_handle;
    [[nodiscard]] cancellation_handle on_cancel(cancellation_token, pace::unique_function<void(std::error_code)>);

    struct io_awaiter;
    io_awaiter wait_readable(native_socket_type fd) noexcept;
    io_awaiter wait_writable(native_socket_type fd) noexcept;
    io_awaiter wait_ready(native_socket_type fd) noexcept;
#ifdef _WIN32
    struct handle_awaiter;
    handle_awaiter wait_handle(HANDLE object) noexcept;
#endif

    struct timer_awaiter;
    template <class Rep, class Period>
    timer_awaiter sleep_for(std::chrono::duration<Rep, Period> duration) noexcept;

    struct yield_awaiter;
    yield_awaiter yield() noexcept;
};
```

The context is neither copyable nor movable.

#### Construction and destruction

| Member | Behaviour |
|:--|:--|
| `io_context(selected)` | Creates the poller for `selected`; `automatic` consults `PACE_IO_BACKEND` first (see [I/O backends](io-backends.md)). Throws `std::system_error` when the native poller cannot be created or the backend is unavailable (`std::errc::not_supported`), `std::invalid_argument` for an unknown `PACE_IO_BACKEND`. |
| `io_context(selected, profile)` | Overrides the build default for this context. An unknown profile throws `std::invalid_argument`. |
| `profile()` | Returns the immutable profile. Thread-safe. |
| `set_idle_reclaimer(reclaim)` | Replace this worker's optional allocator callback. Pass `nullptr` to disable it. Calling outside the running context throws `std::logic_error`. |
| `worker_runtime()` | The [`runtime`](runtime.md) that owns this context as one of its workers, or `nullptr` for a standalone context. |
| `backend()` | The backend actually in use: never `automatic`. |
| `~io_context()` | Requests stop, cancels registered waits, then destroys queued tasks and callbacks, the root frames it still owns and its `local_state` services, in that order. Unstarted bodies are not run. It does not join a thread: `run()` must have returned first. |

#### Submitting and running work

| Member | Behaviour |
|:--|:--|
| `spawn(work)` | Takes ownership of a root task and schedules it. The body never runs inline inside `spawn`. An empty task is ignored. Thread-safe, before or during `run()`. Throws `std::system_error(operation_canceled)` once the context is stopped. |
| `post(work)` | Queues a callback to run on this context, never inline. Thread-safe. Throws `std::invalid_argument` for an empty function and `std::system_error(operation_canceled)` once stopped. |
| `run()` | Runs the context on the calling thread until `stop()` is requested and the queued work has drained, then rethrows the first recorded error. An idle context keeps waiting: there is no work guard and no "run until out of work". Throws `std::logic_error` when this thread is already running a context (nested run), when another thread is running this one, or when this context has run before. |
| `stop()` | Requests a permanent stop. Thread-safe, idempotent, does not wait. It wakes the poller; it does not close sockets. |
| `stopped()` | Whether stop was requested. Thread-safe. `true` does not mean `run()` has returned. |
| `current()` | The context `run()` is executing on the calling thread, or `nullptr`. |

When stop is requested the context cancels socket operations, readiness waits and timers (they resume with
`operation_canceled`), dispatches its `on_cancel` registrations, discards pending callback timers, and keeps
running ready coroutines and posted callbacks until all queues are empty. Coroutines resumed during this drain
observe the stop and should finish; `spawn` and `post` already refuse new work. A context cannot be restarted.

#### Context-local services

| Member | Behaviour |
|:--|:--|
| `local_state(key, create)` | Returns the service stored under the address `key.get()`, calling `create` to make it the first time. The context keeps both `key` and the value until it is destroyed; values may own sockets. Throws `std::invalid_argument` for a null key, an empty `create` or a null result, and `std::system_error(operation_canceled)` once stopped. |
| `find_local_state(key)` | Returns the stored value for `key`, or `nullptr`, without touching reference counts. The pointer stays valid until the context is destroyed. Throws `std::system_error(operation_canceled)` once stopped. |

Both must be called from the thread running this context (otherwise `std::logic_error`). They exist for bounded
per-context services such as connection pools, not per-request data. The runtime-wide counterpart is
[`runtime::shared_state`](runtime.md).

#### Raw descriptors

| Member | Behaviour |
|:--|:--|
| `cancel(fd)` | Unregisters the descriptor's pending waits and resumes them with `operation_canceled`. Does nothing for an unknown descriptor. It does not close the descriptor or stop the context, and the descriptor can be awaited again. |
| `release_socket(fd)` | `cancel(fd)` and then drops the backend's registration for it. It accepts any descriptor you awaited, not only sockets. Call it immediately before closing a raw descriptor; see [closing an awaited descriptor](#closing-an-awaited-descriptor). |

Both are `noexcept`, because they are meant for close and destructor paths, and must run on the context's thread, or
while no thread is running it (before `run()` or after it returns). From another thread, `post` a callback that
calls them. PACE's own socket types do this for you. Resuming the waits may need memory for the ready queue; if
that allocation fails, `std::terminate` is called.

### `io_context::timer_handle`

```cpp
class timer_handle
{
public:
    timer_handle() noexcept = default;
    ~timer_handle();
    timer_handle(timer_handle&&) noexcept;
    timer_handle& operator=(timer_handle&&) noexcept;
    timer_handle(const timer_handle&) = delete;
    timer_handle& operator=(const timer_handle&) = delete;
    void cancel() noexcept;
};
```

The owner of one callback timer made by `call_at` or `call_after`. The timer stays armed while the handle exists.
`cancel()`, the destructor and move assignment onto an armed handle disarm it and destroy the callback (with its
captures) at once. A handle may outlive its context; cancelling it then does nothing.

### `io_context::cancellation_handle`

```cpp
class cancellation_handle
{
public:
    cancellation_handle() noexcept = default;
    ~cancellation_handle();
    cancellation_handle(cancellation_handle&&) noexcept;
    cancellation_handle& operator=(cancellation_handle&&) noexcept;
    cancellation_handle(const cancellation_handle&) = delete;
    cancellation_handle& operator=(const cancellation_handle&) = delete;
    void cancel() noexcept;
};
```

The owner of one `on_cancel` registration. `cancel()`, the destructor and move assignment onto a live handle
unregister the callback; a callback that has not run by then never runs. A handle may outlive its context.

### `io_context::io_awaiter`, `timer_awaiter`, `yield_awaiter`

```cpp
struct [[nodiscard]] io_awaiter;      // opaque
struct [[nodiscard]] timer_awaiter;   // opaque
struct [[nodiscard]] yield_awaiter;   // opaque
```

The results of `wait_*`, `sleep_for` and `yield`. They are opaque: the only supported use is to `co_await` the
returned object once, immediately, on the owning context, and never to move it while it is suspended. Their
members, constructors and layout are not part of the API. They are `[[nodiscard]]`, so a call whose `co_await` was
forgotten warns.

- `wait_*` and `sleep_for`: if the context is already stopped, the await fails with `operation_canceled` without
  suspending. Otherwise the wait takes the awaiting task's token, fails at once if it is already cancelled, and
  fails with the token's error if it is cancelled while suspended, or with `operation_canceled` if the context stops.
- `yield`: always suspends and puts the coroutine at the back of the ready queue; resuming throws if the task's
  token is cancelled or the context is stopped.

### `scheduler_access`

```cpp
struct scheduler_access
{
    static void schedule(io_context& io, std::coroutine_handle<> handle);
};
```

Implementation support for task groups: puts a suspended coroutine on the ready queue of `io`. It must run on the
thread running `io`. It is not a way to resume a coroutine from another thread; use `post` for that.

### Platform types

```cpp
// <pace/runtime/platform.hpp>
using native_socket_type = int;            // std::uintptr_t on Windows
inline constexpr native_socket_type invalid_socket = static_cast<native_socket_type>(-1);
```

`native_socket_type` is the descriptor type every readiness wait and PACE socket uses: a POSIX file descriptor, or
a `SOCKET` value on Windows. `invalid_socket` marks "no socket"; waiting on it fails with
`std::errc::bad_file_descriptor`.

## Functions

### Readiness waits

```cpp
io_awaiter wait_readable(native_socket_type fd) noexcept;
io_awaiter wait_writable(native_socket_type fd) noexcept;
io_awaiter wait_ready(native_socket_type fd) noexcept;
```

`co_await io.wait_readable(fd)` suspends until the descriptor is readable (or reports an error or end of stream);
`wait_writable` likewise for writing; `wait_ready` until either direction can make progress, resuming once even if
both become ready together. They transfer no bytes and report no readiness mask: retry the nonblocking operation
after the wait. They do not own the descriptor, which must stay open, with the same identity, until the wait ends.
PACE's TCP and UDP types run this loop for you.

#### Closing an awaited descriptor

Call `release_socket(fd)` immediately before you close a descriptor you awaited. It ends the pending waits with
`operation_canceled`, removes the backend's registration and drops what the context remembers about the number.

A descriptor closed without it does not break later waits. `wait_readable`, `wait_writable` and `wait_ready`
register with the backend on every call, so when the number is reused, by you or by a PACE socket, the next wait
registers the new descriptor. This holds on epoll and kqueue, where a registration outlives the wait, and on the
other backends, which register per wait. Calling `release_socket(fd)` after a third-party library closed the
descriptor also resets the context's record. Two things remain yours:

- Never close a descriptor while a wait on it is pending. The kernel drops the registration silently and the wait
  never completes; `release_socket` or `cancel` ends it first.
- A duplicate (from `dup` or an inherited copy in a child process) keeps the kernel's registration alive after you
  close your number. Only `release_socket` before the close removes it.

The per-wait registration costs one system call on epoll and kqueue. PACE's own sockets avoid it: they always
release before closing, so the reactor reuses their registrations.

On POSIX the descriptor need not be a socket: pipes, terminals, TUN devices and Linux's `eventfd` family work on
every backend. On Windows readiness waits take Winsock sockets only, and `wait_handle` waits for kernel objects. See
[Handles and signals](handles-and-signals.md) for both, and for awaitable process signals.

### Timers and yielding

```cpp
template <class Rep, class Period>
timer_awaiter sleep_for(std::chrono::duration<Rep, Period> duration) noexcept;
yield_awaiter yield() noexcept;
```

`sleep_for` computes its `steady_clock` deadline when it is **called**, not when it is awaited, so await it
immediately. Zero and negative durations are already due but still suspend for one turn, so a loop of zero sleeps
cannot keep the context from seeing `stop()`. Durations too large for the clock saturate at its maximum. Timers
fire no earlier than their deadline and can fire late because of poll resolution, other ready work or blocking code.

The ready queue holds its first 64 continuations in reusable storage. Larger queues preserve FIFO order in overflow storage.

`yield()` moves the coroutine to the back of the ready queue: other ready coroutines, posted callbacks and I/O get a
turn first.

### Callback timers

```cpp
[[nodiscard]] timer_handle call_at(std::chrono::steady_clock::time_point deadline, pace::unique_function<void()> callback);
template <class Rep, class Period>
[[nodiscard]] timer_handle call_after(std::chrono::duration<Rep, Period> duration, pace::unique_function<void()> callback);
```

Arms a one-shot callback that runs on this context at `deadline` (or after `duration`, computed like `sleep_for`).
It is never invoked inside `call_at`. Callbacks with equal deadlines run in registration order; a due callback is
removed before it runs. Exceptions it throws are handled like a posted callback's. Stopping the context discards the
remaining callbacks without calling them.

Registration is allowed from the context's thread, or before `run()`. It throws `std::invalid_argument` for an empty
callback and `std::system_error(operation_canceled)` once the context is stopped. Callback timers are how scoped
deadlines are built: the callback can cancel or close the operation, and normal completion simply drops the
handle.

### Cancellation callbacks

```cpp
[[nodiscard]] cancellation_handle on_cancel(cancellation_token, pace::unique_function<void(std::error_code)>);
```

The hook for custom awaiters. When `token` is cancelled, `callback` runs **on this context** with the token's error
code (`operation_canceled` or `timed_out`), and should finish or unlink the wait it guards exactly once. Requests
may come from any thread; only the callback's execution is moved to the context. When the context stops, every
remaining registration runs with the token's code, or `operation_canceled` if the token has none.

- An empty token (`can_be_cancelled()` is false) returns an empty handle and registers nothing.
- Otherwise it must run on the context's thread (`std::logic_error` if not) and throws
  `std::system_error(operation_canceled)` once the context is stopped, `std::invalid_argument` for an empty callback,
  and the token's error if it is already cancelled.
- The callback fires on a cancellation request. A token whose deadline merely passes does not fire it: that needs
  the timer an [operation boundary](structured-concurrency.md) arms, which requests a timeout when the deadline
  arrives.
- Exceptions from the callback follow the reactor's error policy below.

### Platform helpers

```cpp
// <pace/runtime/platform.hpp>
inline void initialize_sockets();
#ifdef _WIN32
[[nodiscard]] inline SOCKET create_windows_socket(int family, int type, int protocol) noexcept;
#endif
```

`initialize_sockets()` starts Winsock 2.2 once per process on Windows (thread-safe; `WSACleanup` runs at exit) and
throws `std::system_error` if `WSAStartup` fails. Elsewhere it does nothing. PACE calls it before creating any
socket; call it yourself only before using raw Winsock functions.
`create_windows_socket` creates an overlapped, non-inheritable socket with `WSASocketW`, as every PACE socket on
Windows is; it returns `INVALID_SOCKET` on failure.

## Errors

| Error | When |
|:--|:--|
| `std::logic_error` | Nested, concurrent or repeated `run()`; `local_state`, `find_local_state`, `on_cancel`, readiness waits, timers and `yield` used from a thread that is not running this context; a second pending wait in the same direction on one descriptor (`wait_ready` occupies both) |
| `std::system_error(operation_canceled)` | `spawn`, `post`, `call_at`, `on_cancel`, `local_state`, `find_local_state` after stop; any pending wait when the context stops or `cancel(fd)` is called |
| `std::system_error` with the token's code | A wait whose task token is cancelled (`operation_canceled`, or `timed_out` for a deadline) |
| `std::system_error(bad_file_descriptor)` | Waiting on `invalid_socket` |
| `std::system_error` (native code) | Poller creation or registration failure |
| `std::invalid_argument` | Empty `post` function, timer or cancellation callback; bad `local_state` arguments; unknown `PACE_IO_BACKEND` |

**Reactor error policy.** An exception that escapes a root task, a posted callback, a callback timer, an
`on_cancel` callback or the poller itself is recorded (the first one wins), stops the context, and is rethrown by
`run()` after the drain. A `std::system_error` equal to `operation_canceled` that escapes while the context is
already stopping is the expected outcome of shutdown and is not recorded.

## Threads and concurrency

Exactly one thread runs a context, and everything that touches its sockets, timers and waits runs there. The
thread-safe entry points are `spawn`, `post`, `stop` and `stopped`; `current` is per-thread. Construction before
`run()` and cleanup after it returns may happen on any one thread: `call_at` and `call_after` work before `run()`,
`cancel(fd)`, `release_socket(fd)` and the handles' `cancel()` before or after it.

Each descriptor supports one pending read-direction wait and one pending write-direction wait at a time.

A coroutine or callback runs until it suspends or returns. CPU-bound loops and blocking calls hold the whole
context: no other task, timer or I/O on it makes progress, and shutdown cannot finish until they return. Each turn
of the loop runs a bounded batch of each kind of work (see the limits below) so one busy source cannot starve the
others.

## Lifetime and ownership

- The context must outlive every socket, listener, timer handle use and pending operation bound to it, and must
  not be destroyed while `run()` is executing. Join the thread that runs it, destroy sockets and listeners, then
  destroy the context.
- `spawn` owns its root task until it finishes; roots still suspended when the context is destroyed are destroyed
  with it.
- Readiness waits borrow the descriptor; `local_state` owns its keys and values until destruction.
- `timer_handle` and `cancellation_handle` own their callbacks and may outlive the context.

## Limits and defaults

| Item | Value |
|:--|:--|
| Default backend | `io_backend::automatic` (see [I/O backends](io-backends.md)) |
| Threads per context | 1 |
| Runs per context | 1 |
| Pending waits per descriptor | 1 read-direction + 1 write-direction |
| Work per loop turn | up to 256 each of posted callbacks, ready coroutines, due timers, due callback timers, cancellation callbacks and newly submitted tasks/callbacks |
| Readiness events per poll | Up to 256. Persistent epoll waits also limit each batch to half the registered descriptors, rounded down with a minimum of one. |
| Local work after a small readiness batch | up to two turns before polling again when at most eight callbacks and coroutines are ready. An explicit `yield()` gives I/O a turn. |
| Poll timeout resolution | milliseconds, rounded up |

## See also

- [`pace::run`](run.md): a fresh context for one entry task; `this_context`, `sleep_for`, `yield`
- [`pace::runtime`](runtime.md): one context per worker thread
- [I/O backends](io-backends.md): choosing the poller
- [Structured concurrency](structured-concurrency.md): tokens, deadlines and `on_cancel` in context
- [Tutorial: workers and threads](../../tutorial/08-workers-and-threads.md) ·
  [graceful shutdown](../../tutorial/09-graceful-shutdown.md)
- [Execution model](../../explanation/execution-model.md)
