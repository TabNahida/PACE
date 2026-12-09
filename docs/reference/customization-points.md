# Customization points

[简体中文](customization-points.zh.md) · [Reference](README.md)

## Overview

A customization point is a type or a callable that an application writes and PACE calls: a byte stream that TLS
runs over, a QUIC congestion controller, a SOCKS5 authentication method, an HTTP handler. This page lists every
one, with the concept or signature it must meet and a minimal implementation. Every example on this page is
copied from `tests/customization/customization_tests.cpp`, which compiles them and runs them where a run means
something; `scripts/check_snippets.py` fails CI when the page and the test differ.

| Customization point | Plugs into | Requirement | Header |
|:--|:--|:--|:--|
| [Byte stream](#byte-streams) | `pace::write`, `pace::read_exact`, `pace::relay`, `tls::stream`, `tls::serve_ech_frontend` | concept `pace::byte_stream` | `<pace/net/stream_io.hpp>` |
| [Relay observer](#relay-observers) | `pace::relay` | concept `pace::relay_observer` | `<pace/net/relay.hpp>` |
| [Datagram transport](#datagram-transports) | `pace::any_datagram_transport` | concept `pace::datagram_transport` | `<pace/net/datagram_transport.hpp>` |
| [HTTP handler](#http-handlers) | `http::router`, `http::make_handler`, `http1::app`, `http::app`, every `serve` | four callable shapes | `<pace/http/router.hpp>` |
| [TLS callbacks](#tls-callbacks) | `tls::config`, `crypto::credentials` | `std::function` signatures | `<pace/tls/handshake.hpp>` |
| [ECH route](#split-mode-ech-route) | `tls::serve_ech_frontend` | callable `(const tls::ech_route&)` | `<pace/tls/ech_split.hpp>` |
| [QUIC policy set](#quic-policy-sets) | `quic::basic_connection`, `quic::basic_listener` | concept `quic::policy_set` | `<pace/quic/policies.hpp>` |
| [Congestion controller](#congestion-controller) | `policy_set::congestion_control` | concept `quic::cc::controller` | `<pace/quic/congestion.hpp>` |
| [Datagram transform](#datagram-transform) | `policy_set::packet_transform` | concept `quic::datagram_transform` | `<pace/quic/policies.hpp>` |
| [Datagram port](#datagram-port) | `policy_set::packet_io` | concept `quic::datagram_port` | `<pace/quic/policies.hpp>` |
| [Connection ID generator](#connection-id-generator) | `policy_set::connection_id` | concept `quic::connection_id_generator` | `<pace/quic/policies.hpp>` |
| [Path policy](#path-policy) | `policy_set::path_control` | concept `quic::path_policy` | `<pace/quic/policies.hpp>` |
| [Path scheduler](#path-scheduler) | `policy_set::scheduler` | concept `quic::path_scheduler` | `<pace/quic/policies.hpp>` |
| [Packet tracer](#packet-tracer) | `policy_set::tracer` | concept `quic::packet_tracer` | `<pace/quic/policies.hpp>` |
| [SOCKS5 authentication method](#socks5-authentication) | `proxy::authentication<Methods...>` | concepts `proxy::authentication_method`, `proxy::command_aware_method` | `<pace/proxy/auth.hpp>` |
| [SOCKS5 authentication policy](#socks5-authentication) | `proxy::serve`, `proxy::open`, `proxy::chain::append`, `gateway::serve_gateway` | concept `proxy::authentication_policy` | `<pace/proxy/auth.hpp>` |
| [Policy callback](#policy-callbacks) | `proxy::server_options`, `proxy::connect_udp_options`, `proxy::password_method` | `proxy::policy_callback<R(Args...)>` | `<pace/proxy/policy_callback.hpp>` |
| [Other callbacks](#other-callbacks) | options of several modules | `std::function` signatures | the module's header |

## How misuse is reported

A type that misses a requirement fails to compile with one message that names the requirement, instead of an error
deep inside PACE's templates. Three mechanisms produce it:

- **Checked types.** The class templates and functions that take a QUIC policy set, a SOCKS5 method or policy, an
  HTTP handler, a relay observer or an ECH route check the type with one `static_assert` per requirement, and
  instantiate nothing else when it fails. The message names the member and its signature:

  ```text
  error: static assertion failed: QUIC congestion_control: needs a member std::uint64_t pacing_rate() const
  (bytes per second)
  ```

- **Constrained templates.** Functions whose name is shared by other overloads keep a `requires` clause, so that a
  `requires` expression can test them: `pace::write`, `pace::read_exact`, `pace::relay`'s streams and the
  `tls::stream` constructor take a `byte_stream`. The compiler reports the first requirement the type misses, for
  example ``because 'stream.shutdown_write()' would be invalid``.
- **Closed sets.** Some class templates exist only for PACE's own types and are not customization points:
  `http1::basic_connection` (over `tcp::stream`, `tls::stream`, `proxy::stream` or `pace::any_stream`, which takes
  any other byte stream) and `websocket::basic_stream` (the first three and the HTTP/2 and HTTP/3 tunnel). Another
  transport fails with a `static_assert` that says so, instead of a link error. Likewise `dns::transport`, the upstream of an encrypted resolver, is opaque: only
  `dns::dns_over_tls`, `dns_over_https` and `dns_over_quic` make one.

`tests/compile_fail/` holds one misuse per message; `scripts/check_compile_fail.py` compiles each with GCC and
Clang in CI and checks that it fails with that message and at most one error, and that the repaired version
compiles.

## Byte streams

```cpp
template <class Stream>
concept byte_stream = requires(Stream& stream, const Stream& owner, std::span<std::byte> input,
                               std::span<const std::byte> output) {
    { stream.read_some(input) } -> std::same_as<task<std::size_t>>;
    { stream.write_all(output) } -> std::same_as<task<void>>;
    { stream.shutdown_write() } -> std::same_as<task<void>>;
    { stream.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};
```

A connected, ordered, bidirectional byte stream on one context. `read_some` completes with 1 to `size` bytes, or 0
only at the end of the stream; `write_all` completes once every byte was accepted; `shutdown_write` ends this
direction while reading stays possible; `close` releases the stream at once and resumes suspended operations with
`std::errc::operation_canceled`. One read and one write may be outstanding at a time. TCP, TLS, QUIC and proxy
streams satisfy it.

`tls::stream` uses optional members when a transport has them: `bool is_open() const noexcept`,
`bool supports_concurrent_io() const noexcept` (false serializes reads and writes) and
`task<void> close_gracefully(std::chrono::milliseconds)` (used when the TLS stream closes gracefully).
[`pace::any_stream`](net/transports.md#any_stream) holds any byte stream as one type, for an API that takes a
stream without becoming a template; it forwards the same optional members, and `selected_protocol()`.

<!-- snippet: byte-stream -->
```cpp
// A byte stream that counts the bytes it carries; it works with pace::write, pace::read_exact, pace::relay and
// tls::stream like the built-in streams.
class counted_stream
{
public:
    explicit counted_stream(pace::tcp::stream inner)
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
        sent_ += bytes.size();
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

    std::size_t sent() const noexcept
    {
        return sent_;
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::tcp::stream inner_;
    std::size_t sent_ = 0;
    std::size_t received_ = 0;
};
```

## Relay observers

```cpp
template <class Observer>
concept relay_observer = requires(Observer& observer, relay_direction direction, std::size_t bytes) {
    { observer.before_write(direction, bytes) } -> std::same_as<task<void>>;
};
```

The optional last argument of `pace::relay`, owned for the transfer. `before_write` runs before every write, with
the direction and the size of the chunk; it may suspend to enforce a bandwidth budget, and an exception it throws
ends the relay with that exception.

<!-- snippet: relay-observer -->
```cpp
// Lets a relay forward at most `limit` bytes in total, then fails the transfer.
struct byte_budget
{
    std::size_t limit = 0;

    pace::task<void> before_write(pace::relay_direction, std::size_t bytes)
    {
        if (bytes > limit)
        {
            throw std::system_error(std::make_error_code(std::errc::file_too_large), "relay budget exhausted");
        }
        limit -= bytes;
        co_return;
    }
};
```

## Datagram transports

```cpp
template <class Transport, class Peer>
concept datagram_transport = requires(Transport& transport, const Transport& owner, std::span<std::byte> input,
                                      std::span<const std::byte> output, const Peer& peer) {
    { transport.send_to(output, peer) } -> std::same_as<task<std::size_t>>;
    // transport.receive_from(input) returns task<R> for an R that satisfies datagram_receipt<R, Peer>
    { transport.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};
```

A path that carries whole datagrams to and from peers named by `Peer`, on one context. `send_to` completes with the
size once the path accepted the datagram; `receive_from` reports its size, sender and truncation through a type with
those members, such as `udp::datagram` or `received_datagram<Peer>`; `close` releases the path at once and resumes
suspended operations with `std::errc::operation_canceled`. One send and one receive may be outstanding at a time.
`udp::socket` satisfies it with `udp::endpoint` peers, and
[`pace::any_datagram_transport<Peer>`](net/transports.md#any_datagram_transport) holds any model as one type.

<!-- snippet: datagram-transport -->
```cpp
// A UDP path that counts the datagrams it carries; any_datagram_transport<udp::endpoint> holds it like a udp::socket.
class counted_path
{
public:
    explicit counted_path(pace::udp::socket inner)
        : inner_(std::move(inner))
    {
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> bytes, pace::udp::endpoint peer)
    {
        ++sent_;
        return inner_.send_to(bytes, std::move(peer));
    }

    pace::task<pace::udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        auto datagram = co_await inner_.receive_from(buffer);
        ++received_;
        co_return datagram;
    }

    void close() noexcept
    {
        inner_.close();
    }

    pace::io_context& context() const noexcept
    {
        return inner_.context();
    }

    std::size_t sent() const noexcept
    {
        return sent_;
    }

    std::size_t received() const noexcept
    {
        return received_;
    }

private:
    pace::udp::socket inner_;
    std::size_t sent_ = 0;
    std::size_t received_ = 0;
};
```

## HTTP handlers

`http::handler` is built from one of four shapes; `make_handler`, `router::add`, `get`, `post`, `mount` and the
apps' `route` accept any of them:

| Shape | Signature | Runs |
|:--|:--|:--|
| Buffered | `http::response(http::request)` or `http::response()` | after the whole request body arrived |
| Buffered, asynchronous | `task<http::response>(http::request)` or `task<http::response>()` | the same, as a coroutine |
| Streaming | `task<void>(http::request, http::body_reader&, http::body_writer&)` | right after the request head |
| Service | a type with a const `http::handler as_handler()` | whatever handler it returns |

A router is a handler too. The request parameter may be taken by value or by const reference. Copies of a handler
share one callable, which may run concurrently on several worker threads.

<!-- snippet: http-handlers -->
```cpp
// The four kinds of handler, registered on one router.
struct health_check // A service: anything with a const as_handler() returning http::handler.
{
    pace::http::handler as_handler() const
    {
        return pace::http::make_handler([] { return pace::http::text("ok\n"); });
    }
};

pace::http::router make_routes()
{
    pace::http::router routes;
    // Buffered: takes the request (or nothing) and returns a response...
    routes.get(
        "/hello",
        [](const pace::http::request& incoming) { return pace::http::text("hello " + incoming.target); }
    );
    // ...or a task<response>, to wait for something first.
    routes.get(
        "/later",
        [](pace::http::request) -> pace::task<pace::http::response>
        {
            co_await pace::sleep_for(1ms);
            co_return pace::http::text("later\n");
        }
    );
    // Streaming: runs as soon as the head arrives, reads the body in chunks and writes the response.
    routes.post(
        "/upper",
        [](pace::http::request, pace::http::body_reader& body, pace::http::body_writer& out) -> pace::task<void>
        {
            co_await out.start({.status = 200});
            for (auto chunk = co_await body.read(); !chunk.empty(); chunk = co_await body.read())
            {
                std::ranges::transform(chunk, chunk.begin(), [](unsigned char c) { return std::toupper(c); });
                co_await out.write(chunk);
            }
        }
    );
    routes.mount("/health", health_check{});
    return routes;
}
```

## TLS callbacks

Fields of `tls::config` and constructor arguments of `crypto::credentials`. Each is a `std::function`, so any
callable with a compatible signature fits; a wrong signature fails to convert at the assignment.

| Field | Signature | Called |
|:--|:--|:--|
| `select_identity` | `std::shared_ptr<const crypto::credentials>(std::string_view server_name, std::span<const std::byte> client_hello)` | server, per handshake; null rejects it |
| `verify_peer` | `bool(const crypto::certificate_chain&)` | instead of CA verification; leaf first |
| `select_client_identity` | `std::shared_ptr<const crypto::credentials>(const tls::client_certificate_request&)` | client, when the server asks for a certificate |
| `on_ticket` | `void(std::shared_ptr<const tls::session_ticket>)` | client, per resumption ticket |
| `accept_early_data` | `bool(std::span<const std::byte> ticket_digest, std::chrono::system_clock::time_point replay_until)` | server, per 0-RTT attempt |
| `on_client_hello` | `tls::client_hello_action(const tls::client_hello&)` | TCP server, before the handshake writes |
| `finalize_client_hello` | `void(tls::client_hello_builder&)` | TCP client, per ClientHello |
| `finalize_server_hello` | `void(tls::server_hello_builder&)` | TCP TLS 1.3 server, per ServerHello; breaks RFC 8446 on purpose |
| `key_log` | `void(std::string_view)` | per secret, NSS key log line |
| `crypto::credentials::signing_callback` | `std::vector<std::byte>(crypto::signature_scheme, std::span<const std::byte>)` | per signature with an external key |

<!-- snippet: tls-callbacks -->
```cpp
// TLS callbacks: the server picks its certificate per SNI name; the client accepts exactly one leaf certificate.
pace::tls::config server_config(std::shared_ptr<const pace::crypto::credentials> localhost)
{
    pace::tls::config config;
    config.select_identity = [localhost](std::string_view server_name, std::span<const std::byte>)
    {
        return server_name == "localhost" ? localhost : nullptr; // Null rejects the handshake.
    };
    return config;
}

pace::tls::config client_config(std::vector<std::byte> expected_leaf)
{
    pace::tls::config config;
    config.verify_peer = [expected_leaf](const pace::crypto::certificate_chain& chain)
    { return !chain.empty() && chain.front() == expected_leaf; };
    return config;
}
```

## Split-mode ECH route

The `route` of `tls::serve_ech_frontend` is called once per connection with a `const tls::ech_route&` (the inner
server name and whether ECH was accepted) and returns a task, or another awaitable, that yields a connected byte
stream to the backend.

<!-- snippet: ech-route -->
```cpp
// The route of a split-mode ECH frontend: one backend per inner server name.
auto ech_route = [](const pace::tls::ech_route& route) -> pace::task<pace::tcp::stream>
{
    const std::uint16_t port = route.server_name == "private.example" ? 9443 : 8443;
    co_return co_await pace::tcp::connect({"127.0.0.1", port});
};
```

## QUIC policy sets

```cpp
template <class P>
concept policy_set = cc::controller<typename P::congestion_control>
                     && datagram_transform<typename P::packet_transform>
                     && datagram_port<typename P::packet_io>
                     && connection_id_generator<typename P::connection_id>
                     && path_policy<typename P::path_control>
                     && path_scheduler<typename P::scheduler>
                     && packet_tracer<typename P::tracer>;
```

`quic::basic_connection<P>` and `quic::basic_listener<P>` take a policy set: a struct of seven member types. Derive
it from `quic::default_policies` and replace the members you need. A translation unit that instantiates a policy
set other than `default_policies` includes `<pace/quic/custom_policies.hpp>`. Each member is checked on its own,
and a missing member type is reported by name. The member that was called `trace` is `tracer`; qlog is set with
`transport_options::qlog`.

<!-- snippet: quic-policy-set -->
```cpp
// A policy set replaces the members it names and inherits the rest from default_policies.
struct custom_policies : quic::default_policies
{
    using congestion_control = fixed_window;
    using packet_transform = xor_mask;
    using packet_io = counted_socket;
    using connection_id = server_tagged_ids;
    using path_control = loopback_paths;
    using scheduler = primary_first;
    using tracer = datagram_counter;
};
```

### Congestion controller

```cpp
template <class Controller>
concept controller = std::default_initializable<Controller>
                     && requires(Controller c, const Controller view, const sample& event) {
                            c.on_packet_sent(event);
                            c.on_ack(event);
                            c.on_loss(event);
                            c.on_persistent_congestion(event);
                            { view.congestion_window() } -> std::convertible_to<std::uint64_t>;
                            { view.pacing_rate() } -> std::convertible_to<std::uint64_t>;
                        };
```

One controller is default-constructed per path; every call runs on the connection's context. The window is in
bytes and the pacing rate in bytes per second. Optional members, used when present: `on_ecn_ce(const cc::sample&)`
(without it an ECN mark counts as a loss), `reset_path()` (without it a new controller replaces the old one when the
peer address changes) and `std::string_view state_name(cc::clock::time_point) const` (the state qlog records).
`connection.congestion(path)` returns the controller of a path.

<!-- snippet: quic-congestion -->
```cpp
// A fixed window and pacing rate, for a link whose capacity is known in advance.
struct fixed_window
{
    std::uint64_t window = 64 * 1200;
    std::uint64_t rate = 12'500'000; // Bytes per second: 100 Mbit/s.

    void on_packet_sent(const quic::cc::sample&)
    {
    }

    void on_ack(const quic::cc::sample&)
    {
    }

    void on_loss(const quic::cc::sample&)
    {
    }

    void on_persistent_congestion(const quic::cc::sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return window;
    }

    std::uint64_t pacing_rate() const
    {
        return rate;
    }
};
```

### Datagram transform

```cpp
template <class T>
concept datagram_transform = std::copy_constructible<T> && requires(T& t, std::vector<std::byte>& datagram) {
    { t.encode(datagram) } -> std::convertible_to<bool>;
    { t.decode(datagram) } -> std::convertible_to<bool>;
};
```

Rewrites every outgoing (`encode`) and incoming (`decode`) UDP payload in place; returning false drops the datagram.
Each socket holds its own copy. Constructors of `basic_connection` and `basic_listener` take an initial value.

<!-- snippet: quic-transform -->
```cpp
// Masks every datagram with one byte. Both ends must use the same transform.
struct xor_mask
{
    std::byte key{0x5a};

    bool encode(std::vector<std::byte>& datagram) const
    {
        for (auto& byte : datagram)
        {
            byte ^= key;
        }
        return true;
    }

    bool decode(std::vector<std::byte>& datagram) const
    {
        return encode(datagram);
    }
};
```

### Datagram port

```cpp
template <class S>
concept datagram_port = std::same_as<S, io::injected>
                        || requires(S& s, io_context& io, udp::endpoint to, std::span<std::byte> in,
                                    std::span<const std::byte> out) {
                               S(io, to);
                               { s.receive_from(in) } -> std::same_as<task<udp::datagram>>;
                               { s.send_to(out, to) } -> std::same_as<task<std::size_t>>;
                               { s.local_endpoint() } -> std::convertible_to<udp::endpoint>;
                               s.close();
                           };
```

What a connection reads and writes datagrams through: `io::udp_socket` (the default), a type shaped like
`udp::socket`, or `io::injected`, an application-owned port: the application passes each received datagram to
`inject()`, and PACE sends through the port's `send` function. Optional, used when present: a constructor taking
`udp::bind_options` (to bind a path to an interface) and `receive_from`/`send_to` overloads taking
`udp::packet_info` (ECN and source addresses).

<!-- snippet: quic-port -->
```cpp
// A UDP socket that counts the datagrams a connection sends through it.
struct counted_socket
{
    static inline std::atomic<std::size_t> sent{0};
    pace::udp::socket socket;

    counted_socket(pace::io_context& io, pace::udp::endpoint local)
        : socket(io, std::move(local))
    {
    }

    pace::task<pace::udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        return socket.receive_from(buffer);
    }

    pace::task<std::size_t> send_to(std::span<const std::byte> data, pace::udp::endpoint peer)
    {
        ++sent;
        return socket.send_to(data, std::move(peer));
    }

    pace::udp::endpoint local_endpoint() const
    {
        return socket.local_endpoint();
    }

    void close()
    {
        socket.close();
    }
};
```

### Connection ID generator

```cpp
template <class C>
concept connection_id_generator = std::copy_constructible<C> && requires(const C& c) {
    { c() } -> std::same_as<std::vector<std::byte>>;
};
```

Returns a new connection ID of 1 to 20 bytes on each call; all IDs of one listener have the same length.
`quic::cid::lb_config` is the QUIC-LB generator for load balancers.

<!-- snippet: quic-connection-id -->
```cpp
// 8-byte connection IDs whose first byte names this server, for a load balancer that routes on it.
struct server_tagged_ids
{
    std::byte server{0x07};

    std::vector<std::byte> operator()() const
    {
        std::vector<std::byte> id(8);
        pace::crypto::random_bytes(std::span(id).subspan(1));
        id.front() = server;
        return id;
    }
};
```

### Path policy

```cpp
template <class P>
concept path_policy = std::default_initializable<P>
                      && requires(P& p, const udp::endpoint& address, std::uint32_t id, unsigned count) {
                             { p.accept(address, address) } -> std::convertible_to<bool>;
                             { p.initially_backup(id, address, address) } -> std::convertible_to<bool>;
                             { p.abandon_after_pto(id, count) } -> std::convertible_to<bool>;
                         };
```

Whether to use a new path (`accept(local, remote)`), whether a new multipath path starts as a backup, and whether
to abandon a path after a number of probe timeouts. Derive from `quic::path::standard` to replace one hook and keep
the others.

<!-- snippet: quic-path-policy -->
```cpp
// Accepts new paths only from loopback peers; keeps path::standard's other hooks.
struct loopback_paths : quic::path::standard
{
    bool accept(const pace::udp::endpoint&, const pace::udp::endpoint& remote) const
    {
        return remote.address == "127.0.0.1" || remote.address == "::1";
    }
};
```

### Path scheduler

```cpp
template <class S>
concept path_scheduler = std::default_initializable<S>
                         && requires(S& s, std::span<const sched::path_candidate> paths) {
                                { s(paths) } -> std::convertible_to<std::uint32_t>;
                            };
```

Picks the path of the next packet among the candidates (never empty): validated paths with connection IDs
available, each with its ID, smoothed RTT, the time it can send again (zero: now) and whether it is a backup.

<!-- snippet: quic-scheduler -->
```cpp
// Sends on the lowest-numbered path that is not a backup, else on the first candidate.
struct primary_first
{
    std::uint32_t operator()(std::span<const quic::sched::path_candidate> paths) const
    {
        const auto primary = std::ranges::find_if(paths, [](const auto& path) { return !path.backup; });
        return primary != paths.end() ? primary->id : paths.front().id;
    }
};
```

### Packet tracer

```cpp
template <class T>
concept packet_tracer = std::default_initializable<T> && requires(T& t, bool outgoing, std::size_t size) {
    t.packet(outgoing, size);
};
```

Called synchronously for every datagram sent (`outgoing` true) or received, with its size in bytes.

<!-- snippet: quic-tracer -->
```cpp
// Counts the datagrams of every connection that uses it.
struct datagram_counter
{
    static inline std::atomic<std::size_t> outgoing{0}, incoming{0};

    void packet(bool sent, std::size_t)
    {
        ++(sent ? outgoing : incoming);
    }
};
```

## SOCKS5 authentication

```cpp
template <class Method>
concept authentication_method = requires(const Method& method, stream& conn, role as, std::size_t maximum) {
    { Method::id } -> std::convertible_to<std::uint8_t>;
    { method.authenticate(conn, as, maximum) } -> std::same_as<task<std::string>>;
};

template <class Method>
concept command_aware_method = authentication_method<Method>
                               && requires(const Method& method, stream& conn, role as, std::size_t maximum,
                                           command cmd) {
                                      { method.authenticate(conn, as, maximum, cmd) }
                                          -> std::same_as<task<std::string>>;
                                  };

template <class Policy>
concept authentication_policy =
    requires(const Policy& policy, stream& conn, role as, handshake_options options, command cmd) {
        { policy.negotiate(conn, as, options, cmd) } -> std::same_as<task<std::string>>;
        { std::bool_constant<Policy::requires_authentication>{} };
    };
```

A method has a one-byte `id` (0 to 254, distinct within a policy) and runs its subnegotiation on either `role`
with frames of at most `maximum` bytes, returning the authenticated identity (empty for none). A
`command_aware_method` also receives the command that follows. `proxy::authentication<Methods...>` combines
methods into a policy; a server prefers the first method the client also offers. A whole policy negotiates on its
own and declares `requires_authentication`, true only when it rejects every unauthenticated peer: the SOCKS5
server derives its open-relay check from it.

<!-- snippet: socks-method -->
```cpp
// A private SOCKS5 method (0x80): the client sends a length-prefixed token, the server answers 0 to accept it.
struct token_method
{
    static constexpr std::uint8_t id = 0x80;
    std::string token;

    pace::task<std::string> authenticate(proxy::stream& conn, proxy::role as, std::size_t maximum) const
    {
        if (as == proxy::role::client)
        {
            std::vector<std::byte> frame{static_cast<std::byte>(token.size())};
            const auto text = pace::as_bytes(token);
            frame.insert(frame.end(), text.begin(), text.end());
            co_await pace::write(conn, std::move(frame));
            const auto answer = co_await pace::read_exact(conn, 1);
            if (answer[0] != std::byte{0})
            {
                throw std::system_error(std::make_error_code(std::errc::permission_denied), "token rejected");
            }
            co_return std::string{};
        }
        const auto size = std::to_integer<std::size_t>((co_await pace::read_exact(conn, 1))[0]);
        const auto offered = co_await pace::read_exact(conn, std::min(size, maximum));
        const bool accepted = pace::as_string_view(offered) == token;
        co_await pace::write(conn, std::vector<std::byte>{static_cast<std::byte>(accepted ? 0 : 1)});
        if (!accepted)
        {
            throw std::system_error(std::make_error_code(std::errc::permission_denied), "token rejected");
        }
        co_return "token-user"; // The authenticated identity.
    }
};
```

<!-- snippet: socks-policy -->
```cpp
// A whole policy that counts negotiations around authentication<token_method>.
struct counted_authentication
{
    static constexpr bool requires_authentication = true; // Every peer must present the token.
    proxy::authentication<token_method> inner;
    std::shared_ptr<std::atomic<unsigned>> negotiations = std::make_shared<std::atomic<unsigned>>(0);

    pace::task<std::string> negotiate(
        proxy::stream& conn,
        proxy::role as,
        proxy::handshake_options options,
        proxy::command cmd
    ) const
    {
        ++*negotiations;
        co_return co_await inner.negotiate(conn, as, options, cmd);
    }
};
```

## Policy callbacks

`proxy::policy_callback<R(Args...)>` holds any callable that, given `Args...`, returns `R` or `task<R>`, so a
policy can wait for a database or a rate limiter without blocking the context. Copies share the callable.

| Field | Signature |
|:--|:--|
| `proxy::server_options::authorize` | `access_decision(const access_request&)` |
| `proxy::server_options::authorize_endpoint` | `bool(const access_request&)` |
| `proxy::connect_udp_options::authorize` | `access_decision(const access_request&)` |
| `proxy::connect_udp_options::authorize_endpoint` | `bool(const access_request&)` |
| `proxy::connect_udp_options::authenticate` | `std::optional<std::string>(const http::request&)` |
| `proxy::password_method::verify` | `bool(const password_request&)` |

<!-- snippet: policy-callback -->
```cpp
// An authorization callback may answer at once or, as here, as a coroutine.
proxy::server_options loopback_only_options()
{
    proxy::server_options options;
    options.authorize = [](const proxy::access_request& request) -> pace::task<proxy::access_decision>
    {
        co_await pace::this_context().yield(); // A database or rate limiter could be consulted here.
        co_return proxy::access_decision{.allow = request.target.host == "127.0.0.1"};
    };
    return options;
}
```

## Other callbacks

These are `std::function` fields with one fixed signature; their pages describe when they run.

| Field | Signature |
|:--|:--|
| `client_options::pre_connect` | `void(native_socket_type)` |
| `http1::server_options::admit` | `http1::admission(const http1::request_head&)` |
| `http::request_stream::upload`, `receive`, `trailers` | `task<std::string>()`, `task<void>(const http::response&, http::body_reader&)`, `http::header_map()` |
| `websocket::stream::accept(protocols, authorize)` | `bool(const websocket::upgrade_request&)` |
| `proxy::server_options::before_write` | `task<void>(const access_request&, relay_direction, std::size_t)` |
| `proxy::server_options::report` | `void(const access_request&, relay_result, std::error_code)` |
| `proxy::server_options::handoff` | `task<void>(tcp::stream, std::vector<std::byte>)` |
