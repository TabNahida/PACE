# HTTP URL clients

[简体中文](clients.zh.md) · [HTTP](README.md)

## Overview

One-shot calls take an absolute URL and return an owned response. `http::get`, `http::post`, `http::fetch` and
their `async_` forms are the unified client's calls: include `<pace/http_client.hpp>` (or import
`pace.http_client`). They have the same declarations and meaning in every build that has the unified client
(`http_client = true`, the default, with any HTTP version). Without a protocol argument they use
`pool_options{}.version`: HTTP/1.1 when it is built, which offers HTTP/2 through ALPN on `https://` when HTTP/2 is
built too, else HTTP/2, else HTTP/3. Pass an `http::protocol` first to choose the version yourself. The protocol
namespaces have their own calls with the same names, which also take that version's `limits` (and, for HTTP/1,
`client_options` and a `tls::config`).

| Header | Namespace | Package config |
|:--|:--|:--|
| `<pace/http_client.hpp>` | `pace::http` | `http_client` (on by default) and one HTTP version |
| `<pace/http1.hpp>` | `pace::http1` | `http1` (on by default) |
| `<pace/http2.hpp>` | `pace::http2` | `http2 = true` |
| `<pace/http3.hpp>` | `pace::http3` | `http3 = true` |

`https://` needs `tls = true` for HTTP/1 and HTTP/2 (HTTP/3 always uses QUIC's TLS), and URLs with a host name need
`dns = true`. Numeric IPv4 and IPv6 addresses skip DNS.

| Operation | Direct call, blocks this thread | Coroutine call, on a running context |
|:--|:--|:--|
| GET | `get(url)` | `co_await async_get(url)` |
| POST | `post(url, body, content_type)` | `co_await async_post(url, body, content_type)` |
| Any request | `fetch(url, request)` | `co_await async_fetch(url, request)` |

Each call opens its own connection, sends one request, reads one response and closes the connection. There is
no redirect following, retry, cookie store, decompression or connection reuse between calls. For several
requests on one connection, use the HTTP/1 [`connection_client`](../http1/client.md), a multiplexed [HTTP/2 connection](../http2/README.md) or an [HTTP/3 connection](../http3/README.md) with `request()` or `async_exchange()`. Use the
explicit HTTP/3 connection for streaming callbacks and CONNECT tunnels.

## Synopsis

```cpp
#include <pace/http_client.hpp>

#include <iostream>

pace::task<void> report(std::string url)
{
    auto reply = co_await pace::http::async_get(std::move(url));
    std::cout << reply.status << ' ' << reply.body.size() << " bytes\n";
}

int main()
{
    // Direct call: its own context and connection, 30-second total deadline by default.
    auto reply = pace::http::get("http://127.0.0.1:8080/health");
    std::cout << reply.status << '\n';

    // Coroutine call: runs on the current context and inherits its cancellation and deadline.
    pace::run([] { return report("http://127.0.0.1:8080/health"); });
}
```

## Per-origin connections

Include `<pace/http_client.hpp>` or import `pace.http_client`. Enabling any HTTP protocol includes the client.
Construct `http::client pool(io, options)` on or for one context. Its `get(url)`, `post(url, body, type)` and
`fetch(url, request)` methods return tasks. Each result owns its headers, trailers and body. Keep the pool alive
until outstanding calls finish and destroy it on the owning thread. Destruction closes idle sessions and cancels outstanding work.

`http::pool_options::version` selects `http::protocol::http1`, `http2` or `http3`. It defaults to the first
enabled protocol in that order. Set `h1`, `h2` or `h3` for that protocol's limits, `close` for HTTP/1 close
behavior, and `tls_config` or `http3_tls` for trust. Configure them before constructing
the pool. Each URL supplies its own authority, including its spelling, even on a reused connection.

With HTTP/1, HTTP/2 and TLS enabled, an HTTPS connection using the `http1` selection offers `h2` and
`http/1.1` through ALPN by default. When the peer selects `h2`, the pool multiplexes calls to that origin
over the negotiated connection and applies `h2` limits. An HTTP/1.1 selection or absent ALPN keeps HTTP/1.
Queued calls that have yet to be submitted are redistributed to other connections when HTTP/1 is selected.
Set `auto_upgrade = false` to disable all upgrades or `auto_upgrade_http2 = false` to disable this upgrade.
Cleartext URLs use the selected protocol directly.

One-shot HTTPS URL helpers use the same ALPN rule by default. Pass
`http1::client_options{.auto_upgrade_http2 = false}` to an `http1::` URL helper to select HTTP/1 only.
When ALPN selects HTTP/2, the helper carries over the buffered body, informational response and trailer limits
and the transport close policy, including its timeout. HTTP/2 counts decoded fields with 32 bytes of overhead
per field and includes pseudo-fields in its combined header and trailer budget. HTTP/1 counts bytes on the
wire and limits headers and trailers separately. HTTP/2 requires a positive header budget and counts generated
request fields against that budget. Chunk-line and chunk-count limits apply only to HTTP/1 chunked framing.
The request-count limit applies to HTTP/1 server connections.

The pool groups URLs by scheme, normalized host and effective port. HTTP/1 runs one request at a time on
a connection. Concurrent HTTP/2 and HTTP/3 calls may open streams on the same connection, including while an
earlier response is pending. At the configured stream or request cap, another connection can serve new calls.
When an HTTP/1 peer sends unsolicited bytes or closes while idle, the pool retires that connection. It also retires
a connection with surplus bytes after a final response.

On graceful GOAWAY, the pool stops assigning work to that HTTP/2 or HTTP/3 connection and lets accepted streams
finish. Refused streams fail. A queued call that has yet to be submitted to the protocol can move to a fresh
connection once because no request has been sent. For HTTP/1, the pool also retries an idempotent request once
when a reused connection fails before any response bytes arrive. This applies to direct and proxied connections.
The pool returns redirects as responses.
Cancelling a submitted HTTP/2 or HTTP/3 call resets its stream and releases its slot.

`idle_timeout` defaults to 30 seconds of continuous idle time. Set it to zero to disable time-based eviction.
`max_idle_connections` defaults to 16 across all origins in the client. The cap is enforced as connections become
idle, with the oldest idle connections closed first. Set the cap to zero to close each connection when it becomes idle.

The pool can also retry a buffered request once when the peer explicitly rejects it with HTTP/2
`REFUSED_STREAM` or HTTP/3 `H3_REQUEST_REJECTED`. The peer uses these codes for unprocessed requests.
A submitted request refused during GOAWAY surfaces as `http::request_refused`.

For a single exchange, pass a protocol first, for example `http::get(http::protocol::http2, url)`. The same
selector works with `post`, `fetch` and their `async_` forms. Blocking calls use the 30-second default deadline.

### HTTP/3 discovery and fallback

With `http3 = true` and `tls = true`, the pool can upgrade direct HTTPS requests using either TCP protocol.
An authenticated response can advertise an HTTP/3 alternative in `Alt-Svc`, for example
`h3=":8443"; ma=600; persist=1`. The next request can use that UDP port. The alternative can name another host.
Certificate verification, TLS server name and HTTP authority still use the origin. Requests routed through
an Alt-Svc alternative carry `Alt-Used` with the alternative authority.

The cache holds at most 256 origins and eight alternatives per origin. Clients on a runtime or on the same
standalone context share it. `ma` defaults to 24 hours and is reduced by the response's `Age`. A bare `clear`
item removes the origin's advertisements, including in a combined field such as `h3=":8443", clear`.
Call `client.notify_network_change()` on the owning context when the application detects a network change.
This clears advertisements without `persist=1` and resets backoff and route suppression.

With DNS enabled, the pool queries HTTPS records before dialing a new direct connection. It follows one
AliasMode hop and considers compatible ServiceMode records in priority order. Each record can supply the
target, port, IPv4 and IPv6 hints and ALPN for HTTP/3, HTTP/2 or HTTP/1.1. Address hints can start a
connection while the target's A and AAAA lookups are still in progress. HTTP/1.1 is the default ALPN
for service records unless `no-default-alpn` is present. If an AliasMode target has A or AAAA addresses and
no HTTPS record, the pool uses those addresses with the origin's port and default protocol negotiation.
`dns_config` supplies the resolver options. The URL origin still supplies the TLS and HTTP identity.

HTTP/3 inherits peer verification, client credentials, key logging and cryptographic policy from `tls_config`.
QUIC uses TLS 1.3 independently of the TCP version setting. Inherited settings omit the TCP record size
limit, ClientHello callback and TCP tickets. Set `http3_tls` to supply a separate QUIC policy. Set
`http3_transport` for QUIC version and other transport settings on direct, upgraded and proxied origin
connections. Copies of the options share the address-validation token cache across reconnects. The outer
MASQUE hop uses the proxy chain's `quic_transport`. [Client certificates](../tls/README.md#client-certificates)

When every usable HTTPS record supplies ECH, the pool requires ECH to succeed and uses only native TLS
routes that can apply the DNS ECHConfigList. The pooled TCP adapter cannot apply it, so it is excluded
from that race and from fallback.
[RFC 9848](https://www.rfc-editor.org/rfc/rfc9848)

QUIC starts first when a route is known. It must establish TLS and open the HTTP/3 control and QPACK streams
before winning. The stream setup budget is the greater of `http3_race_delay` and 50 ms. TCP starts after
`http3_race_delay` (default 250 ms), or sooner if QUIC fails. QUIC failures start an origin-wide backoff of
`http3_retry_delay` (default 30 s). Repeated failures can double it up to 256 times the initial interval.
When backoff expires, a warm TCP pool keeps serving requests while one DNS HTTP/3 probe runs in the
background. A ready HTTP/3 connection resets backoff and can serve subsequent requests.

When an upgraded HTTP/3 connection fails, the pool can retry unsent requests once over TCP. It can also
retry submitted idempotent requests if the stream received no response bytes. If an Alt-Svc or DNS HTTP/3
endpoint returns 421, the pool retires the connection, suppresses the endpoint for `http3_retry_delay`
and retries an idempotent request once on the origin's default route. Both retries require TCP to satisfy
the origin's ECH requirement. [RFC 9110 §15.5.20](https://www.rfc-editor.org/rfc/rfc9110#section-15.5.20)

Set `auto_upgrade_http3 = false` to disable HTTP/3 discovery and keep the HTTP/2 ALPN behavior.
`auto_upgrade = false` disables both upgrades. Explicit HTTP/3 requests connect directly by QUIC. Automatic HTTP/3
discovery applies to direct HTTPS connections. [RFC 7838](https://www.rfc-editor.org/rfc/rfc7838) ·
[RFC 9460](https://www.rfc-editor.org/rfc/rfc9460)

## Pooling through a proxy

With `proxy = true`, set `http::pool_options::proxy` to a `proxy::chain`. The pool keeps its own copy. Set
`use_environment_proxy = true` to consult HTTP_PROXY, HTTPS_PROXY, ALL_PROXY and NO_PROXY on each request.
Lowercase variable names take precedence. An explicit chain overrides environment selection, including an empty
chain for direct connections.

For HTTP/1 requests to `http://` origins, a final HTTP or HTTPS proxy hop receives an absolute-form request
with `Proxy-Authorization` when the proxy URL includes credentials. These connections are pooled by proxy
route and can serve multiple origins. HTTPS origins and explicit HTTP/2 prior-knowledge requests use TCP
tunnels keyed by origin and route, as do HTTP/1 requests whose final hop is SOCKS. Origin TLS and ALPN run
inside the HTTPS tunnel. HTTP/3 pools a SOCKS UDP association and requires UDP ASSOCIATE at every hop.
[Outbound proxy chains](../proxy/README.md)

## Functions

The signatures below are those of `http1::`. `limits` is the protocol's own limits type (`http1::limits`,
`http2::limits`, `http3::limits`); `client_options` exists only on HTTP/1. The unified calls in `pace::http` have
the same names and parameters without `limits` and `client_options`, each also with a leading `http::protocol`
overload; their blocking forms are `[[nodiscard]]`.

### Direct calls

```cpp
response get(std::string url, blocking_options wait = {}, limits bounds = {}, client_options options = {});
response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
response fetch(
    std::string url,
    request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
```

Each creates a fresh `io_context` on the calling thread, runs the coroutine call on it and returns the owned
response. `wait` is the total budget of the call; see [`blocking_options`](../runtime/run.md). No helper thread
and no shared global loop is involved. A direct call must not be made from inside a PACE task or callback.

### Coroutine calls

```cpp
task<response> async_get(io_context& context, std::string url, limits bounds = {}, client_options options = {});
task<response> async_post(
    io_context& context,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
task<response> async_fetch(
    io_context& context,
    std::string url,
    request outgoing,
    limits bounds = {},
    client_options options = {}
);

task<response> async_get(std::string url, limits bounds = {}, client_options options = {});
task<response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
task<response> async_fetch(std::string url, request outgoing, limits bounds = {}, client_options options = {});
```

The forms without `io_context&` use the context that runs the task, found when the task starts. The returned task
is lazy: nothing, not even URL parsing, happens until it is awaited or spawned. It owns all its arguments.

`async_get` sends `GET`. `async_post` sends `POST` with `body` and a `Content-Type` field of `content_type`.
`async_fetch` sends `outgoing` as given (method, headers, body, trailers), except that the URL decides the target
and the authority.

### Calls with an explicit trust configuration

```cpp
// HTTP/1, HTTP/2 and HTTP/3 use tls::config.
response get(const Trust& trust, std::string url, blocking_options wait = {}, limits bounds = {});
response fetch(const Trust& trust, std::string url, request outgoing, blocking_options wait = {}, limits bounds = {});
task<response> async_get(io_context& context, const Trust& trust, std::string url, limits bounds = {});
task<response> async_fetch(
    io_context& context,
    const Trust& trust,
    std::string url,
    request outgoing,
    limits bounds = {}
);
```

HTTP/1 adds `client_options options = {}` after `bounds` here too. The URL must be `https://`. The configuration
replaces the default one: it chooses the trusted roots or another
[verification mode](../tls/README.md), and its ALPN list must offer the protocol (`http/1.1`, `h2`, `h3`). It is
borrowed, not copied, and must stay alive until the call completes. There is no `post` or context-free `async_`
form with a trust argument; for a POST, fill `request` (method, body, `Content-Type` header) and call `fetch`.

```cpp
pace::tls::config trust;
pace::tls::load_verify_file(trust, "ca.pem");
trust.alpn = {"http/1.1"};
auto reply = pace::http1::get(trust, "https://localhost:8443/health");
```

### URL rules

All three protocols parse URLs the same way. This is an HTTP client subset, not a general URI parser.

- The scheme is `http` or `https`, in any case, followed by `://`.
- The host is a numeric IPv4 address, a bracketed IPv6 address (`[::1]`) or an ASCII DNS name (labels of 1–63
  letters, digits and `-`, not starting or ending with `-`; at most 253 characters).
- An optional port is a decimal number from 1 to 65535. The default is 80 for `http`, 443 for `https`.
- The path and query are sent as written; an empty path becomes `/`, a query without a path becomes `/?…`.
  The fragment is dropped.
- Rejected: userinfo (`user@`), spaces, control characters, backslashes, non-ASCII characters, percent-encoded
  hosts, IPv6 zone identifiers and unbracketed IPv6 addresses. Encode non-ASCII path and query bytes yourself;
  existing percent escapes are kept as they are.

The authority, exactly as written in the URL, becomes the `Host` field (`:authority` on HTTP/2 and HTTP/3). The
host part is also the name the server certificate must match and the SNI name. The request must not contain a
`Host` field, nor on HTTP/2 and HTTP/3 any `:`-prefixed field.

### What differs between the protocols

| | HTTP/1 | HTTP/2 | HTTP/3 |
|:--|:--|:--|:--|
| `http://` | HTTP/1.1 over TCP | HTTP/2 over TCP with prior knowledge | Rejected |
| `https://` | TLS, ALPN `http/1.1` (or none) | TLS, ALPN `h2` | QUIC, ALPN `h3` |
| Trust type | `tls::config` | `tls::config` | `tls::config` |
| Hostname connection attempts | Happy Eyeballs over TCP | Happy Eyeballs over TCP | Happy Eyeballs over QUIC |
| Extra parameter | `client_options` (close policy) | none | none |
| Malformed response | `http::protocol_error` | See [HTTP/2](../http2/README.md) | See [HTTP/3](../http3/README.md) |
| Platform | All | All | POSIX |

The HTTP/1 call sends `Connection: close`, keeps the request's `version` (empty means `HTTP/1.1`) and finishes
as soon as the response is complete, without waiting for the server to close; see
[`client_options`](../http1/client.md). An HTTP/1 response with no length is read until the server closes.

## Errors

| Situation | Exception |
|:--|:--|
| Malformed URL, `Host` (or pseudo-header) in the request, `http://` with a trust argument, `http://` on HTTP/3 | `std::invalid_argument` |
| `https://` without TLS support, host name without DNS support | `std::system_error` with `std::errc::not_supported` |
| DNS lookup failed or returned no address | `std::system_error` from the resolver, or `std::errc::host_unreachable` |
| Connection, TLS or QUIC failure | `std::system_error` (the last address's error when several were tried) |
| Malformed, truncated or oversized response | The protocol's error (`http::protocol_error` on HTTP/1) |
| Cancellation | `std::system_error` with `std::errc::operation_canceled` |
| Direct call: deadline reached | `std::system_error` comparing equal to `std::errc::timed_out` |
| Direct call: made inside a running PACE context | `std::logic_error`, before any I/O |
| Direct call: `wait.timeout` zero or negative | `std::invalid_argument` |
| HTTP/1: negative `client_options::close_timeout` | `std::invalid_argument` |

A 4xx or 5xx status is a normal response, not an exception. Nothing is retried: once a connection exists, a
failure is reported even if the request may have reached the server.

## Threads and concurrency

A coroutine call runs entirely on one context and inherits the cancellation token and deadline of the task that
awaits it. It has no deadline of its own; bound it with `with_deadline` or `with_options`
([structured concurrency](../runtime/structured-concurrency.md)). Any number of calls may run concurrently on the
same or different contexts; each has its own connection.

A direct call blocks the calling thread until the response or the deadline. It cannot run inside a PACE context,
because it would block that context's event loop. Other event loops (a GUI, another library) are not detected
and are simply blocked. Its `wait.cancellation` token may be cancelled from another thread.

## Lifetime and ownership

The coroutine calls own their URL, body, content type and request. The `io_context&` and a trust configuration
are borrowed and must outlive the task. The returned `response` owns its data. A direct call owns everything for
its duration and leaves nothing running after it returns or throws.

## Limits and defaults

| Item | Default |
|:--|:--|
| `blocking_options::timeout` (direct calls) | 30 s total, covering DNS, connect, TLS, the exchange and close |
| Deadline of coroutine calls | None beyond the caller's |
| `content_type` of `post` | `application/octet-stream` |
| Default trust | System roots with certificate and host name verification |
| Default ALPN | `http/1.1`, `h2` or `h3` |
| Response size | The protocol's `limits` (`max_body_bytes` 1 MiB, `max_header_bytes` 16 KiB by default) |
| DNS deadline and retries | The resolver's defaults |
| TCP connect timeout | The operating system's |

## See also

- [HTTP messages](README.md)
- [HTTP/1 client](../http1/client.md), [HTTP/2](../http2/README.md), [HTTP/3](../http3/README.md)
- [`pace::run` and `blocking_options`](../runtime/run.md), [structured concurrency](../runtime/structured-concurrency.md)
- [TLS](../tls/README.md), [DNS](../dns/README.md)
- Tutorial: [HTTP client](../../tutorial/02-http-client.md); guide: [HTTP recipes](../../guides/http-recipes.md)
