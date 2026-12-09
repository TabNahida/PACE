# Type-erased transports (`any_stream`, `any_datagram_transport`)

[简体中文](transports.zh.md) · [Networking](README.md)

## Overview

`pace::any_stream` holds any [`byte_stream`](README.md#byte_stream) and `pace::any_datagram_transport<Peer>` holds
any `datagram_transport<Peer>`, each as one owning, move-only object. They let an API take "a stream" or "a datagram
path" that the application supplies without becoming a template: a stream from another layer (a SOCKS or HTTP
CONNECT tunnel, a TLS stream, a stream from a userspace TCP stack or another proxy protocol), or a datagram path such
as a socket bound to an egress interface or another proxy's UDP association.

| Header | Contents | Package config |
|:--|:--|:--|
| `<pace/net/any_stream.hpp>` | `pace::any_stream` | always included |
| `<pace/net/datagram_transport.hpp>` | `pace::datagram_transport`, `pace::datagram_receipt`, `pace::received_datagram`, `pace::any_datagram_transport` | always included |

Both headers are included by `<pace/net.hpp>`; with `modules = true` the names are exported by `import pace.net;`.

What takes them:

- `any_stream` satisfies `byte_stream` itself, so everything that takes a byte stream takes it: `pace::write`,
  `pace::read_exact`, `pace::relay` and the generic [`tls::stream` constructor](../tls/README.md#custom-transports),
  which turns any stream into a TLS stream.
- [`http1::basic_connection<any_stream>`](../http1/client.md#basic_connection-connection-secure_connection) runs
  HTTP/1 client exchanges over any stream: plain `http` over the stream itself, `https` over a `tls::stream` built
  on it.
- `any_datagram_transport<Peer>` names the far end with `Peer`: `udp::endpoint` for numeric UDP peers (a
  `udp::socket` is a `datagram_transport<udp::socket, udp::endpoint>` as it is), or a protocol's own address type
  where a peer can be a host name, such as a SOCKS5 destination (`proxy::address`).
- The [proxy client](../proxy/README.md#over-a-callers-transport) runs the SOCKS5 handshake (`proxy::open`) and HTTP
  CONNECT (`proxy::http_connect`) over an `any_stream`, and a SOCKS5 UDP association over an
  `any_datagram_transport<proxy::address>`; an association is such a transport itself, so associations nest.

## Synopsis

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <cstddef>
#include <iostream>
#include <span>
#include <string_view>
#include <utility>

// Takes any stream without being a template.
pace::task<void> greet(pace::any_stream stream)
{
    co_await pace::write(stream, "hello");
    co_await stream.shutdown_write();
}

// Takes any datagram path whose peers are UDP endpoints.
pace::task<void> ping(pace::any_datagram_transport<pace::udp::endpoint>& path, pace::udp::endpoint peer)
{
    co_await path.send_to(pace::as_bytes("ping"), peer);
}

pace::task<void> demo(pace::io_context& io)
{
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto client = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
    auto server = co_await listener.accept();
    co_await greet(std::move(client)); // a tcp::stream converts to any_stream
    std::array<char, 16> text{};
    const auto size = co_await server.read_some(pace::as_writable_bytes(text));
    std::cout << std::string_view(text.data(), size) << '\n';

    auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
    pace::any_datagram_transport path = pace::udp::bind(io, {"127.0.0.1", 0}); // any_datagram_transport<udp::endpoint>
    co_await ping(path, receiver.local_endpoint());
    std::array<std::byte, 16> buffer{};
    const auto datagram = co_await receiver.receive_from(buffer);
    std::cout << pace::as_string_view(std::span(buffer).first(datagram.size)) << '\n';
}

int main()
{
    pace::run(demo);
}
```

## Types

### `any_stream`

```cpp
// <pace/net/any_stream.hpp>
namespace pace
{
class any_stream
{
public:
    template <class Stream>
    requires byte_stream<Stream> && std::move_constructible<Stream> && (!std::is_reference_v<Stream>)
             && (!std::is_const_v<Stream>) && (!std::same_as<Stream, any_stream>)
    any_stream(Stream&& stream);
    any_stream(any_stream&&) noexcept;
    any_stream& operator=(any_stream&&) noexcept;
    any_stream(const any_stream&) = delete;
    any_stream& operator=(const any_stream&) = delete;
    ~any_stream();

    task<std::size_t> read_some(std::span<std::byte> buffer);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    task<void> close_gracefully(std::chrono::milliseconds linger = std::chrono::milliseconds(100));
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] bool supports_concurrent_io() const noexcept;
    [[nodiscard]] std::string selected_protocol() const;
    [[nodiscard]] io_context& context() const noexcept;

    template <class Stream>
    [[nodiscard]] Stream* target() noexcept;
    template <class Stream>
    [[nodiscard]] const Stream* target() const noexcept;
};
}
```

An owning byte stream that holds any `byte_stream`: `tcp::stream`, `tls::stream`, `quic::stream`, `proxy::stream`,
`http::tunnel` or an application type. The constructor is implicit, like `std::function`'s, so a function taking an
`any_stream` accepts any stream moved into it. It takes rvalues only: a named stream must be moved in, and a
copyable stream type is never copied by accident. It is a `byte_stream` itself, and wrapping an `any_stream` again is
not possible (the move constructor applies).

| Member | Effect |
|:--|:--|
| Constructor | Takes ownership of a connected stream (a TLS stream after its handshake) and allocates it on the heap, once |
| `read_some`, `write_all`, `shutdown_write` | Forward to the wrapped stream, with its contract and limits |
| `close_gracefully(linger)` | The wrapped stream's `close_gracefully(linger)` when it has one; otherwise `shutdown_write()` (unless it was already called), then input is discarded until end of stream, `linger` or 64 KiB, then `close()`, except for a stream with `finish_write()` (see below) |
| `close()` | Closes the wrapped stream at once; suspended operations end with `std::errc::operation_canceled`. Idempotent |
| `is_open()` | False after `close()`, `close_gracefully()` or a move, and when the wrapped stream has `is_open()` and reports false |
| `supports_concurrent_io()` | The wrapped stream's `supports_concurrent_io()` when it has one, else true |
| `selected_protocol()` | The ALPN protocol ID the wrapped stream negotiated, from its `selected_protocol()` (a `tls::stream` or `proxy::stream` has one), else empty. An application type that declares it returns an ALPN protocol ID too, such as `http/1.1` or `h2` |
| `context()` | The wrapped stream's context; a moved-from `any_stream` still reports it |
| `target<Stream>()` | A pointer to the wrapped stream when it is a `Stream`, else null |

The wrapped stream keeps its own rules. One read and one write may be outstanding at once when it allows that: TCP,
QUIC and TLS over TCP do, a type whose `supports_concurrent_io()` returns false does not. `close()` and destruction
behave as the wrapped type's `close()` and destructor: a `tcp::stream` closes its socket, a `tls::stream` closes its
transport without `close_notify`, a `quic::stream` resets. Use `target<Stream>()` for what only the wrapped type
offers, such as `tcp::stream::set_no_delay()` or `tls::stream::peer_certificates()`, while no operation runs.

`close_gracefully` without a wrapped `close_gracefully` treats the linger as `tcp::stream` does: a zero linger closes
right after the shutdown, reaching the linger is normal completion, and a negative linger throws
`std::invalid_argument` before anything is sent. A timer and the caller's cancellation close the wrapped stream, so
the wait ends even for a stream whose reads do not observe cancellation; the caller's cancellation is then reported
with its own reason (`timed_out` for a deadline). Errors and cancellation close the stream and propagate.

A wrapped stream with `finish_write()` (a `quic::stream` or `webtransport::stream`) is never closed after its
shutdown, because its `close()` resets the stream and would discard the FIN it queued and data the peer has not
acknowledged. On every path, the zero linger, the linger, the 64 KiB limit and errors alike, `close_gracefully`
leaves it to its destructor, which still delivers what it queued, and reports `is_open() == false`; its drain is
ended through task cancellation, which these streams observe.

The optional members are checked: a wrapped type that declares `is_open`, `supports_concurrent_io`,
`selected_protocol` or `close_gracefully` with another signature than the ones above (for example
`supports_concurrent_io()` without `noexcept`) fails to compile with a message that names the expected signature,
instead of having the member ignored. A `tls::stream` built over an `any_stream` keeps the behaviour it has over the
wrapped `tcp::stream` or `proxy::stream`: a cancelled read that was waiting for input leaves the TLS stream usable.

On Linux, `pace::relay` with `relay_options::splice` splices between two `any_stream`s whose wrapped streams are
`tcp::stream`s or plain TCP proxy tunnels, and so does an `http::tunnel` over such an `any_stream`. Only PACE's own
streams can offer their socket for splicing: it bypasses their `read_some` and `write_all`.

Cost: the stream lives on the heap, so moving an `any_stream` moves a pointer and the wrapped stream stays where it
is. Each operation is one virtual call that returns the wrapped stream's own task: no coroutine frame and no
allocation of its own. On a loopback TCP connection on an Apple M-series machine, 64-byte ping-pong round trips and
16 KiB bulk writes measured the same with and without `any_stream` (about 10.5 µs per round trip, about 8 GB/s);
against a stream whose operations complete at once, the call costs under one nanosecond more. Moving the stream into
the object instead (a small-buffer design) would save the one allocation per connection, but would make the object
as large as the largest stream, move the stream on every move and still not fit a `tls::stream`.

A moved-from `any_stream` reports `is_open() == false` and its `context()`; `close()` does nothing, and
`read_some`, `write_all`, `shutdown_write` and `close_gracefully` throw `std::logic_error` when called.

`http::tunnel` also holds any byte stream, owned (`tunnel::own`) or borrowed (`tunnel::borrow`); it is what the HTTP
servers and clients hand out for CONNECT, Upgrade and takeover, and it forwards only the byte stream members. Use
`any_stream` to store or pass a stream you own as one type: it forwards the optional members above, gives the wrapped
stream back through `target<Stream>()`, and is what `http1::basic_connection<any_stream>` and the other APIs that
take a caller's stream accept. A tunnel can itself be moved into an `any_stream`.

### `received_datagram`

```cpp
// <pace/net/datagram_transport.hpp>
namespace pace
{
template <class Peer>
struct received_datagram
{
    std::size_t size = 0;
    Peer sender{};
    bool truncated = false;
};
}
```

One datagram received into a caller's buffer: the number of bytes copied (a zero-length datagram is not end of
stream), the peer it came from and whether it was larger than the buffer, in which case the remainder was discarded.
`udp::datagram` has the same members for `udp::endpoint`.

### `datagram_receipt` and `datagram_transport`

```cpp
namespace pace
{
template <class Receipt, class Peer>
concept datagram_receipt = requires(Receipt& receipt) {
    { receipt.size } -> std::convertible_to<std::size_t>;
    { receipt.sender } -> std::convertible_to<Peer>;
    { receipt.truncated } -> std::convertible_to<bool>;
};

template <class Transport, class Peer>
concept datagram_transport = requires(Transport& transport, const Transport& owner, std::span<std::byte> input,
                                      std::span<const std::byte> output, const Peer& peer) {
    { transport.send_to(output, peer) } -> std::same_as<task<std::size_t>>;
    // transport.receive_from(input) returns task<R> for an R that satisfies datagram_receipt<R, Peer>
    { transport.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};
}
```

A path that carries whole datagrams to and from peers named by `Peer`, on one `io_context`. `udp::socket` satisfies
`datagram_transport<udp::socket, udp::endpoint>`, and so may application types. A type that models it also keeps
this contract:

| Member | Contract |
|:--|:--|
| `send_to(bytes, peer)` | Sends one datagram and completes with its size once the path accepted it; delivery is not promised |
| `receive_from(buffer)` | Completes with one datagram copied into `buffer`, its sender and whether it was truncated |
| `close()` | Releases the path at once; suspended operations end with `std::errc::operation_canceled` |
| `context()` | The `io_context` that runs every operation |

One send and one receive may be outstanding at a time unless the type documents a stricter limit. Buffers are
borrowed until the operation completes. An optional `bool is_open() const noexcept` is used by
`any_datagram_transport::is_open()`; an `is_open` with another signature fails to compile in
`any_datagram_transport`.

### `any_datagram_transport`

```cpp
namespace pace
{
template <class Peer>
class any_datagram_transport
{
public:
    using peer_type = Peer;

    template <class Transport>
    requires datagram_transport<Transport, Peer> && std::move_constructible<Transport>
             && (!std::is_reference_v<Transport>) && (!std::is_const_v<Transport>)
             && (!std::same_as<Transport, any_datagram_transport>)
    any_datagram_transport(Transport&& transport);
    any_datagram_transport(any_datagram_transport&&) noexcept;
    any_datagram_transport& operator=(any_datagram_transport&&) noexcept;
    any_datagram_transport(const any_datagram_transport&) = delete;
    any_datagram_transport& operator=(const any_datagram_transport&) = delete;
    ~any_datagram_transport();

    task<std::size_t> send_to(std::span<const std::byte> bytes, Peer peer);
    task<received_datagram<Peer>> receive_from(std::span<std::byte> buffer);
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;

    template <class Transport>
    [[nodiscard]] Transport* target() noexcept;
    template <class Transport>
    [[nodiscard]] const Transport* target() const noexcept;
};

template <class Transport>
any_datagram_transport(Transport&&) -> any_datagram_transport</* the type of the receipt's sender */>;
}
```

An owning `datagram_transport<Peer>` that holds any type modelling it, and a model itself. The deduction guide
takes `Peer` from what the transport's `receive_from` reports, so `any_datagram_transport path = udp_socket;` is an
`any_datagram_transport<udp::endpoint>`.

| Member | Effect |
|:--|:--|
| Constructor | Takes ownership of `transport`, an rvalue, and allocates it on the heap, once |
| `send_to(bytes, peer)` | Sends one datagram through the wrapped transport. The bytes are borrowed until completion; the task owns `peer` |
| `receive_from(buffer)` | Receives one datagram into `buffer` |
| `close()` | Closes the wrapped transport at once; suspended operations end with `std::errc::operation_canceled`. Idempotent |
| `is_open()` | False after `close()` or a move, and when the wrapped transport has `is_open()` and reports false |
| `context()` | The wrapped transport's context; a moved-from object still reports it |
| `target<Transport>()` | A pointer to the wrapped transport when it is a `Transport`, else null |

`send_to` runs in a coroutine frame of its own that holds `peer`, so a wrapped `send_to` may take the peer by
reference and suspend. `receive_from` forwards the wrapped task when its receipt type is
`received_datagram<Peer>`, and otherwise converts the receipt in one more frame (as for `udp::socket`, whose receipt
is `udp::datagram`). A moved-from object reports `is_open() == false` and its `context()`; `close()` does nothing,
and `send_to` and `receive_from` throw `std::logic_error` when called.

## Errors

| Condition | Exception |
|:--|:--|
| An operation of the wrapped stream or transport fails | Its exception, unchanged |
| `close()` while an operation is suspended | `std::system_error` with `std::errc::operation_canceled` from that operation (for a type that keeps the contract) |
| Negative linger (`any_stream::close_gracefully`) | `std::invalid_argument`, before anything is sent |
| An operation on a moved-from object | `std::logic_error` |
| A type that does not model `byte_stream` or `datagram_transport<Peer>`, or an lvalue | The constructor does not take part in overload resolution: a compile-time error |
| An optional member declared with another signature | A `static_assert` that names the expected signature |

## Threads and lifetime

Both types belong to the context of what they wrap and are used there, like the wrapped object. Move them only while
no operation is outstanding; the wrapped object itself never moves. Buffers are borrowed until each operation
completes. Destroying the wrapper destroys the wrapped object.
