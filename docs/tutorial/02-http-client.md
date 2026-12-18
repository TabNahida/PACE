# 2. Make HTTP requests

[中文](02-http-client.zh.md) · [Learning path](README.md) · [Previous: first program](01-install-and-first-program.md)

One HTTP request needs no coroutine, event loop or `run`: the direct clients block the calling thread and return
the response. Keep [chapter 1](01-install-and-first-program.md)'s `hello` server running in one terminal while you
work through this chapter.

## Write the client

Save this as `client.cpp` in the `hello` project:

<!-- program: examples/tutorials/02_client.cpp -->
```cpp
#include <pace/http_client.hpp>

#include <iostream>

int main()
{
    try
    {
        auto reply = pace::http::get("http://127.0.0.1:8080/health");
        std::cout << reply.status << " " << reply.body;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

Add a target for it to `xmake.lua`:

```lua
target("client")
    set_kind("binary")
    add_files("client.cpp")
    add_packages("pace")
```

Build it with `xmake -y client` and run `xmake run client`. Expect `200 ok`.

`get` connects, sends the request, reads the whole response and closes the connection before it returns. It blocks
this thread, and `reply` owns its status, headers and body. An HTTP error status such as 404 is a response, not an
exception: check `reply.status`. Connection and timeout errors throw `std::system_error`, and a malformed response
throws `http::protocol_error`. The client does not follow redirects or retry a request.

`pace::http::get` comes from `<pace/http_client.hpp>`, the unified client. It speaks HTTP/1.1, and offers HTTP/2 on
`https://` URLs when the package builds HTTP/2; the same line works in every build. `pace::http1::get` (from
`<pace/http1.hpp>`), `pace::http2::get` and `pace::http3::get` pick one version and also accept its limits.

## Send a body

Replace the `get` line with:

<!-- snippet: tutorial-http-client-post -->
```cpp
auto reply = pace::http::post("http://127.0.0.1:8080/echo", "hello", "text/plain");
```

Build and run the client again; expect `200 hello`. The third argument is the `Content-Type`; without it the body is
sent as `application/octet-stream`.

## Choose a timeout

A direct call has a total budget of 30 seconds by default, covering connection, request and response. To give a GET
two seconds, include `<chrono>` and pass the options after the URL:

<!-- snippet: tutorial-http-client-timeout -->
```cpp
auto reply = pace::http::get("http://127.0.0.1:8080/health", {.timeout = std::chrono::seconds(2)});
```

When the budget runs out the call throws `std::system_error` with `std::errc::timed_out`. Stop the server and run the
client to see how a refused connection is reported instead.

## Use another method

`fetch` sends a request you build yourself. For example, a HEAD request:

<!-- snippet: tutorial-http-client-fetch -->
```cpp
pace::http::request request;
request.method = "HEAD";
auto reply = pace::http::fetch("http://127.0.0.1:8080/health", std::move(request));
```

Expect `200 ` with an empty body. The URL supplies the target and the `Host` header; a `Host` header of your own is
rejected. Set `request.headers` and `request.body` for anything else the request needs.

## Reach hostnames and HTTPS

The URLs so far use a numeric address, which works in the default build. A hostname URL needs DNS and an
`https://` URL needs TLS. Enable both in `xmake.lua` and configure again; xmake downloads OpenSSL the first time:

```lua
add_requires("pace", {configs = {dns = true, tls = true}})
```

Then the same call reaches a public HTTPS server:

<!-- snippet: tutorial-http-client-https -->
```cpp
auto reply = pace::http::get("https://example.com/");
```

HTTPS checks the server certificate against the platform trust roots and the host in the URL. To add a private CA,
load it into a `tls::config` and give it to a client, `pace::http::client client(io, {.tls = trust});`, or pass it
before the URL of a version's own call, as in `pace::http1::get(trust, url)`.
[Chapter 10](10-tls-and-dns.md) sets up a private CA and a local TLS peer.

## Send TCP and UDP in one call

TCP and UDP have the same kind of direct call. With the TCP echo server from [chapter 5](05-tcp.md):

<!-- snippet: tutorial-http-client-tcp -->
```cpp
auto reply = pace::tcp::exchange({"127.0.0.1", 9090}, pace::as_bytes("ping"), 4);
```

With the UDP echo server from [chapter 6](06-udp.md):

<!-- snippet: tutorial-http-client-udp -->
```cpp
auto packet = pace::udp::exchange({"127.0.0.1", 9091}, pace::as_bytes("hello"));
if (packet.truncated)
{
    throw std::runtime_error("UDP reply truncated");
}
```

Include `<pace/net.hpp>`; TCP and UDP are in every build of the package. Both take the same timeout options as the HTTP calls. TCP needs the
length of the reply, because TCP does not keep message boundaries; UDP returns one datagram and its sender.

## Move to async when composing work

Inside a PACE coroutine, use `async_get`, `async_post` or `async_fetch`:

