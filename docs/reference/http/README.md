# HTTP messages and handlers

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

The protocol-independent part of HTTP: the request and response types, the handler type and the router that
HTTP/1, HTTP/2 and HTTP/3 all use, so one handler serves every protocol version.

| Header | Package config |
|:--|:--|
| `<pace/http.hpp>` | always included |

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
| This page | `header_field`, `request`, `response`, `text`/`html`/`json`, `protocol_error`, `handler` |
| [Routing](router.md) | `make_handler`, `router`: handler adapters and exact routing |
| [URL clients](clients.md) | The unified client: `client`, `pool_options` and the URL calls `http::get`/`post`/`fetch` and `async_get`/`async_post`/`async_fetch` (`<pace/http_client.hpp>`) |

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

Headers and trailers preserve insertion order and store the first field inline. Append fields with
`push_back({name, value})`. Use `find(name)` for a case-insensitive pointer to the first field, or `end()` on
a miss. Common names such as `header_names::set_cookie` are available as constants. Iterate the map to read
every occurrence of a repeated field.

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

    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
    std::string connect_protocol{};
};
```

| Member | Meaning |
|:--|:--|
| `method` | Method token as sent, case-sensitive (`GET`, `POST`, …) |
| `target` | Request target in origin form, path plus optional query (`/a/b?x=1`). Never URL-decoded |
| `version` | `HTTP/1.0` or `HTTP/1.1` on HTTP/1, `HTTP/2` or `HTTP/3` on received HTTP/2 and HTTP/3 requests. An HTTP/1 client treats an empty version as `HTTP/1.1` |
| `headers` | Header fields other than the ones the protocol manages. On a received HTTP/2 or HTTP/3 request the `:authority` pseudo-header appears as a `host` field |
| `body` | The complete body, already de-framed (no chunk boundaries); may hold binary bytes |
| `keep_alive` | HTTP/1 only: whether the connection stays open after this exchange |
| `trailers` | Trailer fields, kept separate from `headers` |
| `chunked` | HTTP/1 only: the body was, or is to be, sent with chunked transfer coding |
| `connect_protocol` | Protocol token for HTTP/2 extended CONNECT. Ordinary requests leave it empty. |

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
    std::string version = "HTTP/1.1";
    header_map trailers{};
    bool chunked = false;
    std::optional<std::uint64_t> representation_length{};

    [[nodiscard]] std::string_view header(std::string_view name) const noexcept;
};
```

| Member | Meaning |
|:--|:--|
| `status` | Status code. A server response must be in `[200, 599]` |
| `body` | The complete body |
| `content_type` | Sent as the `Content-Type` field; an empty string sends none. On a received response it holds the peer's `Content-Type` value, or is empty. Set the content type here, never through `headers` |
| `headers` | Other header fields. Framing fields (`Content-Length`, `Transfer-Encoding`, `Connection`, `Trailer`) are generated by the protocol and must not be added |
| `close` | HTTP/1 only. On a server response, `true` closes the connection after it. On a received response, `true` means the connection cannot be reused |
| `version` | On a received response, the peer's version (`HTTP/1.0`, `HTTP/1.1`, `HTTP/2`, `HTTP/3`). Ignored on a server response: the HTTP/1 server always writes an `HTTP/1.1` status line |
| `trailers` | Trailer fields. HTTP/1 sends them only with `chunked = true` |
| `chunked` | HTTP/1 only: send the body with chunked transfer coding; on a received response, whether it arrived chunked |
| `representation_length` | HTTP/1 only, for a reply to `HEAD`: the `Content-Length` to announce when `body` is empty. Used by the reverse proxy; ignored for responses that carry a body |

`header(name)` behaves as on `request`.

Fields marked "HTTP/1 only" are ignored by HTTP/2 and HTTP/3, which have no connection-level framing per message.
The rules each protocol applies when it writes and reads these fields are on its own page.

### `protocol_error`

```cpp
class protocol_error : public std::runtime_error
{
public:
    explicit protocol_error(const std::string& message);
};
```

Thrown by a client when the peer's response is malformed, truncated or larger than the configured limits. The
connection is closed when it is thrown. Transport failures, including cancellation, are `std::system_error`
instead.

### `handler`

```cpp
using handler = std::function<task<response>(request)>;
```

The server-side handler of HTTP/1, HTTP/2 and HTTP/3. It receives the complete request by value and returns a
task that produces the complete response. Write one directly as a coroutine taking `request`, or let
[`make_handler` or `router`](router.md) adapt a lambda that returns `response` or `task<response>`. The HTTP/1
server also accepts a `server_handler` that can stream its response; see [HTTP/1 server](../http1/server.md).

The shared router also accepts a streaming handler that receives a request head, a `body_reader` and a `body_writer`. [Streaming routes](router.md)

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

The routing functions `make_handler` and `router` are on the [routing page](router.md).

## Errors

The types and helpers on this page throw nothing beyond `std::bad_alloc`. `protocol_error` is the exception the
clients use for a malformed peer response. What each server does with an exception thrown by a handler is on its
protocol page; the HTTP/1 server answers with a 500 and closes the connection.

## Threads and concurrency

`request` and `response` are plain values with no thread affinity. A server copies its `handler` into every
connection, and the copies can run at the same time on different worker threads, so state that the handler's
captures share must be synchronized by the application.

## Lifetime and ownership

Every message member owns its data. Views returned by `header()` borrow from the message. A handler receives its
request by value and owns it for the whole coroutine; it may move from it freely.

## Limits and defaults

| Item | Default |
|:--|:--|
| `response::status` | 200 |
| `response::content_type` | `text/plain; charset=utf-8` |
| `response::version` | `HTTP/1.1` |
| `request::keep_alive` | `true` |
| `request::chunked`, `response::chunked`, `response::close` | `false` |

Size limits on received messages belong to each protocol: `http1::limits` for HTTP/1, `http2::limits` and
`http3::limits`.

## See also

- [Routing](router.md) and [URL clients](clients.md)
- [HTTP/1](../http1/README.md), [HTTP/2](../http2/README.md), [HTTP/3](../http3/README.md)
- [Gateway services](../gateway/README.md)
- Tutorial: [HTTP client](../../tutorial/02-http-client.md), [HTTP server](../../tutorial/03-http-server.md)
- [HTTP recipes](../../guides/http-recipes.md)
