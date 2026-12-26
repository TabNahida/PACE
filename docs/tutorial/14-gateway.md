# 14. Static files and a reverse proxy

[中文](14-gateway.zh.md) · [Learning path](README.md) · [Previous: QUIC and HTTP/3](13-quic-and-http3.md)

`http::app` can also serve a directory and forward a path prefix to other servers. These gateway services come with
the `http1` config (on by default). Their options are in namespace `pace::gateway`, declared by
`<pace/gateway.hpp>`; `<pace/http/app.hpp>` already includes them.

## Mount a directory

Create `public/index.html` containing `<h1>Hello from PACE</h1>`. Save this as `gateway.cpp`, with a `gateway`
target that uses `add_packages("pace")`:

<!-- program: examples/tutorials/14_gateway.cpp -->
```cpp
#include <pace/http/app.hpp>

int main()
{
    pace::http::app app;
    app.mount("/", "./public");
    app.listen({"127.0.0.1", 8080});
    app.run();
}
```

Run it from the directory that contains `public` (`xmake run` starts programs in their build directory, so use
`xmake run -w . gateway` from the project directory), then open `http://127.0.0.1:8080/`. `mount` checks the
directory when it is called: if `./public` does not exist there, it throws `std::system_error` and this program,
which has no `catch`, terminates. `/index.html` returns the
same file. Mounting at `/assets` instead maps `/assets/index.html` to `public/index.html`. Files outside the
directory are never served, and no directory listings are generated.

## Add a reverse proxy

Run a second PACE program as the API server on port 9000 (`api.cpp`, another target with `add_packages("pace")`):

<!-- program: examples/tutorials/14_api.cpp -->
```cpp
#include <pace/http/app.hpp>

int main()
{
    pace::http::app origin;
    origin.get("/hello", [] { return pace::http::text("hello from the API\n"); });
    origin.listen({"127.0.0.1", 9000});
    origin.run();
}
```

In `gateway.cpp`, before `app.listen`, add:

<!-- snippet: tutorial-gateway-proxy -->
```cpp
app.proxy("/api", "http://127.0.0.1:9000");
```

`http://127.0.0.1:8080/api/hello` now returns `hello from the API`. By default the prefix is stripped, so the
upstream receives `/hello`. The more specific `/api` mount wins over `/`, and exact routes win over mounts. To spread
requests over two upstreams that serve the same API, pass both URLs:

<!-- snippet: tutorial-gateway-balance -->
```cpp
app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"});
```

Requests go to the upstreams in turn (round robin) and reuse idle upstream connections. A failed exchange is not
replayed on another upstream.

With the two upstreams, the gateway serves:

```mermaid
flowchart LR
    client["curl"] --> app["http::app on 127.0.0.1:8080"]
    app -->|"/api/hello"| proxy["proxy /api: strips the prefix"]
    app -->|"/index.html"| files["mount /: files under ./public"]
    proxy -->|"/hello, in turn"| a["API on :9000"]
    proxy -->|"/hello, in turn"| b["API on :9001"]
```

## Let the application open the connection

Since 1.2.3 you can replace the previous `app.proxy` call with the following code. It accepts GET only,
limits responses to 1 MiB and supplies the TCP stream to the same local server. Try
`curl -i -X POST http://127.0.0.1:8080/api/hello`. The gateway returns 403 locally even with a warm pool.

<!-- snippet: tutorial-gateway-route -->
```cpp
pace::gateway::reverse_proxy_options options;
options.route = [](const pace::http::request& req) -> pace::task<pace::gateway::upstream_route>
{
    pace::gateway::upstream_route route;
    if (req.method != "GET")
    {
        route.rejection = pace::http::text("Read only", 403);
        co_return route;
    }
    route.reuse_scope = "local-api-v1";
    route.max_response_bytes = 1024 * 1024;
    route.connect = [](const pace::gateway::upstream_target& target) -> pace::task<pace::any_stream>
    {
        pace::tcp::endpoint peer{target.host, target.port};
        auto socket = co_await pace::tcp::connect(peer);
        co_return pace::any_stream(std::move(socket));
    };
    co_return route;
};
app.proxy("/api", "http://127.0.0.1:9000", options);
```

The fixed key assumes one local policy. For multiple tenants, authorize first and partition reuse by
tenant, host and policy revision. Omit `reuse_scope` to dial for each request. This example only handles a
cleartext numeric address. For encrypted origins your factory must verify the peer and negotiate the protocol.
To share public responses across authorized sessions, enable a cache budget and set `route.cache_scope`
to a key that identifies the tenant, origin and policy revision. See the
[gateway reference](../reference/gateway/README.md#application-routing-and-connection-reuse).

## Turn on bounded caching

Caching is off by default. Include `<chrono>` and replace the static mount with:

<!-- snippet: tutorial-gateway-file-cache -->
```cpp
using namespace std::chrono_literals;
pace::gateway::static_files_options files;
files.cache.max_bytes = 16 * 1024 * 1024;
files.cache.ttl = 10s;
files.cache_control = "public, max-age=10";
app.mount("/", "./public", files);
```

PACE now keeps a file's bytes for up to ten seconds, so an edit to the file can stay invisible until then.
`cache_control` sets the `Cache-Control` header for downstream caches; it does not enable PACE's own cache. The cache
budget and the file-size limit are separate settings.

To configure the proxy instead:

<!-- snippet: tutorial-gateway-proxy-options -->
```cpp
pace::gateway::reverse_proxy_options proxy;
proxy.balance = pace::gateway::load_balance::least_connections;
proxy.timeout = 2s;
proxy.cache.max_bytes = 32 * 1024 * 1024;
proxy.cache.ttl = 10s;
app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"}, proxy);
```

Only public GET responses that are eligible get stored. To make `/hello` cacheable, have its handler return a
response with the header `Cache-Control: public, max-age=10`. Responses that carry cookies or `Vary`, and requests
that carry credentials or cookies, bypass this shared cache.

## Use workers

On Linux, macOS and FreeBSD, replace `app.run()` with:

<!-- snippet: tutorial-gateway-workers -->
```cpp
app.run({.workers = 4});
```

Each worker has its own event loop, listener and upstream connection pool; the workers share the port through
`SO_REUSEPORT`. The call blocks until Ctrl-C or `SIGTERM` and a graceful stop, and the calling thread is one of the
four workers. On Windows, which has no `SO_REUSEPORT`, `run` with several workers throws. To listen on every
interface, pass `{"0.0.0.0", 8080}` to `listen`. To stop from your own code, call `app.stop()`, or run the same server
as a task with `app.serve()` ([chapter 9](09-graceful-shutdown.md),
[multi-protocol server](../guides/multi-protocol-server.md)).

Change the mount prefix, then send a HEAD request and a byte-range request with curl
(`curl -r 0-3 http://127.0.0.1:8080/`). Compare `files.cache.max_bytes = 0` with caching enabled. The
[gateway reference](../reference/gateway/README.md) explains validators, invalidation, concurrency, limits and how
this differs from a full nginx deployment. [I/O backends](../reference/runtime/io-backends.md) and the
[gateway measurements](../performance/http-gateway.md) cover the next tuning steps.

Next: [15. Use and run a SOCKS5 proxy](15-socks5.md)
