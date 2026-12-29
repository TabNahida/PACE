# HTTP/3

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::http3` is an HTTP/3 (RFC 9114) client and server over authenticated [QUIC](../quic/README.md) connections
with ALPN `h3`. PACE implements framing and QPACK (RFC 9204). Requests and responses use the shared
`http::request` and `http::response` types in [`<pace/http.hpp>`](../http/README.md). One-shot clients return
buffered bodies. Connected clients and server routes can stream bodies.

| Header | Package config |
|:--|:--|
| `<pace/http3.hpp>` (content in `<pace/http3/protocol.hpp>`) | `http3 = true` (turns QUIC on) |

The build defines `PACE_HAS_HTTP3`. With `dns = true` the URL client resolves host names. Otherwise URLs need numeric
addresses. The C++ named module is `pace.http3`.

The module has a batch client (`async_exchange`, `async_get`) that sends requests over a QUIC connection you have
established, and a URL client (`fetch`, `get`, `post` and their `async_` forms) that opens one connection per call.

## Synopsis

```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::text("Hello over HTTP/3, " + request.target + "!");
}

int main()
{
    pace::tls::config server_config;
    server_config.identity = pace::crypto::credentials::from_pem_files("localhost.pem", "localhost-key.pem");
    server_config.alpn = {"h3"};
    pace::tls::config client_config;
    client_config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("ca.pem");
    client_config.alpn = {"h3"};

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_config);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(pace::http3::serve(listener, hello));

                    auto connection =
                        co_await pace::quic::connect(client_config, listener.local_endpoint(), "localhost");
                    std::vector<pace::http::request> requests(2);
                    requests[0].method = "GET";
                    requests[0].target = "/one";
                    requests[1].method = "GET";
                    requests[1].target = "/two";
                    auto responses =
                        co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(requests));
                    for (const auto& response : responses) // In request order.
                    {
                        std::cout << response.status << ' ' << response.body << '\n';
                    }

                    listener.close(); // serve() joins its connections and returns.
                    co_await std::move(server);
                }
            );
        }
    );
}
```

## Types

### `limits`

```cpp
struct limits
{
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_header_fields = 100;
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    std::optional<std::size_t> max_streamed_body_bytes{};
    std::size_t max_buffered_body_bytes = std::size_t{32} * 1024 * 1024;
    std::size_t max_concurrent_streams = 32;
    std::size_t max_requests_per_connection = 1000;
    std::size_t max_concurrent_handlers = 32;
    std::size_t max_informational_responses = 8;
    std::size_t max_dynamic_table_bytes = 4096;
    std::size_t max_qpack_blocked_streams = 16;
    std::size_t max_qpack_blocked_bytes = std::size_t{256} * 1024;
    std::size_t max_resets_per_window = 100;
    std::chrono::milliseconds abuse_window{1000};
    std::size_t max_control_bytes = std::size_t{64} * 1024;
};
```

Per-connection bounds on what clients and servers receive. Client calls take a `limits` directly; servers take
it as `server_options::bounds`. A peer over a limit fails its stream or connection with `http::protocol_error`.
[Limits and defaults](#limits-and-defaults) lists every field.

- `max_header_bytes`: decoded header bytes received per stream (name and value lengths plus 32 bytes per field).
  The request or final head, informational heads and trailers share this allowance.
- `max_header_fields`: header fields received per stream, counted the same way.
- `max_body_bytes`: buffered body bytes received per stream. 0 allows only empty bodies. An outgoing body is not
  limited by it.
- `max_streamed_body_bytes`: optional total bytes received per streamed body. Unset by default.
  The server batches available request data in chunks of up to 16 KiB before handing it to the streaming handler.
  QUIC flow control bounds the amount in flight.
- `max_concurrent_streams` limits active request streams per connection and sets the largest client batch.
  The peer may allow fewer streams, in which case the client opens more as credit arrives. The server allows up to 10
  additional request streams for incomplete headers and responses awaiting QUIC acknowledgement. Further
  requests receive `H3_REQUEST_REJECTED`. QUIC admits peer unidirectional streams, including control and QPACK,
  under a separate limit.
- `max_requests_per_connection`: requests over the life of a connection.
- `max_concurrent_handlers`: server handler tasks running at once on one connection; the effective cap is
  `min(max_concurrent_handlers, max_concurrent_streams)`. 1 serializes handlers.

`max_header_bytes`, `max_header_fields` and `max_requests_per_connection` must be nonzero,
`max_concurrent_streams` and `max_concurrent_handlers` must be 1–10,000, and `abuse_window` must be positive;
otherwise the call that receives the limits throws `std::invalid_argument`.

### `client_options` and `server_options`

```cpp
struct client_options
{
    const quic::transport_options* transport = nullptr;
    const proxy::chain* proxy = nullptr;
    const tls::config* tls = nullptr;
};

