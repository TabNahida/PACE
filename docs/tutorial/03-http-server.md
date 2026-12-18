# 3. Build an HTTP server

[中文](03-http-server.zh.md) · [Learning path](README.md) · [Previous: HTTP requests](02-http-client.md)

This chapter grows [chapter 1](01-install-and-first-program.md)'s server: how `http::app` answers requests, how to
build a response, and how a handler waits without blocking the server. Keep working in `main.cpp` of the `hello`
project. After each change, stop the server, then build and run it again with `xmake -y hello` and
`xmake run hello`.

## How the app answers a request

Chapter 1's `main.cpp` builds its server from these lines:

<!-- snippet: tutorial-http-server-start -->
```cpp
pace::http::app app;
app.get("/health", [] { return pace::http::text("ok\n"); });
app.post("/echo", [](pace::http::request request) { return pace::http::text(std::move(request.body)); });
app.listen({"127.0.0.1", 8080});
app.run();
```

`http::app` separates where it listens from how it runs. `listen` adds a cleartext listener on `127.0.0.1:8080`; to
listen on every interface, pass `{"0.0.0.0", 8080}`. `run` binds every listener, serves them on this thread and stops
gracefully on Ctrl-C or `SIGTERM`, finishing the requests in flight. One route table serves every protocol the
package enables: when it enables `http2`, the same listener also accepts HTTP/2 without TLS, and
`curl --http2-prior-knowledge http://127.0.0.1:8080/health` uses it. [`http1::app`](../reference/http1/app.md) is
the smaller HTTP/1-only server, with the same `route`, `get`, `post`, `mount` and `proxy` members.

A request travels through the app like this:

```mermaid
flowchart LR
    clear["cleartext listener"] -->|"HTTP/2 preface"| h2["HTTP/2"]
    clear -->|"anything else"| h1["HTTP/1.1"]
    tls["TLS listener"] -->|"ALPN h2"| h2
    tls -->|"otherwise"| h1
    udp["QUIC on a TLS<br/>listener's port"] --> h3["HTTP/3"]
    h1 --> site["site chosen by<br/>Host or :authority"]
    h2 --> site
    h3 --> site
    site --> router["router: exact path, else the<br/>longest mount or proxy prefix"]
    router --> handler["handler returns<br/>the response"]
    site -->|"misdirected or bad Host"| bad["421 or 400"]
    router -->|"no match"| miss["404 or 405"]
```

