# HTTP/2

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

PACE serves HTTP/2 over cleartext TCP with prior knowledge or verified TLS with ALPN `h2`.
Clients and servers share the [HTTP messages and router](../http/README.md).

| Header | Package config |
|:--|:--|
| `<pace/http2.hpp>` | `http2 = true`. Add `tls = true` for HTTPS and `dns = true` for host names. |

PACE implements HTTP/2 and HPACK. C++ named module users can import `pace.http2`.

## Synopsis

```cpp
#include <pace/http2.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::text("Hello, " + request.target + "!");
}

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(pace::http2::serve(listener, hello));

                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()), "localhost"
                    );
                    pace::http::request one;
                    one.method = "GET";
                    one.target = "/one";
                    pace::http::request two = one;
                    two.target = "/two";
                    auto pending = group.spawn(connection.request(std::move(one)));
                    auto second = co_await connection.request(std::move(two));
                    auto first = co_await std::move(pending);
                    std::cout << first.body << '\n' << second.body << '\n';
                    co_await connection.close_gracefully();

                    listener.close(); // serve() joins its connections and returns.
                    co_await std::move(server);
                }
            );
        }
    );
}
```

## Types

### `connection` and `request_stream`

Construct `http2::connection(transport, authority, bounds)` with an owned, connected TCP stream or a
TLS stream that has negotiated `h2`. The authority contains the host and optional port. Use the connection on
the transport's `io_context`.

Call `co_await connection.request(request)` for an owned response. Concurrent callers get independent
streams on the same connection. Requests wait for an available stream slot, and cancelling one request
resets its stream. The connection does not replay requests. `close_gracefully()` declines new work, waits
for outstanding streams and for their buffered response DATA to be consumed, and sends GOAWAY. Pass a
timeout to control how long it waits for the transport peer after sending the local close. The default is
100 ms. Zero sends only the local close.
An idle HTTP/2 pool waits for its current TLS write before closing the transport.
`close()` cancels outstanding calls and closes the connection, including after a peer GOAWAY. GOAWAY
fails requests whose HEADERS have yet to be sent and allows accepted streams to finish.
After a graceful peer GOAWAY and completion of all streams, a TCP reset during transport shutdown is treated as completion.

For a streaming exchange, pass `request_stream` as the second argument:

```cpp
struct request_stream
{
    std::function<task<std::string>()> upload;
    std::function<task<void>(const http::response&, http::body_reader&)> receive;
    std::optional<std::size_t> content_length;
    std::function<http::header_map()> trailers{};
};
```

Supply request metadata in `http::request` and leave `request.body` empty. The optional upload callback
returns owned chunks and signals EOF with an empty string. An optional `content_length` sets the length
of the upload. The receive callback gets the final response head and reads body chunks through
`http::body_reader`. It can run while the upload is still pending. The result owns the final response
metadata and trailers and its body is empty. The library drains any unread response chunks after the
callback returns.

Set `request_stream::trailers` to a callback that returns the outgoing trailer fields after upload EOF.
Set `request_stream::informational` to receive interim response heads in order before the final head.
An informational-only callback can be used with a buffered request and response. Server streaming handlers
can send up to eight such heads with `body_writer::inform()`. Set `limits::max_request_body_bytes` to
override the buffered client upload limit independently of `max_body_bytes`.
The callback uses the same field and size limits as buffered trailers.

### Limits

