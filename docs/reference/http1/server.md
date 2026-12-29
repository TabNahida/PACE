# HTTP/1 server

[简体中文](server.zh.md) · [HTTP/1](README.md)

## Overview

`serve` accepts connections and `serve_connection` handles an existing connection. Both take an
[`http::handler`](../http/README.md#handler): a buffered or streaming callable, or a router with buffered and
streaming routes. `serve` over TLS runs each handshake before routing; the TLS overload of `serve_connection` takes a
stream whose handshake has completed. `server_options` sets admission, per-request body limits and timeouts.

| Header | Package config |
|:--|:--|
| `<pace/http1.hpp>` | `http1` (on by default); `tls = true` for the `tls::stream` and `tls::config` overloads |

Buffered handlers run after the whole request arrives. A [streaming route](../http/router.md) runs as soon as the head is available. The message rules and the framing errors are on the [HTTP/1 page](README.md).

Each connection uses a receive window of up to 8 KiB for request heads. On POSIX TCP, a buffered fixed-length
response can submit its encoded head and its owned body in one gathered write. The write retains both buffers
through partial sends. After completion a worker can reuse one encoding allocation and one body allocation,
each up to 16 KiB.

A streaming route can call `body_writer::finish(trailers)` after the last write to emit trailer fields
on a chunked HTTP/1.1 response. Start the response without a fixed length to use chunked framing.
Middleware can also call `body_writer::finish()` once after a fixed-length reply has been sent, including a
buffered proxy reply.

## Synopsis

```cpp
#include <pace/http1.hpp>

#include <chrono>
#include <string>

pace::task<pace::http::response> upload(pace::http::request request)
{
    co_return pace::http::text("received " + std::to_string(request.body.size()) + " bytes\n");
}

pace::task<void> run_server(pace::tcp::listener& listener)
{
    pace::http1::server_options options;
    options.admit = [](const pace::http1::request_head& head)
    {
        if (head.header("Authorization") != "Bearer example")
        {
            return pace::http1::admission::reject(pace::http::text("unauthorized\n", 401));
        }
        // A larger body limit for one path, the default for the others.
        return head.target == "/upload" ? pace::http1::admission::accept(16 * 1024 * 1024)
                                        : pace::http1::admission::accept();
    };
    options.header_timeout = std::chrono::seconds(10);
    options.request_timeout = std::chrono::seconds(15);
    options.send_timeout = std::chrono::seconds(30);
    co_await pace::http1::serve(listener, upload, options);
}
```

## Types

### `http::handler`

```cpp
class handler  // from <pace/http/router.hpp>
{
public:
    handler() noexcept = default;
    template <class Function>
    handler(Function&& function);  // buffered or streaming callable, router or service
    task<response> operator()(request incoming) const;
    [[nodiscard]] explicit operator bool() const noexcept;
};
```

What the servers run for each request; it is described on the [HTTP page](../http/README.md#handler). It converts
implicitly from a buffered callable (taking a `request` or nothing and returning `response` or `task<response>`),
a streaming callable `task<void>(request, body_reader&, body_writer&)`, a [`router`](../http/router.md) and a
service with a const `as_handler()` member. Copies share one callable.

A buffered handler, or a buffered route of a router, receives the complete request and returns the complete
response. A streaming callable, or a streaming route of a router, starts once the head has been validated and
admitted, reads the body through `body_reader` and writes the response through `body_writer`
([incremental bodies](../http/router.md#reading-and-writing-a-body-incrementally)). A lambda that wraps a handler
and calls it is a buffered handler, so the routes it calls are buffered too; pass the router itself to keep its
streaming routes.

### `server_options`

```cpp
struct server_options
{
    limits bounds{};
    std::function<admission(const request_head&)> admit{};
    std::optional<std::chrono::milliseconds> header_timeout = std::chrono::seconds(60);
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    http::handler_error_callback on_error{};
};
```

| Member | Meaning |
|:--|:--|
| `bounds` | Receive [limits](README.md#limits) |
| `admit` | Called for every request after its head has been validated and before its body is read. Empty means accept everything with `bounds.max_body_bytes` |
| `header_timeout` | Wait for each request head, including the idle time before it; 60 s by default, empty for no limit |
| `request_timeout` | Absolute budget for receiving one request; 5 min by default, empty for no limit |
| `send_timeout` | Longest time a response write may make no progress because the client does not read; 60 s by default, empty for no limit |

A timeout that is set must be positive; otherwise `serve` and `serve_connection` throw `std::invalid_argument`.

Streaming routes use `bounds.max_streamed_body_bytes` for their optional total limit in each direction.
An admission decision can further cap the incoming stream. The chunk-count and chunk-line limits still apply.

On a [shared gateway listener](../gateway/README.md), the first request head also has to arrive within the
listener's ingress deadline. Later requests on the same connection use the per-request budget.

**Header timeout.** Runs from the start of the connection, or from the end of the previous response, until the
next request head is complete, so it is also the idle limit of a keep-alive connection. A connection that stays
idle past it is closed and `serve_connection` returns normally; a connection that sent only part of a head fails
with `std::errc::timed_out`.

**Request timeout.** Starts at the same moment as the header timeout and covers the wait for the request, its
head, admission and the reception of the body and trailers. A streaming route uses that same absolute deadline
whenever it reads through `body_reader`, until it accepts a tunnel. The timer is disarmed between those reads. If
the route resumes reading after the deadline, the next read fails. When nothing of a next request has arrived,
expiry ends the connection quietly, like the header timeout.

**Send timeout.** Bounds the time a response write makes no progress because the client does not read, like
nginx's `send_timeout`. It is not a budget for the whole response: it runs only while a write is in flight, so
a large download to a slow client continues as long as the client keeps reading. Over TCP every byte the socket
accepts counts as progress. Over TLS (and proxy streams) progress is seen per 64 KiB of the response, which is
also the most a TLS write seals and sends at a time, so there the client must take 64 KiB in each period. The
time a handler takes and the pauses between the writes of a streamed response (server-sent events, for example)
do not count. Buffered responses, streamed writes, error replies and admission rejections use it. A write
registers with one timer per `io_context`, which ticks a quarter of the shortest send timeout apart while any
response write on that context is in flight: a response that the transport takes at once reads no clock and arms
no timer of its own, and the connection closes about a quarter of the timeout late at most. Graceful close has
its own bound.

Expiry closes the connection and cancels pending I/O. On send expiry, the pending `body_writer` write of a
streaming handler fails with `std::system_error`. A partly written response remains incomplete. Handler work
before the response starts, and between the writes of a streamed response, can have its own deadline via
`with_deadline`. TCP accept and TLS handshake are outside
these budgets. PACE checks expiry after a synchronous `admit` callback returns.

With unread request input, a streaming error response (status 400 or above) or a response whose head has
`close = true` sends `Connection: close`. If an otherwise persistent response has already started when the
handler stops reading, the server closes after the response. For a complete reply with an unfinished upload,
the server half-closes its write side and allows up to 100 ms for the peer to close. It discards up to 64 KiB of
additional input during that interval.

### `request_head`

```cpp
struct request_head
{
    std::string_view method;
    std::string_view target;
    std::string_view version;
    std::span<const http::header_field> headers;
    std::optional<std::size_t> content_length;
    bool chunked = false;
    bool keep_alive = true;
    const http::connection_info* connection = nullptr;
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
    http::target_form form = http::target_form::origin;
};
```

The validated head of a request, passed to `admit`. The request line, header fields and framing have passed the
checks on the [HTTP/1 page](README.md#errors); malformed input never reaches admission. `content_length` is the
declared length, empty for a chunked request or one without a body length. `connection` borrows the transport
metadata of the request (peer and local addresses, TLS server name, PROXY header). `header(name)` returns the
first field whose name matches ignoring ASCII case, or an empty view. Every view, the span and `connection` are
valid only during the `admit` call; copy what you need to keep. No body bytes have been consumed yet, but the last
chunk read by the parser (at most 8 KiB) may already hold some body or pipelined bytes. When a TLS chunk contains
a complete request head, the parser reads it from authenticated plaintext and preserves any bytes after the head.
The server yields its turn before writing a buffered HTTPS response so other ready connections can read.
For a buffered response with a separate body, TLS copies the head and body directly into the same sequence of records.

For an absolute-form HTTP request target, admission and handlers receive the URI path and query as the target
and the URI authority as `Host`, replacing any `Host` field the client sent. The server uses the URI scheme to
choose the default authority port. `form` (here and in `http::request`) says which
[form](../http/README.md#target_form) the target arrived in, so a forward proxy can refuse an origin-form request,
which is not addressed to a proxy; the handler's `request::target_scheme` and `target_authority` keep the
absolute form's scheme and authority as received. An absolute-form `OPTIONS` without path or query gets the
target `*`. The server answers 400 to an absolute target with userinfo or an IPv6 zone identifier, and to `*`
with a method other than `OPTIONS`.

### `admission`

```cpp
struct admission
{
    std::optional<std::size_t> max_body_bytes;
    std::optional<http::response> rejection;

    [[nodiscard]] static admission accept(std::optional<std::size_t> maximum = {});
    [[nodiscard]] static admission reject(http::response result);
};
```

The decision returned by `admit`.

- `accept(n)` reads the body with a limit of `n` bytes for this request only. `n` may be larger or smaller than
  `bounds.max_body_bytes`. `accept()` keeps `bounds.max_body_bytes`; `accept(0)` allows only an empty body. A
  Content-Length above the limit is answered with 413 before the body is read; a chunked body is checked at each
  chunk-size line, before that chunk is read. The other limits are unchanged, and the limit does not carry over
  to the next request on the connection.
- `reject(result)` sends `result` at once, without reading the body and without running the handler, and closes
  the connection whatever `result.close` says. The graceful close that follows may discard the unread body.

### Streaming a response

A response whose body is produced while it is sent comes from a streaming handler. It calls `body_writer::start`
with the head (status, `content_type`, header fields; empty `body` and `trailers`) and, when the size is known, the
body length, then awaits `body_writer::write` for each piece. A declared length is sent as Content-Length; without
one, HTTP/1.1 uses chunked framing and HTTP/1.0 closes the connection after the body. Each write is sent before it
completes, so the server holds at most one piece of the body (the kernel and TLS keep their own bounded buffers).
For `HEAD` and for status 204, 205 or 304 the head is sent and the written bytes are discarded. The full contract
of `body_writer` is on the [HTTP page](../http/README.md#body_writer).

The response is complete when the handler returns. Returning before `start`, or before writing a declared length
in full, is an error: before `start` the server answers 500; after it, the connection is closed. A handler that
throws after `start` also closes the connection; no second response is written after a partial one.

```cpp
#include <pace/http1.hpp>

#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

pace::task<void> backup(pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer)
{
    std::ifstream file("backup.tar", std::ios::binary | std::ios::ate);
    if (!file)
    {
        constexpr std::string_view missing = "no backup\n";
        co_await writer.start({.status = 404}, missing.size());
        co_await writer.write(missing);
        co_return;
    }
    const auto size = static_cast<std::size_t>(file.tellg());
    file.seekg(0);
    co_await writer.start({.content_type = "application/octet-stream"}, size);
    std::string piece(64 * 1024, '\0');
    for (std::size_t left = size; left != 0;)
    {
        file.read(piece.data(), static_cast<std::streamsize>(std::min(left, piece.size())));
        const auto count = static_cast<std::size_t>(file.gcount());
        if (count == 0)
        {
            throw std::runtime_error("backup shrank while it was sent");
        }
        co_await writer.write(std::string_view(piece).substr(0, count));
        left -= count;
    }
}

pace::task<void> run_server(pace::tcp::listener& listener)
{
    pace::http::router routes;
    routes.get("/backup", backup);
    co_await pace::http1::serve(listener, routes);
}
```

The size is taken from the same open file the body is read from. Keeping the file open does not stop another
writer from changing it; if it shrinks, the handler throws and the connection is closed. File reads block the
connection's event loop while they run; move large or slow reads to another thread.

## Functions

### `serve_connection`

```cpp
task<void> serve_connection(tcp::stream stream, http::handler handle, server_options options = {});
task<void> serve_connection(
    tcp::stream stream,
    http::handler handle,
    server_options options,
    std::span<const std::byte> pre_read
);
// With PACE_HAS_TLS:
task<void> serve_connection(tls::stream stream, http::handler handle, server_options options = {});
```

Serves requests on one connection until it ends. The task owns the stream and the handler. It enables
`TCP_NODELAY`. Requests are read, handled and answered one at a time; pipelined requests already received are
kept and served in order. After a response that ends the connection, the stream is closed gracefully
(half-close, then discard input for at most 100 ms and 64 KiB).

- The `pre_read` overload first parses `pre_read`, bytes already read from the connection (such as the prefix of a
  [proxy handoff](#proxy-connections)), and then reads the socket. It copies `pre_read` before returning.
- A `tls::stream` must have completed its handshake, and its negotiated ALPN protocol must be `http/1.1` or none;
  otherwise the task throws `std::invalid_argument` before reading a request.

A handler exception becomes a 500, and a malformed or over-limit request is answered (400, 413, 431, …); both
close the connection. The task returns normally when the peer closes or resets the connection between requests,
when the connection stays idle past `header_timeout` (or `request_timeout`) without starting a request, or after a
response that closes it. Transport and TLS errors in the middle of a request, a timeout that expires during a
request or a response, and cancellation propagate as `std::system_error`. A `server_options` with a timeout that
is not positive throws `std::invalid_argument` when the task starts.

### `serve`

```cpp
task<void> serve(tcp::listener& listener, http::handler handle, server_options options = {});
task<void> serve(io_context& io, tcp::endpoint endpoint, http::handler handle, server_options options = {});
// With PACE_HAS_TLS:
task<void> serve(
    tcp::listener& listener,
    const tls::config& configuration,
    http::handler handle,
    server_options options = {}
);
```

Accepts connections in a loop and runs `serve_connection` for each one in its own task, with a copy of the
handler; the copies share one callable. Each connection is isolated: its errors, including expired timeouts, end
only that connection. All accepted connections belong to this call: when accepting stops, they are cancelled, and
`serve` returns only after every one of them has finished. Invalid `server_options` throw `std::invalid_argument`
from the task.

- The listener overloads borrow the listener, which must outlive the task. Accepting stops when the listener is
  closed or the task is cancelled (for example by stopping the context); `serve` then returns normally. Any other
  accept error is thrown.
- The TLS overload wraps each accepted socket with `configuration` and runs the handshake inside that connection's
  task, so a slow handshake does not delay other clients. Configure the certificate (and ALPN `http/1.1` if you
  offer ALPN) before calling. A failed handshake ends only that connection.
- The `io_context&, tcp::endpoint` overload creates and owns the listener. It binds when the task starts, not when
  it is created, and bind errors are thrown from the task. Use a listener you create for immediate bind errors, an
  ephemeral port's number, TLS or closing the listener separately.

There is no connection limit, no connection registry and no built-in drain of in-flight requests: closing the
listener cancels the connections it accepted. For a custom shutdown policy, run your own accept loop and own the
connections in a `with_task_group` ([structured concurrency](../runtime/structured-concurrency.md)).

## Errors

Set `server_options::on_error` to install a [handler error callback](../http/README.md). The defaults follow.

| Situation | Result |
|:--|:--|
| Malformed or over-limit request | Status reply from the [framing table](README.md#errors), then close |
| Handler throws (including an empty `http::handler`) | 500 `Internal Server Error\n`, then close |
| Buffered handler or `admit` throws `std::system_error` with `operation_canceled` | No reply; the exception propagates from `serve_connection` |
| `admit` throws anything else | 500, then close |
| Invalid response metadata (status outside 200–599, managed or invalid fields, trailers without `chunked`, a streaming head with a body) | 500, then close, instead of the response |
| Streaming handler throws after `start`, writes more than the declared length, or returns before writing it | Connection closed; no second response is written after a partial one |
| Streaming handler throws `std::system_error` (a transport error of its reads or writes, for example), except a bad request body reported by `body_reader` | No reply; the exception propagates from `serve_connection` |
| Peer closes or resets the connection between requests, or it stays idle past `header_timeout` | Connection closed; `serve_connection` returns normally |
| Header, request or send timeout expires during a request or a response | Connection closed, no reply; `std::system_error` from `serve_connection` (`std::errc::timed_out` for a partly received head and for a send timeout) |
| Transport or TLS error during a request, cancellation | `std::system_error` from `serve_connection` |
| TLS stream negotiated an ALPN protocol other than `http/1.1` | `std::invalid_argument` from `serve_connection` |
| Any error of one connection under `serve` | Ends only that connection |
| Accept error other than cancellation or a closed listener | Thrown from `serve` |
| `server_options` with a timeout that is not positive | `std::invalid_argument` from `serve` or `serve_connection` |
| Bind error (`serve(io, endpoint, …)`) | `std::system_error` from the task |

Errors from one connection never stop the others. There is no logging hook. A reply that was written is accepted
by the local socket, not necessarily received by the peer.

## Threads and concurrency

Everything runs on the listener's context. Requests on one connection are handled sequentially; connections are
independent tasks and interleave on that context. To use several threads, run a listener and a `serve` per worker
context (see `app::run_workers` on the [application page](app.md)); the handler copies then run at the same time on
different threads and must synchronize the state they share. `admit` is a synchronous call on the event loop
thread.

## Lifetime and ownership

- `serve_connection` owns its stream, handler and options, and copies `pre_read`.
- `serve` copies the handler into every connection. It borrows the listener and, for TLS, the `tls::config`;
  both, and the context that runs the task, must outlive it.
- The `body_reader` and `body_writer` of a streaming handler are valid only until the handler returns.
- Views in `request_head` live only during the `admit` call.

## Limits and defaults

| Item | Default |
|:--|:--|
| `limits` | See the [HTTP/1 page](README.md#limits-and-defaults) |
| `server_options::header_timeout` | 60 s |
| `server_options::request_timeout` | 5 min |
| `server_options::send_timeout` | 60 s |
| `server_options::admit` | Empty: every request accepted with `bounds.max_body_bytes` |
| Socket read size | 8 KiB |
| Graceful close after the last response | Up to 100 ms and 64 KiB of discarded input |
| Concurrent connections | Unbounded |

## See also

- [HTTP/1](README.md), [HTTP/1 client](client.md), [HTTP/1 application](app.md), [forward-proxy server](forward-proxy.md)
- [Routing](../http/router.md), [gateway services](../gateway/README.md)
- [TCP](../net/tcp.md), [TLS](../tls/README.md), [structured concurrency](../runtime/structured-concurrency.md)
- Tutorial: [HTTP server](../../tutorial/03-http-server.md), [graceful shutdown](../../tutorial/09-graceful-shutdown.md)

## CONNECT and transport takeover

Register a streaming handler with `routes.add("CONNECT", "/", handler)`. The handler receives the
authority-form target in `request.target`. Authenticate and authorize the request, and connect to the allowed
upstream before calling `co_await writer.accept_tunnel()`. This sends 200 without HTTP body framing and returns
an `http::tunnel` that satisfies `pace::byte_stream`. A handler can instead send an HTTP rejection with
`writer.start()`. For a negotiated HTTP/1 Upgrade, pass a 101 head with the selected `Upgrade` field.

To own the remaining connection exchange without sending an HTTP response head, call `co_await writer.takeover()`
before reading the body or starting a response. The first reads contain any bytes the parser read beyond the
request head. These include bytes belonging to pipelined requests, which the server now leaves to your handler
as raw bytes. The transport belongs to the handler until it returns. Pending I/O must finish within that
invocation. The TCP and `tls::stream` paths support concurrent reads and writes through the tunnel. Raw I/O
over the native TLS stream retains its serialized operation rules.

To keep the connection after the handler returns, pass `http::tunnel_ownership::owned`:
`co_await writer.accept_tunnel({.status = 200}, http::tunnel_ownership::owned)` or
`co_await writer.takeover(http::tunnel_ownership::owned)`. The tunnel then owns the TCP or TLS transport and the
bytes the parser had read past the request head, and the server's connection task, and with it
`serve_connection` or the listener's connection, ends when the handler returns, without closing the transport.
The application relays the tunnel in a task of its own on the handler's context, started with
`tunnel.context().spawn(…)`, so a forward proxy can hand each session to its router;
[`serve_proxy`](forward-proxy.md) is such a proxy, ready-made. An owned connection is no
longer the server's: it does not count toward an `http::app` listener's `max_connections`, a graceful stop does
not drain it, cancelling the server does not close it once the handler has returned, and the server's timeouts
no longer apply. It still lives on its context: when `http::app::run` stops its worker contexts, the sessions on
them are cancelled. Over TLS, end a session with `shutdown_write()` before dropping the tunnel, or the client
gets no `close_notify`. The same calls on HTTP/2 and HTTP/3 fail with
`std::logic_error`. [Tunnel ownership](../http/README.md#tunnel_ownership)

`request.connection` supplies the peer and listener addresses, TLS server name when available, and trusted
PROXY metadata. A TLS stream over a CONNECT tunnel can serve HTTP/1 with `http1::serve_connection()`.
The peer and local addresses are empty when its transport has no TCP endpoints. In an admission callback, `request_head::connection` borrows the same information for the call.
[PROXY listener configuration](../net/tcp.md#proxy-protocol)

## Proxy connections

A shared SOCKS5 listener can pass its accepted socket and the consumed prefix to `http1::serve_connection(socket, handle, options, prefix)`. The prefix is a `std::span<const std::byte>` that the call copies before returning. The HTTP parser reads that prefix before reading the socket. [Proxy options](../proxy/README.md)
