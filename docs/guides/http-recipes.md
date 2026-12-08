# HTTP configuration and advanced recipes

[简体中文](http-recipes.zh.md) · [Guides](README.md) · [HTTP server tutorial](../tutorial/03-http-server.md)

These recipes use the HTTP/1 module: include `<pace/http1.hpp>` and use `add_packages("pace")`; HTTP/1 is on by
default (the `http1` config). The HTTPS recipes also need `tls = true`. The snippets run inside a coroutine or
before `io.run()`; `io` is the `pace::io_context` that owns the sockets.

## Response completion and close

By default, a complete Content-Length, chunked or bodyless response returns without
waiting for peer FIN. PACE attempts its TCP FIN / TLS `close_notify`, then releases
the connection without background cleanup. Cleanup transport errors do not replace
a completed response; context cancellation still propagates. EOF-framed responses
still wait for EOF, including authenticated TLS closure for HTTPS.

To request bounded graceful cleanup, pass `client_options` after the limits:

```cpp
pace::http1::client_options closing{
    .close_policy = pace::http1::client_close_policy::graceful,
    .close_linger = std::chrono::milliseconds(25),
};
auto response = co_await pace::http1::async_get(io, endpoint, "/health", {}, closing);
// For a persistent connection: http1::connection client(std::move(socket), {}, closing);
```

`graceful` waits for the peer or this budget and propagates cleanup errors. Zero
only attempts local notification; negative values are rejected with
`std::invalid_argument`. This is not a request or read timeout. The default
`no_wait` ignores the budget (100 ms by default). Truncated bodies, incomplete
chunks and invalid trailers still fail under either policy. Server final-response
draining is separate and unchanged, including early request rejection.
See the [HTTP/1 reference](../reference/http1/README.md) for the close-policy semantics.

## Keep an explicit listener when you need control

`http1::serve(io, endpoint, handler)` owns its listener and binds when the task starts.
Use the listener overload instead for immediate binding, port-zero inspection,
or stopping acceptance separately. Declare the listener outside the tasks and
keep it alive through `io.run()`:

```cpp
pace::io_context io;
pace::tcp::listener listener(io, {"127.0.0.1", 0});
pace::http::router app;
app.get("/health", [](pace::http::request) { return pace::http::response{.body = "ok\n"}; });
io.spawn(pace::http1::serve(listener, app));
// Submit a client/control task that eventually calls io.stop().
io.run();
```

The router (`<pace/http/router.hpp>`, part of `<pace/http.hpp>`) is also the handler
accepted by HTTP/2 and HTTP/3. For one callback without routes, use
`http::make_handler(callback)`. Handlers may run on several worker contexts at once,
so keep shared mutable state synchronized. Read the
[router contract](../reference/http/router.md) before adding shared captures.

## Add HTTPS

Enable `tls = true`. The shape of the HTTP call is the same; add a TLS
configuration and the peer name to verify:

```cpp
pace::tls::config trust; // Platform trust roots and peer verification.
pace::tls::load_verify_file(trust, "my-ca.pem"); // Optional: trust only this private CA or CA bundle instead.
auto response = co_await pace::http1::async_get(io, trust, {"127.0.0.1", 8443},
                                       "localhost", "/health");
```

`localhost` is checked against the certificate independently of the numeric TCP
address. The TLS configuration must remain alive while this lazy task uses it.
The task owns the endpoint, peer name and target values.
See the [TLS reference](../reference/tls/README.md) if your OpenSSL installation
needs an explicit CA file.

For an HTTPS server, configure a certificate chain and private key before accepting:

```cpp
pace::tls::config security;
pace::tls::use_certificate_chain(security, "server-chain.pem", "server-key.pem");
security.alpn = {"http/1.1"};
pace::tcp::listener listener(io, {"127.0.0.1", 8443});
io.spawn(pace::http1::serve(listener, security, route));
io.run();
```

The certificate and key files must match and serve the names clients verify. These
objects must outlive the accept loop; declare `io` before them. Each connection
handshakes independently. HTTP/1.1 over TLS accepts ALPN `http/1.1` or no ALPN;
use the separate HTTP/2 API for `h2`. The committed `tests/certs` keys are public
fixtures for tests only, not deployment credentials.

## Reuse a connection

For several exchanges, construct a persistent connection from a connected transport:

```cpp
pace::tcp::stream socket(io);
co_await socket.connect(endpoint);
pace::http1::connection client(std::move(socket));
pace::http::request request;
request.method = "GET";
request.target = "/health";
request.headers.push_back({"Host", "localhost"});
auto first = co_await client.request(request);
auto second = co_await client.request(std::move(request));
client.close();
```

