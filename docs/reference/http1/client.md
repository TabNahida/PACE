# HTTP/1 client

[简体中文](client.zh.md) · [HTTP/1](README.md)

## Overview

Three ways to send HTTP/1 requests: a persistent `connection` (or `secure_connection` over TLS, or
`basic_connection<any_stream>` over any stream you hold) that sends requests one after another on a connection you
opened; one-shot calls to a numeric endpoint; and URL calls, in a coroutine
(`async_get`, `async_post`, `async_fetch`) or as a direct blocking call (`get`, `post`, `fetch`).

| Header | Package config |
|:--|:--|
| `<pace/http1.hpp>` | `http1` (on by default); `tls = true` for `secure_connection`, `https://` and the `tls::config` overloads; `dns = true` for host names in URLs; `proxy = true` for `client_options::proxy` |

By default, responses are buffered within the [limits](README.md#limits); a 4xx or 5xx status is a normal response. No call
follows redirects, retries, stores cookies or decompresses, and only the one-shot and URL calls use a proxy, when
`client_options::proxy` is set. The URL calls follow the [rules shared by HTTP/1, HTTP/2 and
HTTP/3](../http/clients.md). When the build has HTTP/2, the `https://` URL calls on a direct connection offer ALPN
`h2` alongside `http/1.1` and answer over HTTP/2 when the server selects it; set `client_options::allow_http2` to
false to keep them on HTTP/1. The persistent connections always use HTTP/1. Everything on this page is in
`pace::http1`; `http::get` and the other unprefixed URL calls of `pace::http` are the
[unified client's](../http/clients.md), which take no limits.

A persistent connection reuses a receive window of up to 8 KiB to parse response heads. On POSIX TCP it can
send a fixed-length request head and its body together without copying the body into the encoded head.

## Synopsis

```cpp
#include <pace/http1.hpp>

#include <iostream>

pace::task<void> two_requests(pace::io_context& io, pace::tcp::endpoint server)
{
    // A persistent connection: requests are sent one after another.
    pace::http1::connection client(co_await pace::tcp::connect(server, {.context = &io}));
    for (const char* target : {"/a", "/b"})
    {
        auto reply = co_await client.request({.method = "GET", .target = target, .headers = {{"Host", "localhost"}}});
        std::cout << target << ": " << reply.status << '\n';
    }

    // One-shot calls open and close their own connection.
    auto health = co_await pace::http1::async_get(io, server, "/health");
    auto posted = co_await pace::http1::async_post(io, "http://127.0.0.1:8080/items", R"({"id":1})", "application/json");
    std::cout << health.status << ' ' << posted.status << '\n';
}

int main()
{
    // A direct call blocks this thread and needs no running context.
    auto reply = pace::http1::get("http://127.0.0.1:8080/health");
    std::cout << reply.body;
}
```

## Types

### `basic_connection`, `connection`, `secure_connection`

```cpp
template <class Transport>
class basic_connection
{
public:
    explicit basic_connection(Transport stream, limits bounds = {}, client_options options = {});
    basic_connection(basic_connection&&) noexcept = default;
    basic_connection& operator=(basic_connection&&) noexcept = default;
    basic_connection(const basic_connection&) = delete;
    basic_connection& operator=(const basic_connection&) = delete;
    ~basic_connection() = default;

    task<http::response> request(http::request outgoing);
    task<http::response> request(http::request outgoing, http::response_head_handler informational);
    template <std::same_as<http::request_stream> Stream = http::request_stream>
    task<http::response> request(http::request outgoing, Stream body);

    [[nodiscard]] Transport& transport() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    void close() noexcept;
};

using connection = basic_connection<tcp::stream>;
using secure_connection = basic_connection<tls::stream>;  // with PACE_HAS_TLS
// Also instantiated: basic_connection<pace::any_stream>, and basic_connection<proxy::stream> with PACE_HAS_PROXY.
```

A persistent HTTP/1 connection: one exchange at a time, on the stream's context. Only the instantiations above
exist; any other byte stream runs through `basic_connection<any_stream>`. A connection is not copyable. It can be moved only while no exchange runs; a moved-from connection may be
destroyed, assigned to, or asked `is_open()` and `close()`.

| Member | Effect |
|:--|:--|
| Constructor | Takes ownership of a connected stream: a `tcp::stream`, a `tls::stream` whose handshake has completed, a `proxy::stream` or an `any_stream`. Uses the close fields of `options`. Throws `std::invalid_argument` if `options` is invalid |
| `request(outgoing)` | Validates `outgoing`, writes it and returns one complete final response |
| `request(outgoing, informational)` | The same, and calls `informational` for each 1xx head before the final response |
| `transport()` | The owned stream, for configuration while no exchange runs. Do not read or write it directly |
| `is_open()` | Whether the stream is open and the connection may be reused. It does not probe the peer |
| `close()` | Closes the stream at once; idempotent. Call it on the owning context |

`request` writes the request as described on the [HTTP/1 page](README.md#how-http1-uses-request-and-response).
An HTTP/1.1 request must carry its own `Host`. With an ALPN-capable `tls::stream` (directly or inside an
`any_stream`), the negotiated protocol must be `http/1.1` or none. The persistent connections read the response
while uploading a request body. If the final response completes first, they stop uploading, return the response and
retire the connection. A stream that reports `supports_concurrent_io()` false (a `tls::stream` over such a
transport, an `any_stream` around one) gets the whole request before the response is read instead, so a server that
answers early without reading the body can stall such an upload. Each connection handles one exchange at a time.

When a complete Content-Length body arrives with the head, the client copies the body directly from those
received bytes into the response. A Content-Length or chunked response allows reuse when the full request was
sent, both sides allow persistence and the parser has no surplus bytes after the response. Surplus received bytes close the connection and set
`response::close`. A response with no framing is read until the server closes. `client_options` controls ordinary
close after a complete response. A failed exchange closes the connection immediately.

`basic_connection<any_stream>` runs the same client over a stream the application already holds: a proxy tunnel,
a stream from a userspace TCP stack or from another protocol layer, anything that is a
[`byte_stream`](../net/README.md#byte_stream). Move the stream into a [`pace::any_stream`](../net/transports.md#any_stream)
(it converts implicitly). For `https`, run a client `tls::stream` over the stream first and wrap that; its ALPN is
checked as above. The wrapped stream need not observe task cancellation: the caller's cancellation or deadline
closes the `any_stream` and ends the exchange with the caller's reason, and a final response that arrives during an
upload closes it, which ends a write the server stopped reading. A response that ends the connection closes the
stream with its `close_gracefully`, or with a FIN and a bounded drain when the wrapped type has none.

```cpp
// Sends one GET through `stream`, for example a tunnel that another proxy returned.
pace::task<unsigned> probe(pace::any_stream stream, bool https, const pace::tls::config& trust)
{
    if (https)
    {
        pace::tls::stream secure(std::move(stream), trust, pace::tls::role::client);
        co_await secure.handshake("www.gstatic.com");
        stream = std::move(secure);
    }
    pace::http1::basic_connection<pace::any_stream> client(std::move(stream));
    pace::http::request get{.method = "GET", .target = "/generate_204", .headers = {{"Host", "www.gstatic.com"}}};
    get.keep_alive = false;
    const auto reply = co_await client.request(std::move(get));
    co_return reply.status;
}
```

### Stream an exchange

Since 1.2.1, pass [`http::request_stream`](../http/README.md#request_stream) as the second argument to
`request` over TCP, TLS, a proxy or `any_stream`. The old `request(req, {})` still works. Leave the request
body and trailers empty. Supply `receive`. Each `upload` call returns one chunk, with an empty string for EOF.
Set `content_length` for an exact byte count. An upload of unknown size uses HTTP/1.1 chunked framing and can
supply `trailers`. The limit `max_streamed_body_bytes` applies separately in each direction.

`receive` gets the final head and pulls bytes on demand. Read to the empty string for trailers. The returned
response carries metadata and an empty body. Concurrent transports cancel a pending upload at the final head,
so upload callbacks should honor task cancellation. Sequential transports finish sending first. Cancellation,
partial uploads and unread bodies close the connection. An unframed response ends at peer EOF.

### Upgrade a connected stream

Since 1.2.2, `basic_connection::request_upgrade` takes a bodyless HTTP/1.1 request and an optional
`response_head_handler`. Supply `Host` and one protocol in `Upgrade`. PACE generates `Connection: Upgrade`.
Use TCP, TLS, a proxy stream or a full-duplex `any_stream`. Complete any TLS handshake first.
Wrap the task in `with_deadline` to bound only the handshake. Cancellation closes an unfinished exchange.

The returned `http1::upgrade_result` holds `response` and an optional `tunnel`. A refusal follows ordinary
HTTP response framing and reuse rules. On success, `is_open()` becomes false on the original connection.
The tunnel owns the stream independently and delivers bytes read alongside the 101 first.
An invalid 101 closes the connection and throws `http::protocol_error`.

For WebSocket use GET, version 13 and a fresh random key. Origin, Cookie, Authorization and subprotocol
offers pass through. `http1::valid_websocket_key` checks the key format. `http1::websocket_accept` computes
the expected response and throws `std::invalid_argument` for a bad key. `http1::valid_websocket_protocol`
checks a comma-separated offer and a case-sensitive selection. An empty selection means none.
The exchange checks the accept value and subprotocol automatically. Applications offering extensions
must validate the negotiated extension parameters.

### `client_close_policy`, `client_options`

```cpp
enum class client_close_policy
{
    no_wait,
    graceful
};

struct client_options
{
    client_close_policy close_policy = client_close_policy::no_wait;
    std::chrono::milliseconds close_linger{100};
    bool allow_http2 = true;
    const proxy::chain* proxy = nullptr;
    const tls::config* tls = nullptr;
};
```

A persistent connection uses the close fields. Both persistent connections and endpoint calls reject a non-null
`tls` with `std::invalid_argument`. HTTPS endpoint calls still take their own `configuration` argument.

| Member | Meaning |
|:--|:--|
| `close_policy` | How to close after a complete response ends the connection |
| `close_linger` | Nonnegative wait of the `graceful` policy |
| `allow_http2` | Let the `https://` URL calls offer HTTP/2 through ALPN and answer over it when the build has HTTP/2 |
| `tls` | Origin TLS settings for `https://` URLs, borrowed until completion. Null uses system trust |
| `proxy` | Route of the one-shot and URL calls through a [proxy chain](../proxy/README.md); null connects directly. Borrowed: it must outlive the call. Declared in every build; a non-null value without the proxy module throws `std::system_error` with `std::errc::not_supported` |

The close policy decides how a client closes the connection after the final response of that connection.

- `no_wait` sends the local TCP FIN or TLS `close_notify` without waiting for the peer and releases the stream. A
  transport error during this step does not replace the response that was already received; cancellation still
  propagates. `close_linger` is not used.
- `graceful` waits for the peer to close, at most `close_linger`; zero sends the close notification once and does
  not wait. Errors and cancellation during the close propagate.

Neither policy shortens a response framed by the end of the connection: it still needs the TCP EOF, or over TLS an
authenticated `close_notify`; a TLS connection that ends without one is a truncation error. The policy applies
only to closing, never to requests or response reads, and never to exchanges that keep the connection open.

```cpp
pace::http1::connection client(
    std::move(connected_socket),
    {},
    {.close_policy = pace::http1::client_close_policy::graceful, .close_linger = std::chrono::milliseconds(25)}
);
```

## Functions

### One-shot calls to an endpoint

```cpp
task<http::response> async_fetch(
    io_context& io,
    tcp::endpoint endpoint,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(
    io_context& io,
    tcp::endpoint endpoint,
    std::string target = "/",
    limits bounds = {},
    client_options options = {}
);
// With PACE_HAS_TLS:
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    tcp::endpoint endpoint,
    std::string peer_name,
    std::string target = "/",
    limits bounds = {},
    client_options options = {}
);
```

Connect to a numeric `endpoint`, send one request with `Connection: close`, read the response and close. There is
no DNS lookup and no URL parsing. `async_get` sends `GET target`; `async_fetch` sends `outgoing` with `keep_alive`
forced to `false`.

When the request has no `Host`, one is added: the endpoint address for HTTP, `peer_name` for HTTPS, with the port
appended when it is not 80 (HTTP) or 443 (HTTPS), and IPv6 addresses in brackets (`[::1]:8080`). A `Host` you
supply is kept. Over TLS, `peer_name` is used for certificate verification and, by default, for SNI if it is a DNS name. `endpoint` only
says where to connect. `configuration` chooses the trust and [verification mode](../tls/README.md); give it ALPN
`http/1.1`, or no ALPN.

The HTTPS endpoint call can use TLS 1.3 early data. When `configuration.max_early_data` is nonzero and no proxy is
set, the exchange offers only ALPN `http/1.1`; a GET, HEAD or OPTIONS request goes out as 0-RTT data when
`configuration.resume` holds an `http/1.1` ticket (keep the ticket that `on_ticket` delivers). A 425 reply to an
early request is retried once on a fresh handshake without early data, and an ECH rejection with retry
configurations is retried once with them. Other methods, and every exchange without `max_early_data`, wait for the
handshake before sending.

```cpp
pace::tls::config trust;
pace::tls::load_verify_file(trust, "ca.pem");
auto reply = co_await pace::http1::async_get(io, trust, {"127.0.0.1", 8443}, "localhost", "/health");
```

### URL calls in a coroutine

```cpp
task<http::response> async_fetch(
    io_context& io,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(io_context& io, std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(
    io_context& io,
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_fetch(
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    limits bounds = {},
    client_options options = {}
);
// With PACE_HAS_TLS:
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds = {},
    client_options options = {}
);
task<http::response> async_get(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    limits bounds = {},
    client_options options = {}
);
```

Parse `url`, resolve its host if it is a name, connect, send one request and return the response. Everything
happens when the task runs, not when it is created. The URL decides the target and the `Host`; the request must
not contain a `Host` field. `async_post` sends `body` with a `Content-Type` of `content_type`. The forms without
`io_context&` use the context that runs them.

`https://` URLs use a default `tls::config` that verifies the server against the system roots and offers ALPN
`http/1.1`. When the build has HTTP/2, `allow_http2` is true and no proxy is set, the call also offers `h2`; if the
server selects it, the exchange runs over HTTP/2 and the response's `version` is `HTTP/2`. Set `client_options::tls` or pass
`configuration` to supply origin TLS settings. The call sets ALPN on its own copy. Supplying both forms or
specifying TLS for a cleartext URL throws `std::invalid_argument`. The URL host is used for certificate verification.
By default clients send SNI for DNS names and omit it for IP addresses. `tls::config::server_name` overrides
or suppresses SNI. Resolved addresses are tried in
order until one TCP connection succeeds; after that, nothing is retried. URL syntax and the remaining rules are on
the [URL clients page](../http/clients.md#url-rules).

### Direct calls

```cpp
[[nodiscard]] http::response fetch(
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
[[nodiscard]] http::response get(
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
[[nodiscard]] http::response post(
    std::string url,
    std::string body,
    std::string content_type = "application/octet-stream",
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
// With PACE_HAS_TLS:
[[nodiscard]] http::response fetch(
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
[[nodiscard]] http::response get(
    const tls::config& configuration,
    std::string url,
    blocking_options wait = {},
    limits bounds = {},
    client_options options = {}
);
```

Run the matching URL call on a fresh `io_context` on the calling thread and return its response. `wait` bounds
the whole call (DNS, connect, TLS, exchange and close); its `timeout` must be positive, and its `deadline` and
`cancellation` may shorten it ([`blocking_options`](../runtime/run.md)). Both `post` and `async_post` accept
`.tls = &trust`.

## Errors

| Situation | Exception |
|:--|:--|
| Malformed, truncated or over-limit response | `http::protocol_error`; the connection is closed. Its code is `std::errc::message_size` for a response over a size or count limit, else `std::errc::protocol_error` |
| Invalid request (method, target, version, field names or values, managed fields, `Expect`, `Upgrade`, `CONNECT`, missing `Host` on HTTP/1.1, trailers without `chunked`) | `std::invalid_argument` before anything is written; a persistent connection stays usable |
| `request` while another `request` is running, after the connection closed, or from another context | `std::logic_error` |
| Invalid `client_options` (unknown policy, negative `close_linger`) | `std::invalid_argument` from the constructor or the one-shot call |
| `client_options::proxy` set in a build without the proxy module | `std::system_error` with `std::errc::not_supported` |
| Transport or TLS error, cancellation | `std::system_error`; the connection is closed |
| TLS stream negotiated an ALPN protocol other than `http/1.1` | `std::invalid_argument` |
| URL call errors (bad URL, `Host` supplied, missing TLS or DNS support) | See the [URL clients page](../http/clients.md#errors) |
| Direct call inside a running context, non-positive timeout, deadline reached | `std::logic_error`, `std::invalid_argument`, `std::system_error` with `std::errc::timed_out` |

`http::protocol_error` derives from `std::system_error`: catch it first when both are handled.

## Threads and concurrency

A `basic_connection` belongs to its stream's context: construct it there or before that context runs, call
`request` from a task on that context, and call `close` there. One exchange at a time; a second concurrent
`request` throws without disturbing the first. Different connections are independent. One-shot and URL calls run
on the context given (or the one running them) and any number may run at once. A direct call blocks the calling
thread and must not run on a PACE context thread.

## Lifetime and ownership

- `basic_connection` owns its stream. The connection, its stream and the stream's context must stay alive and
  unmoved until `request` completes; destroying the connection closes it. Move it only while idle.
- `request` owns its request. The returned `response` owns its data.
- One-shot and URL calls borrow the `io_context&`, TLS settings and proxy chain. Keep the settings alive and
  unchanged until completion, including before the task starts and while it is suspended.
- A direct call borrows these objects until it returns or throws.

## Limits and defaults

| Item | Default |
|:--|:--|
| `limits` | See the [HTTP/1 page](README.md#limits-and-defaults) |
| `client_options::close_policy` | `no_wait` |
| `client_options::close_linger` | 100 ms (used by `graceful` only) |
| `client_options::allow_http2` | `true` (used by `https://` URL calls in builds with HTTP/2) |
| `client_options::proxy` | Null: connect directly |
| `client_options::tls` | Null uses system trust |
| `target` of `async_get` (endpoint form) | `/` |
| `content_type` of `post` / `async_post` | `application/octet-stream` |
| Direct call timeout (`blocking_options::timeout`) | 30 s |
| Coroutine call deadline | None beyond the caller's |
| Default `https://` trust and ALPN | System roots, verification on, ALPN `http/1.1` (and `h2`, see above) |
| Exchanges per connection at a time | 1 |

## See also

- [HTTP/1](README.md), [HTTP/1 server](server.md)
- [URL clients across HTTP/1, HTTP/2 and HTTP/3](../http/clients.md), [HTTP messages](../http/README.md)
- [TCP](../net/tcp.md), [TLS](../tls/README.md), [DNS](../dns/README.md), [`pace::run` and `blocking_options`](../runtime/run.md)
- Tutorial: [HTTP client](../../tutorial/02-http-client.md), [TLS and DNS](../../tutorial/10-tls-and-dns.md);
  guide: [HTTP recipes](../../guides/http-recipes.md)
- [RFC 9112, message body length](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3)

## Proxy connections

Set `client_options::proxy` (`.proxy = &chain`) to send a one-shot or URL call through an outbound proxy chain;
the persistent connections ignore it. The URL helpers send absolute-form requests for `http://`
origins when the final hop is an HTTP or HTTPS proxy and include proxy credentials when configured. HTTPS
origins and routes whose final hop is SOCKS use tunnels. Keep the chain alive until the request completes. [Proxy options](../proxy/README.md)
