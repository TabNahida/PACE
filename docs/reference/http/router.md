# HTTP routing

[简体中文](router.zh.md) · [HTTP](README.md)

## Overview

`make_handler` turns an ordinary callable into an `http::handler`, and `router` dispatches requests to such
handlers by exact method and path. Both work with the HTTP/1, HTTP/2 and HTTP/3 servers.

| Header | Package config |
|:--|:--|
| `<pace/http.hpp>` (content in `<pace/http/router.hpp>`) | always included (header-only) |

`<pace/http1.hpp>` includes it too. The router is a small exact-match dispatcher: there are no path parameters,
wildcards, regular expressions, URL decoding, middleware or automatic `OPTIONS` replies.

## Synopsis

```cpp
#include <pace/http.hpp>
#include <pace/http1.hpp>

pace::http::router make_routes()
{
    pace::http::router routes;
    routes.get("/health", [] { return pace::http::text("ok\n"); });
    routes.post(
        "/echo",
        [](pace::http::request request) -> pace::task<pace::http::response>
        { co_return pace::http::response{.body = std::move(request.body)}; }
    );
    routes.add("DELETE", "/items", [](pace::http::request) { return pace::http::response{.status = 204}; });
    return routes;
}

pace::task<void> serve(pace::tcp::listener& listener)
{
    co_await pace::http1::serve(listener, make_routes());
}
```

## Types

### `router`

```cpp
class router
{
public:
    template <class Function>
    router& add(std::string method, std::string path, Function&& function);
    template <class Function>
    router& get(std::string path, Function&& function);
    template <class Function>
    router& post(std::string path, Function&& function);
    template <class Function>
    router& mount(std::string prefix, Function&& function);

    task<response> operator()(request incoming) const;
};
```

A `router` is itself a handler: it converts to `http::handler`, so it can be passed to any `serve` function or
wrapped by another handler. A default-constructed router answers every request with 404.

| Member | Effect |
|:--|:--|
| `add(method, path, function)` | Registers `function` for an exact method and path. Returns `*this` |
| `get(path, function)` | `add("GET", path, function)` |
| `post(path, function)` | `add("POST", path, function)` |
| `mount(prefix, function)` | Registers `function` for every method and for every path under `prefix` |
| `operator()(request)` | Dispatches one request and returns the selected handler's task |

