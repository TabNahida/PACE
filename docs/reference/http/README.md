# HTTP messages and handlers

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

The protocol-independent part of HTTP: the request and response types, the handler type, the streaming body
endpoints, tunnels and the router that HTTP/1, HTTP/2 and HTTP/3 all use, so one handler serves every protocol
version.

| Header | Package config |
|:--|:--|
| `<pace/http.hpp>` (content in `<pace/http/types.hpp>`: `request`, `response`, `scheme`, `target_form`, `connection_info`, `protocol_error`, `request_refused`; `<pace/http/header_map.hpp>`: `header_map`, `header_field`; `<pace/http/body.hpp>` and `<pace/http/datagram.hpp>`: `body_reader`, `body_writer`, `tunnel_ownership`, `request_stream`, `tunnel`, `datagram_tunnel`; `<pace/http/authorization.hpp>`: `basic_credentials`, `parse_basic_authorization`, `basic_authorization`; `<pace/http/router.hpp>`: `handler`, `router`) | always included |

The named module is `pace.http`. Everything is in namespace `pace::http`, which holds only names that mean the
same thing for every HTTP version; implementation support that a header must declare is in `pace::http::detail`
and is not part of the API. The module has no network code. Each protocol module adds its own server and clients
on top of these types, in its own namespace:

| Protocol | Header | Namespace | Reference |
|:--|:--|:--|:--|
| HTTP/1.0 and HTTP/1.1 | `<pace/http1.hpp>` | `pace::http1` | [HTTP/1](../http1/README.md) |
| HTTP/2 | `<pace/http2.hpp>` | `pace::http2` | [HTTP/2](../http2/README.md) |
| HTTP/3 | `<pace/http3.hpp>` | `pace::http3` | [HTTP/3](../http3/README.md) |

Pages of this module:

| Page | Contents |
|:--|:--|
| This page | Messages (`request`, `response`, `header_map`, `connection_info`, `scheme`, `target_form`), `text`/`html`/`json`, Basic credentials, `protocol_error`, `handler`, `body_reader`/`body_writer`, `tunnel_ownership`, `request_stream`, `tunnel`, `datagram_tunnel` |
| [Routing](router.md) | `make_handler`, `router`: handler adaptation, literal paths, named parameters and optional RE2 |
| [URL clients](clients.md) | The unified client: `client`, `pool_options` and the URL calls `http::get`/`post`/`fetch` and `async_get`/`async_post`/`async_fetch` (`<pace/http_client.hpp>`) |
| [Multi-protocol server](app.md) | `app`, `site` and their options: listeners for HTTP/1.1, HTTP/2 and HTTP/3, virtual hosts, certificates, graceful stop (`<pace/http/app.hpp>`, module `pace.gateway`) |

## Synopsis

```cpp
#include <pace/http.hpp>
#include <pace/runtime.hpp>

int main()
{
    pace::http::router routes;
    routes.get("/hello", [] { return pace::http::text("hello\n"); });

    // The same router can be passed to pace::http1::serve, pace::http2::serve or pace::http3::serve.
    // Here it is called directly.
    auto reply = pace::run(routes(pace::http::request{.method = "GET", .target = "/hello"}));
    return reply.status == 200 && reply.body == "hello\n" ? 0 : 1;
}
```

## Types

### `header_field`

```cpp
struct header_field
{
    std::string name;
    std::string value;
    bool never_index = false;
};
```

One header or trailer field. Both strings own their contents. Names keep the spelling they had on the wire or
that the application gave them. HTTP/2 and HTTP/3 deliver lowercase names and combine request Cookie fields.
Other duplicates remain in insertion order. HPACK and QPACK preserve `never_index` when receiving fields
and honor it when sending. Copy the entire field to retain the flag when forwarding.

### `header_map`

```cpp
class header_map
{
public:
    header_map() = default;
    header_map(std::initializer_list<header_field> fields);

    std::size_t size() const noexcept;
    bool empty() const noexcept;
    header_field* begin() noexcept;              // and const overloads
    header_field* end() noexcept;
    header_field& operator[](std::size_t index) noexcept;
    header_field& front() noexcept;
    header_field& back() noexcept;

    void clear() noexcept;
    void reserve(std::size_t capacity);
    void push_back(header_field field);
    void append(std::string name, std::string value);
    void set(std::string name, std::string value);
    std::size_t remove(std::string_view name) noexcept;
    [[nodiscard]] bool contains(std::string_view name) const noexcept;
    [[nodiscard]] auto get_all(std::string_view name) const noexcept;
    template <class Predicate>
    void erase_if(Predicate predicate);

    const header_field* find(std::string_view name) const noexcept;
    const header_field* find(header_names::folded_name name) const noexcept;
    std::string_view get(std::string_view name) const noexcept;
};
```

