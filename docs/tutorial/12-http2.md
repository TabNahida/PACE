# 12. HTTP/2

[中文](12-http2.zh.md) · [Learning path](README.md) · [Previous: WebSocket](11-websocket.md)

HTTP/2 is optional: enable `http2 = true` in the `hello` project's `add_requires` and configure again. Set up `h2_server` and `h2_client` targets the same way as the TCP pair in
[chapter 5](05-tcp.md). This chapter starts with cleartext HTTP/2 with prior knowledge: there is no HTTP/1 upgrade
step.

## Keep the route, change the protocol

Save this as `h2_server.cpp`:

<!-- program: examples/tutorials/12_h2_server.cpp -->
```cpp
#include <pace/http.hpp>
#include <pace/http2.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<void> serve()
{
    auto listener = pace::tcp::listen({"127.0.0.1", 9093});
    pace::http::router routes;
    routes.get("/health", [] { return pace::http::text("ok\n"); });
    co_await pace::http2::serve_connection(co_await listener.accept(), routes);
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

The router and the response helpers are the ones `http1::app` uses for HTTP/1 in [chapter 3](03-http-server.md).
`serve_connection` takes one accepted connection and serves HTTP/2 on it until the peer disconnects. This exercise
exits after that connection; `http2::serve(listener, routes)` accepts connections in a loop.

## Request a response directly

Save this as `h2_client.cpp`:

<!-- program: examples/tutorials/12_h2_client.cpp -->
```cpp
#include <pace/http2.hpp>

#include <iostream>

int main()
{
    try
    {
        auto reply = pace::http2::get("http://127.0.0.1:9093/health");
        std::cout << reply.status << " " << reply.body;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

`http2::get(url)` returns the response directly, with the same 30-second default budget as the HTTP/1 call. In a
coroutine, write `co_await pace::http2::async_get(url)`. Hostnames need `dns = true`; `https://` URLs need `tls = true`.
See [URL clients](../reference/http/clients.md).

## Verify, then add more requests

Build both targets. Start `xmake run h2_server`, then run `xmake run h2_client`; expect `200 ok`. Start the server
again before the next client. Request another path and look at the 404 response.

Hand the connected stream to `http2::connection` to issue several requests. Start the first
request in a task group and await the second in the group body. Each call gets its own stream.

<!-- snippet: tutorial-http2-connection -->
```cpp
pace::http2::connection connection(co_await pace::tcp::connect(endpoint), "localhost");
co_await pace::with_task_group(
    [&](pace::task_group& group) -> pace::task<void>
    {
        pace::http::request one;
        one.method = "GET";
        one.target = "/one";
        auto two = one;
        two.target = "/two";
        auto pending = group.spawn(connection.request(std::move(one)));
        const auto second = co_await connection.request(std::move(two));
        const auto first = co_await std::move(pending);
        std::cout << first.body << '\n' << second.body << '\n';
    }
);
co_await connection.close_gracefully();
```

Keep the connection for later requests. Await `close_gracefully()` to finish its streams and send
GOAWAY. For verified TLS, configure ALPN `h2` on both peers and pass the handshaken stream to
the same connection type. The [HTTP/2 reference](../reference/http2/README.md) covers limits
and duplex streaming bodies.

The complete example is in [`tutorial_http2.cpp`](../../examples/tutorial_http2.cpp).
