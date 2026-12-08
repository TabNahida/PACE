# I/O backends

[简体中文](io-backends.zh.md) · [Runtime](README.md)

## Overview

`io_backend` selects the I/O backend of an `io_context`. Socket and protocol APIs are the same on every backend.

| Header | Package config |
|:--|:--|
| `<pace/runtime/io_backend.hpp>` (also `<pace/runtime.hpp>`) | always included; io_uring needs `uring = true` on Linux |

- **Linux io_uring** submits TCP reads, writes and accepts, and UDP receives and sends to the ring. PACE probes
  operation support at runtime and uses readiness for unsupported operations. Each ring has 256 slots for
  matching completions to pending operations. When a slot is occupied, the new operation uses a map keyed by
  its full ID. On supporting kernels, an accept submission can deliver several accepted sockets before it is
  cancelled. Set `PACE_URING_ACCEPT=single` to use single-shot accepts for comparison.
- **Windows IOCP** submits overlapped TCP reads, writes, accepts and connects, and UDP receives and sends. It
  establishes the socket's completion notification mode before submitting and handles synchronous success
  inline. Readiness waits, adopted sockets, and handles that cannot use this mode use socket notifications.
- **epoll, kqueue and WSAPoll** report readiness. PACE retries the nonblocking socket operation after the wait.

Socket completion backends keep a bounded cache of registration nodes. Repeated operations can reuse a node
after its previous operation completes. The context tracks all pending operations on a socket through close
and cancellation.

Raw `wait_*` operations report readiness on every backend. Use `PACE_URING_MODE=readiness` or
`PACE_IOCP_MODE=readiness` to compare the same backend with socket completions disabled. On Linux,
with io_uring, `PACE_TCP_ZEROCOPY=uring` enables experimental `IORING_OP_SEND_ZC` for writes of at least
64 KiB on PACE-created TCP sockets. It uses a release notification tied to each write. Ordinary sends are
used when this setting or the opcode is unavailable. The earlier `msg` setting also uses ordinary sends. Cancelling a zero-copy write disconnects the TCP
stream to release queued bytes. Set `PACE_URING_MODE=multishot`
to try provided-buffer multishot reads in QUIC and TCP relay copy loops. The ring keeps each receive batch
bounded and falls back to single completions if buffer rings are unavailable.

## Synopsis

```cpp
#include <pace/runtime.hpp>

#include <iostream>

int main()
{
    pace::io_context io;                         // automatic: PACE_IO_BACKEND, else the platform default
    std::cout << to_string(io.backend()) << '\n';
    pace::runtime workers(2, pace::io_backend::automatic);
    std::cout << to_string(workers.context(0).backend()) << '\n';
}
```

Choosing io_uring for a program that uses the automatic default, without changing its code: enable `uring = true`
in `add_requires`, configure and build again, then select the backend at run time:

```sh
PACE_IO_BACKEND=io_uring ./your-server
```

## Types

### `io_backend`

```cpp
enum class io_backend
{
    automatic,
    epoll,
    kqueue,
    wsapoll,
    io_uring,
    iocp
};
```

| Value | Platform | Notes |
|:--|:--|:--|
| `automatic` | all | `PACE_IO_BACKEND` if set, otherwise the platform default below |
| `epoll` | Linux | default on Linux |
| `kqueue` | macOS, FreeBSD | default there |
| `wsapoll` | Windows | fallback when IOCP notifications are unavailable; always used by 32-bit builds |
| `io_uring` | Linux built with `uring = true` | explicit choice only |
| `iocp` | 64-bit Windows, build 20348 or later | default on Windows when available |

The value is passed to `io_context`'s and `runtime`'s constructors. `io_context::backend()` reports the backend
actually in use, never `automatic`.

### Selection

1. A constructor argument other than `automatic` selects that backend. On Linux with `uring = true`,
   io_uring setup failure selects epoll. When the selected backend is unavailable in that build,
   construction throws `std::system_error` with `std::errc::not_supported`.
2. With `automatic`, the environment variable `PACE_IO_BACKEND` is read. Accepted values are the enumerator names
   (`automatic`, `epoll`, `kqueue`, `wsapoll`, `io_uring`, `iocp`); the named backend is then treated as in step 1.
   Any other value throws `std::invalid_argument` at construction.
3. Otherwise the platform default is used: epoll on Linux, kqueue on macOS and FreeBSD, and on Windows IOCP if the
   system supports socket notifications, else WSAPoll.

## Functions

### `to_string(io_backend)`

```cpp
[[nodiscard]] constexpr std::string_view to_string(io_backend value) noexcept;
```

The lower-case name of `value`, the same string `PACE_IO_BACKEND` accepts: `"epoll"`, `"kqueue"`, `"wsapoll"`,
`"io_uring"`, `"iocp"` or `"automatic"`. Found by argument-dependent lookup: `to_string(io.backend())`.

## Errors

