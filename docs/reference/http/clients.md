# HTTP URL clients

[简体中文](clients.zh.md) · [HTTP](README.md)

## Overview

URL calls take an absolute URL and return an owned response. `http::get`, `http::post`, `http::fetch` and
their `async_` forms are the unified client's calls: include `<pace/http_client.hpp>` (or import
`pace.http_client`). They have the same declarations and meaning in every build that has the unified client
(`http_client = true`, the default, with any HTTP version). Without a protocol argument they use
`pool_options{}.version`: HTTP/1.1 when it is built, which offers HTTP/2 through ALPN on `https://` when HTTP/2 is
built too, else HTTP/2, else HTTP/3. Pass an `http::protocol` first to choose the version yourself. The protocol
namespaces have their own calls with the same names, which also take that version's `limits` and
`client_options`, and have forms with a `tls::config`.

| Header | Namespace | Package config |
|:--|:--|:--|
| `<pace/http_client.hpp>` (content in `<pace/http_client/client.hpp>`) | `pace::http` | `http_client` (on by default) and one HTTP version |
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

Each of these one-shot calls opens its own connection, sends one request, reads one response and closes the
connection. There is no redirect following, retry, cookie store, decompression or connection reuse between calls.
For connection reuse across calls, use an [`http::client`](#client). Every URL call and the `http::client` buffer
whole request and response bodies; for streaming bodies, CONNECT tunnels or HTTP Datagrams use a version's
connection: the HTTP/1 [`http1::connection`](../http1/client.md), or an [HTTP/2](../http2/README.md) or
[HTTP/3](../http3/README.md) `connection` with `request()`, `open_tunnel()` or `open_datagrams()`.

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

### `client`

```cpp
class client
{
public:
    explicit client(io_context& io, pool_options options = {});
    ~client();
    client(client&& other) noexcept;
    client& operator=(client&& other) noexcept;

    void notify_network_change(); // HTTP/3 builds

    task<response> fetch(std::string url, request outgoing);
    task<response> get(std::string url);
    task<response> post(std::string url, std::string body, std::string content_type = "application/octet-stream");

    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
};
```

A context-local pool of connections, shared by origin. Include `<pace/http_client.hpp>` or import
`pace.http_client`; enabling any HTTP protocol includes the client. Construct `http::client pool(io, options)` on
or for one context. The client copies `options` and owns its TLS, QUIC, proxy and DNS settings. The constructor
throws `std::invalid_argument` for invalid options and `std::system_error` with `std::errc::not_supported` for a
`version` the build lacks.

`fetch(url, request)`, `get(url)` and `post(url, body, content_type)` return tasks. A call borrows the client and
its context until it completes. The URL supplies scheme, authority and target; each URL supplies its own
authority, including its spelling, even on a reused connection. Each result owns its headers, trailers and body.
A call on another context or after `close()` fails with `std::logic_error`.

`close()` closes every pooled connection at once and fails the calls in progress; it is idempotent and must run
on the owning context. The destructor closes the client too. `is_open()` is false after `close()` and on a
moved-from client. Move a client only while no call runs; a moved-from client may be destroyed, assigned to, or
asked `is_open()` and `close()`.

The client buffers bodies. It has no streaming, tunnel or datagram calls; use a version's connection for those.

### `pool_options`

```cpp
enum class protocol { http1, http2, http3 };
enum class upgrade_policy { none, http2, http3, any };

struct pool_options
{
    protocol version = /* http1 if built, else http2, else http3 */;
    upgrade_policy upgrades = upgrade_policy::any;
    // With HTTP/1:
    http1::limits h1{};
    http1::client_close_policy h1_close_policy = http1::client_close_policy::no_wait;
    std::chrono::milliseconds h1_close_linger{100};
    // With HTTP/2:
    http2::limits h2{};
    // With HTTP/3:
    http3::limits h3{};

    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(30);
    std::size_t max_idle_connections = 16;
    // With TLS:
    std::optional<pace::tls::config> tls{};
    // With HTTP/3:
    std::optional<pace::tls::config> http3_tls{};
    quic::transport_options http3_transport{};
    std::chrono::milliseconds http3_race_delay{250};
    std::chrono::milliseconds http3_retry_delay{30000};
    // With the proxy module:
    std::optional<proxy::chain> proxy{};
    bool use_environment_proxy = false;
    // With DNS:
    pace::dns::resolver_options dns{};
};
```

Members for a feature the build lacks are absent, so naming one fails to compile; the order of the others is
fixed. Set the options before constructing the client.

| Member | Meaning |
|:--|:--|
| `version` | The version to start with. The default depends on the build: HTTP/1.1 when it is built, else HTTP/2, else HTTP/3 |
| `upgrades` | The newer versions the client may switch to on its own for an `https://` origin: `http2` (through ALPN when the pool speaks HTTP/1.1), `http3` (through Alt-Svc or DNS HTTPS records), `any` (both, the default) or `none` (always use `version`) |
| `h1`, `h2`, `h3` | Receive limits of each version |
| `h1_close_policy`, `h1_close_linger` | How an HTTP/1 connection closes after a response that ends it, and the nonnegative wait of the graceful policy; see [`client_options`](../http1/client.md) |
| `idle_timeout` | Retire a connection after this much continuous idle time. Empty keeps idle connections until the client closes. A set value must be positive |
| `max_idle_connections` | Maximum idle connections across all origins in this client; zero keeps none |
| `tls` | TLS configuration for `https://` over TCP (trust, verification, client certificates); empty uses system trust |
| `http3_tls` | TLS configuration for HTTP/3, including trust and optional ECH; empty uses `tls` or system trust |
| `http3_transport` | QUIC settings for direct, upgraded and proxied HTTP/3 connections |
| `http3_race_delay`, `http3_retry_delay` | Delay before starting TCP while HTTP/3 connects, and the initial backoff after an HTTP/3 failure; see [below](#http3-discovery-and-fallback) |
| `proxy` | An explicit route, including an empty chain for direct connections; overrides the environment. The client keeps its own copy |
| `use_environment_proxy` | Consult `HTTP_PROXY`, `HTTPS_PROXY`, `ALL_PROXY` and `NO_PROXY` for each origin when `proxy` is empty |
| `dns` | Resolver settings for origins and service discovery |

With HTTP/1, HTTP/2 and TLS enabled, an HTTPS connection using the `http1` version offers `h2` and `http/1.1`
through ALPN unless `upgrades` is `none` or `http3`. When the peer selects `h2`, the pool multiplexes calls to
that origin over the negotiated connection and applies the `h2` limits. An HTTP/1.1 selection or absent ALPN keeps
HTTP/1. Queued calls that have yet to be submitted are redistributed to other connections when HTTP/1 is selected.
Cleartext URLs use the selected version directly.

The pool groups URLs by scheme, normalized host and effective port. HTTP/1 runs one request at a time on
a connection. Concurrent HTTP/2 and HTTP/3 calls may open streams on the same connection, including while an
earlier response is pending. At the configured stream or request cap, another connection can serve new calls.
When an HTTP/1 peer sends unsolicited bytes or closes while idle, the pool retires that connection. It also retires
a connection with surplus bytes after a final response.

On graceful GOAWAY, the pool stops assigning work to that HTTP/2 or HTTP/3 connection and lets accepted streams
finish. Cancelling a submitted HTTP/2 or HTTP/3 call resets its stream and releases its slot.

`max_idle_connections` is enforced as connections become idle, with the oldest idle connections closed first.

For a single exchange, pass a protocol first, for example `http::get(http::protocol::http2, url)`. The same
selector works with `post`, `fetch` and their `async_` forms. Blocking calls use the 30-second default deadline.

### What the client retries

The client retries a request at most once, and only when the request was not processed or is safe to repeat:

- A queued call that has yet to be submitted to the protocol moves to a fresh connection when its connection
  receives GOAWAY or is retired, because no request has been sent.
- A buffered request that the peer explicitly rejects as unprocessed, with HTTP/2 `REFUSED_STREAM` or HTTP/3
  `H3_REQUEST_REJECTED`.
- On HTTP/1, an idempotent request when a reused connection fails before any response bytes arrive, on direct and
  proxied connections.
- When an upgraded HTTP/3 connection fails, unsent requests over TCP, and submitted idempotent requests whose
  stream received no response bytes.
- An idempotent request answered 421 by an Alt-Svc or DNS HTTP/3 endpoint, on the origin's default route.

Nothing else is retried. A non-idempotent request that may have reached the server fails with the error. A request
refused again, or refused during GOAWAY after submission, surfaces as `http::request_refused`. Redirects and every
4xx and 5xx status are returned as responses. The one-shot URL calls never retry.

### HTTP/3 discovery and fallback

With `http3 = true` and `tls = true`, and `upgrades` set to `http3` or `any`, the pool can upgrade direct HTTPS
requests using either TCP protocol. An authenticated response can advertise an HTTP/3 alternative in `Alt-Svc`,
for example `h3=":8443"; ma=600; persist=1`. The next request can use that UDP port. The alternative can name
another host. Certificate verification, TLS server name and HTTP authority still use the origin. Requests routed
through an Alt-Svc alternative carry `Alt-Used` with the alternative authority.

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
`dns` supplies the resolver options. The URL origin still supplies the TLS and HTTP identity.

HTTP/3 inherits peer verification, client credentials, key logging and cryptographic policy from `tls`.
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

When an upgraded HTTP/3 connection fails, the pool falls back to TCP and retries as listed
[above](#what-the-client-retries). If an Alt-Svc or DNS HTTP/3 endpoint returns 421, the pool also retires the
connection and suppresses the endpoint for `http3_retry_delay`. Both retries require TCP to satisfy the origin's
ECH requirement. [RFC 9110 §15.5.20](https://www.rfc-editor.org/rfc/rfc9110#section-15.5.20)

Set `upgrades` to `upgrade_policy::http2` to disable HTTP/3 discovery and keep the HTTP/2 ALPN behavior, or to
`none` to disable both upgrades. Explicit HTTP/3 requests connect directly by QUIC. Automatic HTTP/3 discovery
applies to direct HTTPS connections. [RFC 7838](https://www.rfc-editor.org/rfc/rfc7838) ·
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

The signatures below are those of the protocol namespaces `http1::`, `http2::` and `http3::`. `limits` and
`client_options` are the protocol's own types (`http1::limits`, `http2::client_options`, …). The unified calls in
`pace::http` have the same names and parameters without `limits` and `client_options`, each also with a leading
`http::protocol` overload. The blocking forms are `[[nodiscard]]`.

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
is lazy: nothing, not even URL parsing, happens until it is awaited or spawned. It owns all its arguments except
what `client_options` points to.

`async_get` sends `GET`. `async_post` sends `POST` with `body` and a `Content-Type` field of `content_type`.
`async_fetch` sends `outgoing` as given (method, headers, body, trailers), except that the URL decides the target
and the authority.

### `client_options`

Each protocol namespace has its own `client_options`, the last parameter of its URL calls. Invalid values throw
`std::invalid_argument`. Pointers in it are borrowed: what they point to must outlive the call.

| Version | Members | Meaning |
|:--|:--|:--|
| All three | `const tls::config* tls = nullptr` | Origin TLS settings for `https://`. The default verifies the certificate and host name with system trust |
| `http1::client_options` | `close_policy`, `close_linger` | How the connection closes after the response; see the [HTTP/1 client](../http1/client.md) |
| | `allow_http2 = true` | Let `https://` calls offer HTTP/2 through ALPN and answer over it when the build has HTTP/2 |
| | `const proxy::chain* proxy = nullptr` | Route through a proxy chain; null connects directly |
| `http2::client_options` | `const proxy::chain* proxy = nullptr` | Route through a proxy chain; null connects directly |
| `http3::client_options` | `const quic::transport_options* transport = nullptr` | QUIC settings of the origin connection; null uses `quic::transport_options{}`. HTTP Datagrams are offered when it allows QUIC DATAGRAM frames |
| | `const proxy::chain* proxy = nullptr` | Route through a proxy chain (a MASQUE hop); null connects directly |

`proxy` is declared in every build; a non-null `proxy` in a build without the proxy module fails with
`std::system_error` and `std::errc::not_supported`. `tls` is also declared in builds without TCP TLS.
It applies only to URL calls. HTTP/1 endpoint calls and connections over an existing transport reject a non-null
`tls`. Established HTTP/2 and HTTP/3 connections take no `client_options`.

```cpp
// Answer an https URL over HTTP/1.1 only.
auto reply = pace::http1::get("https://example.com/", {}, {}, {.allow_http2 = false});
```

### Calls with an explicit trust configuration

All protocol-specific URL calls, including `post` and `async_post` on the current context, accept
`client_options::tls` to choose the origin's trust roots and [verification mode](../tls/README.md).
The proxy chain still configures TLS to the proxy. Each call sets ALPN on its own copy. Keep the original
configuration alive and unchanged until completion, including before the task starts and while it is suspended.
An `http::client` pool owns its own configuration through `pool_options`.

```cpp
pace::task<pace::http::response> upload(
    std::string url, std::string body, const pace::tls::config& trust
)
{
    co_return co_await pace::http3::async_post(
        std::move(url), std::move(body), "application/json", {}, {.tls = &trust}
    );
}
```

These overloads also accept a separate `trust` argument with the same effect as `.tls = &trust`.
Supplying both forms or specifying TLS for an `http://` URL throws `std::invalid_argument`.

```cpp
response get(const tls::config& trust, std::string url, blocking_options wait = {}, limits bounds = {},
             client_options options = {});
response fetch(const tls::config& trust, std::string url, request outgoing, blocking_options wait = {},
               limits bounds = {}, client_options options = {});
task<response> async_get(io_context& context, const tls::config& trust, std::string url, limits bounds = {},
                         client_options options = {});
task<response> async_fetch(
    io_context& context,
    const tls::config& trust,
    std::string url,
    request outgoing,
    limits bounds = {},
    client_options options = {}
);
```

```cpp
pace::tls::config trust;
pace::tls::load_verify_file(trust, "ca.pem");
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
host part is used for certificate verification. By default clients send SNI for DNS names and omit it for IP
addresses. `tls::config::server_name` overrides or suppresses SNI. The request must not contain a
`Host` field, nor on HTTP/2 and HTTP/3 any `:`-prefixed field.

### What differs between the protocols

| | HTTP/1 | HTTP/2 | HTTP/3 |
|:--|:--|:--|:--|
| `http://` | HTTP/1.1 over TCP | HTTP/2 over TCP with prior knowledge | Rejected |
| `https://` | TLS, ALPN `h2` and `http/1.1` (`http/1.1` only through a proxy, without HTTP/2 support or with `allow_http2 = false`) | TLS, ALPN `h2` | QUIC, ALPN `h3` |
| Trust type | `tls::config` | `tls::config` | `tls::config` |
| Hostname connection attempts | Happy Eyeballs over TCP | Happy Eyeballs over TCP | Happy Eyeballs over QUIC |
| `client_options` | Close policy, `allow_http2`, `proxy`, `tls` | `proxy`, `tls` | `transport`, `proxy`, `tls` |
| Malformed response | `http::protocol_error` | `http::protocol_error` | `http::protocol_error` |
| Platform | All | All | POSIX |

The HTTP/1 call sends `Connection: close`, keeps the request's `version` (empty means `HTTP/1.1`) and finishes
as soon as the response is complete, without waiting for the server to close; see
[`client_options`](../http1/client.md). An HTTP/1 response with no length is read until the server closes. When
ALPN selects HTTP/2, the HTTP/1 call carries over the buffered body, informational response and trailer limits
and the close policy, including its timeout.

## Errors

| Situation | Exception |
|:--|:--|
| Malformed URL, `Host` (or pseudo-header) in the request, `http://` with a trust argument, `http://` on HTTP/3 | `std::invalid_argument` |
| Invalid `client_options` or `pool_options` | `std::invalid_argument` |
| `https://` without TLS support, host name without DNS support, `proxy` without the proxy module, a protocol the build lacks | `std::system_error` with `std::errc::not_supported` |
| DNS lookup failed or returned no address | `std::system_error` from the resolver, or `std::errc::host_unreachable` |
| Connection, TLS or QUIC failure | `std::system_error` (the last address's error when several were tried) |
| Malformed, truncated or oversized response | `http::protocol_error`; its code is `std::errc::message_size` for a response over a limit |
| Request refused by the peer without being processed | `http::request_refused` |
| Cancellation | `std::system_error` with `std::errc::operation_canceled` |
| Direct call: deadline reached | `std::system_error` comparing equal to `std::errc::timed_out` |
| Direct call: made inside a running PACE context | `std::logic_error`, before any I/O |
| Direct call: `wait.timeout` zero or negative | `std::invalid_argument` |
| `http::client` call on another context or after `close()` | `std::logic_error` |

A 4xx or 5xx status is a normal response, not an exception. The one-shot calls retry nothing: once a connection
exists, a failure is reported even if the request may have reached the server. What `http::client` retries is
listed [above](#what-the-client-retries).

## Threads and concurrency

A coroutine call runs entirely on one context and inherits the cancellation token and deadline of the task that
awaits it. It has no deadline of its own; bound it with `with_deadline` or `with_options`
([structured concurrency](../runtime/structured-concurrency.md)). Any number of calls may run concurrently on the
same or different contexts; each one-shot call has its own connection.

An `http::client` belongs to one context: make every call and `close()` there. Calls on one client may run
concurrently and share its connections.

A direct call blocks the calling thread until the response or the deadline. It cannot run inside a PACE context,
because it would block that context's event loop. Other event loops (a GUI, another library) are not detected
and are simply blocked. Its `wait.cancellation` token may be cancelled from another thread.

## Lifetime and ownership

The coroutine calls own their URL, body, content type and request. The `io_context&`, a trust configuration and
the objects that `client_options` points to (a proxy chain, QUIC transport options, TLS settings) are borrowed and must outlive
the task. The returned `response` owns its data. A direct call borrows these objects until it returns or throws.

An `http::client` owns a copy of its `pool_options`, including the proxy chain and TLS configurations. Keep the
client alive until its calls finish, and destroy it on the owning thread; destruction closes it like `close()`.

## Limits and defaults

| Item | Default |
|:--|:--|
| `blocking_options::timeout` (direct calls) | 30 s total, covering DNS, connect, TLS, the exchange and close |
| Deadline of coroutine calls | None beyond the caller's |
| `content_type` of `post` | `application/octet-stream` |
| Default trust | System roots with certificate and host name verification |
| Default ALPN | `h2` and `http/1.1` (HTTP/1 with HTTP/2 built), `h2` or `h3` |
| Response size | The protocol's `limits` (`max_body_bytes` 1 MiB, `max_header_bytes` 16 KiB by default) |
| `pool_options::upgrades` | `upgrade_policy::any` |
| `pool_options::idle_timeout` | 30 s |
| `pool_options::max_idle_connections` | 16 |
| `pool_options::http3_race_delay`, `http3_retry_delay` | 250 ms, 30 s |
| DNS deadline and retries | The resolver's defaults |
| TCP connect timeout | The operating system's |

## See also

- [HTTP messages](README.md)
- [HTTP/1 client](../http1/client.md), [HTTP/2](../http2/README.md), [HTTP/3](../http3/README.md)
- [`pace::run` and `blocking_options`](../runtime/run.md), [structured concurrency](../runtime/structured-concurrency.md)
- [TLS](../tls/README.md), [DNS](../dns/README.md), [proxy chains](../proxy/README.md)
- Tutorial: [HTTP client](../../tutorial/02-http-client.md); guide: [HTTP recipes](../../guides/http-recipes.md)