<!-- snippet: tutorial-http-client-async -->
```cpp
pace::run(
    []() -> pace::task<void>
    {
        auto reply = co_await pace::http::async_get("http://127.0.0.1:8080/health");
        std::cout << reply.body;
    }
);
```

`pace::run` creates an event loop on this thread and runs the coroutine to completion. While the request waits, the
loop can run other work. Use the async form when your program already runs tasks, handles connections or makes
several requests at once. The blocking calls throw `std::logic_error` when called inside a running PACE context, so a
handler or coroutine always uses the async form. The async calls do not add the 30-second budget; set a deadline
yourself where you need one ([chapter 7](07-structured-concurrency.md)).

The companion program `xmake run tutorial_http_client` serves a coroutine handler with the HTTP/1 server on a local
listener and checks its chunked response and trailer with an `http::client`. [Chapter 4](04-tasks-and-timers.md)
explains tasks and `pace::run`. [HTTP/1](../reference/http1/README.md) and
[URL clients](../reference/http/clients.md) list every overload and default.

## Reusing a connection

Keep a client for the lifetime of the coroutine that issues related requests. With HTTP/1 enabled, two
sequential requests to the same origin can reuse its TCP connection.

<!-- snippet: tutorial-http-client-reuse -->
```cpp
#include <pace/http_client.hpp>

pace::task<void> read_pages(pace::io_context& io, std::string origin)
{
    pace::http::client client(io);
    auto first = co_await client.get(origin + "/first");
    auto second = co_await client.get(origin + "/second");
}
```

## Read an HTTP/1 response in chunks

With an open [HTTP/1 connection](../reference/http1/client.md) in 1.2.1, read the body on demand in a coroutine.
This loop writes each chunk before asking for more. To upload data too, set `flow.upload` and return an empty string at EOF.

<!-- snippet: tutorial-http-client-stream -->
```cpp
#include <pace/http1.hpp>

#include <iostream>

pace::task<void> download(pace::http1::connection& connection)
{
    pace::http::request_stream flow;
    flow.receive = [](const pace::http::response&, pace::http::body_reader& reader) -> pace::task<void>
    {
        for (auto part = co_await reader.read(); !part.empty(); part = co_await reader.read())
        {
            std::cout << part;
        }
    };
    pace::http::request get{.method = "GET", .target = "/", .headers = {{"Host", "localhost"}}};
    auto reply = co_await connection.request(std::move(get), std::move(flow));
    std::cout << "HTTP " << reply.status << '\n';
}

```

## Switch protocols on a custom stream

Since 1.2.2 a gateway can route its own upstream connection and pass the full-duplex stream to
`http1::basic_connection<any_stream>`. Complete TLS first if needed. Prepare a bodyless HTTP/1.1 request
with `Host` and `Upgrade`, omitting `Connection`. Call `co_await client.request_upgrade(std::move(req))`.
If the result contains a `tunnel`, use it for subsequent bytes. Otherwise forward `response` as ordinary HTTP.
The [HTTP/1 client reference](../reference/http1/client.md) covers WebSocket validation and handshake deadlines.

## Follow an HTTP/3 advertisement

Build the package with `tls = true` and `http3 = true` alongside HTTP/1 or HTTP/2. Keep the
same `http::client` for both HTTPS requests. If the first response carries
`Alt-Svc: h3=":443"; ma=600`, the second request can open QUIC on UDP port 443. With DNS enabled,
an HTTPS record that offers `h3` can select QUIC on the first request as well.

QUIC gets a head start of 250 ms by default. If UDP packets are dropped, the client starts TCP/TLS
and uses the first completed handshake. Inspect `response.version` to see which protocol served the request.
Use `pool_options::http3_race_delay` to change the head start, or set `pool_options::upgrades` to
`http::upgrade_policy::http2` (or `none`) to disable discovery.
[Client reference](../reference/http/clients.md#http3-discovery-and-fallback)

With the default options, each call of a client picks its connection like this (a client whose `version` is
`http::protocol::http3` goes straight to QUIC):

```mermaid
flowchart TD
    call["client.get(url)"] --> origin["origin from the URL:<br/>scheme, host and port"]
    origin --> open{"an open connection to it<br/>with room for one more request?"}
    open -->|yes| send["send the request on it"]
    open -->|no| h3{"https, and HTTP/3 offered by<br/>Alt-Svc or a DNS HTTPS record?"}
    h3 -->|no| tcp["new TCP connection;<br/>https adds TLS, offering h2 if built"]
    h3 -->|yes| race["QUIC first, TCP and TLS after 250 ms;<br/>the first finished handshake wins"]
    tcp --> send
    race --> send
    send --> reply["response; its Alt-Svc field is<br/>remembered for later connections"]
```

An HTTP/1.1 connection carries one request at a time, so concurrent requests to one origin open more connections;
HTTP/2 and HTTP/3 carry many at once, up to their stream limits. With `upgrades` set to `none` or `http2`, or with a
proxy route, the client never takes the HTTP/3 branch.

Next: [3. Build an HTTP server](03-http-server.md)