`function` is adapted with [`make_handler`](#make_handler), so it has the same requirements.

**Registration rules.** `method` must be a non-empty HTTP token; `path` must start with `/` and contain no space,
control character, `?` or `#`. Registering the same method and path twice throws. A mount prefix must start
with `/` and contain no space, control character, `?`, `#` or `\`; trailing slashes are removed, so `/static/` and
`/static` are the same prefix, and mounting the same prefix twice throws.

**Matching.** The request target's query (from the first `?`) is ignored for matching, but the handler receives
the target unchanged. Methods and paths compare case-sensitively and byte for byte; percent escapes are not
decoded, so `/%68ello` does not match `/hello`. For a request:

1. If a route has the request's exact path and method, it runs.
2. A `HEAD` request with no `HEAD` route on that path runs the path's `GET` route. The handler sees method
   `HEAD`; the protocol writes the response headers and drops the body.
3. If no route has that exact path, the mount with the longest matching prefix runs. A prefix matches whole path
   segments: `/api` matches `/api` and `/api/x`, not `/apix`. Prefix `/` matches every path. The mounted handler
   receives the full, unstripped target.
4. If no route and no mount matches, the reply is 404 with body `Not Found\n`.
5. If routes exist for the path but none for this method, the reply is 405 with body `Method Not Allowed\n` and
   an `Allow` field listing the path's methods in registration order, with `HEAD` added after `GET` when there
   is no explicit `HEAD` route.

An exact path therefore always wins over a mount, even when its method does not match.

**Copies.** Copying a router is cheap: copies share one route table. The first registration on a copy gives that
copy its own table, so routes added to a copy never change the original. The callables themselves stay shared
between the copies. Servers copy their handler for every connection; sharing the table keeps that copy free of
allocation.

## Functions

### `make_handler`

```cpp
template <class Function>
handler make_handler(Function&& function);
```

Adapts `function` to `http::handler`. `function` is called either with the `request` or with no arguments (the
request form is used when both are possible), and must return exactly `response` or `task<response>`; anything
else fails to compile with a `static_assert`. The adapter takes ownership of the callable, including one with
move-only captures or an existing `http::handler`. An invocation's task keeps its callable alive from creation
through completion, even if the adapter or router is destroyed. Objects captured by reference must outlive
the server.

The call is lazy: `function` runs when the returned task is first resumed, and an exception it throws is stored
in the task and rethrown at `co_await`. A function that returns `response` runs synchronously on the server's
event loop and must not block.

A service with a `const` member `as_handler()` that returns `http::handler`, such as
[`gateway::reverse_proxy`](../gateway/README.md#reverse_proxy), is adapted by calling that member, so mounting it
keeps its streaming and tunnel paths.

The adapter's implementation helpers are in `pace::http::detail` and are not part of the API.

## Errors

| Situation | Result |
|:--|:--|
| Invalid method, path or prefix, duplicate route or duplicate mount | `add`/`get`/`post`/`mount` throw `std::invalid_argument`; the router is unchanged |
| Callable with the wrong return type | Compile error |
| Exception from the selected handler | Propagates out of the returned task. A server converts it to its error reply (500 on HTTP/1) |
| No match | 404 or 405 response, not an exception |

## Threads and concurrency

Register every route before the router is handed to a server. Registration while the same router (or a copy that
still shares its table) is serving is not supported. Dispatch itself only reads the table, so copies of one
router may dispatch concurrently on different worker threads. The handlers are shared between those threads;
any state they hold or capture must be synchronized by the application.

## Lifetime and ownership

The router owns its routes and the adapted callables, shared between copies. A server that receives a router by
value holds its own copy, so the original may be destroyed or changed afterwards without affecting it.

## Limits and defaults

| Item | Value |
|:--|:--|
| Path lookup | One binary search over the sorted paths, then a scan of that path's methods |
| Mount lookup | Linear scan of the mounts, only when no exact path exists |
| Default response for an empty router | 404 `Not Found\n` |
| Default methods of `get` / `post` | `GET` / `POST` |

## Virtual hosts

Build a path router for each host and register it with `routes.host(pattern, paths)`. Host patterns are ASCII
DNS names, IP literals or wildcard DNS suffixes such as `*.example.com`. Use brackets for IPv6 and append
`:port` to constrain a pattern to that port. Names match case-insensitively and ignore one trailing dot.
An absent port has the same meaning as the scheme's default port. An unqualified pattern matches any port.

The exact host wins over any wildcard. The longest wildcard wins among matching suffixes and matches one or
more labels below its apex. For the same pattern, a matching explicit port wins. Routes registered on the outer
router form the default table. A request uses only the chosen host's path table.

HTTP/1 reads `Host`. The multiplexed servers use the authority received in the request head. The router answers
400 for a missing or invalid authority that reaches it, 421 for an unmatched secure request without a default,
and 404 for the corresponding cleartext request. HTTP/2 and HTTP/3 also enforce their own pseudo-field and
message validation.

For HTTP/1 absolute-form request targets, the router uses the URI authority and its scheme's default port for
virtual-host selection. It matches routes using the path and passes the path and query to the handler.

On a TCP TLS listener, configure the certificate contexts with the same DNS suffixes in
`tls::add_server_name`. SNI contains a DNS name without a port. When the request authority and the
TLS name identify different virtual hosts, the router answers 421. HTTP/1 and HTTP/2 request heads expose their
connection metadata through `request.connection`. [TLS SNI routing](../tls/README.md#server-name-routing-sni)

For classic CONNECT, the authority identifies the tunnel destination. The router uses TLS SNI and the
listener's scheme default port to select the virtual host when SNI is available. Without SNI it uses the
default table. Extended CONNECT follows ordinary authority routing, including the SNI comparison.

## Reading and writing a body incrementally

Register a callable with signature `task<void>(request, body_reader&, body_writer&)` through the same
`add`, `get`, `post` and `mount` methods. Pass the router or `make_handler(callable)` to the server. The
handler starts after the request head arrives. The adapter keeps the callable and request head alive through
completion, including when the callable takes `const request&` or `request&&`. The head has an empty body.

Await `reader.read()` for an owned chunk. An empty string marks the end and makes `reader.trailers` available.
Use `reader.buffered_limit` if your handler needs to collect the whole request. On HTTP/1, after intentionally
cancelling and joining an upload read, call `reader.abandon()` to finish the response and close if input remains.
Other transports can leave this callback empty.

Call `co_await writer.inform(head)` before `start()` to send an informational response such as 103 Early Hints.
The head carries fields only. Each exchange permits up to eight informational heads.
Call `co_await writer.start(response_head)` once, optionally passing the exact body length as a second argument.
Supply an empty body and trailer map in the head. Await each `writer.write(bytes)` while its bytes are valid.
The handler may alternate reads and writes. Returning completes the response. Each endpoint supports one
outstanding operation and lives only for this invocation.

Without a declared length, HTTP/1.1 uses chunked framing and HTTP/1.0 closes the connection. HTTP/2 and HTTP/3
use DATA frames and enforce the configured per-stream body limit across all chunks. The transports apply
backpressure to both directions. HTTP/1 uses a bounded drain when the handler completes a response with unread
request bytes. HTTP/2 and HTTP/3 send 500 if a handler fails before the response head and reset just that stream
after the head has been sent. See the [HTTP/1 server options](../http1/server.md#server_options) for deadlines.

## See also

- [HTTP messages](README.md) and [URL clients](clients.md)
- [HTTP/1 application](../http1/app.md): `http1::app` registers routes on an internal router
- [Gateway services](../gateway/README.md): `static_files` and `reverse_proxy` are mounted with `mount`
- Tutorial: [HTTP server](../../tutorial/03-http-server.md)
