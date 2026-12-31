# WebSocket

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::websocket` provides RFC 6455 WebSocket clients and servers over TCP (`ws`) and, with TLS enabled, over
verified TLS (`wss`): the HTTP/1.1 Upgrade handshake, text and binary messages, fragmentation, subprotocol
selection, ping/pong and the closing handshake. With HTTP/2 or HTTP/3 enabled, the same streams also run over an
extended CONNECT stream ([RFC 8441](https://www.rfc-editor.org/rfc/rfc8441),
[RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)); see [HTTP/2](#http2) and [HTTP/3](#http3). A route of an HTTP
server ([`http::app`](../http/app.md), `http1::app`, a `router`) serves both the HTTP/1.1 Upgrade and extended
CONNECT with one [`accept_handler`](#extended-connect).

| Header | Package config |
|:--|:--|
| `<pace/websocket.hpp>` (content in `<pace/websocket/stream.hpp>` and the headers below) | `websocket` (on by default); `secure_stream` also needs `tls = true`; the `connect` overloads for HTTP/2 and HTTP/3 connections need `http2 = true` or `http3 = true` |

The module defines `PACE_HAS_WEBSOCKET`. `<pace/websocket.hpp>` includes the parts the build supports: the
server-side API for HTTP routes (`<pace/websocket/tunneled.hpp>`: `tunneled_stream` and `accept_handler`) in every
build, and the `connect()` overload of each built HTTP version (`<pace/websocket/http2.hpp>`,
`<pace/websocket/http3.hpp>`), so an HTTP/3 build without HTTP/2 has the whole HTTP/3 WebSocket API. Plain `ws` has
no OpenSSL dependency and does not use the HTTP/1 module: a WebSocket stream parses its own Upgrade request or
response; `accept_handler` uses the HTTP types every HTTP server shares (`pace.http`). Nonces and masking keys come from the operating
system's cryptographic random generator. The C++ named module is `pace.websocket`.

After Upgrade, construct `websocket::message_stream adapter(std::move(ws))` on the owning context to use
`pace::relay` over ws or wss. Both peers must agree on the framing convention. An empty **text** message
signals EOF in one direction. All other text and binary payloads form one byte stream, including across
fragment boundaries. Empty binary messages contribute no bytes. Writes use binary messages within the
configured frame limit. After `shutdown_write()` the peer can still reply. Once both directions signal EOF,
the adapter sends a normal WebSocket Close. An ordinary peer Close ends the entire connection.

## Synopsis

```cpp
#include <pace/runtime.hpp>
#include <pace/websocket.hpp>

#include <iostream>

namespace ws = pace::websocket;

pace::task<void> echo(pace::tcp::stream transport)
{
    auto socket = co_await ws::accept(
        std::move(transport),
        {"echo"},
        [](const ws::upgrade_request& request) { return request.target == "/echo"; } // Your Origin/auth policy.
    );
    while (auto message = co_await socket.receive()) // nullopt once the peer has closed.
    {
        co_await socket.send(std::move(*message));
    }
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
                    auto server = group.spawn(
                        [&]() -> pace::task<void> { co_await echo(co_await listener.accept()); }
                    );

                    auto socket = co_await ws::connect(listener.local_endpoint(), "localhost", "/echo", {"echo"});
                    co_await socket.send_text("Hello from PACE");
                    if (auto reply = co_await socket.receive())
                    {
                        std::cout << std::get<std::string>(reply->payload) << " (" << socket.selected_protocol()
                                  << ")\n";
                    }
                    co_await socket.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}
```

## Types

### `role`, `message_type` and `message`

```cpp
enum class role { client, server };
enum class message_type { text, binary };

struct message
{
    std::variant<std::string, std::vector<std::byte>> payload{};