| Setting | Default | Scope |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB | Name and value lengths plus 32 bytes per field, across initial fields, informational fields and trailers on a stream |
| `max_header_fields` | 100 | Fields per stream |
| `max_body_bytes` | 1 MiB | Buffered body bytes on one stream in one direction. Zero allows empty bodies. |
| `max_streamed_body_bytes` | Unset | Optional total per direction for streamed bodies |
| `initial_stream_receive_window` | 1 MiB | Initial DATA receive credit per stream, sent in SETTINGS |
| `connection_receive_window` | 8 MiB | DATA receive credit shared across streams, raised with WINDOW_UPDATE at startup |
| `max_buffered_body_bytes` | 8 MiB | Aggregate budget for buffered request bodies on a server connection, raised to at least `max_body_bytes` |
| `max_trailer_bytes`, `max_trailer_fields` | Unbounded individually | Additional inbound trailer bounds within the overall header budget |
| `max_informational_responses` | Unbounded individually | Informational responses received before the final response on a stream |
| `max_queued_control_frames` | 1,024 | Outstanding control frames |
| `max_queued_output_bytes` | 256 KiB | Bytes queued by the native engine before transport batching |
| `max_concurrent_streams` | 100 | Simultaneously open streams |
| `max_requests_per_connection` | 1,000 | Requests accepted over a connection's lifetime |
| `max_concurrent_handlers` | 100 | Handler tasks per server connection, also limited by `max_concurrent_streams` |
| `max_header_block_bytes` | 64 KiB | Compressed bytes in one incoming field section |
| `max_header_block_frames` | 16 | HEADERS and CONTINUATION frames in one incoming field section |
| `max_decoded_header_bytes` | 16 KiB | Decoded names and values in one field section |
| `max_dynamic_table_bytes` | 4 KiB | HPACK dynamic table capacity. Zero disables it. |
| `max_resets_per_window` | 100 | Received RST_STREAM frames and resets sent for peer errors and request refusals |
| `max_settings_per_window` | 32 | Received SETTINGS frames, including acknowledgments |
| `max_pings_per_window` | 32 | Received PING frames, including acknowledgments |
| `max_empty_frames_per_window` | 100 | Empty nonfinal DATA frames and unknown empty frames |
| `abuse_window` | 1 second | Interval used by the frame counters |
| `settings_ack_timeout` | 10 seconds | Time allowed for the peer to acknowledge local SETTINGS |

Stream and handler concurrency must be 1–10,000. Header, request, and field-section limits and time
intervals must be positive. A zero frame-rate limit forbids that kind of received frame. The connection
sends GOAWAY with `ENHANCE_YOUR_CALM` for abuse and `SETTINGS_TIMEOUT` for a missing SETTINGS
acknowledgment. Dynamic table and decoded-header limits bound HPACK memory use. Both backends
encode Authorization, Proxy-Authorization, Cookie, Set-Cookie and fields marked `header_field::never_index`
as never-indexed literals. Both preserve the flag on receive.

A receive window must fit in 31 bits. The connection window starts at 65,535 bytes or higher. Streaming
DATA earns receive credit when the application consumes it or when the stream discards it.

Clients can open up to `max_concurrent_streams` streams per connection, subject to the peer's stream limit.
Each buffered response is capped by `max_body_bytes`. One-shot HTTP/1 URL calls that negotiate HTTP/2
carry over the configured `max_body_bytes`.

