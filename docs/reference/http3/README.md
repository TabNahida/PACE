# HTTP/3

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::http3` is an HTTP/3 (RFC 9114) client and server over authenticated [QUIC](../quic/README.md) connections
with ALPN `h3`. PACE implements framing and QPACK (RFC 9204). Requests and responses use the shared
`http::request` and `http::response` types in [`<pace/http.hpp>`](../http/README.md). One-shot clients return
buffered bodies. Connected clients and server routes can stream bodies.

| Header | Package config |
|:--|:--|
| `<pace/http3.hpp>` | `http3 = true` (turns QUIC on) |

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
    std::size_t max_concurrent_streams = 32;
    std::size_t max_requests_per_connection = 1000;
    std::size_t max_concurrent_handlers = 32;
    std::optional<std::size_t> max_streamed_body_bytes{};
};
```

Per-connection bounds, applied to incoming and outgoing messages by clients and servers. Every function takes a
`limits` as its last argument.

- `max_header_bytes`: decoded header bytes per stream (name and value lengths plus 32 bytes per field). Initial
  headers and trailers share this allowance.
- `max_header_fields`: header fields per stream.
- `max_body_bytes`: buffered body per stream, in each direction. 0 allows only empty bodies.
- `max_streamed_body_bytes`: optional total streamed bytes per direction on a streaming route. Unset by default.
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

`max_header_bytes`, `max_header_fields` and `max_requests_per_connection` must be nonzero;
`max_concurrent_streams` and `max_concurrent_handlers` must be 1–10,000.

### Message fields on HTTP/3