    [[nodiscard]] message_type type() const noexcept;
};
```

`role` selects which side of the Upgrade handshake a stream performs. A `message` is one complete application
message, reassembled from its fragments. Its `payload` holds a `std::string` for a text message, which must be
valid UTF-8, or a `std::vector<std::byte>` for a binary message, which may hold any bytes. `type()` derives
`message_type::text` or `message_type::binary` from the payload; a default-constructed message is an empty text
message. Build one with `message{std::string("hi")}` or `message{bytes}`, or read one with
`std::get_if<std::string>(&value.payload)`.

### `limits`

```cpp
struct limits
{
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_frame_bytes = std::size_t{64} * 1024;
    std::size_t max_message_bytes = std::size_t{1024} * 1024;
    std::size_t max_fragments = 1024;
    std::size_t max_control_frames = 1024;
};
```

Per-stream bounds, passed to the constructor or the helper functions.

- `max_header_bytes`: the HTTP Upgrade request or response head. Header parsing also accepts at most 100 fields.
- `max_frame_bytes`: payload of one data frame, sent or received.
- `max_message_bytes`: payload of one reassembled message.
- `max_fragments`: data frames in one message.
- `max_control_frames`: ping, pong and close frames handled by one `receive()` call, which bounds control-frame
  floods.

`max_header_bytes` must be 64 bytes to 1 MiB; the others must be nonzero, and `max_frame_bytes` may not exceed
`max_message_bytes`. Sizes are checked before the payload is allocated.

### `upgrade_request`

```cpp
struct upgrade_request
{
    std::string target;
    std::string host;
    std::string origin;
    std::vector<std::string> protocols;
};
```

What a client asked for, as returned by a server's `accept()` and passed to its authorization callback: the
request target (path and query), the `Host` and `Origin` values and the offered subprotocols in the client's order.
Other request headers are not exposed. A request without `Host`, with two `Host` lines or with a `Host` that is not
`uri-host[:port]` is answered with 400, as by the HTTP/1 server.

### `protocol_error`

```cpp
class protocol_error : public std::system_error
{
public:
    protocol_error(std::uint16_t code, const std::string& message);
    [[nodiscard]] std::uint16_t close_code() const noexcept;
};
```

A WebSocket protocol violation, by the peer or in the upgrade exchange. `close_code()` is the RFC 6455 status that
describes it: 1002 (protocol error), 1007 (invalid UTF-8), 1008 (policy: control-frame flood, or an upgrade the
application rejected) or 1009 (message, frame or fragment limit). Its `code()` compares equal to
`std::errc::message_size` for close code 1009 and to `std::errc::protocol_error` otherwise. Because it is a
`std::system_error`, catch it before `std::system_error`.

### `basic_stream`, `stream` and `secure_stream`

```cpp
template <class Transport>
class basic_stream
{
public:
    explicit basic_stream(Transport transport, role mode, limits bounds = {});
    ~basic_stream();
    basic_stream(basic_stream&&) noexcept;
    basic_stream& operator=(basic_stream&&) noexcept;

    // Not on tunneled_stream:
    task<void> handshake(std::string host, std::string target = "/", std::vector<std::string> protocols = {});
    task<upgrade_request> accept(std::vector<std::string> supported_protocols = {},
                                 std::function<bool(const upgrade_request&)> authorize = {});

    task<std::optional<message>> receive();
    task<std::size_t> receive_batch(std::span<message> destination);
    task<result<std::size_t>> receive_batch(as_result_t, std::span<message> destination);
    task<void> send(message value, std::size_t fragment_bytes = 0);
    task<void> send_batch(std::span<const message> messages, std::size_t fragment_bytes = 0);
    task<void> send_text(std::string text, std::size_t fragment_bytes = 0);
    task<void> send_binary(std::span<const std::byte> bytes, std::size_t fragment_bytes = 0);
    task<void> ping(std::span<const std::byte> payload = {});
    task<void> pong(std::span<const std::byte> payload = {});
    task<void> send_close(std::uint16_t code = 1000, std::string reason = {});
    task<bool> close_gracefully(std::uint16_t code = 1000, std::string reason = {},
                                std::chrono::milliseconds linger = std::chrono::milliseconds(100));
    void close() noexcept;

    bool is_open() const noexcept;
    io_context& context() const noexcept;
    std::string selected_protocol() const;
    std::optional<std::uint16_t> peer_close_code() const;
    std::string peer_close_reason() const;
};

