# Networking (`pace/net.hpp`)

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

The net module provides nonblocking TCP and UDP sockets over the PACE reactor, the `pace::byte_stream` concept that
TCP, TLS and QUIC streams share, generic helpers for any byte stream, and zero-copy views between text and bytes.

| Header | Package config |
|:--|:--|
| `<pace/net.hpp>` | always included |

`<pace/net.hpp>` includes every header of the module:

| Header | Contents | Page |
|:--|:--|:--|
| `<pace/net/address.hpp>` | `pace::net` numeric addresses, prefixes and host/port pairs | this page |
| `<pace/net/local.hpp>` | `pace::local` local byte streams and peer identity | this page |
| `<pace/net/ip.hpp>` | `pace::address_family` | this page |
| `<pace/net/buffer.hpp>` | `pace::as_bytes`, `pace::as_writable_bytes`, `pace::as_string_view` | this page |
| `<pace/net/stream_io.hpp>` | `pace::byte_stream`; `pace::write`, `pace::read_exact` for byte streams | this page |
| `<pace/net/any_stream.hpp>` | `pace::any_stream`, an owning stream that holds any byte stream | [Transports](transports.md) |
| `<pace/net/datagram_transport.hpp>` | `pace::datagram_transport`, `datagram_receipt`, `received_datagram`, `any_datagram_transport` | [Transports](transports.md) |
| `<pace/net/socket_options.hpp>` | `pace::socket_options`, native options shared by TCP and UDP | this page |
| `<pace/net/client_options.hpp>` | `pace::client_options`, `pace::tcp::connect_options` | this page |
| `<pace/net/relay.hpp>` | `pace::relay`, `relay_options`, `relay_buffer_options`, `relay_result`, `relay_direction`, `relay_observer` | this page |
| `<pace/net/tcp.hpp>` | `pace::tcp`: `endpoint`, `stream`, `listener`, `listen_options`, `proxy_protocol_options`, `connect`, `listen`, `exchange` | [TCP](tcp.md) |
| `<pace/net/udp.hpp>` | `pace::udp`: `endpoint`, `socket`, `bind_options`, `packet_info`, `datagram`, `packet`, `outgoing_datagram`, `incoming_datagram`, `open`, `bind`, `exchange`, `send` | [UDP](udp.md) |
| `<pace/net/proxy_protocol.hpp>` | `pace::proxy_protocol`: `header`, `tlv`, `parsed_header`, `version`, `parse`, `encode`, `forward` | [TCP](tcp.md#proxy-protocol) |

The proxied `tcp::connect` and `tls::connect` overloads that take `proxy::connect_options` are declared by
[`<pace/proxy.hpp>`](../proxy/README.md), not by `<pace/net.hpp>`. The named modules export them with the rest of
their overload set: `import pace.net;` (and `pace.tls`) in a build with the proxy module, together with
`import pace.proxy;` for `proxy::chain`.

`pace_net` depends on `pace_runtime` and on nothing outside the C++ standard library and the operating system's
socket API. With `modules = true`, `import pace.net;` exports the names on these pages; also `import pace.runtime;`
for `io_context`, `task` and `run`, or `import pace;` for everything.

Rules shared by every page of the module:

- Addresses are numeric IPv4 or IPv6 strings. Nothing in this module resolves host names; use the
  [DNS module](../dns/README.md) first.
- Every socket belongs to one `io_context`, the one passed at construction (or the running one for the overloads
  without an `io_context&`). Its asynchronous operations run on that context's thread.
- Operations return lazy [`task`](../runtime/task.md)s: nothing happens until the task is awaited or spawned.
- Sockets are move-only. Move them only while no operation is outstanding.
- Streams and sockets read and write `std::byte`: `read_some(std::span<std::byte>)` and
  `write_all(std::span<const std::byte>)`, and the same span types for UDP datagrams. Text crosses that boundary
  through the views of [`<pace/net/buffer.hpp>`](#as_bytes-as_writable_bytes-and-as_string_view), without a copy:
  `write_all(pace::as_bytes("text"))`, `read_some(pace::as_writable_bytes(buffer))`.
- TCP and UDP hot paths accept `pace::as_result` for error-code reporting. The default overloads throw exceptions.
  See [error handling](../errors.md#result-returning-io).

## Client options

```cpp
// <pace/net/client_options.hpp>
namespace pace
{
namespace tcp
{
struct connect_options
{
    socket_options socket{};
    std::function<void(native_socket_type)> pre_connect{};
};
}

struct client_options
{
    io_context* context = nullptr;
    std::optional<std::size_t> max_reply_size{};
    const tls::config* tls = nullptr;
    tcp::connect_options transport{};
};
}
```

TCP, UDP and TLS client helpers (`tcp::connect`, `tcp::exchange`, `udp::exchange`, `udp::send`, `tls::connect`,
`tls::exchange`) take `pace::client_options`. Both structs are copyable, so one named options object can serve
several calls.

- `context`: coroutines select the running context when execution starts; an explicit `context` must match it
  (`std::logic_error` otherwise). Blocking helpers own a fresh context and reject a non-null `context` with
  `std::invalid_argument`.
- `max_reply_size` bounds the reply allocation of an exchange. TCP/TLS default to 1 MiB and UDP to 65536 bytes.
- `tls` points to a borrowed TLS configuration that must outlive the call; null selects verified system trust.
- `transport` supplies native socket settings and the `pre_connect` hook for TCP and TLS. The hook runs
  synchronously with the borrowed native handle after the family is chosen and before the native connect; throwing
  aborts the attempt. Copies of the options hold copies of the callable.

The time budget is not part of `client_options`. A coroutine form inherits the operation boundary it runs in, so a
deadline or cancellation comes from the caller:

```cpp
auto reply = co_await pace::with_deadline(
    pace::deadline::after(2s),
    pace::udp::async_exchange(peer, pace::as_bytes("query"), {.max_reply_size = 512})
);
```

A blocking form (`tcp::exchange`, `udp::exchange`, `udp::send`, `tls::exchange`) takes
[`blocking_options`](../runtime/run.md#blocking_options) before `client_options`: a 30-second total budget by default, a cancellation
token and an absolute deadline, as in `pace::tcp::exchange(peer, request, 4, {.timeout = 5s})`. Expiry reports
`std::errc::timed_out`; calling a blocking form on a thread that runs a PACE context throws `std::logic_error`.

## Socket options

```cpp
// <pace/net/socket_options.hpp>
namespace pace
{
struct socket_options
{
    std::optional<unsigned> interface_index{};
    std::optional<std::uint32_t> mark{};
    std::optional<unsigned> routing_table{};
    std::optional<bool> dont_fragment{};
    bool transparent = false;
    std::optional<bool> keepalive{};
    std::optional<std::chrono::seconds> keepalive_idle{};
    std::optional<std::chrono::seconds> keepalive_interval{};
    std::optional<int> keepalive_count{};
    std::optional<std::chrono::milliseconds> user_timeout{};
    bool fast_open = false;
};
}
```

Native options for TCP listeners (`listen_options::socket`), outbound TCP and TLS connections
(`connect_options::socket`) and UDP sockets (`udp::bind_options::socket`). Unset fields keep the OS defaults.

| Field | Native option | Applies to |
|:--|:--|:--|
| `interface_index` | Bind to an interface (`IP_BOUND_IF`, `SO_BINDTODEVICE`, `IP_UNICAST_IF`, …); zero clears the binding | TCP, UDP |
| `mark` | Linux `SO_MARK`, FreeBSD `SO_USER_COOKIE` | TCP, UDP |
| `routing_table` | FreeBSD `SO_SETFIB` | TCP, UDP |
| `dont_fragment` | DF / path MTU discovery; unset keeps the kernel's policy | TCP, UDP |
| `transparent` | Linux `IP_TRANSPARENT` / `IPV6_TRANSPARENT` for nonlocal binds; a UDP socket also receives original destinations | TCP, UDP |
| `keepalive` | `SO_KEEPALIVE` | TCP |
| `keepalive_idle` | Idle time before the first probe (`TCP_KEEPIDLE`, `TCP_KEEPALIVE` on Apple) | TCP |
| `keepalive_interval` | Time between probes (`TCP_KEEPINTVL`) | TCP |
| `keepalive_count` | Unanswered probes before the connection drops (`TCP_KEEPCNT`) | TCP |
| `user_timeout` | Linux `TCP_USER_TIMEOUT` | TCP |
| `fast_open` | TCP Fast Open for replayable data; `tcp::exchange` sends its request during the handshake | TCP |

A non-positive duration or `keepalive_count` throws `std::invalid_argument`, and so does a TCP-only field on a UDP
socket. An option the platform lacks throws `std::system_error` with `std::errc::operation_not_supported`; kernel
and permission errors propagate.

## Synopsis

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <iostream>
#include <string_view>

pace::task<void> demo(pace::io_context& io)
{
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto client = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
    auto server = co_await listener.accept();

    co_await pace::write(client, "ping"); // owns its string
    const auto request = co_await pace::read_exact(server, 4); // owned bytes
    std::cout << pace::as_string_view(request) << '\n';

    co_await server.write_all(pace::as_bytes("pong")); // borrows the bytes
    std::array<char, 64> buffer{};
    const auto count = co_await client.read_some(pace::as_writable_bytes(buffer));
    std::cout << std::string_view(buffer.data(), count) << '\n';
}

int main()
{
    pace::run(demo);
}
```

## Types

### `address_family`

```cpp
// <pace/net/ip.hpp>
namespace pace
{
enum class address_family
{
    unspecified,
    ipv4,
    ipv6
};
}
```

The address family of a TCP or UDP endpoint or socket.

| Value | As input (endpoint, socket constructor) | As output (endpoint inspection) |
|:--|:--|:--|
| `unspecified` | Infer the family from the numeric address; a socket picks it on first use | Never returned |
| `ipv4` | The address must be IPv4 | IPv4 socket address |
| `ipv6` | The address must be IPv6 (IPv4-mapped addresses such as `::ffff:127.0.0.1` count as IPv6) | IPv6 socket address |

An explicit family that does not match the address throws `std::invalid_argument`. `local_endpoint()`,
`remote_endpoint()` and received datagram senders always report the concrete family of the native socket address.

### Dual-stack UDP interface binding

With `ipv6_only = false`, `interface_index` covers IPv6 and mapped IPv4. An explicit zero clears both.
Platforms with `SO_BINDTODEVICE` bind the device once. Platforms with separate options set IPv6 first,
then IPv4. Windows takes the IPv4 index in network byte order. Missing build-time support reports
`operation_not_supported`. Kernel errors propagate unchanged. Failure of the second operation closes the
socket, including on a reset to zero. Omitting the index leaves the OS defaults alone.

### Addresses, hosts and prefixes

These types need only net. Invalid text returns `std::nullopt`. No lookup occurs.
`ip_address` accepts numeric addresses without brackets or zone suffixes. Its `bytes()` view borrows
network-order bytes from the address. Mapped addresses remain IPv6 until you call `unmapped()`.
`ip_address::from_bytes()` copies network-order octets from a span of `std::uint8_t` or `std::byte`.
It returns IPv4 for 4 bytes, IPv6 for 16 and `std::nullopt` for other sizes. You can reuse the input
buffer immediately.
`ip_prefix` preserves host bits. Its `contains()` compares binary addresses of the same family.
CONNECT-IP still rejects nonzero host bits in network prefixes. `host_port` accepts an ASCII hostname,
IPv4 or bracketed IPv6 with a decimal port from 1 to 65535 by default. Listeners can explicitly allow zero.
The host field excludes IPv6 brackets and `to_string()` restores them.

```cpp
auto endpoint = pace::net::host_port::parse("[::1]:0", pace::net::port_policy::allow_zero);
auto prefix = pace::net::ip_prefix::parse("192.0.2.37/24").value();
auto peer = pace::net::ip_address::parse("::ffff:192.0.2.1").value();
auto copy = pace::net::ip_address::from_bytes(peer.bytes()).value();
bool matches = prefix.contains(copy.unmapped());
auto network = prefix.network().to_string(); // "192.0.2.0"
```

### Local byte streams

`local::supported()` reports support for filesystem Unix domain sockets. Choose an unused absolute path
in a directory writable only by trusted processes. `listen` never replaces existing entries. Close and
destruction attempt to unlink only a socket with the original device and inode. Checking and unlinking
take separate system calls. The application controls directory permissions and may need to remove a
stale entry after a crash.

```cpp
auto server = pace::local::listen("/run/myservice/control.sock");
auto client = co_await server.accept();
pace::local::credentials identity = client.peer_credentials();
```

Clients use `co_await pace::local::connect(path)`. A listener allows one pending `accept()`. Closing it
cancels that wait and leaves accepted streams open. `local::stream` satisfies `byte_stream` and supports
`with_deadline` and `with_cancellation`. Keep the object alive until cancellation completes.
`peer_credentials_supported()` reports support for connection-time UID and GID via `SO_PEERCRED` on Linux
or `getpeereid` on macOS and FreeBSD. A failed query throws `std::system_error`. Reject unverifiable peers
when identity is required. Windows reports both capabilities as false and operations fail with
`operation_not_supported`. Applications handle authorization, framing and update protocols.

### `byte_stream`

```cpp
// <pace/net/stream_io.hpp>
namespace pace
{
template <class Stream>
concept byte_stream =
    requires(Stream& stream, const Stream& owner, std::span<std::byte> input, std::span<const std::byte> output) {
        { stream.read_some(input) } -> std::same_as<task<std::size_t>>;
        { stream.write_all(output) } -> std::same_as<task<void>>;
        { stream.shutdown_write() } -> std::same_as<task<void>>;
        { stream.close() } noexcept;
        { owner.context() } noexcept -> std::same_as<io_context&>;
    };
}
```

A connected, ordered, bidirectional byte stream on one `io_context`. [`tcp::stream`](tcp.md#stream),
[`tls::stream`](../tls/README.md#stream) and [`quic::stream`](../quic/README.md#stream) satisfy it, and so may
application types. [`pace::write`](#write), [`pace::read_exact`](#read_exact) and the generic
[`tls::stream` constructor](../tls/README.md#custom-transports) accept any `byte_stream`, and
[`pace::any_stream`](transports.md#any_stream) holds any of them as one type. A `udp::socket` is not one: it carries
datagrams, not a stream; it is a [`datagram_transport`](transports.md#datagram_receipt-and-datagram_transport).

The concept checks the signatures. A type that models it also keeps this contract:

| Member | Contract |
|:--|:--|
| `read_some(buffer)` | Completes with 1 to `buffer.size()` bytes, or with 0 only at end of stream (and for an empty buffer) |
| `write_all(bytes)` | Completes once every byte was accepted by the transport, not when the peer received it |
| `shutdown_write()` | Ends this direction: the peer reads end of stream, while this side can still read |
| `close()` | Marks the stream closed and cancels suspended operations. Completion backends release the native handle after the final completion. |
| `context()` | The `io_context` that runs every operation of the stream |

One read and one write may be outstanding at a time, unless the type documents a stricter limit: a `tls::stream`
allows one operation in total. Buffers are borrowed until the operation completes.

| Type | `shutdown_write()` | `close()` |
|:--|:--|:--|
| `tcp::stream` | Sends FIN | Closes the socket |
| `tls::stream` | Sends `close_notify`; reading continues until the peer's | Closes the transport without `close_notify` |
| `quic::stream` | Queues FIN, like `finish_write()` | Resets both directions, like `reset()` |

An application type satisfies the concept by forwarding to a stream it owns, for example to count the bytes it
receives:

```cpp
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <cstddef>
#include <span>
#include <utility>

class counting_stream
{
public:
    explicit counting_stream(pace::tcp::stream inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        const auto count = co_await inner_.read_some(buffer);
        received_ += count;
        co_return count;
    }

    pace::task<void> write_all(std::span<const std::byte> bytes)
    {
        return inner_.write_all(bytes);
    }

    pace::task<void> shutdown_write()
    {
        return inner_.shutdown_write();
    }

    void close() noexcept
    {
        inner_.close();
    }

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::tcp::stream inner_;
    std::size_t received_ = 0;
};

static_assert(pace::byte_stream<counting_stream>);
```

## Functions

### `as_bytes`, `as_writable_bytes` and `as_string_view`

```cpp
// <pace/net/buffer.hpp>
namespace pace
{
[[nodiscard]] std::span<const std::byte> as_bytes(std::string_view text) noexcept;
[[nodiscard]] std::span<std::byte> as_writable_bytes(std::span<char> characters) noexcept;
[[nodiscard]] std::span<std::byte> as_writable_bytes(std::string& text) noexcept;
[[nodiscard]] std::string_view as_string_view(std::span<const std::byte> bytes) noexcept;
}
```

Views between text and the bytes that streams read and write. None of them copies or allocates: the result points
at the argument's storage and is valid only as long as that storage is.

| Function | Result |
|:--|:--|
| `as_bytes(text)` | The characters of `text` as bytes, for `write_all` and `send_to`; takes a string literal, `std::string` or `std::string_view` |
| `as_writable_bytes(characters)` | A character buffer (`std::array<char, N>`, `std::vector<char>`, a `char` array) as writable bytes, for `read_some` and `receive_from` |
| `as_writable_bytes(text)` | The characters of an already-sized `std::string` as writable bytes, to read into it; the size does not change |
| `as_string_view(bytes)` | Bytes as a `std::string_view`, for parsing or printing what was read; takes a span, `std::vector<std::byte>` or `std::array<std::byte, N>` |

```cpp
co_await stream.write_all(pace::as_bytes("GET / HTTP/1.0\r\n\r\n"));

std::string reply(512, '\0');
reply.resize(co_await stream.read_some(pace::as_writable_bytes(reply)));
```

A temporary `std::string` passed to `as_bytes` lives until the end of the full expression, so
`co_await stream.write_all(pace::as_bytes(prefix + body))` is safe; a view stored in a variable must not outlive its
string. Unlike `std::as_bytes`, `pace::as_bytes` takes text, not a span. Buffers that already hold `std::byte`, such
as `std::array<std::byte, N>` or `std::vector<std::byte>`, are passed directly.

PACE carries binary data as `std::byte`: spans (`std::span<const std::byte>`) for bytes a call reads, and
`std::vector<std::byte>` for bytes a call returns. `std::string` and `std::string_view` are for text only. These
helpers are the bridge, so code that moves text through a byte API needs no `reinterpret_cast`.

### `write`

```cpp
template <byte_stream Stream>
task<void> write(Stream& stream, std::string text);
template <byte_stream Stream>
task<void> write(Stream& stream, std::vector<std::byte> bytes);
```

Writes every character of `text`, or every byte of `bytes`, with `stream.write_all`. The task owns its argument, so
a temporary or a value that goes out of scope before the task runs is safe: an lvalue argument is copied, an rvalue
is moved. Use the `std::string` form for text and the `std::vector<std::byte>` form for binary data, such as the
result of `read_exact` or `proxy_protocol::encode`. Completion means the bytes were handed to the transport, not
that the peer received or processed them. Exceptions from `write_all` propagate.

### `read_exact`

```cpp
template <byte_stream Stream>
task<void> read_exact(Stream& stream, std::span<std::byte> bytes);
template <byte_stream Stream>
task<std::vector<std::byte>> read_exact(
    Stream& stream,
    std::size_t size,
    std::size_t maximum = std::size_t{1024} * 1024
);
```

Reads exactly the requested number of bytes by calling `read_some` until the buffer is full. It never reads past
the requested length, so the bytes of the next message stay in the stream. An empty request completes without
reading.

- The span overload fills the caller's buffer, which must stay valid until the task completes. If the operation
  fails, a prefix of the buffer may already have been overwritten. Pass a character buffer as
  `pace::as_writable_bytes(buffer)`.
- The `size` overload returns exactly `size` bytes in an owned `std::vector<std::byte>`; read text through
  `pace::as_string_view(result)`. It throws `std::length_error` when
  `size > maximum`, before allocating or reading. `maximum` bounds the allocation, not the stream; raise it for
  larger messages.

`read_exact` adds no timeout and no framing of its own: the caller decides how many bytes the next message has
(for example from a length prefix). Use a [deadline](../runtime/structured-concurrency.md) to bound the wait.

## Errors

| Condition | Exception |
|:--|:--|
| EOF before the requested bytes arrived (`read_exact`) | `std::system_error` with `std::errc::connection_reset` |
| `size > maximum` (`read_exact`) | `std::length_error`, before any I/O |
| Transport error, cancellation, closed stream | Propagated unchanged from `read_some` / `write_all` |

`as_bytes`, `as_writable_bytes` and `as_string_view` are `noexcept` and cannot fail.

## Threads and concurrency

The helpers run on the stream's owning context and inherit its concurrency rules. `read_exact` is one read
operation for its whole duration: start no other read on the same stream until it completes. On a `tls::stream`,
start no other operation at all, since TLS allows one operation at a time. `write` is one write operation. The
views of `<pace/net/buffer.hpp>` do no I/O and may be used on any thread.

## Lifetime and ownership

The stream is borrowed: keep it alive, at the same address and on its owning context until the task completes.
`write` owns its bytes; the span overload of `read_exact` borrows its buffer. The views of `<pace/net/buffer.hpp>`
borrow the storage they point at: keep it alive and unchanged until every operation that uses the view has
completed.

## Limits and defaults

| Item | Value |
|:--|:--|
| `read_exact` `maximum` default | 1 MiB (`1024 * 1024` bytes) |

## See also

- [TCP](tcp.md), [UDP](udp.md)
- [TLS](../tls/README.md), [DNS](../dns/README.md), [QUIC](../quic/README.md)
- [Tasks](../runtime/task.md), [running a program](../runtime/run.md), [structured concurrency](../runtime/structured-concurrency.md)
- Tutorial: [TCP](../../tutorial/05-tcp.md), [UDP](../../tutorial/06-udp.md)
- Guide: [protocol tuning](../../guides/protocol-tuning.md)
- [Migrating to the byte interface](../../migration/0.6-to-1.0.md#byte-streams-have-one-interface-in-bytes)

## Bidirectional relay

```cpp
// <pace/net/relay.hpp>
namespace pace
{
struct relay_buffer_options
{
    std::size_t initial = 16 * 1024;
    std::size_t maximum = 16 * 1024;
};

struct relay_options
{
    std::optional<std::chrono::milliseconds> idle_timeout{};
    std::optional<std::chrono::milliseconds> linger{};
    bool splice = false;
    relay_buffer_options a_to_b{}, b_to_a{};
    bool splice_after_growth = false;
};

enum class relay_direction
{
    a_to_b,
    b_to_a
};

template <class Observer>
concept relay_observer = requires(Observer& observer, relay_direction direction, std::size_t bytes) {
    { observer.before_write(direction, bytes) } -> std::same_as<task<void>>;
};

struct relay_result
{
    std::uint64_t a_to_b = 0;
    std::uint64_t b_to_a = 0;
};

template <byte_stream A, byte_stream B, class Observer = /* none */>
task<relay_result> relay(A& a, B& b, relay_options options = {}, Observer observer = {});
}
```

`co_await pace::relay(a, b, options)` forwards both directions on the streams' common context. TCP streams, bidirectional QUIC streams and handshaken TLS streams can be paired in any combination. The relay owns the TLS session for the duration of the transfer. Custom transports must permit one concurrent read and write. EOF half-closes the opposite writer using TCP FIN, QUIC FIN or TLS `close_notify`, so the peer can still send a reply. Completion returns the byte counts `a_to_b` and `b_to_a`. An error, cancellation or timeout during the transfer closes both endpoints. Streams of another context throw `std::logic_error`; passing one stream twice throws `std::invalid_argument`.

Each direction has its own copy buffer. Both default to a fixed 16 KiB pool slot. Sizes must satisfy `0 < initial <= maximum <= PTRDIFF_MAX`. Invalid settings throw `std::invalid_argument` before I/O. After a full read is written, the next read capacity doubles up to the maximum. Short reads are written immediately. The pool keeps up to sixteen 16 KiB slots per context. Larger allocations are released when that direction ends. By default, `splice = true` requests an immediate splice and the configured sizes apply to the copy fallback.

Set both `splice` and `splice_after_growth` to start with small copies. Each direction becomes eligible for splice when its next read capacity reaches its own maximum and any buffered input has drained. Equal initial and maximum sizes allow an immediate attempt. While growing, the relay allocates the requested size and releases it before entering the splice loop. A short message never waits for more data.

This example reserves seven bytes for an application frame header on downloads. The application supplies the framing. Uploads retain their default size.

```cpp
pace::relay_options options;
options.b_to_a = {16 * 1024 - 7, 64 * 1024 - 7};
auto totals = co_await pace::relay(client, origin, options);
```

`relay_options::idle_timeout` bounds time without progress. `linger` bounds the reverse direction after the first EOF. Unset, the default, disables the limit; a set duration must be positive (`std::invalid_argument`). Expiry ends the relay with `std::errc::timed_out`. The default observer is none. An optional fourth argument owns an observer satisfying `relay_observer`, whose `before_write(direction, size)` returns `task<void>` and can rate-limit writes. On Linux, `.splice = true` requests pipe-based forwarding for two plain TCP streams. The gateway defers splice for plain HTTP/1 upgrade tunnels, growing from 2,032 bytes to 16 KiB per direction. SOCKS5 requests splice immediately by default. Relays
with TLS, framed streams or an observer use the copy loop. A TCP urgent mark switches that direction to copying.
