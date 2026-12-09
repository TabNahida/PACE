# HTTP/1

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

HTTP/1.0 and HTTP/1.1 over TCP and TLS: a server, a persistent client, one-shot and URL clients, a forward-proxy
server and the small `http1::app`. Content-Length and chunked framing, trailers, keep-alive and strict framing validation are built in.

| Header | Package config |
|:--|:--|
| `<pace/http1.hpp>` (content in `<pace/http1/protocol.hpp>`, `<pace/http1/forward_proxy.hpp>` and `<pace/http1/app.hpp>`) | `http1` (on by default) |

The named module is `pace.http1`. The names are in namespace `pace::http1`, like `pace::http2` and
`pace::http3`; the protocol-independent [messages and router](../http/README.md) that the module uses stay in
`pace::http`. The HTTPS overloads exist when the build also has `tls = true` (`PACE_HAS_TLS`); host names in URLs
need `dns = true`. The library `pace_http1` also contains the [gateway services](../gateway/README.md), which
`<pace/gateway.hpp>` declares; `<pace/http1.hpp>` does not include them.

| Page | Contents |
|:--|:--|
| This page | How HTTP/1 writes and reads messages, `limits`, framing rules and errors shared by server and client |
| [Server](server.md) | `serve`, `serve_connection`, `server_options`, admission, streaming responses, timeouts |
| [Forward proxy](forward-proxy.md) | `serve_proxy`: an HTTP forward-proxy server (CONNECT and absolute-form requests, Basic proxy authentication) that hands each session to the application |
| [Client](client.md) | `connection`, `secure_connection`, `client_options`, one-shot calls, URL calls, HTTPS overloads |
| [Application](app.md) | `http1::app`: an HTTP/1-only server with routes, mounts and proxies in a few lines; [`http::app`](../http/app.md) adds HTTP/2, HTTP/3, TLS listeners and sites |

