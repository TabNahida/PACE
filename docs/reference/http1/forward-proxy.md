# HTTP/1 forward-proxy server

[简体中文](forward-proxy.zh.md) · [HTTP/1](README.md)

## Overview

`serve_proxy` is the inbound half of an HTTP forward proxy: it reads the client's requests with the
[HTTP/1 server](server.md), authenticates them, and hands each session to the application as a
`proxy_request` instead of connecting anywhere. The application's router picks the outbound (a direct
connection, a [proxy chain](../proxy/README.md), a tunnel, a block page) from the destination, the user and the
request, and relays the session's bytes. It covers both kinds of proxy request:

- **CONNECT** `host:port`: the destination as sent and, after the 2xx answer, the client connection as a byte
  stream. The proxy sends 200 before calling the handler, or leaves the answer to the handler, which can then
  report 502 or 504 when its outbound fails.
- **Forward** (`GET http://host[:port]/path HTTP/1.1`): the destination from the absolute-form target, the request
  head rewritten for the origin (origin form, Host first, hop-by-hop fields removed, `Connection: close`), and a
  stream that carries exactly that one request to the origin and its answer back, with `Connection: close`
  toward the client. Any outbound works, since the session is plain bytes.

The session's connection is owned ([`http::tunnel_ownership::owned`](../http/README.md#tunnel_ownership)): it
outlives the handler, so a router can start the relay in a task of its own and return.

| Header | Package config |
|:--|:--|
| `<pace/http1/forward_proxy.hpp>`, included by `<pace/http1.hpp>` | `http1` (on by default); `tls = true` for the `tls::stream` overload |

Only HTTP/1 is served: browsers and command-line tools speak HTTP/1.1 to a proxy. Each connection hands over at
most one session; requests the proxy answers itself (400, 407) keep the connection when they had no body, so a
client can retry with credentials on it. A forward session carries one request: the stream of `into_stream()`
never passes a later request of the client to the origin, and it marks the origin's answer `Connection: close`
whatever the origin said, so a keep-alive client cannot take a later reply of that origin for another host's.

## Synopsis

```cpp
#include <pace/http1.hpp>
#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <exception>
#include <utility>

// Relays one session: the client's bytes (the forwarded head first) to the origin, and the answer back.
pace::task<void> relay_session(pace::any_stream client, pace::tcp::stream upstream)
{
    try
    {
        (void)co_await pace::relay(client, upstream);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed session ends only itself
    {
    }
}

// The application's router. Here every session goes out directly.
pace::task<void> route(pace::http1::proxy_request session)
{
    auto upstream = co_await pace::tcp::connect(pace::as_result, session.target.host, session.target.port);
    if (!upstream)
    {
        // Deferred CONNECT answers and forward requests can both be answered by the proxy itself.
        auto failed = pace::http::text("upstream unreachable\n", 502);
        co_await session.answer(std::move(failed));
        co_return;
    }
    if (session.type == pace::http1::proxy_request::kind::connect)
    {
        co_await session.answer({.status = 200});
    }
    // The session owns its connection: relay it in a task of its own and return.
    auto& io = session.context();
    io.spawn(relay_session(session.into_stream(), std::move(upstream).value()));
}

pace::task<void> serve_client(pace::tcp::stream client, const pace::http1::proxy_server_options& options)
{
    try
    {
        co_await pace::http1::serve_proxy(std::move(client), route, options);
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): a failed connection ends only itself
    {
    }
}

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 3128});
            pace::http1::proxy_server_options options;
            options.defer_connect_answer = true;
            options.verify = [](const pace::http1::proxy_login& login)
            { return login.credentials.matches("user", "secret"); };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    for (;;)
                    {
                        (void)group.spawn(serve_client(co_await listener.accept(), options));
                    }
                }
            );
        }
    );
}
```

## Types

### `proxy_server_options`