The connection owns the socket and parsing buffer. Keep it at a stable address while
an exchange is pending; move it only while idle. HTTP/1.1 requests on a persistent
connection must carry their own `Host`. One `request` may be active at a time;
HTTP/1.1 does not multiplex. A closing or EOF-framed response, an invalid response or
cancellation makes the connection unusable for another request (`is_open()` returns
false); connect again. Use `secure_connection` with an already-handshaken `tls::stream`
for the same pattern over HTTPS. Do not interleave raw transport reads with HTTP operations.

## Set practical bounds

```cpp
pace::http1::limits bounds;
bounds.max_header_bytes = 8192;
bounds.max_body_bytes = 65536;
bounds.max_requests_per_connection = 100;
bounds.max_trailer_bytes = 2048;
io.spawn(pace::http1::serve(listener, route, {.bounds = bounds}));
```

Servers take the limits as `server_options::bounds`; pass the same `limits` to
`async_get`, `async_fetch` and the connection constructors. Defaults also cap field count, chunk line bytes, chunk count and
client informational responses; the default body limit is 1 MiB. Malformed or
ambiguous Content-Length/chunked framing is rejected and the connection is closed.
Trailers cannot redefine framing, Host, connection control or authentication fields.

These limits bound individual messages and parsing metadata. The server options
below also set receive and write deadlines; global memory and connection-count
policy remain application responsibilities. Endpoint overloads do not resolve names;
the URL client resolves hostnames when the optional [DNS module](../reference/dns/README.md)
is enabled. There are no redirects, retries or decompression. HTTP/2,
[HTTP/3](../reference/http3/README.md) and [WebSocket](../reference/websocket/README.md)
have separate APIs.

## Check headers before accepting a body

`server_options` adds admission, per-request body limits and deadlines to any handler:

```cpp
pace::http::response admitted_route(pace::http::request request) {
    return pace::http::response{.body = request.body};
}

pace::http1::server_options options;
options.admit = [](const pace::http1::request_head& head) {
    if (head.header("Authorization") != "Bearer example")
        return pace::http1::admission::reject(pace::http::response{.status = 401});
    return pace::http1::admission::accept(head.target == "/import" ? 1024 * 1024 : 4096);
};
options.request_timeout = std::chrono::seconds(10);
options.send_timeout = std::chrono::seconds(30);
io.spawn(pace::http1::serve(listener, admitted_route, options));
```

Admission runs after request-line, header and framing validation and before body
collection. A rejection is sent immediately, even if the peer withholds the body,
and then closes the connection. The selected limit applies to both Content-Length
and chunked input, and is selected again on each keep-alive request. The borrowed
head is valid only during the synchronous callback; one bounded socket read may
already hold a few body bytes, but the body is not awaited. Accepted requests still
reach a buffered handler with a complete body. An exception thrown by the
admission callback yields a 500 response.

To send a large body without holding it in memory, use a streaming handler: start
the response with its length, then write the body piece by piece, awaiting each
write before producing the next piece.

```cpp
pace::task<void> backup(pace::http::request, pace::http::body_reader&, pace::http::body_writer& out) {
    std::ifstream file("backup.tar", std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::size_t>(file.tellg());
    file.seekg(0);
    co_await out.start({.content_type = "application/octet-stream"}, size);
    std::string chunk(64 * 1024, '\0');
    while (file.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || file.gcount() > 0)
        co_await out.write(std::string_view(chunk.data(), static_cast<std::size_t>(file.gcount())));
}
```

The server stops the handler on disconnect, cancellation or write expiry. The
[routing reference](../reference/http/router.md) describes `body_reader` and
`body_writer`.

Servers have finite defaults: `header_timeout` (60 s) bounds the wait for each
request head, so it is also the idle limit of a keep-alive connection, and
`request_timeout` (5 min) bounds receiving one request. Those two are absolute budgets
for their phase; receiving a few bytes does not restart them. `send_timeout` (60 s)
is different: it bounds the time a response write makes no progress because the client
does not read, so it does not cut off long streamed responses. A set timeout must be
positive, and an empty `std::optional` disables it. They exclude the handler before
the response starts and the TLS handshake. Expiry closes the transport without a
guaranteed 408. On a streaming route the request budget covers the reads from
`body_reader`. Admission calls are synchronous and must return promptly:
a deadline cannot preempt a blocked application callback.

Reference: [HTTP/1 module](../reference/http1/README.md) · [shared HTTP clients](../reference/http/clients.md).
Next: [workers and threads](../tutorial/08-workers-and-threads.md).

## Echo an upload as it arrives

Register the same route for HTTP/1, HTTP/2 or HTTP/3. Waiting for each write bounds the response data held by this handler.

```cpp
routes.post("/echo", [](pace::http::request, pace::http::body_reader& in,
                        pace::http::body_writer& out) -> pace::task<void>
{
    co_await out.start({.content_type = "application/octet-stream"});
    for (;;)
    {
        auto bytes = co_await in.read();
        if (bytes.empty())
        {
            break;
        }
        co_await out.write(bytes);
    }
});
```
