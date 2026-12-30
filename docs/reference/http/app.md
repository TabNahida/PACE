# Multi-protocol server

[简体中文](app.zh.md) · [HTTP](README.md)

## Overview

`http::app` is an nginx-style server configured in C++: TCP listeners that serve HTTP/1.1 and HTTP/2, optionally
HTTP/3 on a TLS listener's port number, in front of virtual hosts (sites) chosen by the `Host` field or
`:authority`, with TLS certificates chosen by SNI and reloaded on `SIGHUP`. `run` serves on worker threads and
stops gracefully on `SIGINT` and `SIGTERM`; `serve` is the same server as a task on a context you run.

| Header | Package config |
|:--|:--|
| `<pace/http/app.hpp>`, included by `<pace/gateway.hpp>` | `http1` (on by default); TLS, HTTP/2 and HTTP/3 parts with `tls`, `http2`, `http3` |

Include `<pace/gateway.hpp>` to use `http::app`; `<pace/http/app.hpp>` alone and the umbrella `<pace/pace.hpp>`
declare it too. `<pace/http.hpp>` and `<pace/http1.hpp>` do not: they stop at the router and at
[`http1::app`](../http1/app.md).

The names are in namespace `pace::http` and exported by the named module `pace.gateway`. The app builds on the
gateway listener ([`serve_gateway`](../gateway/README.md#shared-tcp-listener)), the HTTP/1, HTTP/2 and HTTP/3
servers and their `server_options`, the [router](router.md) and the [gateway services](../gateway/README.md); it adds
no protocol code of its own. There is no configuration file format.

Features absent from a build are absent from the API at compile time: without TLS there is no `listen_tls`,
`tls_listen_options`, `certificate`, `reload_certificates` or `run_options::on_reload`; without HTTP/2 the
`http2` fields are missing and listeners serve HTTP/1.1 only; without HTTP/3 there is no `http3_listen_options`
or `tls_listen_options::http3`. What remains means the same in every build.

### `http1::app` and `http::app`

| | [`http1::app`](../http1/app.md) | `http::app` |
|:--|:--|:--|
| Protocols | HTTP/1.1 | HTTP/1.1, h2c, TLS with HTTP/1.1 and HTTP/2, HTTP/3 |
| Listeners | One endpoint | Any number, cleartext, TLS or redirecting |
| Virtual hosts | Through `router::host` | Sites with their own routes and certificates |
| Signals | None | Graceful stop on `SIGINT`/`SIGTERM`, certificate reload on `SIGHUP` |
| Stopping from code | Stop your own context | `stop()` |

Both apps support `route`, the same method shortcuts, `any`, `mount` and `proxy`.
`http1::app` stays the small HTTP/1-only application; `http::app` does not replace it.

## Synopsis

```cpp
#include <pace/gateway.hpp>

int main()
{
    pace::http::app app;
    app.get("/", [] { return pace::http::text("default site\n"); });
    app.site({"example.com", "www.example.com"})
        .get("/", [] { return pace::http::text("example.com\n"); })
        .mount("/assets", "./public");
    app.site({"*.api.example.com"}).proxy("/", "http://127.0.0.1:9000");
    app.listen({"127.0.0.1", 8080});
    app.run(); // until SIGINT or SIGTERM
}
```

With TLS, HTTP/3 and a redirect (a build with TLS and HTTP/3):

```cpp
pace::http::app app;
app.certificate("default.pem", "default-key.pem");
app.site({"example.com"}).certificate("example.pem", "example-key.pem").get("/", handler);
app.listen({"0.0.0.0", 80}, {.https_redirect = pace::http::https_redirect_options{}});
app.listen_tls({"0.0.0.0", 443}, {.http3 = pace::http::http3_listen_options{}});
app.run({.workers = 4});
```

## Types

### `app`

```cpp
class app
{
public:
    app();
    explicit app(router_options options);
    app(app&&) noexcept;
    app& operator=(app&&) noexcept;

    // The default site
    template <class Function> app& route(std::string method, std::string path, Function&& function);
    template <class Function> app& get(std::string path, Function&& function);
    template <class Function> app& post(std::string path, Function&& function);
    template <class Function> app& put(std::string path, Function&& function);
    template <class Function> app& patch(std::string path, Function&& function);
    template <class Function> app& del(std::string path, Function&& function);
    template <class Function> app& head(std::string path, Function&& function);
    template <class Function> app& options(std::string path, Function&& function);
    template <class Function> app& any(std::string path, Function&& function);
    app& mount_routes(std::string prefix, router routes);
    app& mount(std::string prefix, std::filesystem::path directory);
    app& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);
    app& proxy(std::string prefix, std::vector<std::string> upstreams);   // and the five other proxy overloads
    app& certificate(std::filesystem::path chain, std::filesystem::path key);           // TLS builds
    app& certificate(std::shared_ptr<const crypto::credentials> identity);              // TLS builds
    [[nodiscard]] http::site& default_site() noexcept;

    http::site& site(std::vector<std::string> names);
    http::site& site(std::vector<std::string> names, router_options options);
    app& on_error(handler_error_callback callback);
    app& observe(std::shared_ptr<gateway::observer> sink);
    app& observe_writes(std::shared_ptr<gateway::observer> sink);

    app& listen(tcp::endpoint endpoint, listen_options options = {});
    app& listen_tls(tcp::endpoint endpoint, tls_listen_options options = {});           // TLS builds

    void run(run_options options = {}) const;
    [[nodiscard]] task<void> serve(serve_options options = {}) const;
    void stop();
    void reload_certificates();                                                         // TLS builds
};
```

**Configuration.** The routes, mounts, proxies and certificate set on the app itself belong to the default site;
the members behave as on [`site`](#site) and return `*this`. `site(names)` adds a site and returns it; the
reference stays valid as long as the app. `listen` and `listen_tls` add listeners; an app may have any number.
Configure the app on one thread before serving. Use a dynamic router for later route changes.

`http::app app({.automatic_options = true});` enables 204 replies with `Allow` for unhandled `OPTIONS`
on a matched path. The default site and each `site(names)` inherit the app's [router options](router.md#router_options).
Use `site(names, options)` to choose both settings for one site. For example, `app.site({"manual.example"}, {})`
uses static routes and disables automatic replies on that site. Each site owns an independent table.
When `.dynamic = true`, keep a copy from `site.routes()` or `app.default_site().routes()` for live updates.

**Serving.**

| Member | Effect |
|:--|:--|
| `run(options)` | Validates the configuration, loads the certificates and binds the listeners. Serves on `options.workers` contexts until a graceful stop completes. The calling thread runs the first context. Handles signals (see [lifecycle](#lifecycle)) |
| `serve(options)` | Validates and loads the certificates before it returns, then returns a task that binds every listener on the current context when it starts and serves until a graceful stop completes. Installs no signal handler. The task does not borrow the app. Cancelling it closes every connection at once |
| `stop()` | Starts a graceful stop of every `run` and `serve` of this app in progress and returns at once. A stop requested while none is in progress is remembered: the next `run` or `serve` binds its listeners and then stops gracefully at once, so a stop from another thread (a service control handler, say) cannot be lost in the window before serving starts. Several such stops count as one, and the next `run` or `serve` consumes it |
| `reload_certificates()` | Reads every certificate given as files again for every `run` and `serve` in progress; see [certificates](#certificates) |

`stop` and `reload_certificates` are thread-safe; the other members are not. A moved-from app may only be
destroyed or assigned to; `stop` and `reload_certificates` then do nothing.

Set `on_error` before serving to share a [handler error callback](README.md) across listeners.
A protocol's own `server_options::on_error` takes precedence. Pass `{}` to clear the app default.
Use `observe` for the existing handler completion callbacks or `observe_writes` to receive a
[write report](../gateway/README.md) on completion or abandonment. The last registration wins.
Pass `nullptr` to disable either mode.

### `site`

```cpp
class site
{
public:
    template <class Function> site& route(std::string method, std::string path, Function&& function);
    template <class Function> site& get(std::string path, Function&& function);
    template <class Function> site& post(std::string path, Function&& function);
    template <class Function> site& put(std::string path, Function&& function);
    template <class Function> site& patch(std::string path, Function&& function);
    template <class Function> site& del(std::string path, Function&& function);
    template <class Function> site& head(std::string path, Function&& function);
    template <class Function> site& options(std::string path, Function&& function);
    template <class Function> site& any(std::string path, Function&& function);
    site& mount_routes(std::string prefix, router routes);
    site& mount(std::string prefix, std::filesystem::path directory);
    site& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);
    site& proxy(std::string prefix, std::vector<std::string> upstreams);
    site& proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options);
    site& proxy(std::string prefix, std::initializer_list<std::string> upstreams);
    site& proxy(std::string prefix, std::initializer_list<std::string> upstreams, gateway::reverse_proxy_options options);
    site& proxy(std::string prefix, std::string upstream);
    site& proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options);
    site& certificate(std::filesystem::path chain, std::filesystem::path key);           // TLS builds
    site& certificate(std::shared_ptr<const crypto::credentials> identity);              // TLS builds

    [[nodiscard]] const std::vector<std::string>& names() const noexcept;
    [[nodiscard]] router routes() const;
};
```

A site is created by `app::site` and owned by the app; it cannot be copied or created on its own.

| Member | Effect |
|:--|:--|
| `route_regex`, `get_regex` | Explicit [RE2 routes](router.md#reserved-characters) when built with `--http_regex=y` |
| `route(method, path, function)` | Register a method on a literal or patterned path with a handler accepted by [`make_handler`](router.md#make_handler) |
| `get`, `post`, `put`, `patch`, `del`, `head`, `options` | Register `GET`, `POST`, `PUT`, `PATCH`, `DELETE`, `HEAD` or `OPTIONS` |
| `any(path, function)` | Handle remaining methods on the selected path after explicit methods and the `HEAD` fallback to `GET`, before automatic `OPTIONS` |
| `mount_routes(prefix, routes)` | Mount a static or dynamic [`router`](router.md#router_options) preserving the full path |
| `mount(prefix, directory, options)` | A [`static_files`](../gateway/README.md#static_files) service under `prefix` |
| `proxy(prefix, upstreams, options)` | A [`reverse_proxy`](../gateway/README.md#reverse_proxy) to one or more upstream base URLs under `prefix` |
| `certificate(chain, key)` | The site's TLS certificate from a PEM chain (leaf first) and its unencrypted PEM key, read when serving starts and again by every reload |
| `certificate(identity)` | The site's TLS certificate, already loaded; a reload keeps it |
| `names()` | The host names in normalized form; empty for the default site |
| `routes()` | A copy of the routes |

The configuration members are those of [`http1::app`](../http1/app.md) and follow the same matching rules.

### `listen_options`

**Review wildcard exposure before upgrading to 1.2.1.** For `listen` and `listen_tls`, both `0.0.0.0` and `::`
default to `listen_family::automatic`. Clients on the other address family may now reach your service. To restrict
access, set `.family` to `pace::http::listen_family::ipv4` or `pace::http::listen_family::ipv6`. Set each explicitly
when binding separately on one port. For wildcards this takes precedence over `tcp.ipv6_only`. Concrete addresses
(including loopback), low-level TCP and UDP and caller-owned listeners retain their behavior.

The app binds separate sockets so IPv4 peers retain native addresses. Both sockets share the port number even
with port 0, including the corresponding UDP port for HTTP/3. `on_listening` reports actual endpoints in configuration
order, IPv4 then IPv6 for a pair. The connection cap applies across both families. Automatic mode skips an
unsupported or unavailable family when the other works. An unavailable explicit family or a fixed port conflict
fails startup and releases the sockets.

```cpp
struct listen_options
{
    pace::tcp::listen_options tcp{};
    std::chrono::milliseconds accept_timeout{5000};
    pace::http1::server_options http1{};
    pace::http2::server_options http2{};                     // HTTP/2 builds
    std::optional<https_redirect_options> https_redirect{};
    std::optional<std::size_t> max_connections{};
    listen_family family = listen_family::automatic;
    bool rebalance_http1 = false;
};
```

A cleartext listener: HTTP/1.1 and, in builds with HTTP/2, HTTP/2 with prior knowledge (h2c) on the same port.
In 1.0, h2c is always on for cleartext listeners in builds with HTTP/2; there is no option to turn it off (a
switch can be added compatibly later). The upgrade from HTTP/1.1 (`Upgrade: h2c`) is not offered: a request that
asks for it, such as the one `curl --http2` sends, is answered over HTTP/1.1, with `Connection: close`.

**WebSocket.** A WebSocket route runs [`websocket::accept_handler`](../websocket/README.md#extended-connect).
Registered on `GET`, it serves the RFC 6455 HTTP/1.1 Upgrade handshake (`ws://` on a cleartext listener, `wss://`
on a TLS listener that negotiated `http/1.1`); registered on `CONNECT`, it serves extended CONNECT
([RFC 8441](https://www.rfc-editor.org/rfc/rfc8441) on HTTP/2, [RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)
on HTTP/3). Register the same handler on both to reach every client:

```cpp
const auto chat = pace::websocket::accept_handler(session, {"chat"}, authorize);
app.route("CONNECT", "/chat", chat).get("/chat", chat);
```

The handler validates the Upgrade, answers 101 and runs the session on the HTTP/1.1 connection, with the same
`authorize` (and so the same `Origin` policy), subprotocol selection and `limits` as on extended CONNECT; see
[`accept_handler`](../websocket/README.md#extended-connect) for the answers to invalid handshakes. A route that is not
a WebSocket route ignores an `Upgrade` request: it gets the route's ordinary HTTP/1.1 answer (404 or 405 without a
matching route), with `Connection: close`. A CONNECT-only route therefore answers a `ws://` client with 405, as in
1.0; add the `GET` route to serve it.

| Field | Meaning |
|:--|:--|
| `tcp` | Socket settings ([`tcp::listen_options`](../net/tcp.md)): backlog, IPv6-only, socket options, trusted PROXY protocol. On POSIX the app enables `reuse_port` for multiple workers. Windows rejects an explicit `reuse_port = true` |
| `accept_timeout` | Time from accepting a connection through classification and its first request head; must be positive |
| `max_connections` | The most TCP connections of this listener open at once, counted across the workers. A connection accepted beyond it is closed at once, without a response. Empty (the default): no limit. A set value must be nonzero |
| `http1`, `http2` | The servers' limits and timeouts ([HTTP/1](../http1/server.md#server_options), [HTTP/2](../http2/README.md)) |
| `https_redirect` | When set, every request is answered with a redirect to https instead of being served |
| `rebalance_http1` | Allow a busy POSIX worker to transfer an idle HTTP/1 connection between buffered requests. Defaults to false |

### `https_redirect_options`

```cpp
struct https_redirect_options
{
    std::uint16_t port = 443;
};
```

A redirecting listener answers every request, whatever its method, with `308 Permanent Redirect` and
`Location: https://<host>[:port]<target>`: the request's host without its port (an IPv6 address in brackets), the
`port` unless it is 443, and the request target. A request without a valid `Host` gets 400. `port` must be nonzero.

### `tls_listen_options`

```cpp
struct tls_listen_options
{
    pace::tcp::listen_options tcp{};
    std::chrono::milliseconds accept_timeout{5000};
    pace::http1::server_options http1{};
    pace::http2::server_options http2{};                     // HTTP/2 builds
    pace::tls::config tls{};
    std::optional<http3_listen_options> http3{};             // HTTP/3 builds
    std::optional<std::size_t> max_connections{};
    listen_family family = listen_family::automatic;
};
```

A TLS listener: HTTP/1.1, and HTTP/2 in builds with HTTP/2, chosen by ALPN (`h2`, `http/1.1`). TLS builds only.

| Field | Meaning |
|:--|:--|
| `tcp`, `accept_timeout`, `http1`, `http2`, `max_connections` | As for `listen_options`; `accept_timeout` also bounds the TLS handshake, and `max_connections` does not count HTTP/3 connections |
| `tls` | TLS settings shared by every site: versions, groups, ciphers, tickets, client authentication, ECH keys, key log. The app chooses certificates and ALPN, so `identity`, `select_identity`, `server_names` and `alpn` must stay empty and `missing_sni` and `unknown_sni` must stay `use_default`. Copied |
| `http3` | When set, HTTP/3 over QUIC on the UDP port with the TCP port's number |

### `http3_listen_options`

```cpp
struct http3_listen_options
{
    pace::http3::server_options server{};
    pace::quic::transport_options transport{};
    std::optional<std::chrono::seconds> alt_svc_max_age = std::chrono::hours(24);
    http3_workers workers = http3_workers::automatic;
    bool balance_initial = false;
};

enum class http3_workers { automatic, first, every };
```

HTTP/3 builds only.

| Field | Meaning |
|:--|:--|
| `server` | HTTP/3 limits and timeouts ([HTTP/3](../http3/README.md)) |
| `transport` | QUIC settings of the listener ([QUIC](../quic/README.md)) |
| `alt_svc_max_age` | The TCP listener adds `Alt-Svc: h3=":<port>"; ma=<seconds>` to its HTTP/1 and HTTP/2 responses, unless the handler set `Alt-Svc` itself, so clients find HTTP/3. Empty: no `Alt-Svc`. Must not be negative |
| `workers` | Which workers of `run` serve HTTP/3: `every`, through a QUIC listener group; `first`, from one UDP socket, as PACE 1.0 did; `automatic` (the default), `every` where each worker can bind its own socket (`SO_REUSEPORT`: Linux, macOS, the BSDs) and `first` elsewhere (Windows). See [Workers and HTTP/3](#workers-and-http3) |
| `balance_initial` | With multiple workers and Linux kernel routing, distribute new handshakes by connection count. Off by default. Existing connections stay on their workers. See [QUIC listener groups](../quic/README.md) |

HTTP/3 responses carry no `Alt-Svc`. With port 0, the app picks a free TCP port and binds UDP on the same number.

### `run_options`

```cpp
struct run_options
{
    std::size_t workers = 1;
    std::optional<std::chrono::milliseconds> drain_timeout = std::chrono::seconds(30);
    std::function<void(std::span<const tcp::endpoint>)> on_listening{};
    std::function<void(std::exception_ptr)> on_reload{};      // TLS builds
    std::function<void(std::size_t)> on_worker_start{};
};
```

| Field | Meaning |
|:--|:--|
| `workers` | Number of worker threads. Each runs its own `io_context`. Must be nonzero |
| `drain_timeout` | After a stop request, how long requests in flight may take before the remaining connections are closed. Empty: wait for them. A set value must be positive |
| `on_listening` | Called once with the bound endpoints, in `listen` order, after binding and before serving (a port of 0 is resolved). Connections made from it wait in the listen backlog |
| `on_reload` | Called on the first worker after each reload that `SIGHUP` started: a null pointer on success, else the error. It must not block; an exception it throws is ignored |
| `on_worker_start` | Runs once per worker in its own `io_context` after `on_listening` returns. Use the zero-based worker index to set affinity or initialize thread-local data. Calls may overlap. Each worker can start serving once its own callback returns. An exception stops the app and `run` rethrows the first error. |

### `serve_options`

```cpp
struct serve_options
{
    std::optional<std::chrono::milliseconds> drain_timeout = std::chrono::seconds(30);
    std::function<void(std::span<const tcp::endpoint>)> on_listening{};
};
```

As in `run_options`, for `serve`.

## Virtual hosts

**Names.** A site has one or more names: exact DNS names (`example.com`), wildcards (`*.example.com`, which
match one or more labels in front of `.example.com` but not `example.com` itself) and IP addresses. Names are
matched case-insensitively, without a trailing dot and without the port; a name may not contain a port. The same
name on two sites is an error. An exact name beats a wildcard and the longest wildcard wins.

**Routing.** A request goes to the site that claims the name in its `Host` field (HTTP/1) or `:authority`
(HTTP/2, HTTP/3). The exact rule, in order:

1. The protocol layer rejects requests without a usable authority before the app sees them: an HTTP/1.1 request
   without `Host`, any HTTP/1 request with two `Host` lines or a `Host` that is not `uri-host[:port]` (400, RFC 9112
   section 3.2), and an HTTP/2 or HTTP/3 request with neither `:authority` nor `Host` (a malformed request; the
   stream is reset).
2. A classic `CONNECT` names the proxied authority, not this server, so its site is chosen by the TLS SNI (the
   default site on cleartext listeners).
3. A host that is not a DNS name or an IP address with an optional port (for example `my_host`, `a..example`) gets
   400.
4. A valid host goes to the site that claims it; a valid host no site claims goes to the default site: the routes on
   the app itself.
5. An HTTP/1.0 request without `Host`, the only request that reaches the app with no host, goes to the default
   site.

**Certificates.** On a TLS listener (TCP or QUIC) the certificate is chosen by SNI with the same name rules: the
certificate of the site that claims the SNI name. A site without a certificate, a name no site claims and a
handshake without SNI use the default site's certificate; without one, those handshakes fail. A TLS listener needs
at least one certificate on some site.

**Misdirected requests.** A TLS client may send a request for one host on a connection set up for another
(HTTP/2 connection reuse does this). The app routes by the host, and answers `421 Misdirected Request` when the
certificate the connection negotiated does not serve the host's site: the request is served if the host's site
uses that certificate (its own, or the default one when it has none), or if the certificate is valid for the host
name; otherwise 421, so the client retries on a connection with the right certificate. HTTP/1 closes the
connection after a 421. Cleartext listeners never answer 421.

## Lifecycle

**Binding.** `run` and `serve` validate the whole configuration and load the certificate files first; then they
bind every listener, calling `on_listening` once all are bound. Nothing is bound when validation or loading fails.

**Graceful stop.** `SIGINT`, `SIGTERM` (under `run`) and `stop()` start a graceful stop: every TCP listener
closes, so new connections are refused; HTTP/2 and HTTP/3 connections get GOAWAY and finish their open streams;
kept-alive HTTP/1 connections waiting for their next request are closed, and a request in flight is answered with
`Connection: close`; HTTP/3 connections that arrive during the stop get GOAWAY at once. A connection accepted just
before the stop still gets its first request answered, within `accept_timeout`. When every connection has ended,
`run` or `serve` returns. Upgraded connections and tunnels (WebSocket, `CONNECT`) are not interrupted by the stop
itself. After `drain_timeout` the remaining connections are closed. A second `SIGINT` or `SIGTERM` closes them at
once.

**Reload.** Under `run`, `SIGHUP` reloads the certificates and reports the result to `on_reload`.

**Windows.** `run` stops gracefully on Ctrl+C, Ctrl+Break, closing the console, logoff and shutdown (the console
control events behind [`process_signal`](../runtime/handles-and-signals.md)). Windows has no `SIGHUP`: call
`reload_certificates()`, or `pace::deliver_signal(pace::process_signal::hangup)` to reach `run`'s handler. A
service control handler calls `stop()`.

## Certificates

A certificate given as files is read when serving starts and again on every reload; one given as a loaded
`crypto::credentials` is kept. A reload loads every file before it changes anything: on success, new TLS and QUIC
handshakes on every worker and listener use the new certificates, and established connections keep theirs. If any
file cannot be loaded, every site keeps its previous certificate and the error is reported: thrown by
`reload_certificates()`, passed to `on_reload` after `SIGHUP`. With HTTP/3, every certificate must be able to sign
a TLS 1.3 handshake (ECDSA, RSA-PSS or Ed25519 keys), when serving starts and at every reload.

## Workers and HTTP/3

On Windows, the first worker accepts connections on one exclusive TCP socket per bound endpoint.
A new socket can change workers only before its first I/O. On POSIX, multiple workers share the port
through `SO_REUSEPORT` (`SO_REUSEPORT_LB` on FreeBSD), and the kernel chooses a listening socket.

Before reading from a new connection, the accepting worker checks
the number of open and queued connections on each worker for that bound TCP endpoint. It keeps the connection
on a tie, or hands it to a less loaded worker. Each worker can queue 64 handoffs per endpoint. If the queue
is full or closed, the accepting worker serves the connection locally. The original accept deadline and
listener-wide connection limit still apply. By default established connections stay on one worker. A busy HTTP/2
connection counts as one connection regardless of its stream count.

On a plain TCP listener, `app.listen(endpoint, {.rebalance_http1 = true})` also samples which connections
complete repeated requests on each worker. If the distribution stays uneven, a worker may transfer a connection
after a buffered reply, once the request, writes and any read-ahead are finished. The new worker keeps the
request count and charges queue time against the next header and request deadlines. A busy or stopped
destination leaves the socket on its original worker. Requests on one connection can now use different
thread-local state. Leave this option off if your handler depends on worker affinity.

This option applies to multi-worker `run` on POSIX. HTTP/1 admission callbacks, streaming exchanges, tunnels,
TLS, HTTP/2 and HTTP/3 keep their existing worker assignment.

`http3_listen_options::workers` controls HTTP/3 independently. With `every`, each HTTP/3 port uses a
[`quic::listener_group`](../quic/README.md#listener-groups) across the workers. The kernel hashes UDP by addresses, which change when a client's NAT rebinds or the client migrates, so the group routes by
connection ID instead: each worker issues connection IDs that name it, and every datagram reaches the worker that
owns its connection. On Linux an eBPF program does this in the kernel when the process may load it (CAP_BPF or
CAP_SYS_ADMIN); otherwise the worker that receives a datagram hands it to the owner. New connections spread across
the workers.

On macOS and the BSDs other than FreeBSD one socket of a UDP port receives every datagram, and its worker forwards
each to its owner; spreading still pays, as the measurements below show. Where `SO_REUSEPORT` does not exist
(Windows) the group would share one socket, whose worker also sends for all, and that loses to one worker on larger
responses: there `automatic` keeps HTTP/3 on the first worker. `serve` runs one worker and one UDP socket.

| Host | Server | 64-byte bodies | 4 KiB bodies |
|:--|:--|--:|--:|
| Linux, Xeon E5-2683 v4, server pinned to its CPUs, eBPF unavailable | 1 worker | 135,000 | 85,000 |
| | 4 workers, a socket each | 485,000 | 264,000 |
| | 4 workers, one socket (`single_socket`) | 311,000 | 68,000 |
| macOS, 12-core Apple M6, load average near 10 | 1 worker | 198,000 | 69,000 |
| | 4 workers, a socket each | 448,000 | 116,000 |

HTTP/3 requests a second, PACE's HTTP/3 load client on the same host with 32 connections of 8 streams, median of
three 5-second runs.

**Behaviour change since 1.0**, where HTTP/3 ran on the first worker only. Set
`http3_listen_options::workers` to `http3_workers::first` to keep that: one UDP socket on the first worker, which then
runs every HTTP/3 handler.

## Errors

| Situation | Exception |
|:--|:--|
| `site` with no name, an invalid name, a name with a port or a name another site has | `std::invalid_argument` from `site` |
| `certificate` with an empty path or a null identity | `std::invalid_argument` from `certificate` |
| No listener; zero workers; a drain timeout, accept timeout or server timeout that is not positive; a `max_connections` of 0; a redirect port of 0; a negative `alt_svc_max_age` | `std::invalid_argument` from `run` or `serve`, before binding |
| A TLS listener without any certificate; `tls_listen_options::tls` with an identity, `select_identity`, `server_names`, ALPN or an SNI policy | `std::invalid_argument` from `run` or `serve`, before binding |
| A certificate file that cannot be read | `std::system_error` with the operating system's code, before binding |
| Invalid PEM, a key that does not match, a certificate HTTP/3 cannot use | `std::invalid_argument`, before binding |
| `run` on a thread that already runs a PACE context | `std::logic_error` |
| Bind failure or unsupported socket option | `std::system_error` from `run` or the `serve` task |
| A failed reload | Thrown by `reload_certificates()`, passed to `on_reload`; the previous certificates stay |
| An error that ends a listener | The other listeners stop gracefully; `run` or `serve` then throws it |

Errors of single requests and connections are handled by the servers and never leave `run` or `serve`.

## Threads and concurrency

Handlers run on the worker assigned to the connection. Synchronize any state they share across threads.
`stop`, `reload_certificates` and the callbacks are safe from
any thread; `on_listening` runs on the thread that called `run` (on the context for `serve`), `on_reload` on the
first worker.

## Lifetime and ownership

The app owns its sites. `run` and `serve` copy the routes, listeners and certificate sources. The `serve` task
does not borrow the app. Static route copies retain the original table. Dynamic route copies receive later
updates. `stop` and `reload_certificates` reach every server started from the app.

## Limits and defaults

| Item | Default |
|:--|:--|
| `workers` | 1 |
| `drain_timeout` | 30 s |
| `accept_timeout` | 5 s |
| `max_connections` | Empty (no limit) |
| Server limits and timeouts | Those of `http1`, `http2` and `http3::server_options` |
| HTTP/3 | Off; on with `tls_listen_options::http3` |
| `alt_svc_max_age` | 24 hours when HTTP/3 is on |
| HTTP/3 workers (`http3_listen_options::workers`) | `automatic`: every worker of `run` where `SO_REUSEPORT` exists, the first elsewhere |
| HTTPS redirect | Off |
| ALPN on TLS listeners | `h2`, `http/1.1` (only `http/1.1` without HTTP/2); `h3` over QUIC |

## See also

- [Guide: run a multi-protocol server](../../guides/multi-protocol-server.md)
- [HTTP/1 application](../http1/app.md), [routing](router.md), [gateway services and listener](../gateway/README.md)
- [TLS](../tls/README.md), [signals](../runtime/handles-and-signals.md)