The clients and buffered handlers exchange complete messages. Streamed bodies, informational responses sent by
the server, `CONNECT` tunnels and `Upgrade` are available only to [streaming handlers](server.md#streaming-a-response)
on the server. The server answers `Expect: 100-continue`; the clients do not send it, and neither side implements
content-coding (compression).
[WebSocket](../websocket/README.md), [HTTP/2](../http2/README.md) and [HTTP/3](../http3/README.md) have their own
modules; apart from the HTTPS URL calls, which may answer over HTTP/2 (see the [client page](client.md)), this
module neither negotiates nor upgrades to them.

## Synopsis

```cpp
#include <pace/http1.hpp>

#include <stdexcept>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::text("Hello from " + request.target + "\n");
}

pace::task<void> check(pace::io_context& io, pace::tcp::endpoint endpoint)
{
    auto reply = co_await pace::http1::async_get(io, endpoint, "/PACE");
    io.stop();
    if (reply.body != "Hello from /PACE\n")
    {
        throw std::runtime_error("unexpected reply");
    }
}

int main()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    io.spawn(pace::http1::serve(listener, hello));
    io.spawn(check(io, listener.local_endpoint()));
    io.run();
}
```

## Types

### `limits`

```cpp
struct limits
{
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    std::size_t max_requests_per_connection = 1000;
    std::size_t max_header_fields = 100;
    std::size_t max_trailer_bytes = std::size_t{8} * 1024;
    std::size_t max_trailer_fields = 32;
    std::size_t max_chunk_line_bytes = 1024;
    std::size_t max_chunks = 65536;
    std::size_t max_informational_responses = 8;
    std::optional<std::size_t> max_streamed_body_bytes{};
};
```

Bounds on what a server or client receives. They do not limit messages the application builds itself, the total
memory, the number of connections or how long a connection lives (see the server's
[deadlines](server.md) for that).

| Member | Bounds | Role |
|:--|:--|:--|
| `max_header_bytes` | Start line and header fields, including the final empty line | Both |
| `max_body_bytes` | The de-framed buffered body, including Content-Length, chunked and EOF framing | Both |
| `max_streamed_body_bytes` | Optional total bytes per direction on a streaming route, unset by default | Server |
| `max_requests_per_connection` | Requests served on one connection; the last permitted response closes it | Server |
| `max_header_fields` | Number of header fields | Both |
| `max_trailer_bytes` | Trailer field lines and the final empty line | Both |
| `max_trailer_fields` | Number of trailer fields | Both |
| `max_chunk_line_bytes` | One chunk-size line, including extensions and CRLF | Both |
| `max_chunks` | Number of chunks, including the terminating zero-size chunk | Both |
| `max_informational_responses` | Maximum 1xx responses before the final response | Client |

A Content-Length larger than `max_body_bytes` is rejected before anything is allocated or read. Zero is not
"unlimited": a zero limit allows none of that resource, so `max_body_bytes = 0` allows only empty bodies and
`max_requests_per_connection = 0` closes every connection without serving it.

### How HTTP/1 uses `request` and `response`

The message types are described on the [HTTP page](../http/README.md#types). HTTP/1 applies these rules to them.

**Received messages.** `method` and `target` keep their wire spelling. `version` is `HTTP/1.0` or `HTTP/1.1`.
`body` holds the de-framed payload; chunk boundaries and chunk extensions are not kept. Trailers are stored in
`trailers` and never merged into `headers`. Duplicate fields stay separate. On a received response,
`content_type` is the first `Content-Type` value (or empty) and `headers` holds no `Content-Type` field, `chunked`
tells whether it arrived chunked, `version` is the server's version and `close` tells whether the connection ends
after it. A received response may contain managed fields such as `Content-Length`; remove them before sending that
value on as a server response.

**Written messages.** Field names must be HTTP tokens and values must not contain CR, LF, NUL or other control
characters except tab. `Content-Length`, `Transfer-Encoding`, `Connection` and `Trailer` are generated by PACE and
must not appear in `headers`. A response's `Content-Type` comes from `response::content_type`; a `Content-Type`
field in a server response's `headers` replaces it (the first one, if there are several), so exactly one is sent,
and none when the value is empty or the status is 204. A server adds a `Date` field to every final response
unless `headers` already has one (only the first is sent); a 101 or CONNECT 2xx head is sent as given. A request must not carry `Expect` or
`Upgrade`, and `CONNECT` is not
sent: this API cannot carry out those handshakes. An HTTP/1.1 request needs exactly one valid `Host` field; the
one-shot and URL clients add it.

- A request's `keep_alive` produces `Connection: keep-alive` or `Connection: close`. A response's `close` ends the
  connection after it.
- With `chunked = false` the body is sent with a Content-Length. With `chunked = true` it is sent as one data chunk
  (none for an empty body), the terminating chunk and the `trailers`. Chunking changes the framing only; the body
  is still a complete buffer.
- Trailers require `chunked = true`. PACE validates them and writes a `Trailer` field naming them. Fields that
  affect framing, routing, connection control, authentication, cookies or content handling are refused as
  trailers; ordinary fields such as `X-Checksum` are fine. A receiver also refuses forbidden trailers, and any
  field that `Connection` names, even when they were not declared.
- An HTTP/1.0 request gets a Content-Length response even when the handler asked for `chunked`; a response with
  trailers to an HTTP/1.0 request is invalid.
- The server always writes an `HTTP/1.1` status line with a standard reason phrase for common codes and
  `Response` otherwise.

**HEAD and bodyless statuses.** A reply to `HEAD` carries the framing fields the body would have had (the body's
Content-Length, or `representation_length` when set) and no body, chunks or trailers. 204 and 304 have no body or Transfer-Encoding. A 304 can carry the selected representation length in Content-Length; 205 has `Content-Length: 0` and no body. The client does not read a body
for `HEAD`, 204 or 304, and a large announced length on them does not count against `max_body_bytes`. It rejects
a 204 that has Content-Length or Transfer-Encoding and a 205 whose body is not empty.

**Informational responses.** A persistent client can pass a `response_head_handler` to
`request(outgoing, callback)`. The callback runs for each 1xx head before the final response, up to
`max_informational_responses`. Streaming handlers can call `body_writer::inform()` to send up to eight
informational heads. The Upgrade path handles 101.

**Expect.** For an HTTP/1.1 request with `Expect: 100-continue` the server sends `100 Continue` when it starts
to read a body that has not arrived yet: before a buffered handler runs, or at a streaming handler's first
`body_reader` read. A request rejected by `admit`, or answered by a streaming handler that never reads the body,
gets its final response with no `100 Continue`, and the connection then closes. The field stays in
`request.headers`. An HTTP/1.0 request's `100-continue` is ignored, and any other expectation is answered 417.

**Upgrade.** A request with an `Upgrade` field that reaches a buffered handler is answered over HTTP/1.1 as if
the field were absent ([RFC 9110 section 7.8](https://www.rfc-editor.org/rfc/rfc9110#section-7.8)):
`curl --http2` against a cleartext server gets its response over HTTP/1.1. The upgrade to HTTP/2 (`Upgrade: h2c`)
is not offered. Only a streaming handler can switch protocols, with a 101 head;
[`websocket::accept_handler`](../websocket/README.md#extended-connect) on a `GET` route is one that switches to
WebSocket. A response that carries an `Upgrade` field without switching (a 426, say) names `upgrade` in
`Connection` too ([RFC 9110 section 7.8](https://www.rfc-editor.org/rfc/rfc9110#section-7.8)). Every response to a
request that
carried `Upgrade` and did not switch protocols is sent with `Connection: close`, from buffered and streaming
handlers alike, so that a front proxy which starts to tunnel on any Upgrade request has no HTTP server left
behind it.

## Functions

The functions of this module are documented on its pages: [`serve`, `serve_connection`](server.md); [`serve_proxy`](forward-proxy.md);
[`async_get`, `async_fetch`, `async_post`, `get`, `post`, `fetch`](client.md); [`app`](app.md).

## Errors

Both sides validate framing strictly. A server answers bad input with the status below and closes the connection;
a client throws `http::protocol_error` and closes the connection. A streaming handler that reads a bad or
over-limit request body through `body_reader::read()` gets the same exception.

`http::protocol_error` derives from `std::system_error`. Its code compares equal to `std::errc::message_size` when
the peer exceeded a size or count limit (the 413 and 431 rows below) and to `std::errc::protocol_error` otherwise.
Catch it before `std::system_error`, which also covers transport errors.

| Input | Server reply |
|:--|:--|
| Malformed request line, header or chunk syntax; invalid chunk size or trailer | 400 |
| Duplicate Content-Length (even identical), invalid Content-Length | 400 |
| Both Transfer-Encoding and Content-Length; duplicate Transfer-Encoding fields | 400 |
| `Connection` naming `Host`, a framing field or `Trailer` | 400 |
| HTTP/1.1 request without `Host`; any request with two `Host` lines or an empty or invalid `Host` (not `uri-host[:port]`, or containing a comma) | 400 |
| HTTP/1.0 request with Transfer-Encoding | 400 |
| Incomplete message at end of input | 400 when a reply is still possible |
| A transfer coding other than a single `chunked` | 501 |
| `CONNECT` request for a buffered handler | 501 |
| `Expect` field other than `100-continue` | 417 |
| Body or chunk count over the limit | 413 |
| Header, trailer or chunk-line bytes or field count over the limit | 431 |
| Version other than `HTTP/1.0` or `HTTP/1.1` | 505 |

Chunk extensions are checked (token or quoted-string values) and then ignored. `Host` is checked only for
syntax (RFC 9112 section 3.2; an HTTP/1.0 request may omit it); virtual hosting, authentication and origin policy are the application's. Other errors (invalid
application input, transport errors, cancellation) are listed on the [server](server.md#errors) and
[client](client.md#errors) pages.

## Threads and concurrency

Every object of this module is bound to the context that runs it, and every operation runs on that context's
thread. A server runs the requests of one connection one after another; different connections run concurrently,
on different threads when the server runs on several workers, and share the handler's state. A client allows one
exchange at a time. Details are on the [server](server.md#threads-and-concurrency) and
[client](client.md#threads-and-concurrency) pages.

## Lifetime and ownership

Messages are owned values. A server owns each accepted connection and its copy of the handler; a client owns its
transport. Listeners, contexts and TLS configurations are borrowed and must outlive the tasks that use them. The
exact rules are on each page.

Header value and line delimiter scans use NEON on supported arm64 builds and SSE4.2 when the x86-64
build targets it. Other builds use the scalar scanner. The parser reads the head from the receive buffer and
stores the parsed fields in the message. All paths apply the same HTTP/1 field grammar and limits.

## Limits and defaults

| `limits` member | Default |
|:--|:--|
| `max_header_bytes` | 16 KiB |
| `max_body_bytes` | 1 MiB |
| `max_requests_per_connection` | 1000 |
| `max_header_fields` | 100 |
| `max_trailer_bytes` | 8 KiB |
| `max_trailer_fields` | 32 |
| `max_chunk_line_bytes` | 1024 bytes |
| `max_chunks` | 65536 |
| `max_informational_responses` | 8 |
| Server status range | 200–599 |

Server and client options have their own defaults, listed on the [server](server.md#limits-and-defaults) and
[client](client.md#limits-and-defaults) pages.

## See also

- [HTTP messages](../http/README.md), [routing](../http/router.md), [URL clients across protocols](../http/clients.md)
- [Forward-proxy server](forward-proxy.md), [gateway services](../gateway/README.md)
- [TLS](../tls/README.md), [TCP](../net/tcp.md)
- Tutorial: [HTTP client](../../tutorial/02-http-client.md), [HTTP server](../../tutorial/03-http-server.md);
  guide: [HTTP recipes](../../guides/http-recipes.md)
- [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112.html), HTTP/1.1 message syntax