struct server_options
{
    limits bounds{};
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(60);
    std::optional<std::chrono::milliseconds> request_timeout = std::chrono::minutes(5);
    std::optional<std::chrono::milliseconds> send_timeout = std::chrono::seconds(60);
    bool webtransport = false;
    http::handler_error_callback on_error{};
};
```

`client_options` is the last parameter of every URL call. `tls` borrows the `https://` origin's TLS configuration.
The default uses system trust. The call sets ALPN `h3` on its own copy. Keep the original alive and unchanged
until completion. You can also use the overloads taking `configuration`. Supplying both forms or setting `tls`
on an `http://` URL throws `std::invalid_argument`. Established connections take no `client_options`.

`transport` sets the QUIC options of the origin
connection; null uses `quic::transport_options{}`. `proxy` routes the connection through a proxy chain; null
connects directly. Both are borrowed and must outlive the call. A build without the proxy module throws
`std::system_error` with `std::errc::not_supported` when `proxy` is set.

`serve`, `serve_connection`, `serve_for_handoff` and `serve_until_handoff` take a `server_options` as their last
argument:

- `bounds`: the receive limits of each connection.
- `idle_timeout`: close a connection gracefully with GOAWAY once it has had no open request stream for this
  long. The listener's QUIC idle timeout still applies.
- `request_timeout`: reset a request stream whose request has not completely arrived this long after the stream
  opened. A CONNECT request is complete with its head. A streaming handler's `body_reader` then fails with
  `http::protocol_error`.
- `send_timeout`: the longest time a response may make no progress because the peer does not read, 60 s by
  default. A request stream that has response data to send but got no flow-control credit for this long is
  reset with `H3_REQUEST_CANCELLED`; other streams continue, and a connection left without streams ends by
  `idle_timeout`. Streams that wait for connection-level credit are not stalled by themselves, since they share
  it in turns: such a stream is reset only when nothing at all was written on the connection for this long. It
  measures time without progress, not the duration of a response. The timer that checks it ticks a quarter of
  the timeout apart and runs only while a stream waits for credit, so an idle open stream costs nothing and
  expiry is found about a quarter of the timeout late at most. A peer that stops acknowledging or sends nothing
  at all is closed by QUIC loss detection and the QUIC idle timeout.
- `webtransport`: offer [WebTransport](../webtransport/README.md) (`SETTINGS_WT_ENABLED`) and hand WebTransport
  streams to their sessions; a `webtransport::accept_handler` on a `CONNECT` route accepts the sessions. Off by
  default; it needs the `webtransport` module.

An empty timeout sets no limit. A set timeout must be positive; otherwise the call throws `std::invalid_argument`.