using stream = basic_stream<tcp::stream>;
using secure_stream = basic_stream<tls::stream>; // with tls = true
```

A WebSocket over an owned transport: a connected `tcp::stream`, a `tls::stream` whose handshake has completed
and negotiated no ALPN or `http/1.1`, or a proxy stream; or over an extended CONNECT stream
([`tunneled_stream`](#tunneled_stream-tunnel_transport-and-tunneled_handler)), which has no `handshake()` or
`accept()` because the HTTP exchange is its opening handshake. Give the
transport to the WebSocket before reading any HTTP bytes from it: the stream parses the Upgrade itself, including
frame bytes that arrive with the headers. There is no conversion from a request already parsed by an HTTP server.

**Serving WebSocket on an HTTP server.** A route of [`http::app`](../http/app.md), `http1::app` or a `router`
served by the HTTP/1, HTTP/2 or HTTP/3 servers does not use `basic_stream::accept`: the server has read the
request by the time the route runs. Register [`accept_handler`](#extended-connect) instead, on a `GET` route for
the HTTP/1.1 Upgrade (`ws://`, and `wss://` on a TLS listener) and on a `CONNECT` route for extended CONNECT; the
same handler serves both, and its session gets a `tunneled_stream`. A raw listener of its own, accepted with
`websocket::accept` as in the [synopsis](#synopsis), remains the way to serve WebSocket without an HTTP server.

- `basic_stream(transport, mode, bounds)` takes ownership of `transport` and validates `bounds`.
- `handshake(host, target, protocols)` performs the client Upgrade. `host` is the `Host` value, independent of the
  numeric address the transport is connected to; `target` is an origin-form path and query starting with `/`,
  without a fragment; `protocols` are the offered subprotocols. The client checks the exact accept key, the
  `Connection` and `Upgrade` tokens, that the selected subprotocol was offered, and that no extension was
  negotiated.
- `accept(supported_protocols, authorize)` performs the server Upgrade and returns the `upgrade_request`. The
  server selects the first of its `supported_protocols` that the client offered; with no overlap it selects none,
  as RFC 6455 allows, so check `selected_protocol()` if your application requires one. `authorize`, if set, runs
  synchronously and must not block; returning false answers 403. An invalid request is answered with 400, and a
  WebSocket version other than 13 with 426 and the supported version.
- `receive()` returns the next complete message. It reassembles fragments, validates UTF-8 after reassembly,
  answers ping and consumes pong, also between the fragments of a message. After a peer close it sends the close
  reply, closes the transport and returns an empty optional.
- `send(value, fragment_bytes)` sends one message in frames of `fragment_bytes`; 0, or a value larger than
  `max_frame_bytes`, means `max_frame_bytes`. Text is checked for UTF-8. The data is owned across suspension.
  `send_text` and `send_binary` are shorthands; `send_binary` copies `bytes` before it returns.
- `ping(payload)` and `pong(payload)` send control frames of at most 125 bytes, copying `payload` before they
  return. Incoming pings are answered by
  `receive()`; there is no pong callback or heartbeat timer.
- `send_close(code, reason)` starts the closing handshake; then call `receive()` to process the peer's reply. The
  reason must be valid UTF-8 of at most 123 bytes. No data may be sent afterwards.
- `close_gracefully(code, reason, linger)` sends close (unless already sent), discards incoming messages until the
  peer's close frame arrives, and closes the transport in every case. It returns true if the peer's close frame
  arrived and false if `linger` expired first (a zero linger does not wait); other errors propagate, and a negative
  linger throws `std::invalid_argument` before anything is sent. The linger is cooperative and its timer is
  released as soon as the exchange ends.
- `close()` and the destructor close the transport at once, without a closing handshake.
- `selected_protocol()` is the negotiated subprotocol or an empty string. `peer_close_code()` and
  `peer_close_reason()` report the peer's close frame; the code is empty if none arrived or it carried no status.

### Batched messages

`receive_batch(slots)` waits for the first message using the same rules as `receive()`. It fills more slots only
while complete, unfragmented data frames are already buffered. A control frame, a fragment or a partial frame
stays queued for the next receive. The return value is the number of messages in the filled prefix. Zero means
the peer closed. An empty destination throws `std::invalid_argument` without closing the stream.
A successful receive replaces only the returned prefix. Reusing the slots lets the stream reuse their storage.
A busy stream periodically gives other work on its context a turn between frames. A batch can therefore end
with complete data still buffered. Pass the slots again to continue.

`receive_batch(pace::as_result, slots)` returns a `pace::result<std::size_t>` under the same buffering and
lifetime rules. A successful zero indicates a peer close frame. EOF before that frame is a protocol error.
Transport, protocol and cancellation failures carry error codes. Discard the slot contents on failure.
An empty destination returns `std::errc::invalid_argument`. Overlapping reads still throw `std::logic_error`.

`send_batch(messages, fragment_bytes)` checks every message before writing. Each message follows the same
limits and fragmentation rules as `send()`, including a fresh mask for each client frame. Small adjacent
messages can share a transport write. The temporary space for combining frames is bounded by the resource
profile's initial read size. A write failure may leave a prefix on the wire.

Both calls borrow their spans until completion. Keep the destination exclusively available during a receive
and the outgoing messages unchanged during a send. Discard the destination contents if a receive fails.
A typical echo loop can reuse the same slots on each iteration.

```cpp
std::array<pace::websocket::message, 16> slots;
while (const auto count = co_await socket.receive_batch(slots))
{
    co_await socket.send_batch(std::span(slots).first(count));
}
```

### `tunneled_stream`, `tunnel_transport` and `tunneled_handler`

```cpp
class tunnel_transport; // opaque

using tunneled_stream = basic_stream<tunnel_transport>;
using tunneled_handler = std::function<task<void>(tunneled_stream&)>;
```

A `tunneled_stream` is a WebSocket whose opening handshake the HTTP layer performed: one HTTP/2 or HTTP/3 extended
CONNECT stream, or an HTTP/1.1 connection that an HTTP server switched with a 101 response for `accept_handler`. It is
the same type for all three versions, in every build with the `websocket` module. Its `tunnel_transport` is opaque:
only [`accept_handler`](#extended-connect) and the [`connect`](#extended-connect) overloads for HTTP connections
create one. The stream has every member of `basic_stream` except `handshake()` and `accept()`, which do not compile for
it. A `tunneled_handler` runs one WebSocket session; its stream is valid until the returned task completes.

## Functions

```cpp
template <class Transport>
task<basic_stream<Transport>> upgrade(Transport transport, std::string authority, std::string target = "/",
                                      std::vector<std::string> protocols = {}, limits bounds = {});
```

Client: wrap a connected TCP or handshaken TLS `transport` and perform `handshake()`. `authority` is the `Host`
value, including the port when needed, not a URL. Use this form for `wss` after the TLS handshake.

```cpp
template <class Transport>
task<basic_stream<Transport>> accept(Transport transport, std::vector<std::string> protocols = {},
                                     std::function<bool(const upgrade_request&)> authorize = {},
                                     limits bounds = {});
```

Server: wrap an accepted TCP or handshaken TLS `transport` and perform `basic_stream::accept()`. An empty
`authorize` accepts every request. It returns only the stream; use the member `accept()` when you also need the
`upgrade_request`.

```cpp
task<stream> connect(io_context& io, tcp::endpoint peer, std::string authority, std::string target = "/",
                     std::vector<std::string> protocols = {}, limits bounds = {});
task<stream> connect(tcp::endpoint peer, std::string authority, std::string target = "/",
                     std::vector<std::string> protocols = {}, limits bounds = {});
```

Client: connect TCP to the numeric `peer`, then `upgrade()`. The second form uses the current context.

```cpp
task<basic_stream<proxy::stream>> connect(tcp::endpoint peer, std::string authority, proxy::connect_options options,
                                          std::string target = "/", std::vector<std::string> protocols = {},
                                          limits bounds = {});
```

With `proxy = true`. Client: open a connection to `peer` through the proxy chain in `options`, then `upgrade()`;
see [proxy connections](#proxy-connections).

The helpers own their transport and every argument; references captured by the `authorize` callback stay
borrowed. They do not parse `ws://` URLs or resolve names; use [DNS](../dns/README.md) for that.

### Extended CONNECT

```cpp
http::handler accept_handler(tunneled_handler handle, std::vector<std::string> protocols = {},
                             std::function<bool(const upgrade_request&)> authorize = {}, limits bounds = {});

task<void> connect(http2::connection& connection, std::string target, tunneled_handler handle,
                   std::vector<std::string> protocols = {}, limits bounds = {}); // with http2 = true
task<void> connect(http3::connection& connection, std::string target, tunneled_handler handle,
                   std::vector<std::string> protocols = {}, limits bounds = {}); // with http3 = true
```

`accept_handler` returns an [`http::handler`](../http/README.md#handler) for a WebSocket route. Register it with
`router::add("CONNECT", path, …)` for extended CONNECT on HTTP/2 and HTTP/3, and on `GET` for the RFC 6455 HTTP/1.1
Upgrade; one handler can serve both routes:

- **Extended CONNECT** (`CONNECT` with `:protocol` `websocket`): it answers 200, or 400 to a request that is not a
  valid WebSocket extended CONNECT.
- **HTTP/1.1 Upgrade** (`GET`): it validates the request as `basic_stream::accept` does: HTTP/1.1, no body,
  `Upgrade: websocket` and `Connection: upgrade` among the tokens, a single well-formed 16-byte
  `Sec-WebSocket-Key`, at most one `Origin`. It answers 101 with `Sec-WebSocket-Accept` through the server's
  takeover of the connection (`body_writer::accept_tunnel`) and runs `handle` on the switched connection, which
  closes when the session ends. After the closing handshake the server sends its FIN and waits at most 100 ms for
  the client's, as `tcp::stream::close_gracefully` does, so a client that keeps the connection open cannot hold it.
  A version other than 13 gets 426 with `Sec-WebSocket-Version: 13`, `Upgrade: websocket` and
  `Connection: upgrade, close`, any other invalid request 400; on HTTP/2 and HTTP/3, where `GET` cannot upgrade, it
  gets 400. A rejected Upgrade request is answered with `Connection: close`, like every HTTP/1.1 request that asks
  for an Upgrade the route does not perform.

In both cases it selects the first of `protocols` that the client offered, asks `authorize` (if set; it runs
synchronously and must not block; it sees the target, `Host` or `:authority`, `Origin` and offered protocols) and
answers 403 when it returns false, applies `bounds` to the stream, and runs `handle`. It throws
`std::invalid_argument` for an empty `handle` or an invalid protocol list.

The server does not time out an idle session: after the handshake the HTTP server's request and header timeouts no
longer apply. The stream's operations follow the handler's own cancellation and deadlines, so bound them there, for
example with `with_deadline(deadline::after(60s), socket.receive())`.

`connect` opens an extended CONNECT stream for the origin-form `target` on an established connection, offers
`protocols`, validates the answer and runs `handle` with the stream. Other requests can run on the connection
meanwhile. It returns when `handle` has finished and the session has ended; the stream lives in the connection's
request stream, so it cannot outlive the call. It throws `std::invalid_argument` for an invalid target or protocol
list and `websocket::protocol_error` for a rejected or invalid answer.

## Errors

| Condition | Exception |
|:--|:--|
| Invalid role or limits, invalid host, target or subprotocol list, Upgrade request over `max_header_bytes`, invalid outgoing message (UTF-8, size, fragment count), control payload over 125 bytes, invalid close code or reason | `std::invalid_argument` |
| Peer protocol violation, invalid or rejected Upgrade or extended CONNECT, end of input without a close frame | `websocket::protocol_error` (code `message_size` for close code 1009, else `protocol_error`) |
| Conflicting operation, call from another context, operation before the Upgrade, handshake in the wrong role or twice, send after close, use of a moved-from stream, TLS transport with ALPN other than `http/1.1` | `std::logic_error` |
| Cancellation, or the context stopped | `std::system_error` with `std::errc::operation_canceled` |
| Transport already closed | `std::system_error` with `std::errc::bad_file_descriptor` |
| Socket and TLS errors | `std::system_error` from the transport |

Because `websocket::protocol_error` derives from `std::system_error`, catch it before `std::system_error`.

The stream rejects wrong masking direction, reserved bits and opcodes, extensions, non-minimal length encodings,
unexpected continuations, fragmented or oversized control frames, invalid UTF-8, invalid close codes and
oversized messages. After a protocol error during an open session it sends the matching close frame (best effort)
and closes the transport. Failures during active operations close the transport. Rejecting a conflicting
operation or an empty receive batch leaves the stream and any active operation alone.

## Threads and concurrency

- One receive and one send may run together, including batches and upgraded or extended CONNECT streams.
  A pending receive can coexist with a push, `ping()`, `pong()` or `send_close()`. A second read or a second
  write throws `std::logic_error`. A TLS or proxy transport reporting `supports_concurrent_io() == false`
  permits one operation total. The opening handshake and `close_gracefully()` require both directions idle.
- The receiver sends automatic pong and close replies between complete frames, after any bounded write
  already in progress. A peer close interrupts unsent fragments or messages with `std::errc::broken_pipe`.
  The pending receive processes the close reply to `send_close()` and returns an empty optional or a batch
  count of zero when it observes the peer close. Consume any earlier data messages as usual.
- Cancelling either active direction closes the transport, even when waiting for the first byte. Join both
  operations before moving or destroying the stream. Serialize multiple producers in the application.
- Every member runs on the transport's context. Call `close()` on that thread too, or while the context is not
  running.

## Lifetime and ownership

- The stream owns its transport and closes it when destroyed. Keep the stream and its context alive until every
  operation has completed.
- Move a stream only while it is idle. A moved-from stream supports only destruction, assignment, `close()` and
  `is_open()`.
- Single sends own the data. Batch operations borrow caller storage. Received messages belong to the caller.
- The `authorize` callback is stored for the duration of `accept()`, or by the handler that `accept_handler`
  returns; what it captures by reference must outlive it.
- A `tunneled_stream&` is valid only while its `tunneled_handler` runs. On an HTTP/1.1 connection the session owns
  the connection: it closes when the handler returns, and the server does not read another request from it.

## Limits and defaults

| Setting | Default | Bounds |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB | 64 bytes – 1 MiB |
| `max_frame_bytes` | 64 KiB | nonzero, ≤ `max_message_bytes` |
| `max_message_bytes` | 1 MiB | nonzero |
| `max_fragments` | 1024 per message | nonzero |
| `max_control_frames` | 1024 per `receive()` | nonzero |
| Upgrade header fields | 100 | fixed |
| Control frame payload | 125 bytes | fixed |
| Close reason | 123 bytes of UTF-8 | fixed |
| `close_gracefully()` linger | 100 ms | |
| Default close code | 1000 | |
| Receive buffer | 8 KiB per stream | grows to hold one whole data frame, up to 68 KiB; returns to 8 KiB after 16 consecutive data frames that fit it |

The stream does not provide `permessage-deflate`, URL parsing, automatic reconnection or partial message delivery.

## See also

- [TLS](../tls/README.md) for `secure_stream`
- [TCP](../net/tcp.md), [HTTP/1](../http1/README.md), [HTTP/2](../http2/README.md), [HTTP/3](../http3/README.md)
- [HTTP handlers and routing](../http/router.md) for `accept_handler`
- Tutorial: [WebSocket](../../tutorial/11-websocket.md)
- [Runnable example](../../../examples/tutorial_websocket.cpp)
- [RFC 6455](https://www.rfc-editor.org/rfc/rfc6455), [RFC 8441](https://www.rfc-editor.org/rfc/rfc8441),
  [RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)

## Proxy connections

Use `websocket::connect(peer, authority, {.proxy = chain})` to open a WebSocket over a proxy chain. The opening
handshake carries the origin authority. Set the timeout, deadline or cancellation token in the nested `client`
options to give tunnel setup and the HTTP Upgrade one operation budget. [Proxy options](../proxy/README.md)

## HTTP/2

Enable the `websocket = true` and `http2 = true` package configs for RFC 8441 extended CONNECT.
On the server, register `websocket::accept_handler(handle, protocols, authorize, bounds)` on a CONNECT
route. On the client, open an [HTTP/2 connection](../http2/README.md) and await
`websocket::connect(connection, target, handle, protocols, bounds)`.

```cpp
pace::http::router routes;
const auto chat = pace::websocket::accept_handler(
    [](pace::websocket::tunneled_stream& socket) -> pace::task<void>
    {
        while (auto message = co_await socket.receive())
        {
            co_await socket.send(std::move(*message));
        }
    }
);
routes.add("CONNECT", "/chat", chat); // RFC 8441 and RFC 9220 clients
routes.get("/chat", chat);            // ws:// and wss:// clients (HTTP/1.1 Upgrade)

// Client, on an established pace::http2::connection named connection:
co_await pace::websocket::connect(
    connection,
    "/chat",
    [](pace::websocket::tunneled_stream& socket) -> pace::task<void>
    {
        co_await socket.send_text("hello");
        auto reply = co_await socket.receive();
        co_await socket.close_gracefully();
    }
);
```

Both callbacks receive an established `websocket::tunneled_stream&` and can send, receive and close
messages while the callback is running. Other HTTP/2 requests can use the same connection concurrently.
HTTP/2 flow control bounds data in flight. Set `http2::limits::max_streamed_body_bytes` to limit total
received tunnel bytes. The total is unlimited by default. A completed WebSocket Close handshake
ends the HTTP/2 stream with END_STREAM. A close timeout or abrupt closure resets the tunnel with
`RST_STREAM(CANCEL)` and releases the tunnel without waiting for more data from the peer.

## HTTP/3

Enable `websocket = true` and `http3 = true` for RFC 9220; HTTP/2 is not needed. Register the same
`websocket::accept_handler()` on a CONNECT route of an HTTP/3 server. On the client, establish QUIC with ALPN
`h3`, construct an `http3::connection` and await `websocket::connect(connection, target, handle, …)`. The stream
type, callbacks, subprotocol list and authorization callback are the same as on HTTP/2. Each WebSocket uses one
request stream while other requests can use the same connection. An orderly WebSocket close sends a stream FIN.
An abrupt server close resets the stream with `H3_REQUEST_CANCELLED`.
[HTTP/3 connection](../http3/README.md#connection-and-request_stream)
