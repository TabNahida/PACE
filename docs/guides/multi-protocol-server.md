# Run a multi-protocol server

[简体中文](multi-protocol-server.zh.md) · [Guides](README.md) · [Reference](../reference/http/app.md)

This guide builds one server step by step with [`http::app`](../reference/http/app.md): several sites on one
port, HTTP/1.1 and HTTP/2 over TLS with a certificate per site, HTTP/3, a redirect from http to https, worker
threads, a graceful stop and certificate reloads. Include `<pace/gateway.hpp>` and use `add_packages("pace")`;
TLS needs `tls = true`, HTTP/3 needs `http3 = true`. The complete program is
[`examples/multi_site_server.cpp`](../../examples/multi_site_server.cpp).

## One site, two protocols

An app with only routes on itself serves them as the default site. A cleartext listener speaks HTTP/1.1 and, in
builds with HTTP/2, HTTP/2 with prior knowledge on the same port:

```cpp
#include <pace/gateway.hpp>

int main()
{
    pace::http::app app;
    app.get("/", [](pace::http::request request) { return pace::http::text("hello over " + request.version + "\n"); });
    app.listen({"127.0.0.1", 8080});
    app.run(); // Ctrl+C stops it gracefully
}
```

```console
$ curl http://127.0.0.1:8080/
hello over HTTP/1.1
$ curl --http2-prior-knowledge http://127.0.0.1:8080/
hello over HTTP/2
```

`run` returns after a graceful stop: on `SIGINT` or `SIGTERM` it closes the listener, lets the requests in flight
finish for up to 30 seconds (`run_options::drain_timeout`) and closes the rest.

## Several sites

`site(names)` adds a virtual host. Requests are routed by their `Host` field (`:authority` in HTTP/2 and HTTP/3);
the routes on the app itself answer every host no site claims:

```cpp
app.site({"example.com", "www.example.com"}).get("/", [] { return pace::http::text("example\n"); });
app.site({"*.example.org"}).mount("/", "/srv/org");             // static files
app.site({"api.example.com"}).proxy("/", "http://127.0.0.1:9000"); // reverse proxy
```

Names are matched without case and port; a wildcard matches one or more labels. A site has the same `get`, `post`,
`route`, `mount` and `proxy` members as [`http1::app`](../reference/http1/app.md).

## TLS with a certificate per site

Give each site its certificate and the app a default one, then add a TLS listener. TLS picks the certificate by
the SNI name of the handshake, ALPN picks HTTP/2 or HTTP/1.1:

```cpp
app.certificate("/etc/pace/default.pem", "/etc/pace/default-key.pem");
app.site({"example.com"}).certificate("/etc/pace/example.pem", "/etc/pace/example-key.pem").get("/", handler);
app.listen_tls({"0.0.0.0", 443});
```

The default certificate also answers handshakes without SNI and names no site claims; without it those handshakes
fail. When a client sends a request for a host that the connection's certificate does not cover, the app answers
`421 Misdirected Request` and the client opens a new connection. Settings shared by every site (protocol
versions, session tickets, client certificates) go into `tls_listen_options::tls`:

```cpp
pace::tls::config shared;
shared.version = pace::tls::protocol_version::tls13;
app.listen_tls({"0.0.0.0", 443}, {.tls = shared});
```

## HTTP/3

Set `http3` on the TLS listener to also serve HTTP/3 over QUIC on the UDP port with the same number. Its HTTP/1
and HTTP/2 responses then carry `Alt-Svc: h3=":443"; ma=86400`, which tells clients that HTTP/3 is there:

```cpp
app.listen_tls({"0.0.0.0", 443}, {.http3 = pace::http::http3_listen_options{}});
```

Every certificate must suit TLS 1.3 (an ECDSA, RSA or Ed25519 key). Set `alt_svc_max_age` to change or (with
`std::nullopt`) drop the advertisement.

## Redirect http to https

A cleartext listener with `https_redirect` answers every request with `308 Permanent Redirect` to the same host
and path over https:

```cpp
app.listen({"0.0.0.0", 80}, {.https_redirect = pace::http::https_redirect_options{}});
```

Set `.port` when HTTPS is not on 443.

## Workers

Set `run_options::workers` to run the server on several threads.

```cpp
app.run({.workers = 4});
```

Synchronize state shared by concurrent handlers. On Windows the first worker accepts TCP connections
and distributes them before the first I/O. On POSIX each worker listens on the shared port.
[`http3_listen_options::workers`](../reference/http/app.md#workers-and-http3) controls HTTP/3 separately.

## Reload certificates

Renew a certificate by replacing its files and sending `SIGHUP`:

```console
$ cp new.pem /etc/pace/example.pem && cp new-key.pem /etc/pace/example-key.pem
$ kill -HUP "$(pidof my-server)"
```

New handshakes on every worker, TCP and QUIC, use the new certificates; established connections keep theirs. If
a file is missing or invalid, every site keeps its previous certificate and `run_options::on_reload` receives the
error:

```cpp
app.run({.on_reload = [](std::exception_ptr error)
         {
             if (error)
             {
                 try { std::rethrow_exception(error); }
                 catch (const std::exception& failure) { std::cerr << "reload failed: " << failure.what() << '\n'; }
             }
         }});
```

Under systemd, `ExecReload=/bin/kill -HUP $MAINPID` makes `systemctl reload` do this. On Windows, where there is
no `SIGHUP`, call `app.reload_certificates()`, which throws the error instead.

## Stop from code and embed

`stop()` starts the same graceful stop as `SIGTERM`, from any thread: a Windows service's stop handler, an admin
endpoint or a test. To run the server inside your own context, without signal handlers, `co_await serve()`:

```cpp
co_await pace::with_task_group(
    [&](pace::task_group& group) -> pace::task<void>
    {
        auto server = group.spawn(app.serve({.drain_timeout = std::chrono::seconds(5)}));
        co_await wait_for_shutdown_request();
        app.stop();
        co_await std::move(server); // returns once the connections have drained
    }
);
```

Cancelling the `serve` task instead closes every connection at once.

## See also

- [Multi-protocol server reference](../reference/http/app.md)
- [HTTP server tutorial](../tutorial/03-http-server.md), [gateway tutorial](../tutorial/14-gateway.md)
- [HTTP configuration and recipes](http-recipes.md), [protocol tuning](protocol-tuning.md)