On a server connection, the effective buffered request receive budget is the larger of `max_body_bytes` and
`max_buffered_body_bytes`. Buffered request bytes stay charged while the handler runs, even if the stream resets.
If the aggregate budget runs out while buffering an otherwise valid request, the server resets that stream with
`REFUSED_STREAM` before it dispatches the request. Clients can retry the refused request on another stream.
Oversized bodies and invalid trailers reset their stream with `PROTOCOL_ERROR`.
See [RFC 9113 §8.7](https://www.rfc-editor.org/rfc/rfc9113#section-8.7).

When a request exceeds the lifetime quota, the server sends `GOAWAY(NO_ERROR)` and refuses new streams
with `REFUSED_STREAM` while accepted streams finish. Exceeding the reset budget or filling the control queue
can end the connection with `ENHANCE_YOUR_CALM`.

A streaming handler can publish a bodyless response, such as 204, before consuming the request. Its input
reader remains usable until the upload ends.

### Message fields on HTTP/2

`http::request` and `http::response` are shared with HTTP/1.1 and HTTP/3. On HTTP/2:

- Received messages have `version` `"HTTP/2"`. Header names are sent in lowercase.
- The `authority` argument (or the URL) supplies `:authority`; the request's `target` supplies `:path`. Targets
  start with `/`. Only `OPTIONS` may use `*`. Extended CONNECT supplies `:protocol` through
  `request.connect_protocol`.
- `Content-Length` and `Host` fields in `headers` are replaced by generated framing and the authority. A request's
  `Content-Type` header is kept; a response's comes from `response.content_type`.
- Connection-specific fields (`Connection`, `Keep-Alive`, `Proxy-Connection`, `Transfer-Encoding`, `Upgrade`) and a
  `TE` other than `trailers` are rejected. `TE: trailers` is permitted only in request headers.
- The server joins received Cookie fields with `; ` before dispatch.
- `request.keep_alive`, `request.chunked`, `response.close`, `response.chunked` and an outgoing `version` are
  ignored: HTTP/2 has its own framing and stream lifecycle. In particular `response.close` does not close the
  connection.
- Trailers are sent and received. HEAD requests and 204, 205 and 304 responses carry no body.

## Functions

### Compatibility client

```cpp
task<std::vector<http::response>> async_exchange(tcp::stream transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
task<std::vector<http::response>> async_exchange(tls::stream transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

Send the batch with one request per stream and return the responses in request order,
whatever order the streams complete in. The call owns `transport` and closes it after the batch. `authority` is
the HTTP authority (host and optional port), independent of the address the transport is connected to. The batch
must hold 1 to `max_concurrent_streams` requests and fit `max_requests_per_connection`. Stream openings honor
the peer's concurrent stream limit. If any stream fails, is reset or is incomplete, the whole call throws
without returning partial results or retrying.

The TCP form speaks HTTP/2 prior knowledge: it starts with the connection preface, with no HTTP/1.1 `Upgrade: h2c`.
The TLS form (`tls = true`) needs a stream whose verified handshake negotiated ALPN `h2`: configure the client
`tls::config` with `alpn = {"h2"}` before connecting.

```cpp
template <class Transport> // tcp::stream, or tls::stream with tls = true
task<http::response> async_get(Transport transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

A batch of one `GET` of `target`. Returns that response; the connection is closed afterwards. For new multiplexed code, use `connection::request()`. See the [migration guide](../../migration/0.6-to-1.0.md#http2-connections).

### Server

```cpp
task<void> serve_connection(tcp::stream transport, http::handler handle, limits bounds = {});
task<void> serve_connection(tls::stream transport, http::handler handle, limits bounds = {});
```

Serve one connection until the peer finishes or the connection fails. The call owns `transport`. The TLS form
needs a completed handshake that negotiated `h2`. Errors and cancellation propagate to the caller.

```cpp
task<void> serve(tcp::listener& listener, http::handler handle, limits bounds = {});
task<void> serve(tcp::listener& listener, const tls::config& configuration, http::handler handle,
                 limits bounds = {});
```

Accept connections and serve each one until `listener` is closed or the call is canceled; then cancel and join
every accepted connection and return normally. A failing connection (or, in the TLS form, a failed handshake) ends
only itself. The TLS form performs each handshake with `configuration`, which must have a certificate and ALPN
`{"h2"}`.

`http::handler` is `std::function<task<http::response>(http::request)>`; see [routing](../http/router.md) for
building one from a router.

### URL client

```cpp
task<http::response> async_fetch(io_context&, std::string url, http::request, limits bounds = {});
task<http::response> async_get(io_context& io, std::string url, limits bounds = {});
task<http::response> async_post(io_context& io, std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {});
task<http::response> async_fetch(std::string url, http::request request, limits bounds = {});
task<http::response> async_get(std::string url, limits bounds = {});
task<http::response> async_post(std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {});
http::response fetch(std::string url, http::request request, blocking_options wait = {}, limits bounds = {});
http::response get(std::string url, blocking_options wait = {}, limits bounds = {});
http::response post(std::string url, std::string body, std::string content_type = "application/octet-stream",
                    blocking_options wait = {}, limits bounds = {});

// With tls = true: the caller's TLS configuration, for https:// only.
task<http::response> async_fetch(io_context&, const tls::config&, std::string url, http::request,
                                 limits bounds = {});
task<http::response> async_get(io_context& io, const tls::config& trust, std::string url, limits bounds = {});
http::response fetch(const tls::config& trust, std::string url, http::request request,
                     blocking_options wait = {}, limits bounds = {});
http::response get(const tls::config& trust, std::string url, blocking_options wait = {}, limits bounds = {});
```

Each call opens one connection, sends one request and returns its response. `http://` URLs use prior knowledge;
`https://` URLs use TLS with the system trust store and ALPN `h2` (an `https://` URL without `tls = true` throws
`std::system_error` with `std::errc::not_supported`). A caller-supplied `tls::config` must set ALPN `{"h2"}`
itself and outlive the call. These calls share their URL, request and deadline rules with the HTTP/1 and HTTP/3
URL clients; see [URL clients](../http/clients.md). The blocking forms run on a private context and throw
`std::logic_error` when called inside a PACE context.

## Errors

| Condition | Exception |
|:--|:--|
| Invalid `limits`, empty authority, empty or oversized batch, invalid request or outgoing header, `CONNECT` | `std::invalid_argument` |
| Outgoing headers over the limits | `std::length_error` |
| TLS transport without ALPN `h2`, peer protocol error, reset or incomplete stream, GOAWAY that refuses a request | `std::runtime_error` |
| Peer refused an unprocessed request with `REFUSED_STREAM` | `http::request_refused`, derived from `http::protocol_error` |
| Incoming headers or body over the limits | `std::length_error` or a protocol error |
| Server: request truncated by end of input, or response output blocked after it | `http::protocol_error` |
| Call from another context | `std::logic_error` |
| Cancellation, or the context stopped | `std::system_error` with `std::errc::operation_canceled` |
| Socket and TLS errors | `std::system_error` from the transport |

A handler that throws produces a `500 Internal Server Error` response for its stream; the connection continues.
Cancellation of a handler is not turned into a response. `serve()` isolates accepted connections, so these
errors never reach its caller; `serve_connection()` and `async_exchange()` propagate them.

## Threads and concurrency

- All calls run on the context that owns the transport; one connection is driven by one coroutine that owns the
  protocol session and the transport.
- Within one connection, completed requests run their handlers concurrently, up to
  `min(max_concurrent_handlers, max_concurrent_streams)`. A handler suspended on asynchronous I/O does not block
  other streams or protocol progress, and handler completions wake the driver without polling. This is
  cooperative concurrency on one context, not parallel CPU work: a handler doing synchronous work blocks the
  context. Handler state shared between requests must tolerate coroutine interleaving.
- Ready requests wait within the stream limit while handler slots are busy; there is no unbounded queue. Responses
  may complete out of order.
- After a clean TCP end of input, already complete requests still run and their responses use the peer's remaining
  flow-control credit; truncated requests fail the connection, and a response that would need more credit fails
  instead of waiting.

## Lifetime and ownership

- `async_exchange`, `async_get`, `serve_connection` and the URL client own their transport and close it before
  completing.
- `serve()` borrows `listener` and, in the TLS form, `configuration`: both must outlive the call. Closing the
  listener cancels and joins every accepted connection before `serve()` returns; stopping the context also cancels
  unrelated work on it.
- When a connection ends, queued requests are dropped and running handlers are canceled and joined before the
  call returns. PACE waits inside a handler observe that cancellation automatically; custom awaiters must take
  part in [cancellation](../runtime/structured-concurrency.md). Anything a handler captures must stay valid until
  then.
- A reset stream discards its pending response and cancels its handler. The slot and any buffered body
  remain charged until the handler exits.

## Flow control

[Streaming routes](../http/router.md) apply the stream's flow control to request reads and response writes.
A handler failure before starting the response produces a 500. After the response starts, the server sends
`RST_STREAM(INTERNAL_ERROR)`. A TCP half-close still lets completed requests send within existing credit.
Use [`http::client`](../http/clients.md#per-origin-connections) to pool sessions by origin.

## Priorities and extended CONNECT

The native scheduler applies RFC 9218 urgency `u=0` through `u=7` and incremental delivery `i` from
the `Priority` field and incoming `PRIORITY_UPDATE` frames. The default urgency is 3. Equal-priority
nonincremental bodies are sent in stream order, while incremental bodies share available credit. After
every 64 KiB of DATA, the longest-waiting writable stream gets a frame.
Legacy PRIORITY frames do not change scheduling.

Register a streaming `CONNECT` handler on `/` for classic CONNECT. Its target is the request authority, which
must contain the host and explicit port to authorize. Routing uses TLS SNI when available and the default
virtual host otherwise. Extended CONNECT uses the target path and puts the protocol token
in `request.connect_protocol`. The server advertises `SETTINGS_ENABLE_CONNECT_PROTOCOL` and the client waits
for that setting before opening an extended tunnel.

On either kind of request, `co_await writer.accept_tunnel()` sends the successful response head and hands the
handler an `http::tunnel`. `shutdown_write()` sends END_STREAM in that direction. In-flight DATA in the other
direction is still readable, and credit follows bytes the handler consumes. Return or cancel only after any
operations on the tunnel have joined. Reject a tunnel by sending a non-2xx through `writer.start()`.
Established tunnels have flow control and are exempt from the HTTP body totals. A peer reset of an accepted
tunnel raises `std::system_error` with `std::errc::connection_reset` on reads and writes. When an accepted server
tunnel fails with a transport error, the server sends `RST_STREAM(CONNECT_ERROR)`.
[RFC 9113 §8.5](https://www.rfc-editor.org/rfc/rfc9113.html#section-8.5)

Use `http2::serve_connection()` with an ALPN-`h2` TLS stream over a CONNECT tunnel to serve HTTP/2 inside it.
The request connection metadata includes SNI. TCP endpoints are empty when the transport has none.

Use `co_await connection.open_tunnel(request)` to open a client tunnel. A connection for classic CONNECT
uses the destination authority as its constructor's authority. For extended CONNECT, fill in the target path and
protocol. The connection lives through the tunnel's use. For WebSocket framing, use the
[WebSocket transport](../websocket/README.md#http2).

An HTTP/2 streaming response can send trailers determined at the end of the exchange. For example, call
`co_await writer.finish({{"grpc-status", "0"}})` after the last write. The client receives trailers after EOF.
The handler can continue reading the request after finishing its response. HTTP/2 on cleartext TCP uses prior
knowledge.

## Local benchmark

Build with `--protocol_benchmarks=y` and run `pace_protocol_multiplex --protocol h2 --rtt-ms 20` to add
20 ms of loopback round-trip latency. Add `--h2-window 65535` to compare with 65,535-byte stream and
connection windows.

## See also

- [HTTP messages and handlers](../http/README.md), [routing](../http/router.md), [URL clients](../http/clients.md)
- [HTTP/1](../http1/README.md), [HTTP/3](../http3/README.md), [TLS](../tls/README.md)
- [Protocol tuning](../../guides/protocol-tuning.md)
- Tutorial: [HTTP/2](../../tutorial/12-http2.md)
- [Runnable example](../../../examples/tutorial_http2.cpp)
- [RFC 9113](https://www.rfc-editor.org/rfc/rfc9113)

## Proxy connections

Set `.proxy = &chain` in the URL client limits to use HTTP/2 over a tunneled TCP connection. HTTPS requests verify the origin inside the tunnel. [Proxy options](../proxy/README.md)

## Datagram tunnels

`connection::open_datagrams(request)` opens an extended CONNECT after the peer enables
`SETTINGS_ENABLE_CONNECT_PROTOCOL`. The streaming handler accepts it with `body_writer::accept_datagrams()`. `datagram_tunnel::send(bytes)` takes a `std::span<const std::byte>`; `receive()` returns the next datagram as an
owned `std::vector<std::byte>`, or `std::nullopt` at the end of the tunnel.
HTTP/2 carries each HTTP Datagram in a DATAGRAM capsule on the request stream. DATAGRAM capsule values
are bounded to 65,528 bytes. Unknown capsule types are skipped incrementally. A malformed capsule
fails `datagram_tunnel::receive()` with `http::protocol_error`. The server resets the stream with
`PROTOCOL_ERROR`. When a datagram handler ends with the request side still open, HTTP/2 resets the
stream with `CANCEL`. See [CONNECT-UDP](../../guides/connect-udp.md).
