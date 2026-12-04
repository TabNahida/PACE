# Errors

[简体中文](errors.zh.md) · [Reference](README.md)

## Overview

PACE reports failures with exceptions by default. Awaiting a task rethrows whatever the task threw, so errors travel through
`co_await` chains like ordinary C++ exceptions. Each module page lists the errors of its own operations; this page
describes the categories they all use.

| Header | Package config |
|:--|:--|
| standard `<system_error>`, `<stdexcept>`; `<pace/http.hpp>`, `<pace/websocket.hpp>`, `<pace/tls.hpp>`, `<pace/dns.hpp>` for the module-specific types | — |

## Types

Who caused a failure decides how it is reported. A failure caused by the peer or the network is a
`std::system_error`; a bug in the calling program is a `std::logic_error` or one of its standard subclasses.

| Exception | Means | Typical causes |
|:--|:--|:--|
| `std::system_error` | The operation failed at run time, because of the network, the peer or the environment | A socket error from the OS (`connection_reset`, `broken_pipe`, …); cancellation; a deadline; a malformed message, a protocol violation or a peer exceeding a limit; a TLS handshake or verification failure; a DNS lookup failure |
| `pace::http::protocol_error`, `pace::websocket::protocol_error`, `pace::tls::ech_retry_error`, … | A peer violated a protocol or refused what was offered; derived from `std::system_error`, so it is caught and mapped like one. Its code is `protocol_error`, or `message_size` when the peer exceeded a limit | A malformed, truncated, reset or over-limit HTTP message, on any HTTP version (`http::request_refused`, a subclass, says the request may be replayed); an invalid WebSocket frame (`close_code()` returns the close code sent to the peer; 1009 is `message_size`); a TLS server that rejects ECH and sends authenticated retry configurations (`ech_retry_error`, code `protocol_error`; `retry_configs()` returns them, and `tls::connect` retries once with them) |
| `std::invalid_argument` | An argument is malformed | An unparsable address, endpoint or URL; an invalid header name or value; a limit or option out of range; headers the caller built over an HTTP/2 or HTTP/3 limit; a Content-Type in `response::headers` (it belongs in `content_type`; a server answers 500); a TLS stream given to an HTTP connection that negotiated another ALPN protocol |
| `std::out_of_range` | An index is out of range | `runtime::context(index)` with `index >= size()` |
| `std::length_error` | A size the caller passed exceeds a documented maximum (never a size the peer sent) | `read_exact(size, maximum)` or `tcp::exchange` with `size` above `maximum`; a UDP receive capacity above 65536; crypto input beyond an algorithm's limit |
| `std::logic_error` | The call is not allowed in the object's current state, or comes in the wrong order | An operation from a thread other than its context's; a second concurrent operation where one is allowed; using a stream before its handshake; a blocking client called inside a running context; a nested `pace::run` |
| `std::overflow_error` | A counter that must not wrap is exhausted | An HPKE context's sequence number; internal 64-bit identities (practically never) |
| `std::bad_alloc` | Memory allocation failed | Can propagate from any operation that allocates |

The `std::logic_error` family means the program is wrong: fix the call rather than retry it. PACE never reports
anything a peer sent with it. Input from the peer, whatever its fault, is a `std::system_error` whose code compares
equal to `std::errc::protocol_error`, or to a more specific `std::errc` value such as `message_size` when a peer
exceeds a size limit. PACE does not throw `std::length_error`, `std::runtime_error` or an undocumented type for
peer input. `std::system_error` and the protocol errors describe the network and the peer, and are expected in
correct programs. Because the protocol errors are `std::system_error`s, a handler for one of them goes before a
`catch (const std::system_error&)` that would otherwise take it.

## Result-returning I/O

Pass `pace::as_result` as the first argument to TCP `connect` (member or free function), `accept`,
`read_some` and `write_all`, or UDP `send_to` and `receive_from` (including the packet-info overloads).
These operations return `task<pace::result<T>>`. Native socket failures and readiness cancellation go
directly into the result. The socket ownership, buffer lifetime, and single-operation rules apply to both API forms.

