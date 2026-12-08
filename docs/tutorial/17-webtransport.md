# 17. WebTransport

[中文](17-webtransport.zh.md) · [Learning path](README.md) · [Previous: An edge gateway](16-edge-gateway.md)

WebTransport gives a client and a server one session over HTTP/3 in which both sides open streams, as on a QUIC
connection, and send unreliable datagrams. Browsers use it where WebSocket's single ordered stream is too limiting;
native programs get the same model through any HTTP/3 server and the usual `https://` URL. This chapter serves one
session, echoes a stream and a datagram, and closes the session in order.

WebTransport is on by default whenever HTTP/3 is built: enable `http3 = true` as in
[chapter 13](13-quic-and-http3.md). The programs use the test certificate and CA in `tests/certs` and fixed port
9095.

## Serve a session

A WebTransport session starts as an extended CONNECT request on an HTTP/3 connection. The server needs two things:
`http3::server_options::webtransport`, so that the connection's SETTINGS offer WebTransport, and a `CONNECT` route
whose handler comes from `webtransport::accept_handler`. That handler checks the request and runs your coroutine
with the accepted session:

<!-- program: examples/tutorials/17_wt_server.cpp -->
```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

#include <array>
#include <iostream>

// Echo the client's first stream and first datagram, then wait for the client to close the session.
pace::task<void> echo(pace::webtransport::session& session)
{
    auto stream = co_await session.accept_stream();
    std::array<std::byte, 1024> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        co_await stream.write_all(std::span(buffer).first(count));
    }
    stream.finish_write();
    if (const auto datagram = co_await session.receive_datagram())
    {
        (void)co_await session.send_datagram(*datagram);
    }
    const auto how = co_await session.closed();
    std::cout << "session closed with code " << how.code << ": " << how.message << '\n';
}

pace::task<void> serve()
{
    pace::tls::config security;
    security.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    security.alpn = {"h3"};
    auto listener = pace::quic::listen({"127.0.0.1", 9095}, security);
    pace::http::router routes;
    routes.add("CONNECT", "/echo", pace::webtransport::accept_handler(echo));
    pace::http3::server_options options;
    options.webtransport = true;
    co_await pace::http3::serve_connection(co_await listener.accept(), routes, options);
}

int main()
{
    try
    {
        pace::run(serve);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

`accept_stream()` returns the streams the client opens, in arrival order; a `webtransport::stream` reads and writes
like a `quic::stream`, and `finish_write()` ends this side of it. Datagrams can be lost, like UDP packets; PACE
queues 16 received ones and drops later ones until you read them. When the session handler returns, the server
closes the session if it is still open.

A browser sends an `Origin` field. By default the server accepts only its own origin (`https://` with the request's
authority); `server_options::check_origin` and `server_options::authorize` decide otherwise. A real service also
checks a token or credential in `authorize`, as every proxy and API route should.

## Connect and close

The client connects to an `https://` URL, opens a stream, sends a datagram and closes the session with a code and
a message:

<!-- program: examples/tutorials/17_wt_client.cpp -->
```cpp
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

#include <array>
#include <iostream>
#include <string>

pace::task<void> talk()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    auto session = co_await pace::webtransport::connect("https://127.0.0.1:9095/echo", {.tls = &trust});

    auto stream = co_await session.open_stream();
    co_await stream.write_all(pace::as_bytes("Hello over WebTransport"));
    stream.finish_write();
    std::string reply;
    std::array<std::byte, 1024> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        reply += pace::as_string_view(std::span(buffer).first(count));
    }
    std::cout << reply << '\n';

    (void)co_await session.send_datagram(pace::as_bytes("ping"));
    if (const auto datagram = co_await session.receive_datagram())
    {
        std::cout << "datagram: " << pace::as_string_view(*datagram) << '\n';
    }
    co_await session.close(0, "bye");
    (void)co_await session.closed();
}

int main()
{
    try
    {
        pace::run(talk);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

Start the server, then the client in another terminal. The client prints

```text
Hello over WebTransport
datagram: ping
```

and the server `session closed with code 0: bye`. `close()` sends the code and message to the peer and resets every
stream of the session that is still open; `closed()` waits until the session, and on a client its connection, has
ended. Unidirectional streams work the same way with `open_stream(pace::quic::stream_type::unidirectional)`;
`stream::reset(code)` abandons one stream with a 32-bit application code that the peer reads from `peer_reset()`.

The [WebTransport reference](../reference/webtransport/README.md) lists the checks the server makes, the limits, and
what is not implemented (WebTransport over HTTP/2, and several sessions on one connection). Tunnels of whole IP
packets use [CONNECT-IP](../reference/proxy/connect-ip.md) instead.

Next: [Guides](../guides/README.md), for recipes beyond the tutorial.