The shared message types map to HTTP/3 as they do to [HTTP/2](../http2/README.md#types): received messages have
version `"HTTP/3"`, `authority` and `target` supply `:authority` and `:path`, generated framing replaces
`Content-Length` and `Host`, connection-specific fields are rejected, trailers are supported, and HEAD, 204, 205 and 304
carry no message body. The server joins Cookie fields with `; ` before dispatch. QPACK preserves
`header_field::never_index` on receive and honors it when sending. Use a streaming CONNECT route and `connection::open_tunnel()` to carry a tunnel.

### `connection` and `request_stream`

Construct `http3::connection` with an established QUIC connection, the request authority and optional limits.
Independent `request(request)` calls can run concurrently on the connection's context. The driver checks for queued
requests as soon as QUIC acknowledgments free a stream slot. Supplying a
`request_stream` starts its `upload` and `receive` callbacks concurrently. The upload callback returns
an empty string at end of input. The receive callback gets the response head and a `body_reader`.
The result contains the response metadata and trailers. If the upload length is known, set `content_length`.

Set `request_stream::trailers` to a callback that returns the outgoing trailer fields after upload EOF.
Set `request_stream::informational` to receive interim response heads in order before the final head.
An informational-only callback can be used with a buffered request and response. Server streaming handlers
can send up to eight such heads with `body_writer::inform()`. Set `limits::max_request_body_bytes` to
override the buffered client upload limit independently of `max_body_bytes`.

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
task<std::vector<http::response>> async_exchange(quic::connection transport, std::string authority,
                                                 std::vector<http::request> requests, limits bounds = {});
```

Send the requests of the batch on separate bidirectional streams and return the responses in request order. The
call owns `transport`, an established connection that negotiated ALPN `h3`, and closes it after the batch. The
driver services reads, writes and stream credit together. The batch must hold 1 to `max_concurrent_streams`
requests and fit `max_requests_per_connection`. A refused, reset, truncated or malformed stream fails the whole
call: there is no partial result and no retry.

```cpp
task<http::response> async_get(quic::connection transport, std::string authority, std::string target = "/",
                               limits bounds = {});
```

A batch of one `GET` of `target`. For other methods, custom headers or several requests, use `async_exchange`.

### Server

```cpp
task<void> serve_connection(quic::connection transport, http::handler handle, limits bounds = {});
```

Serve one established connection that negotiated `h3` until the peer finishes or the connection fails. Errors and
cancellation propagate.

```cpp
task<void> serve(quic::listener& listener, http::handler handle, limits bounds = {});
```

Accept connections on `listener` and serve each one until the listener is closed or the call is canceled; then
cancel and join every accepted connection and return normally. The listener's server context needs a certificate
and ALPN `{"h3"}`. A failed handshake or connection ends only itself; an engine failure propagates. A deadline
on the call that expires also cancels and joins the connections, then throws `std::errc::timed_out`.

The receive driver parses only the prefix filled by QUIC. It checks individual streams for QPACK
blocking only while at least one field section is blocked.
[HTTP/3 server measurements](../../performance/protocols.md#http3-server-throughput)

### Application streams after one request

When both peers agree to switch protocols after one successful HTTP/3 request, use
`exchange_for_handoff` on the client and `serve_for_handoff` on the server. The client receives
the HTTP response and an optional `handed_off_connection`. The server receives an optional handoff
after the response has been acknowledged. A 2xx status enables the handoff. Other statuses,
including 425 for an unsafe early request, end the exchange without opening application streams.

Keep the handoff object alive throughout the application exchange. It owns the HTTP/3 streams
already accepted and the original QUIC transport. After the response the client uses
`handoff->transport.open_stream()` and the server accepts the new bidirectional stream. The
application owns subsequent framing and any peer unidirectional streams arriving after the switch.

### URL client

```cpp
task<http::response> async_fetch(io_context&, std::string url, http::request, limits bounds = {});
task<http::response> async_get(io_context& io, std::string url, limits bounds = {});
task<http::response> async_post(io_context& io, std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {});
task<http::response> async_fetch(std::string url, http::request request, limits bounds = {});
task<http::response> async_get(std::string url, limits bounds = {});
task<http::response> async_post(std::string url, std::string body,
                                std::string content_type = "application/octet-stream", limits bounds = {});
http::response fetch(std::string url, http::request request, blocking_options wait = {}, limits bounds = {});
http::response get(std::string url, blocking_options wait = {}, limits bounds = {});
http::response post(std::string url, std::string body, std::string content_type = "application/octet-stream",
                    blocking_options wait = {}, limits bounds = {});

// The client copies the TLS configuration and sets ALPN to {"h3"}.
task<http::response> async_fetch(io_context&, const tls::config& settings, std::string url, http::request,
                                 limits bounds = {});
task<http::response> async_get(io_context& io, const tls::config& settings, std::string url, limits bounds = {});
http::response fetch(const tls::config& settings, std::string url, http::request request,
                     blocking_options wait = {}, limits bounds = {});
http::response get(const tls::config& settings, std::string url, blocking_options wait = {}, limits bounds = {});
```

Each call sends one request on the winning QUIC connection and returns its response. Only `https://` URLs are
accepted. The default is system trust. A `tls::config` supplies trust, pins, verification callbacks, ECH, tickets,
client credentials and key logging. The URL client sets ALPN to `h3`. On the server, pass a `tls::config` with
ALPN `{"h3"}` to `quic::listen`. Set `client_auth = pace::tls::client_authentication::require` there for mutual
TLS. [Client certificates](../tls/README.md#client-certificates)

Set `limits::quic_transport` for origin QUIC settings such as a version restriction. The options are borrowed
until the call completes. Reuse the options to share the address-validation token cache across calls.
Hostname URLs race IPv6 and IPv4 QUIC handshakes with a 250 ms connection attempt delay. These
calls share their URL, request and deadline rules with the other URL clients; see
[URL clients](../http/clients.md). The blocking forms run on a private context and throw `std::logic_error` when
called inside a PACE context.

### HTTP/3 with the unified client

Use [`http::client`](../http/clients.md#http3-discovery-and-fallback) to discover HTTP/3 through Alt-Svc or
HTTPS records. The pool races ready connections, so QUIC needs enough stream credit to open the control
and QPACK streams. The native QUIC TLS backend inherits the TCP trust policy when it can apply the same
settings. The pool uses TCP when it cannot carry the policy unless the caller supplies `http3_tls`. DNS-only ECH bindings require an ECH-capable route. The pool authenticates alternatives
using the original HTTPS host and can retry eligible requests on TCP after a QUIC failure or HTTP 421.
Set `pool_options::http3_transport` for the pool's origin QUIC settings.
[DNS over HTTPS](../dns/README.md#dns-over-https) also supports reusable HTTP/3 connections and limits
the time spent waiting for initial stream credit.


## Errors

| Condition | Exception |
|:--|:--|
| Invalid `limits`, connection without ALPN `h3`, empty authority, empty or oversized batch, invalid request or outgoing header, `CONNECT`, non-`https` URL | `std::invalid_argument` |
| Headers or body over the limits | `std::length_error` for the affected client request |
| Peer refused an unprocessed request with `H3_REQUEST_REJECTED` or GOAWAY | `http::request_refused`, derived from `http::protocol_error` |
| Peer protocol error, malformed message, reset or incomplete stream, excess peer streams | `http::protocol_error` |
| Cancellation, or the context stopped | `std::system_error` with `std::errc::operation_canceled` |
| QUIC failures | as listed for [QUIC](../quic/README.md#errors) |

A handler failure before sending headers produces a `500 Internal Server Error` response for its stream. `serve()` isolates accepted
connections; `serve_connection()` and `async_exchange()` propagate their errors.

## Threads and concurrency

- All calls run on the context that owns the QUIC connection. One driver coroutine per connection owns the HTTP/3 engine
  and the QUIC streams and waits on QUIC events, never on fixed sleeps.
- Within one connection, completed requests run their handlers concurrently, up to
  `min(max_concurrent_handlers, max_concurrent_streams)`. Handler results enter a bounded queue and wake the
  driver explicitly. A handler waiting for asynchronous I/O does not block protocol progress or other streams;
  synchronous work in a handler blocks the context. Shared handler state must tolerate coroutine interleaving.
- Responses may complete out of order; batch results keep request order.

## Lifetime and ownership

- `async_exchange`, `async_get`, `serve_connection` and the URL client own their connection and close it before
  completing.
- `serve()` borrows `listener`, which must outlive the call. Closing the listener cancels and joins every accepted
  connection before `serve()` returns.
- Each connection opens its own control stream and QPACK encoder and decoder streams. Response bodies stay alive
  until QUIC has accepted them.
- When a connection ends, queued requests are dropped and running handlers are canceled and joined before the call
  returns. PACE waits inside a handler observe that cancellation automatically; custom awaiters must take part in
  [cancellation](../runtime/structured-concurrency.md).

## Limits and defaults

| Setting | Default | Bounds |
|:--|--:|:--|
| `max_header_bytes` | 16 KiB per stream, headers and trailers together | 1 byte–16 MiB |
| `max_header_fields` | 100 per stream | nonzero |
| `max_body_bytes` | 1 MiB per stream and direction | 0 = empty bodies only |
| `max_informational_responses` | 8 | Informational heads per request |
| `max_concurrent_streams` | 32 | 1–10,000 |
| `max_requests_per_connection` | 1,000 | nonzero |
| `max_concurrent_handlers` | 32 | 1–10,000 |
| `max_buffered_body_bytes` | 32 MiB of incoming body data per connection | 0 = empty buffered bodies only |
| `max_qpack_table_bytes` | 4 KiB per direction | 0–1 MiB |
| `max_qpack_blocked_streams` | 16 | capped by the concurrent stream limit |
| `max_qpack_blocked_bytes` | 256 KiB per connection | 0 = no retained field sections |
| `max_control_bytes` | 64 KiB | 256 bytes–16 MiB |
| `max_peer_resets_per_second` | 100 | peer resets and refusals |
| URL client trust | System store, ALPN `h3` | |

The native engine sends and receives dynamic QPACK instructions. It resets only the affected stream with
`H3_EXCESSIVE_LOAD` when its local blocked-byte budget is full. Exceeding the advertised blocked-stream count
is a connection error.

PACE uses the Priority field and PRIORITY_UPDATE (RFC 9218) to schedule responses, giving waiting
lower-priority streams a turn every 64 KiB. Updates for retired streams are ignored.

Reaching the server's request limit sends GOAWAY and drains accepted streams, including delivery of their
response FINs. The client stops opening streams after GOAWAY and cancels the streams the server refused.
`connection::close_gracefully()` drains the client's requests and sends a client GOAWAY.
`http::client` can retry a buffered request rejected by a peer reset once on another connection.
GOAWAY refusals on submitted streams, explicit connections and one-shot calls report
`http::request_refused`. For batches, this result describes a single stream. Replay each request
according to its own safety requirements.
The shared router uses authority and QUIC SNI for virtual hosts and returns 421 if they select different hosts.

[Streaming routes](../http/router.md) apply stream flow control to request reads and response writes. A peer
`STOP_SENDING(H3_NO_ERROR)` ends the upload while the client reads the response through FIN. Otherwise a
one-shot client waits for its upload to finish even if the response arrives first. An early rejection by a
streaming server handler requests that the client stop sending when the QUIC backend supports it.

A request reset cancels its handler and keeps any buffered body charged until the handler exits. A handler failure
before sending its head returns 500 on that stream. After the head, a failure resets the stream with
`H3_INTERNAL_ERROR`. Cancellation uses `H3_REQUEST_CANCELLED`. A successful CONNECT carries tunnel bytes in
DATA frames. A later HEADERS frame is a protocol error. Use
[`http::client`](../http/clients.md#per-origin-connections) to reuse and multiplex connections across calls.

The server accepts MAX_PUSH_ID. Server push and WebTransport are unsupported.

## See also

- [QUIC](../quic/README.md), the transport
- [HTTP messages and handlers](../http/README.md), [routing](../http/router.md), [URL clients](../http/clients.md)
- [HTTP/2](../http2/README.md), [protocol tuning](../../guides/protocol-tuning.md)
- Tutorial: [QUIC and HTTP/3](../../tutorial/13-quic-and-http3.md)
- [Runnable example](../../../examples/tutorial_http3.cpp)
- [RFC 9114](https://www.rfc-editor.org/rfc/rfc9114), [RFC 9204](https://www.rfc-editor.org/rfc/rfc9204)

## Proxy connections

Set `.proxy = &chain` in the URL client limits to carry QUIC packets through SOCKS5 UDP ASSOCIATE or
CONNECT-UDP. The tunnel must carry at least 1,200 bytes of UDP payload in each direction. [Proxy options](../proxy/README.md)

`connection::open_datagrams(request)` opens an extended CONNECT that carries RFC 9297 HTTP Datagrams.
Use `body_writer::accept_datagrams()` in the streaming handler. `datagram_tunnel::send(bytes)` takes a `std::span<const std::byte>`; `receive()` returns the next datagram as an
owned `std::vector<std::byte>`, or `std::nullopt` at the end of the tunnel. Both HTTP/3 engines negotiate
`SETTINGS_H3_DATAGRAM` with the peer when the QUIC transport supports DATAGRAM. Set
`limits::enable_datagrams = false` to use capsules. Both sides can receive DATAGRAM capsules on the stream.
`max_payload_size()` accounts for the Quarter Stream ID on QUIC DATAGRAM. Capsule parsing starts after
a successful CONNECT response. When the extension requires a `Capsule-Protocol` advertisement, the header must
be a valid Structured Field Boolean true. The parser ignores well-formed parameters and skips unknown capsule
types incrementally. A malformed capsule fails `datagram_tunnel::receive()` with `http::protocol_error`
and resets the affected stream with `H3_MESSAGE_ERROR`. A datagram for an active request without datagram
semantics resets that stream with `H3_DATAGRAM_ERROR`. GOAWAY closes active datagram tunnels without
counting the resulting local resets against the peer budget. See [CONNECT-UDP](../../guides/connect-udp.md).