```cpp
auto incoming = co_await listener.accept(pace::as_result);
if (!incoming) {
    log_error(incoming.error());
    co_return;
}
auto stream = std::move(incoming).value();
auto read = co_await stream.read_some(pace::as_result, buffer);
if (!read) {
    log_error(read.error());
} else if (read.value() == 0) {
    // EOF when buffer is nonempty.
}
```

Check the result before calling `value()`, which throws `std::system_error` on failure. Success has an empty
`error()`, including TCP EOF and an empty UDP datagram. A failed `write_all` may have sent a prefix.
A closed socket reports `bad_file_descriptor`. Closing it during a wait reports `operation_canceled`.
Deadlines report `timed_out`. An overlapping TCP read/write/accept or UDP send/receive in the same direction
reports `operation_in_progress`.

Existing tasks, including TLS and QUIC operations, can be awaited as `co_await pace::as_result(task)`.
This form converts run-time failures from the underlying task. A `task<result<T>>` keeps the original
`std::system_error` code and category, which includes every peer and protocol error PACE reports. It maps invalid
arguments to `invalid_argument` and allocation failures in the task body to `not_enough_memory`; exceptions from
code outside PACE map `std::length_error` to `message_size` and other `std::runtime_error`s to `io_error`. Any other `std::logic_error` (a call the object's
state does not allow) and exceptions outside these types are rethrown from `co_await`: misuse is not reported as
a network failure. Task creation and argument evaluation follow ordinary
C++ allocation and exception rules.

## Error codes

A `std::system_error` carries a `std::error_code`. Compare it with `std::errc` values rather than matching the
message:

| Code | Raised when |
|:--|:--|
| `std::errc::operation_canceled` | The context was stopped, a cancellation token was triggered, or the socket was closed while the operation was suspended |
| `std::errc::timed_out` | A deadline expired: a `blocking_options` deadline, a scope deadline, an HTTP deadline, or a whole DNS lookup |
| `std::errc::bad_file_descriptor` | The socket or stream was already closed |
| `std::errc::protocol_error` | The peer violated a protocol: malformed or truncated input, an invalid frame or record, a TLS handshake, certificate verification or record-layer failure; the message names the reason |
| `std::errc::not_supported`, `operation_not_supported`, `address_family_not_supported` | The platform or build lacks the feature, such as an option the OS does not offer |
| `std::errc::message_size` | A peer's message exceeded a configured limit, or a datagram did not fit |
| `std::errc::no_buffer_space` | The OS could not queue a datagram |
| any other value | Passed through from the operating system (`std::system_category()` or `std::generic_category()`) |

DNS failures are codes of `pace::dns::error_category()`, named by `enum class pace::dns::errc` (`no_data`,
`not_found`, `server_failure`, `refused`, `bad_response`, …), so `error.code() == pace::dns::errc::not_found` tests
for NXDOMAIN; DNS cancellation and expiry of the whole lookup use the generic `operation_canceled` and `timed_out`
instead. SOCKS5 replies map to the generic codes through `make_error_code(proxy::reply)` (`denied` is
`permission_denied`, `command_unsupported` is `operation_not_supported`, …), and `proxy::reply` converts to
`std::error_code` directly. Richer per-module categories (TLS alerts, for
example) may be added in a 1.x release; their codes will still compare equal to the generic values above.

```cpp
try
{
    co_await stream.read_some(buffer);
}
catch (const std::system_error& error)
{
    if (error.code() == std::errc::operation_canceled)
    {
        co_return; // shutting down: expected
    }
    throw;
}
```

## Threads and concurrency

An exception thrown inside a root task or a posted function, and not caught there, stops its `io_context`;
`run()` rethrows the first such exception after the context has drained. A `runtime` stops its other workers
when one fails and rethrows after joining them. While a context is stopping, an uncaught
`operation_canceled` from a root task is not treated as a failure.

## See also

- [Runtime](runtime/README.md) — how errors and cancellation propagate through tasks and contexts
- [Structured concurrency](runtime/structured-concurrency.md) — cancellation tokens and deadlines
- [Execution model](../explanation/execution-model.md#errors-across-threads)
