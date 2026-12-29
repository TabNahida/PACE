# WebTransport

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`pace::webtransport` implements WebTransport over HTTP/3
([draft-ietf-webtrans-http3-17](https://datatracker.ietf.org/doc/draft-ietf-webtrans-http3/)): a session opened by
an extended CONNECT ([RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)) with `:protocol` `webtransport-h3`, in which
both sides open bidirectional and unidirectional streams and exchange unreliable datagrams
([RFC 9297](https://www.rfc-editor.org/rfc/rfc9297) HTTP Datagrams in QUIC DATAGRAM frames). A server accepts
sessions on a route of an HTTP/3 server; a client connects to an `https://` URL.

| Header | Package config |
|:--|:--|
| `<pace/webtransport.hpp>` (content in `<pace/webtransport/session.hpp>`) | `webtransport` (on by default), built when `http3 = true` |

The module defines `PACE_HAS_WEBTRANSPORT`; its library is `pace_webtransport` and its C++ named module
`pace.webtransport`. Build option `--webtransport=n` leaves it out; HTTP/3 then neither offers nor recognises
WebTransport.

Draft 17 is implemented. The wire format of drafts 15 and 16 is the same apart from the code point of
`SETTINGS_WT_ENABLED`, so PACE sends and accepts both code points (draft 17 section 7.1), and accepts the older
`:protocol` token `webtransport` from clients. WebTransport over HTTP/2 is not implemented; see
[Not implemented](#not-implemented).

## Synopsis

```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

// Echo every bidirectional stream and every datagram of a session until the client closes it.
pace::task<void> echo(pace::webtransport::session& session)
{
    for (;;)
    {
        auto stream = co_await session.accept_stream(); // throws once the session has ended
        std::array<std::byte, 4096> buffer{};
        while (const auto count = co_await stream.read_some(buffer))
        {
            co_await stream.write_all(std::span(buffer).first(count));
        }
        stream.finish_write();
    }
}

pace::task<void> serve()
{
    pace::tls::config security;
    security.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    security.alpn = {"h3"};
    auto listener = pace::quic::listen({"127.0.0.1", 4433}, security);
    pace::http::router routes;
    routes.add("CONNECT", "/echo", pace::webtransport::accept_handler(echo, {.protocols = {"echo/1"}}));
    pace::http3::server_options options;
    options.webtransport = true; // advertise SETTINGS_WT_ENABLED
    co_await pace::http3::serve(listener, routes, options);
}

pace::task<void> client()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    auto session = co_await pace::webtransport::connect(
        "https://localhost:4433/echo",
        {.tls = &trust, .protocols = {"echo/1"}}
    );
    auto stream = co_await session.open_stream();
    co_await stream.write_all(pace::as_bytes("hello"));
    stream.finish_write();
    (void)co_await session.send_datagram(pace::as_bytes("ping"));
    co_await session.close(0, "done"); // WT_CLOSE_SESSION, then the connection closes
    (void)co_await session.closed();
}

int main()
{
    pace::run(serve);
}
```

## Server

An HTTP/3 server offers WebTransport when its `http3::server_options::webtransport` is set (on `http::app`, set it in
`http3_listen_options::server`). It then sends `SETTINGS_WT_ENABLED` (both code points) beside
`SETTINGS_ENABLE_CONNECT_PROTOCOL` and `SETTINGS_H3_DATAGRAM`; recognises WebTransport streams the client opens; and
holds WebTransport requests until the client's SETTINGS have arrived (section 3.1), for at most `request_timeout`. A
connection that did not negotiate QUIC DATAGRAM frames does not offer WebTransport.

`accept_handler(handle, options)` returns an `http::handler` for a `CONNECT` route; `handle` is a `session_handler`,
`std::function<task<void>(session&)>`. For each request it checks, in order:

| Check | Failure |
|:--|:--|
| HTTP/3 | 501 (HTTP/1.1 and HTTP/2) |
| Extended CONNECT with `:protocol` `webtransport-h3` (or `webtransport`), no content | 400 |
| The server offers WebTransport (`server_options::webtransport`) | 501 |
| The client enabled HTTP Datagrams (`SETTINGS_H3_DATAGRAM`) | 400 |
| The client sent the `reset_stream_at` transport parameter (without it its sessions are malformed, section 3.1) | 400 |
| `Origin`, when present: `check_origin`, or by default `https://` with the request's own authority | 403 |
| `authorize`, when set | 403 |
| Fewer than `max_sessions` sessions run in every copy of the handler | 429 |

It then selects the first of `options.protocols` that the client offers in `WT-Available-Protocols` and sends it in
`WT-Protocol`, answers 200 and runs `handle(session)`. When `handle` returns, the server closes the session with code
0 if it is still open and waits up to `close_timeout` for the client to end its side of the CONNECT stream. A
`handle` that throws resets the session.

| `server_options` field | Default | Meaning |
|:--|:--|:--|
| `protocols` | empty | Application protocols in preference order; printable ASCII |
| `authorize` | empty (allow) | `bool(const http::request&)`, after the Origin check |
| `check_origin` | empty (same origin) | `bool(std::string_view origin, const http::request&)` |
| `max_sessions` | 256 | Concurrent sessions of the handler and its copies |
| `close_timeout` | 1 s | Wait for the client's end of the CONNECT stream after closing |

Without WebTransport flow control (see [Not implemented](#not-implemented)) a connection carries one session at a
time (draft 17 section 4.1): a second WebTransport CONNECT on the same connection is refused with
`H3_REQUEST_REJECTED`. Other requests on the connection are served as usual. A server's graceful shutdown (GOAWAY,
also sent once the connection reaches `max_requests_per_connection`) does not end running sessions, which keep
opening streams; `session::draining()` reports it so that the application can close them.

## Sessions

A `session` is valid while its handler runs (server) or until it is destroyed (client). All calls run on the
connection's context.

| Member | Meaning |
|:--|:--|
| `accept_stream()` | The next stream the peer opened, bidirectional or unidirectional |
| `open_stream(quic::stream_type)` | A new stream; waits while the peer's QUIC stream limit is reached |
| `send_datagram(bytes)` | `true` when queued; `false` when the QUIC send queue was full |
| `receive_datagram()` | The next datagram, empty once the session has ended |
| `max_datagram_size()`, `dropped_datagrams()` | Payload limit now; received datagrams dropped because 16 waited |
| `close(code, message)` | `WT_CLOSE_SESSION`, FIN of the CONNECT stream, reset of every stream |
| `drain()`, `draining()` | Send `WT_DRAIN_SESSION`; whether the peer sent it or its connection is going away |
| `closed()` | Waits for the end; returns `close_info{code, message, clean}` |
| `is_open()`, `protocol()`, `request()`, `id()`, `context()` | State, negotiated protocol, the CONNECT request, session ID |

A session ends when either side sends `WT_CLOSE_SESSION` (the message is cut to 1024 bytes at a character
boundary), when the CONNECT stream ends (code 0, empty message) or is reset, or when the connection ends (`clean` is
false). Its streams are then reset with `WT_SESSION_GONE`, and `accept_stream()`, `open_stream()` and
`send_datagram()` throw `std::system_error(connection_aborted)`. Anything the peer sends on the CONNECT stream after
`WT_CLOSE_SESSION`, a malformed `WT_CLOSE_SESSION` and the HTTP/2-only capsules `WT_MAX_STREAM_DATA` and
`WT_STREAM_DATA_BLOCKED` reset the CONNECT stream with `H3_MESSAGE_ERROR`. A `STOP_SENDING` on the CONNECT stream ends
the session too: this side stops writing to it and waits up to `close_timeout` (1 s on a client) for the
`WT_CLOSE_SESSION` or FIN the peer may have sent first, which then gives the reason; otherwise the session ends with
`clean` false and the CONNECT stream is reset. On a client,
`closed()` also waits until the session's connection has closed.

## Streams

`webtransport::stream` is a QUIC stream without HTTP framing, with the operations of `quic::stream`: `read_some`,
`write_all`, `finish_write` / `shutdown_write`, `reset(code)`, `stop_sending(code)`, `close()`, `peer_reset()`,
`peer_stop()`, `id()`, `is_unidirectional()`, `is_local()`. It satisfies `byte_stream`. Application error codes are 32
bits; PACE maps them into HTTP/3's `WT_APPLICATION_ERROR` range (skipping the reserved code points
`0x1f * N + 0x21`) and back, and `peer_reset()` is empty for a code outside that range. Destroying an unfinished
stream resets it with code 0; after `finish_write()` the data still reaches the peer.

`reset(code)` sends RESET_STREAM_AT (draft-ietf-quic-reliable-stream-reset) with a Reliable Size that covers the
stream header, as section 4.4 requires: the peer always learns which session the stream belonged to, also when the
header is lost and retransmitted, while data written after the header may be discarded. A received reset that ends a
stream right after its header reads as a reset, not as its end. Sessions require the `reset_stream_at` transport
parameter from the peer, which PACE's QUIC always sends; should it be missing anyway, a reset waits until the header
has been acknowledged and then sends RESET_STREAM.

Up to 64 streams the peer opened wait for `accept_stream()`; later ones are reset with `WT_BUFFERED_STREAM_REJECTED`.
Streams that arrive before their session's CONNECT (16 per connection, for at most 5 s) are buffered and reset with
`WT_BUFFERED_STREAM_REJECTED` beyond that; a stream for a session that has ended, or whose session ID lies beyond the
client's QUIC stream limit, is reset with `WT_SESSION_GONE`. A
session ID that is not a client-initiated bidirectional stream closes the connection with `H3_ID_ERROR`.

## Client

`connect(io, url, options)` (and `connect(url, options)` on the current context) opens a new QUIC connection to an
`https://` URL with ALPN `h3`, waits for the server's SETTINGS and sends the CONNECT. With DNS enabled, hostname URLs use
the same IPv6 and IPv4 QUIC handshake race as [HTTP/3](../http3/README.md). Numeric addresses bypass DNS.

`connect(transport, authority, target, options)` uses an established QUIC connection that negotiated `h3` and
DATAGRAM frames. In both cases the session owns the connection and closes it when it ends.

| `client_options` field | Meaning |
|:--|:--|
| `tls` | Trust and client identity, borrowed; ALPN is set to `h3`. Null: system trust |
| `transport` | QUIC settings, borrowed; DATAGRAM frames must stay enabled |
| `bounds` | `http3::limits` of the connection |
| `protocols` | Offered in `WT-Available-Protocols`; a `WT-Protocol` outside this list fails the call |
| `headers` | Extra request fields, such as `Origin` or `Authorization` |

A server without `SETTINGS_WT_ENABLED`, `SETTINGS_H3_DATAGRAM` or the `reset_stream_at` transport parameter fails the
call with `http::protocol_error`; a status
other than 2xx with `std::system_error(permission_denied)` whose message names the status.

## Not implemented

| Feature | Why |
|:--|:--|
| WebTransport over HTTP/2 ([draft-ietf-webtrans-http2](https://datatracker.ietf.org/doc/draft-ietf-webtrans-http2/)) | It multiplexes streams inside one HTTP/2 stream as `WT_STREAM` capsules, with its own per-stream and session flow control (`WT_MAX_STREAM_DATA`, `WT_MAX_DATA`, `WT_MAX_STREAMS`) and resets, all mandatory: a second stream transport beside QUIC, not an extension of the existing extended CONNECT and capsule support. A later release can add it behind the same `session` and `stream` types. |
| WebTransport flow control and several sessions per connection | Needed only for pooling (draft 17 section 5); PACE sends no `SETTINGS_WT_INITIAL_*`, so flow control stays disabled and its capsules are ignored, and a connection carries one session. |
| Buffering datagrams before a session is accepted | Draft 17 says SHOULD; PACE drops them, as RFC 9297 allows for any datagram. |

## Interoperability

`tests/interop/webtransport_peers.py` runs a session (protocol negotiation, both stream kinds in both directions,
datagrams, a stream reset with RESET_STREAM_AT, close code and message) between PACE and
[webtransport-go](https://github.com/quic-go/webtransport-go) v0.14.0, which implements draft 16, with PACE as the
client and as the server.
