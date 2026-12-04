# Ownership and lifetimes

[简体中文](ownership.zh.md) · [Explanation](README.md)

PACE never keeps an object alive behind your back. There is no hidden reference counting on sockets, buffers or
handlers: whoever holds a value owns it, and borrowing is visible in the type. The few handles that share their
state on purpose say so in their type and documentation ([below](#deliberately-shared-handles)). This page explains
the rules that follow from that and the mistakes they prevent. The rules themselves are summarized in the
[runtime reference](../reference/runtime/README.md); the mechanics are in [Architecture](architecture.md#tasks-and-object-ownership).

## Why explicit ownership

Implicit sharing (`shared_ptr` around every connection, callbacks that capture it) is convenient and costs an
atomic increment and decrement on every hand-off, a heap allocation per object and, worse, lifetimes nobody can
read from the code. A connection that "lives as long as someone still references it" is a connection whose
shutdown order is accidental. PACE uses coroutine frames instead: the frame of the task that serves a connection
owns the socket, the buffers and the parsed request, and they are destroyed, in a known order, when that task ends.

## Tasks are lazy and consumed once

Calling a coroutine function creates its frame but runs nothing. The task starts when it is awaited or spawned,
and either consumes it. A `task` is move-only, and an lvalue task cannot be awaited:

```cpp
auto pending = stream.read_some(buffer);
co_await std::move(pending);   // explicit: this task is used up here
```

A `join_handle` from `task_group::spawn` follows the same rule: awaiting it moves the child's result out, so it is
written `co_await std::move(handle)`.

Laziness is what makes the rest predictable: nothing runs before its owner decides, so there is never a task
racing ahead of the code that is supposed to own its result.

## What a coroutine frame owns

Parameters passed **by value** are copied or moved into the frame and live as long as the task. Parameters passed
by reference, pointer, `std::span` or `std::string_view` are not: the frame holds the reference, and the referenced
object must outlive the task.

```cpp
pace::task<void> send(pace::tcp::stream& stream, std::string_view text);

std::string greeting = make_greeting();
co_await send(stream, greeting);          // fine: greeting outlives the awaited task

auto task = send(stream, make_greeting()); // wrong: the temporary string dies here,
co_await std::move(task);                  // before the lazy task first runs
```

Because tasks are lazy, "the argument is alive during the call" is not enough: it has to be alive until the task
finishes. Owning parameters remove the question. PACE's own APIs offer both: `stream.write_all(pace::as_bytes(text))`
borrows and is meant to be awaited at once, while `pace::write(stream, std::string)` owns its bytes and can be stored
or spawned. The same rule covers the `pace::as_bytes` view itself: it points into `text`, so a stored
`stream.write_all(pace::as_bytes(make_greeting()))` task has the same bug as the `send` example above.

## Coroutine lambdas

A lambda's captures live in the closure object, not in the coroutine frame. If the closure is a temporary, the
coroutine reads destroyed captures after its first suspension:

```cpp
io.spawn([&config]() -> pace::task<void> { co_await serve(config); }());  // wrong: the closure dies at the ;
```

Prefer a named coroutine function with value parameters. Where a lambda is convenient, give it to something that
keeps it: `pace::run(lambda)` owns the callable until shutdown finishes, which is why it takes the lambda rather
than `lambda()`.

## Sockets and listeners

- A socket or listener must stay at a stable address while one of its operations is suspended: do not move or
  destroy it until every operation on it has completed.
- Close it on its own context. `close()` cancels its pending operations, which resume with
  `std::errc::operation_canceled`; destroy the object after they have unwound.
- On every transport, `close()` is abortive and never flushes. For an orderly end use
  `close_gracefully()`, or `shutdown_write()` (QUIC: `finish_write()`) followed by draining the peer's data.
- The `io_context` outlives every socket, listener and timer created on it.
- The teardown order of an application is therefore: stop the context, join the thread that ran it, destroy
  sockets and listeners, destroy the context. `pace::run` and `runtime::run` do the first two for you.

## Moved-from handles

Every move-only handle (sockets, streams, listeners, connections, tasks, join handles, timer handles) is empty
after a move. A moved-from object may only be destroyed, assigned to, or asked `is_open()` or `close()` where it
has them; those never crash, and `close()` does nothing. Anything else on a moved-from object is a bug, not a
reported error.

## Options borrow, long-lived objects own

Options structs never hold references. Large configuration that an operation only borrows is passed as a
`const T*` field (`tls::config`, `proxy::chain`, `quic::transport_options`): the pointed-to object must outlive
the operation, and null selects the documented default. Pools, listeners and servers, which outlive the call
that creates them, copy or own the configuration they keep: `http2::client_options::proxy` borrows a chain for one
URL call, while `http::pool_options::proxy` is a `std::optional<proxy::chain>` the client keeps a copy of, as it does
its TLS, QUIC and DNS settings. `proxy::connect_options::proxy` borrows its chain
through `std::reference_wrapper`, which binds only a named chain, because the proxied overloads have no direct mode.

## Results own their data

Calls that return data return it by value: the direct clients return a complete `response`, `udp::exchange`
returns the datagram, `pace::run` returns the entry's value. Nothing returned refers into a context that has
already stopped or a buffer that will be reused. Views (`std::span`, `std::string_view`) are parameters, where the
caller controls the lifetime, or accessors into an object the caller owns, valid while that object lives and is not
modified. A few accessors document a narrower scope:

- `snapshot::get()` returns a reference that is valid until the calling coroutine next suspends;
- `task_group::own()` returns a reference that is valid until the group's scope has joined its children;
- `io_context::find_local_state()` returns a pointer that is valid until the context is destroyed.

## Deliberately shared handles

These types share their state between copies by design, and that sharing is their purpose:

- `channel` and `snapshot`: copies are handles to one queue or one published value;
- `cancellation_source` and `cancellation_token`: copies observe one cancellation state;
- configuration that many connections use at once, held through `std::shared_ptr`: crypto identities and trust
  stores, ECH keys, ClientHello templates, and the `proxy_protocol::header` a TCP stream received;
- `dns::cache`, whose copies are one cache shared by a runtime's workers, and `proxy::policy_callback`, whose
  copies share one stored callable (kept alive by a running call);
- `http::handler`, whose copies (one per served connection) share one callable, kept alive by every invocation that
  has started.

Everything else has a single owner.

## Shared state between workers

HTTP handlers and other callbacks are stored by value in the tasks that serve with them. State those handlers reach
through references or pointers, such as a cache or a counter, is the
application's, and so is its synchronization when several workers use it: PACE does not lock anything on your
behalf. Prefer state per worker,
which needs no lock, and share only what must be shared.

## See also

- [Execution model](execution-model.md)
- [Runtime reference](../reference/runtime/README.md), [`task`](../reference/runtime/task.md)
- Tutorial: [Tasks and timers](../tutorial/04-tasks-and-timers.md)