| Error | When |
|:--|:--|
| `std::invalid_argument` | `PACE_IO_BACKEND` holds an unknown name |
| `std::system_error(not_supported)` | An explicitly chosen backend is unavailable: io_uring without `uring = true` or off Linux, IOCP off Windows, in a 32-bit build or before build 20348, or a native backend of another platform |
| `std::system_error` (native code) | The kernel refused the selected platform poller or its fallback |

PACE does not change system limits for you.

## Threads and concurrency

Every context owns its own poller: an epoll or kqueue descriptor, an io_uring ring, or a completion port, plus a
wakeup channel (eventfd on Linux, a kqueue user event, `PostQueuedCompletionStatus` on Windows) that `spawn`, `post`
and `stop` use from other threads. No helper thread polls sockets. The one-thread-per-context rules of
[`io_context`](io-context.md#threads-and-concurrency) apply to every backend.

On Linux, the serving thread arms the io_uring wakeup channel on its first wait. Earlier notifications stay
in the eventfd. PACE requests cooperative completion processing so a busy worker can collect completions at
kernel transitions. If the kernel rejects those setup flags, PACE retries with the ordinary ring settings.

With persistent epoll interests, each wait collects up to half the registered descriptors, with a minimum batch
capacity of one. Other ready peers can take their turn before a recently served connection is selected again.
The worker can still sleep indefinitely when it has no work.

## Lifetime and ownership

A context registers a socket on its first wait and keeps that registration until the socket is cancelled or
released. When you own a raw socket:

- `io_context::cancel(fd)` interrupts its waits and leaves it open; it can be awaited again.
- `io_context::release_socket(fd)` belongs immediately before you close it. It cancels the waits and drops the
  backend's registration and the context's record of the number. epoll and kqueue both keep a registration after a
  wait completes, and the kernel removes it when the descriptor is closed. A wait from `wait_readable`,
  `wait_writable` or `wait_ready` therefore registers again every time, so a descriptor closed without this call,
  and a new one that reuses its number, are still awaited correctly. Calling `release_socket(fd)` after a
  third-party close resets the record too. See
  [closing an awaited descriptor](io-context.md#closing-an-awaited-descriptor) for what the call still guards.

PACE sockets cancel their operations on close. For completion I/O, a coroutine resumes after the terminal
kernel completion, and close keeps the native socket alive until all of its completions have drained.
Keep the socket object and borrowed buffers alive until the coroutine returns. Readiness registrations carry
generation keys so late events can be discarded after a descriptor is reused. On epoll, draining a socket can
leave its readiness subscription installed while the handler waits on another socket. If readiness arrives with
no waiter for that direction, the reactor removes that interest to avoid repeated wakeups.

Stopping the context drains outstanding socket operations, including when `run()` exits with an error.
If io_uring reports lost completion entries, `run()` reports a fatal ring error. The context retains outstanding
requests and their storage because their terminal completions can no longer be observed.

Create a fresh context in the child after `fork()`. An inherited context rejects `run()` with
`std::errc::operation_not_permitted` on epoll, kqueue and io_uring. The child shares the parent's epoll instance
and ring, and has no copy of a kqueue, so the inherited context leaves the poller alone there: releasing a socket,
`stop()` and the destructor change neither the parent's registrations nor a descriptor that reused the queue's
number. A child that only closes its copies and calls `exec` or `_exit` needs nothing else.

On Linux each poller uses a private memory page that the kernel clears in the child at fork. Ownership checks on
registrations, waits, submissions, wakeups and teardown read this marker. If the kernel or process policy prevents
setting up the page, the check compares the process ID from `getpid()`. macOS and FreeBSD compare a fork count
that a `pthread_atfork` handler advances in the child, so a child created without running those handlers is not
detected.

## Limits and defaults

| Item | Value |
|:--|:--|
| Default | `io_backend::automatic` |
| Linux default | epoll, with persistent level-triggered interests |
| macOS / FreeBSD default | kqueue, with persistent level-triggered read and write filters |
| Windows default | IOCP (64-bit, build 20348+), else WSAPoll |
| io_uring submission ring | 256 entries per context; a batch size for submissions, not a connection limit |
| io_uring kernel requirement | `IORING_FEAT_NODROP` |
| io_uring polls | one-shot, so the same workload can need more submissions than epoll |
| IOCP sockets | Microsoft Winsock provider sockets; one-shot level-triggered registrations |
| Readiness events per poll | 256 |

Linux defaults to epoll. Select io_uring explicitly to use the completion path. The
`pace_iocp_diagnostic` test program exercises the Windows API directly, without PACE's poller; the 64-bit-only
limit for IOCP comes from its result that every 32-bit registration fails with `WSAEINVAL` under WoW64.

## See also

- [`io_context`](io-context.md) and [`runtime`](runtime.md): the constructors that take a backend
- [Build options](../build-options.md): `uring`
- [Platform support](../platform-support.md)
- [HTTP gateway performance](../../performance/http-gateway.md)
- Microsoft: [Winsock socket state notifications](https://learn.microsoft.com/en-us/windows/win32/winsock/winsock-socket-state-notifications)
  and [`SOCK_NOTIFY_REGISTRATION`](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/ns-winsock2-sock_notify_registration);
  [liburing](https://github.com/axboe/liburing)