Headers and trailers keep insertion order in contiguous storage with the first field inline.
Field names compare without ASCII case. `find(name)` returns a pointer to the first match or `end()`.
The `header_names` constants such as `header_names::set_cookie` are already folded for faster comparisons.
`get(name)` borrows the first value. Use `contains(name)` to distinguish an empty value from a missing field.
`get_all(name)` borrows all matching values in order without joining them. The range and its values borrow the
map until it changes or is destroyed. `operator[]`, `front()` and `back()` do not check bounds.

Use `append(name, value)` for each separate field such as `Set-Cookie`, or `push_back(field)` to specify
`never_index`. `set(name, value)` replaces all matches at the first matching position with the supplied spelling,
keeping `never_index` if any match had it. It appends on a miss. `remove(name)` returns the number removed.
Use `erase_if(predicate)` for other conditions.

### `connection_info`

```cpp
struct connection_info
{
    bool secure = false;
    std::uint16_t authority_default_port = 0;
    std::string server_name{};
    std::optional<tcp::endpoint> peer{}, local{};
    std::shared_ptr<const proxy_protocol::header> proxy_header{};
};
```

Transport metadata that a server shares between the requests of one connection, through
`request::connection`. `secure` is true over TLS and QUIC. `server_name` is the TLS SNI name, or empty.
`peer` and `local` are the socket endpoints when the transport has them. `proxy_header` is the
[PROXY protocol](../net/tcp.md#proxy-protocol) header received from a trusted load balancer, or null.
`authority_default_port` is nonzero only when the request names an explicit scheme (an HTTP/1 absolute-form
target, or the HTTP/2 and HTTP/3 `:scheme`) that differs from the transport's; it is that scheme's default port,
which virtual-host routing uses for an authority without a port.

### `scheme`

```cpp
enum class scheme { http, https };
```

The URI scheme a connection serves: `http`, or `https` over TLS. `http2::connection` takes one when it runs over
an `http::tunnel`, to set the `:scheme` of its requests.

### `target_form`

```cpp
enum class target_form { origin, absolute, authority, asterisk };
```

The form a received request-target arrived in (RFC 9112 section 3.2), reported in `request::form` and, on HTTP/1,
in `http1::request_head::form`:

| Value | Target | Sent by |
|:--|:--|:--|
| `origin` | `/path?query` | a client talking to the origin server |
| `absolute` | `http://example.com:8080/path?query` | an HTTP/1 client talking to a forward proxy |
| `authority` | `example.com:443` | `CONNECT` without a protocol |
| `asterisk` | `*` | a server-wide `OPTIONS` |

Only HTTP/1 has the absolute form. HTTP/2 and HTTP/3 carry the scheme and authority of every request in
`:scheme` and `:authority`, whatever the client's intent, so their servers report `authority` for a CONNECT
without `:protocol`, `asterisk` for the path `*`, and `origin` for everything else, extended CONNECT included.

### `request`

```cpp
struct request
{
    std::string method;
    std::string target;
    std::string version;
    header_map headers{};
    std::string body;
    bool keep_alive = true;
    header_map trailers{};
    bool chunked = false;
    bool early_data = false;
    std::string connect_protocol{};
    std::shared_ptr<const connection_info> connection{};
    target_form form = target_form::origin;
    std::string target_scheme{};
    std::string target_authority{};

    [[nodiscard]] std::string_view path() const noexcept;
    [[nodiscard]] std::string_view query() const noexcept;
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
};
```

| Member | Meaning |
|:--|:--|
| `method` | Method token as sent, case-sensitive (`GET`, `POST`, …) |
| `target` | Request target in origin form, path plus optional query (`/a/b?x=1`). Never URL-decoded |
| `version` | `HTTP/1.0` or `HTTP/1.1` on HTTP/1, `HTTP/2` or `HTTP/3` on received HTTP/2 and HTTP/3 requests. An HTTP/1 client treats an empty version as `HTTP/1.1` |
| `headers` | Header fields other than the ones the protocol manages. On a received HTTP/2 or HTTP/3 request the `:authority` pseudo-header appears as a `host` field. A request's `Content-Type` is an ordinary field here |
| `body` | The complete body, already de-framed (no chunk boundaries); may hold binary bytes |
| `keep_alive` | HTTP/1 only: whether the connection stays open after this exchange |
| `trailers` | Trailer fields, kept separate from `headers` |
| `chunked` | HTTP/1 only: the body was, or is to be, sent with chunked transfer coding |
| `early_data` | Some bytes of this received request arrived as TLS early data (0-RTT), which an attacker can replay; servers answer 425 to unsafe methods. Set by the HTTP/1 and HTTP/3 servers. Always `false` on HTTP/2, whose servers do not accept early data |
| `connect_protocol` | Protocol token of an HTTP/2 or HTTP/3 extended CONNECT (`websocket`, `connect-udp`, …). Ordinary requests leave it empty |
| `connection` | The [`connection_info`](#connection_info) of the connection the request arrived on, when the server supplies it; null on requests a client builds |
| `form` | The [`target_form`](#target_form) the server received the target in; `origin` on requests a client builds, and clients ignore it |
| `target_scheme` | Absolute form only: the target's scheme in lower case, `http` or `https`; empty otherwise |
| `target_authority` | Absolute form only: the target's authority as received (`Example.COM:8080`), which replaces the client's `Host`; empty otherwise. Case and an explicit default port are kept: normalise it before comparing with an allow-list |

An HTTP/1 server turns an absolute-form target into `target` in origin form and a `Host` field holding its
authority, replacing any `Host` the client sent, so routing and handlers work as for an origin-form request.
`form`, `target_scheme` and `target_authority` keep what it received: a forward proxy tells
`GET http://example.com/ HTTP/1.1` from `GET / HTTP/1.1` with `Host: example.com` by `form`, and finds the
destination in `target_authority` (and the target of a CONNECT in `target`). An `OPTIONS` whose absolute URI has
neither path nor query (`OPTIONS http://example.com:8001 HTTP/1.1`) asks about the server as a whole: its
`target` is `*`, which is what a proxy forwards (RFC 9112 section 3.2.4), and its `form` stays `absolute`. The
server answers 400 to an absolute URI with userinfo (`user@`), an IPv6 zone identifier (`[fe80::1%25eth0]`), a
fragment, or a scheme other than `http` and `https`, and to the asterisk form with a method other than `OPTIONS`.

`path()` and `query()` borrow the bytes before and after the first `?` in `target`. A missing query
gives an empty view. Routing and forwarding preserve escapes, so `%2F` in a `path_param()` stays in one segment.
Use `percent_decode()` explicitly for a captured value, or `parse_query(req.query())` for the query.

`header(name)` returns the value of the first field in `headers` whose name equals `name` ignoring ASCII case,
or an empty view when there is none, so a missing field and an empty one look the same. The view points into
the request; copy it before the request changes or is destroyed. Trailers are not searched.

### `response`

```cpp
struct response
{
    unsigned status = 200;
    std::string body;
    std::string content_type = "text/plain; charset=utf-8";
    header_map headers{};
    bool close = false;
    std::string version{};
    header_map trailers{};
    bool chunked = false;
    std::optional<std::uint64_t> representation_length{};
    bool handoff = false;
    std::shared_ptr<const std::string> shared_body{};

    [[nodiscard]] std::string_view body_view() const noexcept;
    [[nodiscard]] std::string take_body();

    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
};
```

| Member | Meaning |
|:--|:--|
| `status` | Status code. A server response must be in `[200, 599]` |
| `body` | The complete body |
| `content_type` | A response's `Content-Type`; see below |
| `headers` | Other header fields. Framing fields (`Content-Length`, `Transfer-Encoding`, `Connection`, `Trailer`) are managed by the protocol and must not be added. A `Content-Type` or `Date` here replaces the one the server would send; see below |
| `close` | HTTP/1 only. On a server response, `true` closes the connection after it. On a received response, `true` means the connection cannot be reused |
| `version` | On a received response, the peer's version (`HTTP/1.0`, `HTTP/1.1`, `HTTP/2`, `HTTP/3`). Empty by default, meaning "not received". Ignored on a server response: the HTTP/1 server always writes an `HTTP/1.1` status line |
| `trailers` | Trailer fields. HTTP/1 sends them only with `chunked = true` |
| `chunked` | HTTP/1 only: send the body with chunked transfer coding; on a received response, whether it arrived chunked |
| `representation_length` | For a reply to `HEAD` or a 304 response: the `Content-Length` of the selected representation to announce while `body` is empty. Used by the reverse proxy; ignored for responses that carry a body |
| `handoff` | HTTP/3 only, under [`http3::serve_until_handoff`](../http3/README.md#application-streams-after-one-request): on a 2xx response from a buffered handler, switch the connection to the application protocol once the response has been acknowledged. Ignored on other statuses, by the other servers and on a received response |
| `shared_body` | Optional immutable content for a buffered server response. A nonempty `body` takes precedence. Clients receive content in `body` |
| `body_view()` | View of the outgoing bytes, borrowing storage from the response |
| `take_body()` | Returns mutable content and clears both fields. Moves an owned string and copies shared bytes |

Keep shared bytes immutable. HTTP/1, HTTP/2 and HTTP/3 retain the storage until the transport has finished using it.
Streaming handlers pass only metadata to `writer.start()` and send the body with `writer.write()`.

`header(name)` behaves as on `request`.

**Content-Type.** `content_type` is sent as the `Content-Type` field; an empty string sends none, and no server
sends one on a 204 response. Every client delivers a received `Content-Type` in `content_type` (empty when the
peer sent none) and never in `headers`. A `Content-Type` field in the `headers` of a response a server sends
replaces `content_type`, on HTTP/1, HTTP/2 and HTTP/3 alike: the server sends exactly one `Content-Type`, the first
such field (none if its value is empty). The default suits `text`; `html` and `json` set their own.

**Date.** Every server adds a `Date` field ([RFC 9110 section 6.6.1](https://www.rfc-editor.org/rfc/rfc9110#section-6.6.1))
to each final response, formatted once per second and thread. A `Date` field in `headers` is sent instead (the first one, if there are several). The
responses that open a tunnel (101, CONNECT 2xx) and informational responses carry none.

Fields marked "HTTP/1 only" are ignored by HTTP/2 and HTTP/3, which have no connection-level framing per message.
The rules each protocol applies when it writes and reads these fields are on its own page.

### `handler_failure` and `handler_error_callback`

```cpp
struct handler_failure
{
    std::exception_ptr error;
    std::string_view method;
    std::string_view target;
    bool response_started = false;
};
using handler_error_callback = std::function<std::optional<response>(const handler_failure&)>;
```

Set `server_options::on_error` for HTTP/1, HTTP/2 or HTTP/3, or set `app::on_error` once.
The worker calls it synchronously once if a buffered or streaming handler throws. The original method and
target are saved only with a callback installed. Both views expire on return. Keep `error` for later
diagnostics if needed. Disconnects and cancellation do not trigger this callback.

Return a replacement before the final response starts. Returning `std::nullopt` or throwing preserves the
built-in error handling, which does not expose the exception text. Once the protocol takes the final head,
`response_started` is true and the return value is ignored. HTTP/1 closes the connection.
HTTP/2 and HTTP/3 reset the affected stream.

### `response_head_handler` and `streamed_response_handler`

```cpp
using response_head_handler = std::function<task<void>(const response&)>;
using streamed_response_handler = std::function<task<void>(const response&, body_reader&)>;
```

Client callbacks. A `response_head_handler` receives one informational (1xx) response head before the final
response. A `streamed_response_handler` receives the final response head, whose `body` is empty, and reads the
body from the `body_reader` before it returns.

### `protocol_error` and `request_refused`

```cpp
class protocol_error : public std::system_error
{
public:
    explicit protocol_error(const std::string& message);
    protocol_error(std::errc code, const std::string& message);
};

class request_refused : public protocol_error
{
public:
    using protocol_error::protocol_error;
};
```

`protocol_error` reports a peer that violated HTTP or failed a request: a malformed, truncated or refused message,
or one over a configured limit. Clients throw it, and so do the body readers of streaming handlers. Its code
compares equal to `std::errc::protocol_error`, or to `std::errc::message_size` when the peer exceeded a size or
count limit. A stream failure may leave its multiplexed connection usable: on HTTP/2 and HTTP/3 it usually ends
only that request. Transport failures, including cancellation, are plain `std::system_error`, so catch
`protocol_error` before `std::system_error`. `what()` carries the `std::system_error` suffix (such as
`": Protocol error"`), so compare messages with `starts_with` or `find`, not equality.

`request_refused` means the peer refused a request it did not process (an HTTP/2 `REFUSED_STREAM`, an HTTP/3
`H3_REQUEST_REJECTED`, or a stream beyond a GOAWAY), or that the connection was retired before the request was
submitted. The caller may replay the request.

### `handler`

```cpp
class handler
{
public:
    handler() noexcept = default;
    template <class Function>
    handler(Function&& function);

    task<response> operator()(request incoming) const;
    explicit operator bool() const noexcept;
};
```

The server handler of HTTP/1, HTTP/2 and HTTP/3. The converting constructor accepts:

- a callable taking `request` (or nothing) and returning `response` or `task<response>`, a buffered handler that
  receives the complete request and returns the complete response;
- a streaming callable `task<void>(request, body_reader&, body_writer&)`, which a server runs right after decoding
  the request head; the head's `body` is empty;
- a [`router`](router.md), whose streaming routes stay streaming;
- a service with a `const` member `as_handler()` returning `handler`, such as
  [`gateway::reverse_proxy`](../gateway/README.md#reverse_proxy); that member is called.

Any other type fails to compile. [`make_handler(f)`](router.md#make_handler) is the same as `handler(f)`.

`operator()` runs the handler on a complete request; exceptions are stored in the returned task. Calling a
streaming handler this way runs it on the buffered body and collects its response. A default-constructed handler
is empty: `operator bool` is false and calling it fails the returned task with `std::logic_error`.

Copies of a handler share one callable, and with it any state the callable holds. Servers copy their handler into
every connection; a started invocation keeps the callable alive even if every handler copy is destroyed. A server
finds streaming routes through the handler itself, so a router passed directly, or inside a handler, keeps its
streaming routes. A lambda that wraps another handler (for logging, say) is a buffered handler: requests and
responses through it are buffered, even when the wrapped handler streams.

### `body_reader`

```cpp
class body_reader
{
public:
    body_reader(const body_reader&) = delete;
    body_reader& operator=(const body_reader&) = delete;

    task<std::string> read();
    const header_map& trailers() const noexcept;
    void abandon();
    std::optional<std::size_t> buffered_limit() const noexcept;
};
```

The request body of a streaming handler, or the response body of a `request_stream`. Only the library constructs
one; the handler receives it by reference, and it is valid until the handler (or the receive callback) returns.
One `read()` may be pending at a time.

- `read()` returns the next owned, nonempty chunk, or an empty string at the end of the body. A peer failure or a
  body over a limit throws `http::protocol_error` (`message_size` for a limit); transport failures throw
  `std::system_error`.
- `trailers()` holds the trailer fields; it is complete once `read()` has returned the end of the body.
- `abandon()`: after cancelling and joining a `read()`, lets the server finish the response and discard the unread
  request body. HTTP/1 then closes the connection if input remains; other transports may ignore it.
- `buffered_limit()` is the server's limit for a handler that collects the whole body, or empty when none applies.

### `body_writer`

```cpp
class body_writer
{
public:
    body_writer(const body_writer&) = delete;
    body_writer& operator=(const body_writer&) = delete;

    task<void> inform(response head) const;
    task<void> start(response head, std::optional<std::size_t> length = {}) const;
    task<void> write(std::string_view bytes) const;
    task<tunnel> accept_tunnel(response head = {}) const;
    task<datagram_tunnel> accept_datagrams(response head = {}) const;
    task<tunnel> takeover() const;
    task<tunnel> accept_tunnel(response head, tunnel_ownership ownership) const;
    task<tunnel> takeover(tunnel_ownership ownership) const;
    task<void> finish(header_map trailers = {}) const;
};
```

The response of a streaming handler. Only the library constructs one; it is valid until the handler returns.
The server completes the message when the handler returns. A call the server cannot honour fails the returned
task with `std::logic_error`; in particular, a streaming handler called through `handler::operator()` cannot
`inform`, `accept_tunnel`, `accept_datagrams`, `takeover` or `finish`.

- `inform(head)` sends a bodyless 1xx head, such as 103 Early Hints, before the final response. Each exchange
  permits up to eight. Use `accept_tunnel` for 101.
- `start(head, length)` sends the final response head once. The head's `body` and `trailers` must be empty.
  `length` declares the body size; empty streams it (chunked on HTTP/1.1, close-delimited on HTTP/1.0).
- `write(bytes)` sends the next piece of the body; `bytes` must stay valid until the task completes.
- `accept_tunnel(head)` accepts a CONNECT with a 2xx response, or an HTTP/1 Upgrade with a 101 response, and
  returns the [`tunnel`](#tunnel). Call it before starting a response; on HTTP/1, finish reading any framed
  request body first.
- `accept_datagrams(head)` accepts an extended CONNECT or Upgrade that carries HTTP Datagrams, advertises the
  Capsule Protocol and returns a [`datagram_tunnel`](#datagram_tunnel).
- `takeover()` claims an HTTP/1 connection right after its request head; bytes the server already buffered become
  the tunnel's first input.
- `accept_tunnel(head, ownership)` and `takeover(ownership)` do the same with a chosen
  [`tunnel_ownership`](#tunnel_ownership). The one-argument forms are `borrowed`. An `owned` tunnel needs an
  HTTP/1 connection; on HTTP/2 and HTTP/3, whose tunnels are streams of a shared connection, and in a handler
  called directly, the task fails with `std::logic_error` and nothing is sent.
- `finish(trailers)` ends a streamed response with trailers after its last data. HTTP/1 sends trailers only on a
  chunked response that has a body.

Each endpoint supports one outstanding operation; the handler may alternate reads and writes. The
[routing page](router.md#reading-and-writing-a-body-incrementally) describes the framing and backpressure of each
protocol.

```cpp
#include <pace/http.hpp>
#include <pace/runtime.hpp>

#include <cctype>

// Echoes the request body in upper case, one chunk at a time.
pace::task<void> shout(pace::http::request, pace::http::body_reader& reader, pace::http::body_writer& writer)
{
    co_await writer.start({.status = 200, .content_type = "text/plain"});
    for (;;)
    {
        auto chunk = co_await reader.read();
        if (chunk.empty()) // The end of the body.
        {
            break;
        }
        for (auto& c : chunk)
        {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        co_await writer.write(chunk);
    }
}

int main()
{
    pace::http::handler handle = shout; // Pass it to any serve() function; here it is called directly.
    auto reply = pace::run(handle(pace::http::request{.method = "POST", .target = "/", .body = "hello"}));
    return reply.body == "HELLO" ? 0 : 1;
}
```

### `tunnel_ownership`

```cpp
enum class tunnel_ownership { borrowed, owned };
```

What a tunnel from `body_writer::accept_tunnel` or `takeover` holds.

- `borrowed`: the tunnel refers to the connection the server keeps. It is valid until the handler returns, so
  the handler awaits the whole tunnel session. HTTP/1, HTTP/2 and HTTP/3.
- `owned`: HTTP/1 only. The tunnel takes the transport (TCP or TLS) and the bytes the server had read past the
  request head. When the handler returns, the server's connection task ends without closing the transport, and
  the tunnel stays usable until the application closes or destroys it. From then on the connection is the
  application's alone: it no longer counts toward a listener's `max_connections`, a graceful stop does not drain
  it, cancelling the server does not close it, and the server's timeouts do not apply to it. Until the handler
  returns, the tunnel shares the fate of the handler, which a forced stop still cancels.

An owned tunnel stays on the context of the handler that took it, like every socket: run its session there, with
`tunnel.context().spawn(…)`, not in a `task_group` of another context (spawning into a group from another context
throws `std::logic_error`). A task spawned on the context is a root task: it runs until it ends or the context
stops, and stopping the context cancels it. `http::app::serve` runs handlers on the calling context, so its
tunnels outlive `app.stop()`; `http::app::run` runs them on worker contexts it creates, so they are cancelled
when `run` stops its workers at the end of a stop, and destroyed with them. A root task's exception other than
cancellation stops its context, so the session catches what it does not expect.

Destroying or closing a tunnel is abortive: over TLS, a tunnel dropped without `shutdown_write()` ends the
connection without a `close_notify` alert.

```cpp
#include <pace/http.hpp>
#include <pace/runtime.hpp>

#include <system_error>

// The session of a CONNECT, after its handler has returned.
pace::task<void> relay_later(pace::http::tunnel client)
{
    try
    {
        co_await pace::write(client, "hello\n");
        co_await client.shutdown_write();
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the client went away or the context stopped
    {
    }
}

// A streaming CONNECT handler that hands the client's connection to a task of its own and returns.
pace::task<void> open_session(
    pace::http::request incoming,
    pace::http::body_reader&,
    pace::http::body_writer& writer
)
{
    if (incoming.form != pace::http::target_form::authority)
    {
        co_await writer.start(pace::http::text("not a CONNECT\n", 400));
        co_return;
    }
    auto client = co_await writer.accept_tunnel({.status = 200}, pace::http::tunnel_ownership::owned);
    auto& context = client.context();
    context.spawn(relay_later(std::move(client)));
}

int main()
{
    pace::http::router routes;
    routes.add("CONNECT", "/", open_session); // Pass routes to http1::serve or an http::app.
    return 0;
}
```

### `request_stream`

```cpp
struct request_stream
{
    std::function<task<std::string>()> upload;
    streamed_response_handler receive;
    std::optional<std::size_t> content_length;
    std::function<header_map()> trailers{};
    response_head_handler informational{};
};
```

A request whose body is uploaded and whose response is read in pieces, passed to `request()` on an
[HTTP/1](../http1/client.md), [HTTP/2](../http2/README.md) or [HTTP/3](../http3/README.md) connection. The callbacks run on the connection's
context, and `upload` and `receive` can run concurrently.

| Member | Meaning |
|:--|:--|
| `upload` | Returns the next chunk of the request body; an empty chunk ends it |
| `receive` | Receives the final response head and reads its body |
| `content_length` | Declared length of the upload, sent as `Content-Length`; empty sends none. An upload shorter than it fails with `std::invalid_argument` |
| `trailers` | Called once after the upload ends to obtain the request trailers |
| `informational` | Receives informational heads in wire order, before `receive` |

### `tunnel`

```cpp
class tunnel
{
public:
    template <byte_stream Stream>
    static tunnel borrow(Stream& stream);
    template <byte_stream Stream>
    static tunnel own(Stream stream);

    tunnel(tunnel&& other) noexcept;
    tunnel& operator=(tunnel&& other) noexcept;

    io_context& context() const noexcept;
    task<std::size_t> read_some(std::span<std::byte> bytes);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    bool is_open() const noexcept;
    void close() noexcept;
};
```

A full-duplex byte stream that satisfies [`pace::byte_stream`](../net/README.md#byte_stream): an accepted or
opened CONNECT, an HTTP/1 Upgrade or a taken-over connection. One read and one write may be pending at once.

- A tunnel from a connection's `open_tunnel` or an `owned` `accept_tunnel` or `takeover` owns or shares what it
  needs. A `borrowed` one is valid until its handler returns. `tunnel::own(stream)` takes ownership of an idle
  byte stream, which must support a concurrent read and write.
- `tunnel::borrow(stream)` only refers to `stream`, which must outlive the tunnel.
- `shutdown_write()` ends the sending direction; the other direction stays readable.
- `close()` is abortive and idempotent: it closes the underlying stream without a graceful shutdown.
- Move a tunnel only while it is idle. A moved-from tunnel is closed: `is_open()` is false.

### `datagram_tunnel`

```cpp
class datagram_tunnel
{
public:
    explicit datagram_tunnel(tunnel stream);
    datagram_tunnel(datagram_tunnel&&) noexcept;
    datagram_tunnel& operator=(datagram_tunnel&&) noexcept;

    task<bool> send(std::span<const std::byte> bytes);
    task<std::optional<std::vector<std::byte>>> receive();
    std::size_t max_payload_size() const;
    bool uses_quic_datagrams() const;
    std::uint64_t dropped_incoming() const noexcept;
    io_context& context() const noexcept;
    void close() noexcept;
};
```

An extended CONNECT or Upgrade that carries [RFC 9297](https://www.rfc-editor.org/rfc/rfc9297) HTTP Datagrams,
over QUIC DATAGRAM frames or the Capsule Protocol. It comes from `body_writer::accept_datagrams()` or a
connection's `open_datagrams()`; the constructor runs the Capsule Protocol over an already negotiated byte tunnel.
One `receive()` and one `send()` may be pending at a time.

HTTP Datagrams are unreliable: like UDP, a datagram can be lost on the way, and PACE drops one locally rather
than queue it without bound.

- `send(bytes)` sends one datagram; `bytes` must stay valid until the task completes. It returns `false` when the
  datagram was dropped locally: the QUIC send queue was full or, over the Capsule Protocol, another send was still
  writing. `true` does not mean the peer received it. A payload over `max_payload_size()` throws
  `std::system_error` with `std::errc::message_size`, and a send after the tunnel has ended throws
  `std::system_error` with `std::errc::connection_aborted`.
- `receive()` returns the next datagram; an engaged empty vector is an empty datagram, and `std::nullopt` marks the
  end of the tunnel. Up to 16 received datagrams wait for `receive()`; later ones are dropped.
- `dropped_incoming()` counts the received datagrams dropped because 16 were already waiting.
- `max_payload_size()` is the largest payload `send()` accepts now; it can change with the QUIC path.
- `uses_quic_datagrams()` tells whether datagrams travel in QUIC DATAGRAM frames rather than capsules.

## Functions

### `text`, `html`, `json`

```cpp
inline response text(std::string body, unsigned status = 200);
inline response html(std::string body, unsigned status = 200);
inline response json(std::string body, unsigned status = 200);
```

Return a `response` that owns `body`, with the given status and a content type of `text/plain; charset=utf-8`,
`text/html; charset=utf-8` or `application/json`. They do not escape, serialize or validate anything: `json`
takes text that is already JSON. Every other field keeps its default and can be changed on the result.

### URLs, queries and cookies

`<pace/http/url.hpp>` is included by `<pace/http.hpp>`.

```cpp
std::string percent_encode(std::string_view text);
std::optional<std::string> percent_decode(std::string_view text);
std::optional<query_params> parse_query(std::string_view text, std::size_t max_fields = 1000);
std::optional<std::string_view> cookie(const header_map& headers, std::string_view name) noexcept;
std::string to_string(const set_cookie& value);
std::optional<url> url::parse(std::string_view text);
```

`percent_encode` preserves ASCII letters, digits and `-._~`. It encodes other bytes as `%HH`.
`percent_decode` leaves `+` intact and returns `std::nullopt` for a malformed escape.

`parse_query` accepts a query without `?` or an `application/x-www-form-urlencoded` body. It splits at
`&` and the first `=` before decoding, treating `+` as a space. It skips empty fields, accepts a name
without `=` as an empty value, and returns `std::nullopt` for malformed escapes or excess fields.
`query_params` owns the pairs in order, including duplicates. It supports iteration, `size()`, `empty()`
and unchecked indexing. `get(name)` borrows the first case-sensitive match or returns `std::nullopt`.

`cookie` looks across all `Cookie` fields for the first case-sensitive name. It borrows the value without
surrounding quotes or decoding. Missing or malformed matches return `std::nullopt`.
Use `headers.append("Set-Cookie", to_string(value))` for each `set_cookie`. Supply a token `name`,
a `value` of visible ASCII excluding double quotes, comma, semicolon and backslash, an optional `path`
in the same alphabet beginning with `/`, and an optional host `domain`. Empty path and domain are omitted.
`max_age` is optional in seconds, with negative ages clamped to zero. Flags `secure` and `http_only`
default to false. Optional `same_site` takes `cookie_same_site::strict`, `lax` or `none`. Invalid fields
and `none` without `secure` throw `std::invalid_argument`.

`url::parse` accepts absolute HTTP, HTTPS, WS and WSS URLs without userinfo or DNS resolution.
It owns the lowercase `scheme`, original `authority`, unbracketed `host`, effective `port` (default 80 or
443), and raw `target` including any query and a leading `/`. HTTP fragments are omitted. WebSocket fragments
and invalid URLs return `std::nullopt`. The HTTP client still accepts only HTTP and HTTPS.

### `basic_credentials`, `parse_basic_authorization`, `basic_authorization`

```cpp
struct basic_credentials
{
    std::string username{};
    std::string password{};

    [[nodiscard]] bool matches(std::string_view expected_username, std::string_view expected_password) const noexcept;
};

[[nodiscard]] std::optional<basic_credentials> parse_basic_authorization(std::string_view value);
[[nodiscard]] std::string basic_authorization(std::string_view username, std::string_view password);
```

HTTP Basic authentication (RFC 7617), for `Authorization` and `Proxy-Authorization` fields alike.

`parse_basic_authorization(value)` reads a field value: the scheme name `Basic` in any case, one or more spaces,
and the base64 of `username:password` in the standard alphabet, padded or not. It splits at the first colon, so a
password may contain colons. It returns empty for another scheme and for a malformed value: no colon, invalid
base64 (see [`base64::decode`](../runtime/README.md#base64encode-base64decode)), more than one token or
parameters, or a control character in the decoded text. Spaces and tabs around the value are ignored. It never
throws for bad input.

`matches(expected_username, expected_password)` checks parsed credentials against an account. It compares both
fields every time, in time that depends only on their lengths and not on their contents, so a client cannot
learn a password one byte at a time from response times; `==` stops at the first difference. `Basic Og==`, the
encoding of `:`, parses to an empty user name and password and so matches an empty account: never check against
an account that is not configured.

`basic_authorization(username, password)` builds such a value, `Basic ` and the base64 of `username:password`.
The bytes are sent as given; RFC 7617 recommends UTF-8. A user name containing `:`, or a control character in
either part, throws `std::invalid_argument`, since the receiver could not recover them.

```cpp
#include <pace/http.hpp>
#include <pace/http1.hpp>

// Admission that answers 407 unless the client sent the proxy's account.
pace::http1::admission require_account(const pace::http1::request_head& head)
{
    const auto login = pace::http::parse_basic_authorization(head.header("Proxy-Authorization"));
    if (login && login->matches("user", "secret"))
    {
        return pace::http1::admission::accept();
    }
    pace::http::response challenge{.status = 407, .body = {}, .content_type = {}};
    challenge.headers.push_back({"Proxy-Authenticate", "Basic realm=\"proxy\""});
    return pace::http1::admission::reject(std::move(challenge));
}

int main()
{
    pace::http1::server_options options;
    options.admit = require_account;
    return pace::http::basic_authorization("user", "secret") == "Basic dXNlcjpzZWNyZXQ=" ? 0 : 1;
}
```

[`http1::serve_proxy`](../http1/forward-proxy.md) checks `Proxy-Authorization` this way for a whole forward proxy.

The routing functions `make_handler` and `router` are on the [routing page](router.md).

## Errors

The message types and helpers on this page throw nothing beyond `std::bad_alloc`, except `basic_authorization`
as described above. The other failures:

| Situation | Exception |
|:--|:--|
| Malformed, truncated or refused peer message, or one over a limit | `http::protocol_error` (`request_refused` for an unprocessed request); code `protocol_error` or `message_size` |
| Transport failure, cancellation | `std::system_error` |
| Calling an empty `handler` | `std::logic_error`, from the returned task |
| A `body_writer` call the server cannot honour, such as an `owned` tunnel on HTTP/2 or HTTP/3 | `std::logic_error`, from the returned task |
| A server response with an invalid `content_type` or a framing field in `headers` | `std::invalid_argument` inside the server, which answers 500 |
| `datagram_tunnel::send` over `max_payload_size()` | `std::system_error` with `std::errc::message_size` |
| `datagram_tunnel::send` after the tunnel ended | `std::system_error` with `std::errc::connection_aborted` |

What each server does with an exception thrown by a handler is on its protocol page; every server answers 500 if
no response head has been sent yet.

## Threads and concurrency

`request` and `response` are plain values with no thread affinity. A server copies its `handler` into every
connection, and the copies can run at the same time on different worker threads. They share one callable, so
state that the callable holds or captures must be synchronized by the application.

`body_reader`, `body_writer`, `tunnel` and `datagram_tunnel` belong to the context of the connection they come
from. Use them from that context only.

## Lifetime and ownership

Every message member owns its data. Views returned by `header()` borrow from the message. A handler receives its
request by value and owns it for the whole coroutine; it may move from it freely. `request::connection` shares
the connection's metadata and stays valid as long as the request holds it.

A `body_reader` and a `body_writer` are valid until the handler that received them returns; do not keep them
beyond it. A `tunnel` from `borrow()` must not outlive its stream, and one from a `borrowed` `accept_tunnel` or
`takeover` must not outlive its handler; any other tunnel owns or shares what it needs.
A connection's `open_tunnel()` requires the connection to stay open until the tunnel closes.

## Limits and defaults

| Item | Default |
|:--|:--|
| `response::status` | 200 |
| `response::content_type` | `text/plain; charset=utf-8` |
| `response::version` | empty (not received) |
| `request::keep_alive` | `true` |
| `request::form` | `target_form::origin` |
| `request::chunked`, `request::early_data`, `response::chunked`, `response::close` | `false` |
| Informational heads per exchange (`body_writer::inform`) | 8 |
| Received datagrams waiting for `datagram_tunnel::receive()` | 16 |

Size limits on received messages belong to each protocol: `http1::limits` for HTTP/1, `http2::limits` and
`http3::limits`.

## See also

- [Routing](router.md) and [URL clients](clients.md)
- [HTTP/1](../http1/README.md), [HTTP/2](../http2/README.md), [HTTP/3](../http3/README.md)
- [Gateway services](../gateway/README.md)
- Tutorial: [HTTP client](../../tutorial/02-http-client.md), [HTTP server](../../tutorial/03-http-server.md)
- [HTTP recipes](../../guides/http-recipes.md), [CONNECT-UDP](../../guides/connect-udp.md)