| Member | Meaning |
|:--|:--|
| `server` | [`server_options`](server.md#server_options) of the request heads: `bounds` (`max_header_bytes`, `max_header_fields`, …), `header_timeout`, `request_timeout`, `send_timeout`, and `admit`, which runs before the proxy's own checks. They end when a session is handed over |
| `verify` | `proxy_account_check`. When set, every request needs a Basic `Proxy-Authorization` field it accepts; any other request gets 407 with `Proxy-Authenticate: Basic realm="<realm>"`. Empty: no authentication |
| `realm` | The realm of the 407 challenge, `"proxy"` by default: printable ASCII without `"` or `\` |
| `defer_connect_answer` | CONNECT only. `false` (default): 200 is sent before the handler runs. `true`: nothing is sent; the handler answers with `proxy_request::answer` |
| `forward_origin_form` | Forward origin-form and asterisk-form requests (`GET /path` with Host, `OPTIONS *`) to the authority of their Host field. `false` (default): answer them 400, since they are not proxy requests |
| `forward_https` | Forward absolute-form `https://` requests, whose target port defaults to 443; the application must then reach the origin over TLS itself. `false` (default): answer them 400 |

Invalid options (an invalid realm, an empty handler, invalid `server` timeouts) throw `std::invalid_argument` from
the task, before anything is read.

### `proxy_account_check` and `proxy_login`

`proxy_account_check` holds any callable that, given a `const proxy_login&`, returns `bool` or
`pace::task<bool>`: a table lookup can answer at once, a database check can be a coroutine. True accepts the
credentials, and the user name becomes `proxy_request::user`. Copies share the callable; an empty check converts
to `false`. Only a well-formed Basic field reaches the check (parsed with
[`http::parse_basic_authorization`](../http/README.md#basic_credentials-parse_basic_authorization-basic_authorization)); a missing, malformed or non-Basic
field gets 407 at once. Compare passwords with `login.credentials.matches(user, password)`, which runs in
constant time. The check runs after the head is read and is not bounded by `request_timeout`.

| `proxy_login` member | Meaning |
|:--|:--|
| `credentials` | `http::basic_credentials`: user name and password |
| `connection` | `std::shared_ptr<const http::connection_info>`: the client's peer and local addresses and a trusted PROXY header |

### `proxy_request`

| Member | Meaning |
|:--|:--|
| `type` | `proxy_request::kind::connect` or `proxy_request::kind::forward` |
| `target` | `proxy_target`: the destination as the client sent it, `host` (a name, or an IP literal; IPv6 without brackets) and `port`. A forward request's port defaults from the scheme (80, or 443 for `https://`), an origin-form request's from the connection (80, or 443 over TLS). It has the fields of `proxy::address`: `proxy::address{target.host, target.port}` |
| `user` | The user name the account check accepted; empty without `verify` |
| `forwarded_head` | Forward only: the head for the origin; empty for CONNECT. See below |
| `head` | `http::request`: the head as received, without body: `method`, `version`, the header fields (`Proxy-Authorization` included; drop it before logging), `form`, `target_scheme`, `target_authority`, and `connection` with the client's addresses. Informational: the session took its framing (method, version, `Content-Length`, chunked coding, upgrade) from the request when the proxy took the connection over, so editing `head` changes nothing |

`proxy_request` is move-only and owns the client connection, on the context that ran `serve_proxy`. The
connection itself is private: `answer()` and `into_stream()` are the only ways to use it, so a forward session
cannot be relayed unframed by mistake.

`forwarded_head` is `METHOD origin-form-target VERSION`, then `Host` (the target's authority as received), then
the other fields in the order received, without the hop-by-hop ones: `Connection` and every field it names,
`Keep-Alive`, `Proxy-Connection`, `Proxy-Authorization`, `Proxy-Authenticate`, `TE`, and `Upgrade` unless
`Connection` names `upgrade`. `Content-Length`, `Transfer-Encoding`, `Trailer` and `Expect` stay, because the body
follows exactly as the client framed it. The head ends with `Connection: close`, or with
`Connection: Upgrade` for an upgrade (WebSocket over the proxy), after which both directions carry the upgraded
protocol. The version is the client's, so an HTTP/1.0 client gets an answer it can read. The application may edit
`forwarded_head` before `into_stream()`, for example to add `Via` or `X-Forwarded-For`, keeping the request line
and the framing fields; PACE adds neither and leaves `Max-Forwards` as received.

| Member function | Meaning |
|:--|:--|
| `bool answered() const noexcept` | Whether the client has its answer from the proxy: a CONNECT's 2xx, or any `answer()` |
| `bool is_open() const noexcept` | Whether the session still holds an open connection: false after `into_stream()`, or once `answer()` ended the session |
| `io_context& context() const noexcept` | The context of the connection, which ran `serve_proxy`: run the session there |
| `task<void> answer(http::response reply)` | The proxy's own answer. On a CONNECT, a 2xx (no body) opens the tunnel. Any other final status, and every status on a forward request (a 502, a block page), is a complete response with `Content-Length` (none for 204 and 304) and `Connection: close`, without its body for a HEAD request. The connection is then half-closed, drained for up to 100 ms and 64 KiB so that closing does not reset it before the client has read the answer, and closed. `reply.content_type` is sent unless `reply.headers` has a Content-Type or the status has no body |
| `any_stream into_stream(http1::limits bounds = {})` | The session as one byte stream to relay to the outbound; see below. Takes the connection and `forwarded_head` |

`answer()` throws `std::logic_error` when `answered()` or the connection was taken or closed,
and `std::invalid_argument` for a status outside 200 to 599, chunked coding or trailers, a body on a 2xx CONNECT,
204 or 304 answer, a framing field (`Content-Length`, `Transfer-Encoding`, `Connection`, `Trailer`) or an
invalid field. `into_stream()` throws `std::logic_error` for a deferred CONNECT not yet answered and for a
connection taken or closed.

A CONNECT's stream is the tunnel itself, and keeps Linux splicing in `pace::relay`. A forward session's stream
holds the session to one exchange:

- Reads (client to origin) deliver `forwarded_head`, then exactly the request body, by its `Content-Length` or its
  chunked framing, and then end of stream once the client closes. Chunked framing is checked as it passes:
  chunk-size lines (hex digits, then only `;`-separated extensions of tokens and quoted strings, within
  `bounds.max_chunk_line_bytes`), CRLFs, and trailer fields with the server's field syntax (no obs-fold, within
  `max_trailer_bytes` and `max_trailer_fields`). What the client sends after its
  request, such as a pipelined request with its cookies and `Proxy-Authorization`, is discarded and never reaches
  the origin; more than 64 KiB of it ends the session.
- Writes (origin to client) take the origin's answer. Each head is parsed with the server's field syntax and
  rebuilt from what was checked: the status line as `HTTP/1.1`, the code and a reason phrase of HTAB, SP, VCHAR
  and obs-text only, and the fields one per line. The heads are bounded by `bounds.max_header_bytes`,
  `max_header_fields` and `max_informational_responses`. Interim 1xx heads (`100 Continue`) pass, except to an
  HTTP/1.0 client. The final head loses `Connection`, the fields it names, `Keep-Alive`, `Proxy-Connection`,
  `Upgrade`, `Proxy-Authenticate` and `Proxy-Authentication-Info` (the origin cannot ask the client for proxy
  credentials), and `Content-Length` when `Transfer-Encoding` is present (RFC 9112 section 6.3); it gains
  `Connection: close`.
- The answer's body passes unchanged by its framing: none for a HEAD request, 204 or 304; `Content-Length` bytes;
  chunked framing checked as above; otherwise until the origin closes. The client's side is half-closed after
  the body, and anything the origin sends after it is dropped, so the client's honouring of `Connection: close`
  is not the only barrier between this origin and the client's next request.
- An upgrade request (WebSocket over the proxy) opens the client-to-origin direction beyond the request only
  after the origin's `101` has passed to the client unchanged; any other answer is handled as above.
- A malformed request body or origin head, or an origin that ends before its final head, closes the connection
  and fails the operation with `http::protocol_error`. The client then gets no answer; a router that wants to
  send a 502 instead reads the origin's head itself.
- Linux splicing applies only where bytes pass unchanged and uncounted: an origin-to-client body that the origin's
  close ends, and both directions of a switched upgrade.

### `proxy_handler`

`std::function<pace::task<void>(proxy_request)>`: receives each session.

## Functions

### `serve_proxy`

```cpp
pace::task<void> serve_proxy(pace::tcp::stream client, pace::http1::proxy_handler handle,
                             pace::http1::proxy_server_options options = {});
pace::task<void> serve_proxy(pace::tcp::stream client, pace::http1::proxy_handler handle,
                             pace::http1::proxy_server_options options, std::span<const std::byte> pre_read);
pace::task<void> serve_proxy(pace::tls::stream client, pace::http1::proxy_handler handle,
                             pace::http1::proxy_server_options options = {}); // tls = true
```

Serves proxy requests on one connection. Each head is read and validated by the HTTP/1 server within
`options.server`. Then:

1. The target is classified: CONNECT, an absolute-form `http://` target, or (opted in) an `https://` or an
   origin-form one. Anything else gets 400.
2. With `verify`, the credentials are checked; failure gets 407.
3. The connection is taken over (CONNECT: after 200 unless deferred), the server lets go of it, and `handle`
   runs with the `proxy_request`.

The call returns when `handle` does, or without calling it when the connection ends first (the client closed, or
stayed idle past `header_timeout`). The `pre_read` overload replays bytes already read from the connection, such
as the byte a mixed SOCKS and HTTP port peeked, or the prefix that
[`proxy::server_options::handoff`](../proxy/README.md) passes on; it copies them before returning. The TLS
overload serves a proxy reached over `https://` after its handshake (ALPN `http/1.1` or none).

## Errors

| Condition | Result |
|:--|:--|
| Malformed head, over a limit, unsupported framing | The HTTP/1 server's answer (400, 413, 417, 431, 501, 505), then the connection closes |
| Origin-form or asterisk-form request without `forward_origin_form` | 400; the connection stays when the request had no body |
| `https://` target without `forward_https` | 400, as above |
| Missing, malformed or refused `Proxy-Authorization` with `verify` | 407 with `Proxy-Authenticate`, as above |
| The account check throws | 500, then the connection closes; a `std::system_error` propagates from the task instead |
| A head that stops halfway past `header_timeout` | `std::system_error` with `std::errc::timed_out` from the task |
| Transport errors, cancellation, an exception from `handle` | Propagate from the task |
| Invalid options or an empty handler | `std::invalid_argument` from the task |

Security notes: `target.host` is the name as the client wrote it, not canonicalised (case, trailing dot, IP
literal forms), so apply destination rules to the resolved address, not to the string. The account check has no
rate limiting or lockout of its own. Keep `Proxy-Authorization` out of logs of `head`.

## Threads and concurrency

`serve_proxy` and `handle` run on the context of the client stream, and the session's connection lives there.
Start the relay with `session.context().spawn(…)` or in a task group on that context. The account
check runs there too; copies of `proxy_server_options` share its callable, so a check shared by connections on
several contexts synchronizes its own state.

## Lifetime and ownership

`serve_proxy` owns the client stream until it hands a session over; the session then owns the connection and
the bytes the server had read past the head (pipelined bytes included), until `into_stream()` takes them.
Dropping the `proxy_request` or its stream closes the connection. Over TLS, end a session with `shutdown_write()` before dropping it, or the client
gets no `close_notify`. The server's timeouts no longer apply to a handed-over session: bound it with
`relay_options` or the router's own deadlines.

## Limits and defaults

| Item | Default |
|:--|:--|
| Head limits and timeouts | Those of [`server_options`](server.md#limits-and-defaults) |
| Sessions per connection | 1 |
| CONNECT answer | `HTTP/1.1 200 Connection Established`, before the handler runs |
| `realm` | `"proxy"` |
| Origin-form and `https://` targets | Refused with 400 |
| Forwarded `Connection` | `close`, or `Upgrade` for an upgrade |
| Origin heads in `into_stream()` | `limits{}`: 16 KiB, 100 fields, 8 interim answers |
| Client bytes discarded after a forwarded request | 64 KiB, then the session ends |
| Drain after `answer()` | 100 ms or 64 KiB |

## See also

- [HTTP/1 server](server.md), [HTTP/1](README.md), [HTTP types and tunnels](../http/README.md)
- [Proxy client and SOCKS5 server](../proxy/README.md), [TCP](../net/tcp.md)