The first bytes of a cleartext connection, or the ALPN protocol of a TLS handshake, choose the protocol. The `Host`
field (`:authority` in HTTP/2 and HTTP/3) chooses the site; this app has no sites of its own, so its routes form the
default site, which answers every host. The site's router then chooses the handler, and the connection's protocol
frames the response. [HTTPS](#add-https) at the end of this chapter adds the TLS listener and HTTP/3.

A handler may take the `http::request` or nothing at all, and returns an `http::response`. `http::text`,
`http::html` and `http::json` make a response with the matching content type from a string you already have;
`json` does not serialize anything for you.

Try these requests against the running server:

- `curl -i http://127.0.0.1:8080/missing`: no route matches, so the router answers 404.
- `curl -I http://127.0.0.1:8080/health`: HEAD uses the GET handler, and the response is sent without its body.
- `curl -i -X POST http://127.0.0.1:8080/health`: the path exists but not for POST, so the answer is 405 with
  `Allow: GET, HEAD`.
- `curl -i 'http://127.0.0.1:8080/health?probe=1'`: the query is not part of the match; the handler still sees it
  in `request.target`.

Paths match exactly and case-sensitively, without percent-decoding or wildcards.

## Build the response yourself

`http::text` is a shortcut. To keep the next routes short, add `namespace http = pace::http;` after the includes.
Then replace the echo route with one that fills in the `http::response` fields directly:

<!-- snippet: tutorial-http-server-echo -->
```cpp
app.post(
    "/echo",
    [](http::request request)
    { return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
);
```

Run `curl -i --data-binary hello http://127.0.0.1:8080/echo`; expect `hello` with the new content type. Moving
`request.body` hands the buffered string to the response without a copy. `response` also has `status`, `headers`
and `close`. Do not set `Content-Length` or `Connection` yourself: the server writes the framing headers. For other
methods, use `app.route("PUT", "/echo", handler)`.

## Add a real suspension point

Include `<chrono>` and add a route whose handler waits:

<!-- snippet: tutorial-http-server-slow -->
```cpp
app.get(
    "/slow",
    []() -> pace::task<http::response>
    {
        co_await pace::sleep_for(std::chrono::milliseconds(5));
        co_return http::text("done\n");
    }
);
```

The handler now returns `task<response>` and finishes with `co_return`; the app accepts both forms. While it waits,
the event loop serves other connections. `pace::sleep_for` uses the event loop the handler runs on. Coroutine syntax
alone does not move work off the loop: a blocking call, such as a synchronous database query, still blocks every
connection on it. [Chapter 8](08-workers-and-threads.md) shows where such work goes.

## Await another request in a handler

A handler that calls another service uses the async client, so the loop keeps serving while it waits. Include
`<pace/http_client.hpp>`, which declares it, and add:

<!-- snippet: tutorial-http-server-proxy -->
```cpp
app.get(
    "/proxy",
    []() -> pace::task<http::response>
    {
        auto reply = co_await http::async_get("http://127.0.0.1:8080/health");
        co_return http::text("upstream said: " + reply.body, reply.status);
    }
);
```

`curl http://127.0.0.1:8080/proxy` prints `upstream said: ok`: the handler requested `/health` from this same server
and built its own response from the reply. Build a new response rather than returning the client's `reply` as it is:
`reply.headers` holds the headers as received, including `Content-Length`, which the server writes itself and
rejects in a handler's response. The blocking `http::get` from [chapter 2](02-http-client.md) would throw here, because it refuses to
run inside a running PACE context. The async calls have no default deadline; [chapter 7](07-structured-concurrency.md)
adds one.

## The whole program

With every change of this chapter, `main.cpp` reads:

<!-- program: examples/tutorials/03_server.cpp -->
```cpp
#include <pace/http/app.hpp>
#include <pace/http_client.hpp>

#include <chrono>
#include <iostream>

namespace http = pace::http;

int main()
{
    try
    {
        pace::http::app app;
        app.get("/health", [] { return pace::http::text("ok\n"); });
        app.post(
            "/echo",
            [](http::request request)
            { return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
        );
        app.get(
            "/slow",
            []() -> pace::task<http::response>
            {
                co_await pace::sleep_for(std::chrono::milliseconds(5));
                co_return http::text("done\n");
            }
        );
        app.get(
            "/proxy",
            []() -> pace::task<http::response>
            {
                auto reply = co_await http::async_get("http://127.0.0.1:8080/health");
                co_return http::text("upstream said: " + reply.body, reply.status);
            }
        );
        app.listen({"127.0.0.1", 8080});
        std::cout << "Listening on http://127.0.0.1:8080\n";
        app.run();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

Try `/health`, `/echo`, `/slow` and `/proxy` with curl as above. PACE's CI builds this file and checks each route.

## Check it with the companion

From the PACE checkout, `xmake run tutorial_http` serves `/health`, `/echo` and `/slow` with an `http::app` with
explicit request limits on a free port, requests `/health?probe=1` and `/slow` with `async_get`, prints
`HTTP /health and /slow verified` and exits. It runs the app with `serve`, the same server as a task on the context
of `pace::run`, and ends it with `app.stop()`. `xmake run tutorial_http serve` keeps the same server on port 8080 with
`app.run()` until Ctrl-C.

## Set deadlines for streaming routes

`listen` takes an `http::listen_options` as its second argument. Its `http1` member is an
`http1::server_options`, which holds the HTTP/1 limits and timeouts. The defaults are finite: `header_timeout` (60 s) bounds the wait for each request head, so it also closes an idle
keep-alive connection, and `request_timeout` (5 min) bounds receiving a request, including the route's reads from
`body_reader`. `send_timeout` (60 s) closes a connection whose client stops reading a response; it measures time
without write progress, so a long-lived response such as server-sent events is not cut off. Set a timeout to
`std::nullopt` to disable it.
[Listener options](../reference/http/app.md#listen_options), [HTTP/1 server options](../reference/http1/server.md#server_options)

Since 1.2.1, both `app.listen({"0.0.0.0", 8080})` and `app.listen({"::", 8080})` listen on IPv4 and IPv6
by default. The loopback examples in this chapter remain local. To expose only IPv4, write
`app.listen({"0.0.0.0", 8080}, {.family = pace::http::listen_family::ipv4})`. The same rule applies to
[`listen_tls`](../reference/http/app.md#listen_options).

## Add HTTPS

Serving HTTPS needs a certificate and the `tls = true` package config. Then `app.certificate(chain, key)` and
`app.listen_tls(endpoint)` add a TLS listener that serves HTTP/1.1 and, with `http2`, HTTP/2; with `http3`, its
options can add HTTP/3 on the same port number. [Chapter 10](10-tls-and-dns.md) sets up TLS with local test certificates; [HTTP recipes](../guides/http-recipes.md) then shows the HTTPS server and also covers connection
reuse, deadlines, body limits, streamed responses and the client close policy, for when your application needs them.
The [multi-protocol server](../reference/http/app.md), [HTTP/1](../reference/http1/README.md) and
[routing](../reference/http/router.md) references list the full contracts.

Next: [4. Tasks and timers](04-tasks-and-timers.md)