When a server reaches `max_requests_per_connection` it sends
[GOAWAY](https://www.rfc-editor.org/rfc/rfc9114.html#section-5.2) with the first refused stream ID.
Admitted responses can finish. After they drain, the server allows one smoothed round trip (5–25 ms)
for the peer to retire the connection and rejects racing requests with `H3_REQUEST_REJECTED`.
New requests cannot extend this interval. A listener shutdown or peer GOAWAY ends it early.
The handoff APIs have separate rules when a protocol switch is pending.

### Message fields on HTTP/3

The shared message types map to HTTP/3 as they do to [HTTP/2](../http2/README.md#types): received messages have
version `"HTTP/3"`, `authority` and `target` supply `:authority` and `:path`, generated framing replaces
`Content-Length` and `Host`, connection-specific fields are rejected, trailers are supported, and HEAD, 204, 205 and 304
carry no message body. The Content-Type and Date rules are the same: a server sends `response.content_type`, or
the first Content-Type field of the response's `headers` in its place, and adds a `date` field unless `headers`
already has one. Unlike HTTP/2, the server
sets `request.early_data` when part of a request arrived as QUIC 0-RTT data, and answers 425 to an unsafe
method. The server joins Cookie fields with `; ` before dispatch. QPACK preserves
`header_field::never_index` on receive and honors it when sending. Use a streaming CONNECT route and `connection::open_tunnel()` to carry a tunnel.

### `connection` and `request_stream`

Construct `http3::connection` with an established QUIC connection that negotiated ALPN `h3`, the request
authority and optional limits. The connection parameter is `http3::transport_connection`, an alias of
`quic::connection_base`, to which a `quic::connection` converts. Move a connection only while it is idle.
Independent `request(request)` calls can run concurrently on the connection's context. A request beyond
`max_requests_per_connection` throws `std::logic_error`. The driver checks for queued
requests as soon as QUIC acknowledgments free a stream slot. Supplying an
[`http::request_stream`](../http2/README.md#connection-and-request_stream), the type HTTP/2 also uses, starts its `upload` and `receive` callbacks concurrently. The upload callback returns
an empty string at end of input. The receive callback gets the response head and a `body_reader`.
The result contains the response metadata and trailers. If the upload length is known, set `content_length`;
an upload that ends before that length throws `std::invalid_argument`.

Set `request_stream::trailers` to a callback that returns the outgoing trailer fields after upload EOF.
Set `request_stream::informational` to receive interim response heads in order before the final head.
An informational-only callback can be used with a buffered request and response. Server streaming handlers
can send up to eight such heads with `body_writer::inform()`. A client upload is not limited by
`max_body_bytes`, which bounds only received bodies.

```cpp
pace::http3::connection client(std::move(transport), "localhost");
const auto reply = co_await client.request({.method = "GET", .target = "/health"});
co_await client.close_gracefully();
```

A CONNECT request uses `open_tunnel()` to obtain an `http::tunnel`. For extended CONNECT, set
`request.connect_protocol` and a path. The client waits for the peer to advertise support (RFC 9220).
On the server, a streaming CONNECT handler uses `co_await writer.accept_tunnel()` to accept the request.
An extended CONNECT with no matching handler receives 501.
The tunnel supports independent reads, writes and write shutdown. Keep the client connection alive while
its tunnels are open. See [WebSocket over HTTP/3](../websocket/README.md#http3).

## Functions

### Batch client

```cpp
task<std::vector<http::response>> async_exchange(transport_connection transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

Send the requests of the batch on separate bidirectional streams and return the responses in request order. The
call owns `transport`, an established connection that negotiated ALPN `h3`, and closes it after the batch. The
driver services reads, writes and stream credit together. The batch must hold 1 to `max_concurrent_streams`
requests and fit `max_requests_per_connection`. A refused, reset, truncated or malformed stream fails the whole
call: there is no partial result and no retry.

```cpp
task<http::response> async_get(transport_connection transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

A batch of one `GET` of `target`. For other methods, custom headers or several requests, use `async_exchange`.

### Server

```cpp
task<void> serve_connection(transport_connection transport, http::handler handle, server_options options = {});
```

Serve one established connection that negotiated `h3`; another ALPN throws `std::invalid_argument`. A handler
exception becomes a 500 response on its stream. The call returns when the peer ends the connection, or once a
connection idle past `idle_timeout` has closed after GOAWAY. Transport errors, peer protocol errors and
cancellation propagate.

```cpp
task<void> serve(transport_listener& listener, http::handler handle, server_options options = {});
```

`transport_listener` is an alias of `quic::listener_base`.

Accept connections on `listener` and serve each one until the listener is closed or the call is cancelled; then
cancel and join every accepted connection and return normally. The listener's server context needs a certificate
and ALPN `{"h3"}`. A failed handshake or connection ends only itself; an engine failure propagates. A deadline
on the call that expires also cancels and joins the connections, then throws `std::errc::timed_out`.

The receive driver checks for stream resets and stop requests even when a stream has no new bytes.
It probes for a read when QUIC has buffered input, has received FIN, or reports an error. It parses only the bytes QUIC returns. It checks individual streams for QPACK
blocking only while at least one field section is blocked. It decodes a complete HEADERS frame directly from the
receive buffer and retains bytes when a frame is fragmented or QPACK needs a later insertion. On the server,
QPACK places regular request fields in the header map passed to the handler and decodes pseudo-fields separately.
The request owns its fields after the receive buffer is released. The server reuses a bounded number of stream
table nodes and checks for final acknowledgements only after both directions have ended.
For buffered responses with only generated fields, the server can reuse one encoded head per connection when
the status, Content-Length, short Content-Type and the second of the Date match. QUIC accepts framing and body bytes together, up to
the available stream credit and packet space, and attaches FIN when it accepts the last byte.
[HTTP/3 server measurements](../../performance/protocols.md#http3-server-throughput)

### Application streams after one request

```cpp
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    transport_connection transport, std::string authority, http::request outgoing, limits bounds = {});
task<std::optional<handed_off_connection>> serve_for_handoff(transport_connection transport, http::handler handle,
                                                             server_options options = {});
task<std::optional<handed_off_connection>> serve_until_handoff(transport_connection transport, http::handler handle,
                                                               server_options options = {});
```

When both peers agree to switch protocols after one successful HTTP/3 request, use
`exchange_for_handoff` (which takes `limits`) on the client and `serve_for_handoff` (which takes
`server_options`) on the server. The client receives
the HTTP response and an optional `handed_off_connection`. The server receives an optional handoff
after the response has been acknowledged. A 2xx status enables the handoff. Other statuses,
including 425 for an unsafe early request, end the exchange without opening application streams.

Keep the handoff object alive throughout the application exchange. It owns the HTTP/3 streams
already accepted and the original QUIC transport. After the response the client uses
`handoff->transport().open_stream()` and the server accepts the new bidirectional stream. The
application owns subsequent framing and any peer unidirectional streams arriving after the switch.
Destroying the handoff object leaves HTTP/3's control and QPACK streams open without resetting them, since a peer
closes the connection when one of them ends (`H3_CLOSED_CRITICAL_STREAM`); data that arrives on them later is
discarded.

A server switches only once the switching response has been acknowledged. If the peer resets or stops that request
stream first, or `send_timeout` resets it, the server closes the connection and returns `std::nullopt`; the peer's
resets and STOP_SENDINGs are still observed while the server waits, although nothing else is read.

QUIC DATAGRAMs belong to the application across the switch. The handoff calls omit `SETTINGS_H3_DATAGRAM`
so the peer's HTTP/3 layer leaves the application's queue alone. A DATAGRAM the peer sends right after the response,
while the call still waits for the acknowledgement or the end of its stream, stays in the connection's queue for
`handoff->transport().receive_datagram()`.

`serve_until_handoff` serves a connection that both browsers and the application protocol's clients reach, as a
protocol that authenticates over HTTP/3 and hides behind an ordinary web site does (Hysteria 2). It serves like
`serve_connection`: any number of concurrent requests, streaming handlers and CONNECT tunnels, the usual timeouts.
A buffered handler switches the connection by returning a 2xx response with `http::response::handoff` set;
unmarked 2xx responses, and marked responses with another status, are ordinary responses. Once the marked response
has been acknowledged, the call returns the connection:

```cpp
auto handoff = co_await pace::http3::serve_until_handoff(
    std::move(connection),
    [](pace::http::request request) -> pace::task<pace::http::response>
    {
        if (request.method == "POST" && request.target == "/auth" && authenticated(request))
        {
            co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
        }
        co_return co_await masquerade(std::move(request)); // an ordinary web site
    });
if (handoff)
{
    // Application streams and DATAGRAMs on handoff->transport().
}
```

At the switch the server stops reading from the connection. Request streams the client opens later stay in the
connection's queue for the application. Like `serve_for_handoff`, this server reserves QUIC
DATAGRAMs for the application from the start. Before the switch, datagram tunnels use DATAGRAM capsules on their
request streams. The switch takes effect once the batch of handler results that holds
the marked response has been processed: responses completed in the same batch are ordinary ones. Requests still in
progress then are cancelled with their handlers, and their streams reset with `H3_REQUEST_CANCELLED`, as are request
streams whose head has not arrived; responses that are already complete are still delivered before the call returns.
The call also waits for the cancelled handlers to return, so a handler that ignores cancellation delays it.
No GOAWAY is sent: the HTTP/3 control and QPACK streams stay open with the `handed_off_connection`. The request
limit still applies, but once `max_requests_per_connection` requests have been accepted, the GOAWAY that drains the
connection waits until no buffered request that may still switch is in progress; it is sent, as by `serve_connection`,
only when none switched. Until then further requests are refused with `H3_REQUEST_REJECTED`. The call returns
`std::nullopt` when the connection ends without a switch, because the peer closed it or it stayed idle past
`idle_timeout` (closed after GOAWAY). Errors and cancellation propagate as from `serve_connection`. WebTransport is
not offered: `options.webtransport` throws `std::invalid_argument`. After the switch, client-initiated bidirectional
streams belong to the application alone; HTTP/3 requests and application streams do not share the connection
afterwards (a hook that claims streams by their first frame type, as quic-go's stream hijacker does, is not
provided).

#### Borrowing a typed connection

```cpp
template <class Policies>
task<std::pair<http::response, std::optional<handed_off_connection>>> exchange_for_handoff(
    quic::basic_connection<Policies>& transport, std::string authority, http::request outgoing, limits bounds = {});
template <class Policies>
task<std::optional<handed_off_connection>> serve_for_handoff(quic::basic_connection<Policies>& transport,
                                                             http::handler handle, server_options options = {});
template <class Policies>
task<std::optional<handed_off_connection>> serve_until_handoff(quic::basic_connection<Policies>& transport,
                                                               http::handler handle, server_options options = {});
template <class Policies>
task<void> serve_connection(quic::basic_connection<Policies>& transport, http::handler handle,
                            server_options options = {});
```

Passing a `quic::basic_connection<Policies>` as an lvalue borrows it instead of moving it into the call, so the
caller keeps the connection's type: it can feed a connection on an `io::injected` port with `inject()` while the
exchange runs, since the handshake and the response arrive that way, and reach `congestion()` afterwards, for
example to select a controller from a bandwidth the HTTP exchange negotiated. The returned `handed_off_connection`
then refers to the caller's connection (`&handoff->transport() == &connection`) and keeps only the HTTP/3 streams.
The connection must outlive the call and the `handed_off_connection`, and must not be moved meanwhile:
`handoff->transport()` refers to it and dangles once it moves. The `handed_off_connection` may be destroyed before
the connection, which stays usable (the HTTP/3 streams it held stay open). The calls otherwise behave as the owning
ones; a failed exchange still closes the connection.

### URL client

```cpp
task<http::response> async_fetch(io_context& io, std::string url, http::request outgoing, limits bounds = {},
                                 client_options options = {});
task<http::response> async_get(io_context& io, std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(io_context& io, std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {},
                                client_options options = {});
task<http::response> async_fetch(std::string url, http::request outgoing, limits bounds = {},
                                 client_options options = {});
task<http::response> async_get(std::string url, limits bounds = {}, client_options options = {});
task<http::response> async_post(std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {},
                                client_options options = {});
[[nodiscard]] http::response fetch(std::string url, http::request outgoing, blocking_options wait = {},
                                   limits bounds = {}, client_options options = {});
[[nodiscard]] http::response get(std::string url, blocking_options wait = {}, limits bounds = {},
                                 client_options options = {});
[[nodiscard]] http::response post(std::string url, std::string body,
                                  std::string content_type = "application/octet-stream", blocking_options wait = {},
                                  limits bounds = {}, client_options options = {});

// The client copies the TLS configuration and sets ALPN to {"h3"}.
task<http::response> async_fetch(io_context& io, const tls::config& configuration, std::string url,
                                 http::request outgoing, limits bounds = {}, client_options options = {});
task<http::response> async_get(io_context& io, const tls::config& configuration, std::string url,
                               limits bounds = {}, client_options options = {});
[[nodiscard]] http::response fetch(const tls::config& configuration, std::string url, http::request outgoing,
                                   blocking_options wait = {}, limits bounds = {}, client_options options = {});
[[nodiscard]] http::response get(const tls::config& configuration, std::string url, blocking_options wait = {},
                                 limits bounds = {}, client_options options = {});
```

Each call sends one request on the winning QUIC connection and returns its response. Only `https://` URLs are
accepted. The default is system trust. A `tls::config` supplies trust, pins, verification callbacks, ECH, tickets,
client credentials and key logging. The URL client sets ALPN to `h3`. On the server, pass a `tls::config` with
ALPN `{"h3"}` to `quic::listen`. Set `client_auth = pace::tls::client_authentication::require` there for mutual
TLS. [Client certificates](../tls/README.md#client-certificates)

Set `client_options::transport` for origin QUIC settings such as a version restriction. The options are
borrowed until the call completes. Reuse the options to share the address-validation token cache across calls.
`configuration` must outlive the call, and `io` the returned task.
With DNS enabled, direct connections to a hostname race IPv6 and IPv4 QUIC handshakes. While an attempt is
pending, the next starts after 250 ms if another address is available. Numeric addresses bypass DNS.
These calls share their URL, request and deadline rules with the other URL clients; see
[URL clients](../http/clients.md). The blocking forms run on a private context and throw `std::logic_error` when
called inside a PACE context.

### HTTP/3 with the unified client

Use [`http::client`](../http/clients.md#http3-discovery-and-fallback) to discover HTTP/3 through Alt-Svc or
HTTPS records. The pool races ready connections, so QUIC needs enough stream credit to open the control
and QPACK streams. QUIC's TLS inherits the TCP trust policy when it can apply the same
settings. The pool uses TCP when it cannot carry the policy unless the caller supplies `http3_tls`. DNS-only ECH bindings require an ECH-capable route. The pool authenticates alternatives
using the original HTTPS host and can retry eligible requests on TCP after a QUIC failure or HTTP 421.
Set `pool_options::http3_transport` for the pool's origin QUIC settings.
[DNS over HTTPS](../dns/README.md#dns-over-https) also supports reusable HTTP/3 connections and limits
the time spent waiting for initial stream credit.


## Errors

Set `server_options::on_error` to install a [handler error callback](../http/README.md). The defaults follow.

| Condition | Exception |
|:--|:--|
| Invalid `limits` or `server_options`, connection without ALPN `h3`, empty authority, empty or oversized batch, invalid request or outgoing header, `CONNECT` in a batch, non-`https` URL | `std::invalid_argument` |
| Outgoing headers over `max_header_bytes` or `max_header_fields`, an upload shorter than its `content_length` | `std::invalid_argument` |
| Peer refused an unprocessed request with `H3_REQUEST_REJECTED` or GOAWAY | `http::request_refused`, derived from `http::protocol_error` |
| Peer protocol error, malformed message, reset or incomplete stream, excess peer streams | `http::protocol_error` |
| Received data over a limit | `http::protocol_error` with `std::errc::message_size` |
| Request beyond `max_requests_per_connection` on a `connection` | `std::logic_error` |
| Cancellation, or the context stopped | `std::system_error` with `std::errc::operation_canceled` |
| QUIC failures | as listed for [QUIC](../quic/README.md#errors) |

`http::protocol_error` derives from `std::system_error`. Its code compares equal to `std::errc::protocol_error`,
or to `std::errc::message_size` when the peer exceeded a limit. Catch it before `std::system_error`.

A handler failure before sending headers produces a `500 Internal Server Error` response for its stream. `serve()` isolates accepted
connections; `serve_connection()` and `async_exchange()` propagate their errors.

## Threads and concurrency

- All calls run on the context that owns the QUIC connection. One driver coroutine per connection owns the HTTP/3 engine
  and the QUIC streams and waits on QUIC events, never on fixed sleeps.
- Within one connection, completed requests run their handlers concurrently, up to
  `min(max_concurrent_handlers, max_concurrent_streams)`. Handler results enter a bounded queue and wake the
  driver explicitly. A handler waiting for asynchronous I/O does not block protocol progress or other streams;
  synchronous work in a handler blocks the context. Shared handler state must tolerate coroutine interleaving.
- The server starts buffered handlers in the dispatch turn. If the handler completes immediately, its response
  can enter the QUIC send queue in that turn. A suspended handler retains its concurrency slot until it exits.
- Responses may complete out of order; batch results keep request order.

## Lifetime and ownership

- `async_exchange`, `async_get`, `serve_connection` and the URL client own their connection and close it before
  completing: they return once the CONNECTION_CLOSE has been written to the socket, or after a 100 ms linger if the
  socket cannot take it, so it is sent even when the context stops right after the call. Through a `masque://`
  proxy, the URL client also closes its HTTP/3 connection to the proxy gracefully, within the same linger.
- `serve()` borrows `listener`, which must outlive the call. Closing the listener cancels and joins every accepted
  connection before `serve()` returns.
- Each connection opens its own control stream and QPACK encoder and decoder streams. Response bodies stay alive
  until QUIC has accepted them.
- When a connection ends, queued requests are dropped and running handlers are cancelled and joined before the call
  returns. PACE waits inside a handler observe that cancellation automatically; custom awaiters must take part in
  [cancellation](../runtime/structured-concurrency.md).

## Limits and defaults

| Setting | Default | Bounds |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB per stream, headers and trailers together | 1 byte–16 MiB |
| `max_header_fields` | 100 per stream | nonzero |
| `max_body_bytes` | 1 MiB received per stream | 0 = empty bodies only |
| `max_streamed_body_bytes` | Unset | total received per streamed body |
| `max_buffered_body_bytes` | 32 MiB of incoming body data per connection | 0 = empty buffered bodies only |
| `max_concurrent_streams` | 32 | 1–10,000 |
| `max_requests_per_connection` | 1,000 | nonzero |
| `max_concurrent_handlers` | 32 | 1–10,000 |
| `max_informational_responses` | 8 | Informational heads per request |
| `max_dynamic_table_bytes` | 4 KiB per direction | 0–1 MiB; 0 disables dynamic QPACK compression |
| `max_qpack_blocked_streams` | 16 | capped by the concurrent stream limit |
| `max_qpack_blocked_bytes` | 256 KiB per connection | 0 = no retained field sections |
| `max_resets_per_window` | 100 | peer-induced stream resets and refusals in each `abuse_window` |
| `abuse_window` | 1 second | positive |
| `max_control_bytes` | 64 KiB | 256 bytes–16 MiB |
| URL client trust | System store, ALPN `h3` | |

PACE sends and receives dynamic QPACK instructions. It resets only the affected stream with
`H3_EXCESSIVE_LOAD` when its local blocked-byte budget is full. Exceeding the advertised blocked-stream count
is a connection error.

PACE uses the Priority field and PRIORITY_UPDATE (RFC 9218) to schedule responses, giving waiting
lower-priority streams a turn every 64 KiB. Updates for retired streams are ignored.

Reaching the server's request limit sends GOAWAY and drains accepted streams, including delivery of their
response FINs. The client stops opening streams after GOAWAY and cancels the streams the server refused.
`connection::close_gracefully()` drains the client's requests, sends a client GOAWAY and closes the connection; it
completes once the CONNECTION_CLOSE has been written to the socket. When it is cancelled first, for example by a
deadline shorter than the peer's round trip, it closes at once and still waits up to 100 ms for that packet to be
written before the cancellation propagates.
`http::client` can retry a buffered request rejected by a peer reset once on another connection.
GOAWAY refusals on submitted streams, explicit connections and one-shot calls report
`http::request_refused`. For batches, this result describes a single stream. Replay each request
according to its own safety requirements.
The shared router uses authority and QUIC SNI for virtual hosts and returns 421 if they select different hosts.

[Streaming routes](../http/router.md) apply stream flow control to request reads and response writes. A peer
`STOP_SENDING(H3_NO_ERROR)` ends the upload while the client reads the response through FIN. Otherwise a
one-shot client waits for its upload to finish even if the response arrives first. An early rejection by a
streaming server handler requests that the client stop sending.

A request reset cancels its handler and keeps any buffered body charged until the handler exits. A handler failure
before sending its head returns 500 on that stream. After the head, a failure resets the stream with
`H3_INTERNAL_ERROR`. Cancellation uses `H3_REQUEST_CANCELLED`. A successful CONNECT carries tunnel bytes in
DATA frames. A later HEADERS frame is a protocol error. Use
[`http::client`](../http/clients.md#per-origin-connections) to reuse and multiplex connections across calls.

The server accepts MAX_PUSH_ID but does not implement server push. For
[WebTransport](../webtransport/README.md), enable `server_options::webtransport` and QUIC DATAGRAM
support, then register `webtransport::accept_handler` on a CONNECT route.

## See also

- [QUIC](../quic/README.md), the transport
- [HTTP messages and handlers](../http/README.md), [routing](../http/router.md), [URL clients](../http/clients.md)
- [HTTP/2](../http2/README.md), [protocol tuning](../../guides/protocol-tuning.md)
- [WebTransport](../webtransport/README.md), [CONNECT-IP](../proxy/connect-ip.md)
- Tutorial: [QUIC and HTTP/3](../../tutorial/13-quic-and-http3.md)
- [Runnable example](../../../examples/tutorial_http3.cpp)
- [RFC 9114](https://www.rfc-editor.org/rfc/rfc9114), [RFC 9204](https://www.rfc-editor.org/rfc/rfc9204)

## Proxy connections

Set `client_options::proxy` to `&chain` in a URL call to carry QUIC packets through SOCKS5 UDP ASSOCIATE or
CONNECT-UDP. The tunnel must carry at least 1,200 bytes of UDP payload in each direction. [Proxy options](../proxy/README.md)

`connection::open_datagrams(request)` opens an extended CONNECT that carries RFC 9297 HTTP Datagrams.
Use `body_writer::accept_datagrams()` in the streaming handler. `datagram_tunnel::send(bytes)` takes a `std::span<const std::byte>`; `receive()` returns the next datagram as an
owned `std::vector<std::byte>`, or `std::nullopt` at the end of the tunnel. Outside the handoff calls, a QUIC
connection that negotiated DATAGRAM frames offers `SETTINGS_H3_DATAGRAM` to the
peer. To disable them, set `quic::transport_options::max_datagram_frame_size` to 0; datagrams then travel as
DATAGRAM capsules on the request stream. Both sides can receive DATAGRAM capsules on the stream.
`max_payload_size()` accounts for the Quarter Stream ID on QUIC DATAGRAM. Capsule parsing starts after
a successful CONNECT response. When the extension requires a `Capsule-Protocol` advertisement, the header must
be a valid Structured Field Boolean true. The parser ignores well-formed parameters and skips unknown capsule
types incrementally. A malformed capsule fails `datagram_tunnel::receive()` with `http::protocol_error`
and resets the affected stream with `H3_MESSAGE_ERROR`. A datagram for an active request without datagram
semantics resets that stream with `H3_DATAGRAM_ERROR`. A datagram that arrives together with the reset or end of
its stream, or with the connection's close, still reaches the tunnel before it ends. GOAWAY closes active datagram
tunnels without counting the resulting local resets against the peer budget. See [CONNECT-UDP](../../guides/connect-udp.md).
