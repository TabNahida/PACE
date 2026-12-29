# HTTP routing

[简体中文](router.zh.md) · [HTTP](README.md)

## Overview

`make_handler` turns an ordinary callable into an [`http::handler`](README.md#handler), and `router` dispatches
requests to such handlers by method and path, optionally per virtual host. Both work with the HTTP/1, HTTP/2
and HTTP/3 servers.

| Header | Package config |
|:--|:--|
| `<pace/http.hpp>` (content in `<pace/http/router.hpp>`) | always included |

`<pace/http1.hpp>` includes it too. Routes accept literal paths, named segments and terminal wildcards. RE2 is optional.
The router preserves escapes. Automatic `OPTIONS` replies are opt-in. The header also declares
implementation support for `handler`, `make_handler`, `router` and the servers in `pace::http::detail`; those
names are not part of the API.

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
    routes.del("/items", [](pace::http::request) { return pace::http::response{.status = 204}; });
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
struct router_options
{
    bool dynamic = false;
    bool automatic_options = false;
};

class router
{
public:
    router() = default;
    router& use(middleware steps);
    explicit router(router_options options);
    router& not_found(handler handle);
    router& method_not_allowed(handler handle);
    router snapshot() const;
    void publish(router replacement);
    void update(const std::function<void(router&)>& edit);
    bool remove(std::string_view method, std::string_view path);
    bool remove_any(std::string_view path);
    bool unmount(std::string_view prefix);
    bool remove_host(std::string_view pattern);
    router& host(std::string_view pattern, router routes);
    template <class Function>
    router& add(std::string method, std::string path, Function&& function);
    template <class Function>
    router& route(std::string method, std::string path, Function&& function);
    template <class Function>
    router& get(std::string path, Function&& function);
    template <class Function>
    router& post(std::string path, Function&& function);
    template <class Function>
    router& put(std::string path, Function&& function);
    template <class Function>
    router& patch(std::string path, Function&& function);
    template <class Function>
    router& del(std::string path, Function&& function);
    template <class Function>
    router& head(std::string path, Function&& function);
    template <class Function>
    router& options(std::string path, Function&& function);
    template <class Function>
    router& any(std::string path, Function&& function);
    template <class Function>
    router& mount(std::string prefix, Function&& function);

    task<response> operator()(request incoming) const;
};
```

A `router` is itself a handler: it converts to `http::handler`, so it can be passed to any `serve` function.
Its streaming routes stay streaming when the router is passed directly or inside an `http::handler`; a lambda
that calls the router is a buffered handler instead. A default-constructed router answers every request with 404.

| Member | Effect |
|:--|:--|
| `host(pattern, routes)` | Registers the route table `routes` for an exact authority or a wildcard such as `*.example.com`, with an optional port; see [virtual hosts](#virtual-hosts). Returns `*this` |
| `add(method, path, function)` | Registers `function` for a method and a literal or [patterned path](#reserved-characters). Returns `*this` |
| `route(method, path, function)` | Alias for `add(method, path, function)` |
| `get(path, function)` | `add("GET", path, function)` |
| `post(path, function)` | `add("POST", path, function)` |
| `put(path, function)`, `patch(path, function)`, `del(path, function)` | Register `PUT`, `PATCH` or `DELETE` |
| `head(path, function)`, `options(path, function)` | Register explicit `HEAD` or `OPTIONS` |
| `any(path, function)` | Handle all remaining methods on this path, including extension methods |
| `mount(prefix, function)` | Registers `function` for every method and for every path under `prefix` |
| `operator()(request)` | Dispatches one request and returns the selected handler's task |

`function` is adapted with [`make_handler`](#make_handler), so it has the same requirements: a buffered or
streaming callable, a router, a service with `as_handler()`, or an `http::handler`.

**Registration rules.** `method` must be a non-empty HTTP token; `path` must start with `/` and contain no space,
control character, `?`, `#` or `\`. Registering the same method and path twice throws. A mount prefix must start
with `/` and contain no space, control character, `?`, `#` or `\`; trailing slashes are removed, so `/static/` and
`/static` are the same prefix, and mounting the same prefix twice throws.

<a id="reserved-characters"></a>
**Path parameters.** `/users/:id` and `/users/{id}` each bind one nonempty segment. Both accept
`/users/42`, where `req.path_param("id")` yields `"42"`. A parameter name must match
`[A-Za-z_][A-Za-z0-9_]*` and be unique in the pattern. The first differing segment favors a literal.
Registering two equivalent shapes with the same method throws, even with different names.
Inside a literal segment, `:` and `*` remain ordinary characters.

**Terminal wildcards.** With `/files/*`, a request for `/files/a/b?download=1` gives `"a/b"` from
`req.path_param("*")`. The slash is required. `/files/` matches with an empty tail, while `/files`
and `/filesx/a` do not match. Repeated slashes and percent escapes are preserved.
Use `/*` to include the root, or `/users/:id/files/*` to bind both `id` and the tail (capture 2).
A wildcard must occupy the entire final segment. `/*name` and `/*/more` are invalid.
More specific wildcard routes win, with literal segments ahead of parameters and parameters ahead
of the tail. `mount` still requires a literal prefix.

**Optional RE2.** Configure a source build with `xmake f --http_regex=y` to enable
`PACE_HAS_HTTP_REGEX`. The default build needs no regex library. Use `router.add_regex(method, pattern, fn)`
or `router.get_regex(pattern, fn)`. On an app or site, use `route_regex` or `get_regex`.
For example, `R"(/files/(?P<name>.+))"` captures `a/b` in `/files/a/b`. The router compiles each
expression at registration and tries full path matches in registration order using RE2's byte mode.
Invalid expressions throw `std::invalid_argument`. Ordinary routes never interpret a dot as a regex operator.

**Inline constraints.** With RE2 enabled, all method shortcuts, `any` and general method registration
on routers, apps and sites accept `{name:regex}`. For example, `/users/{id:[0-9]{2,4}}/avatar` binds two to four
digits to `id`. In `/v{ver:[0-9]+}/file-{name:[^/]+}.json`, the path `/v2/file-abc.json` binds
`ver` to `2` and `name` to `abc`.

Each constraint matches a nonempty part of one path segment. A segment can contain one constraint
with a literal prefix and suffix. Different segments may mix constraints, plain parameters and a final
wildcard. Captures follow route parameter order. Parentheses inside a constraint add no path captures.
Use `get_regex` for captures spanning slashes or individually numbered regex groups.

Registration compiles each constraint once. Quantifiers such as `{2,4}`, character classes such as
`[^{}]`, escaped braces and `\Q...\E` quoted text are recognized when locating the closing brace.
For example, `R"(/literal/{id:\{[0-9]+\}})"` matches literal braces around digits. Matching uses the
raw path, so encoded braces stay encoded. Invalid constraints or registration without RE2 throw
`std::invalid_argument`.

**Literal ends with a regex in the middle.** For an unconstrained segment, `/users/:id/avatar`
already works in the default build. To restrict the ID to digits, use the four-argument overload
`get_regex("/users/", R"((?P<id>[0-9]+))", "/avatar", fn)` on a router, app or site.
For other methods, use `add_regex(method, prefix, pattern, suffix, fn)` on a router or
`route_regex(method, prefix, pattern, suffix, fn)` on an app or site.

The prefix and suffix are literal, may be empty and must not overlap. A nonempty prefix starts with
`/`. The router checks both ends before sending only the middle to RE2 for a full match. Anchors
refer to the middle. In `/users/42/avatar?v=1`, capture zero is `/users/42/avatar` and the named
capture `id` is `42`. Inline constraints and both explicit regex forms share registration order.

All pattern routes expose `req.path_param("name")` and one-based `req.path_capture(1)`.
Index zero gives the matched path. Missing or unmatched captures give an empty view. Read the
views before changing or moving `req.target`. A saved copy of the request retains its captures
after the router is destroyed. Obtain fresh views from the copy. The query is excluded and `%2F` stays encoded.

For buffered server handlers, read-only requests borrow the matched segment or wildcard rule
until the handler completes, including across suspension. Copying or moving the request out
retains the rule. Explicit RE2 group names and offsets belong to the individual request.

**Matching.** The request target's query (from the first `?`) is ignored for matching, but the handler receives
the target unchanged. Methods and paths compare case-sensitively and byte for byte; percent escapes are not
decoded, so `/%68ello` does not match `/hello`. For a request:

1. Choose the path first. Literal paths win, followed by named segments, terminal wildcards and finally
   inline constraints or explicit regexes. A catch-all `/*` shadows regex routes. Use `mount("/", fn)` to
   fall back after RE2. Once a path matches, the router never tries a less specific path or mount.
2. Run the explicit method handler if present. A `HEAD` request without a `HEAD` handler falls back to
   `GET` on this path. The handler sees `HEAD` and the protocol omits the response body.
3. Otherwise run `any` on the selected path, regardless of registration order. This also handles `OPTIONS`.
   A second `any` for the same path shape throws. `route("*", path, fn)` registers the literal method `*`.
4. If no handler applies and `automatic_options` is enabled, an `OPTIONS` request receives an empty 204
   with `Allow`. Other unsupported methods receive 405 with `Allow` and default body `Method Not Allowed\n`.
5. Only when no path matches, try the mount with the longest matching prefix. Prefixes match whole segments.
   `/api` matches `/api` and `/api/x`. The root prefix `/` matches every path. Mounts receive the full target.
   With no matching mount, the default response is 404 with body `Not Found\n`.

`Allow` lists explicit methods in registration order. It inserts an implicit `HEAD` immediately after `GET`
and appends an implicit `OPTIONS` when enabled. Explicit `HEAD` and `OPTIONS` keep their original positions
and appear only once. Automatic replies apply to a matched path only. They do not handle server-wide
`OPTIONS *` or add CORS headers. Register `options` for a custom reply or preflight policy.

**Static copies.** In the default mode, copies share one table. The first registration on a copy gives that
copy its own table, so routes added to a copy never change the original. The callables themselves stay shared
between the copies. Servers copy their handler for every connection; sharing the table keeps that copy free of
allocation.

### Custom 404 and 405 responses

Pass a buffered handler returning a response or an asynchronous task to `not_found` or `method_not_allowed`.
The router sets the status and sets or replaces `Allow` on a 405. No catch-all route is needed.
Pass `{}` to restore either default. Dynamic updates publish these handlers with the table.
In-flight requests keep their original snapshot.

```cpp
pace::http::router routes;
routes.not_found([] { return pace::http::json(R"({"error":"missing"})"); })
      .method_not_allowed([] { return pace::http::json(R"({"error":"method"})"); });
```

## Functions

### `make_handler`

```cpp
template <class Function>
[[nodiscard]] handler make_handler(Function&& function);
```

Adapts `function` to `http::handler`; `make_handler(f)` is the same as `http::handler(f)`, which also converts
implicitly. `function` is one of:

- A buffered callable, called either with the `request` or with no arguments (the request form is used when both
  are possible). It must return exactly `response` or `task<response>`; anything else fails to compile with a
  `static_assert`.
- A streaming callable `task<void>(request, body_reader&, body_writer&)`; see
  [reading and writing a body incrementally](#reading-and-writing-a-body-incrementally).
- A `router`, whose streaming routes stay streaming.
- An existing `http::handler`, which is returned as is.

For both buffered and streaming handlers, use `const http::request&` to read the request. The adapter
prefers that overload when a callable also accepts `http::request&&`. Generic reference handlers such
as `[](auto&& req)` receive a const reference by default. The reference stays valid until the handler
completes. To retain an independent request, copy it with `auto saved = req;` and obtain views from
`saved`. A handler taking `http::request` by value or `http::request&&` can still move the body.
For an rvalue reference, move the request into owned storage before retaining it past completion.

The adapter takes ownership of the callable, including one with move-only captures. Copies of the resulting
handler share that one callable. An invocation's task keeps its callable alive from creation through completion,
even if the handler or router is destroyed. Objects captured by reference must outlive the server.

The call is lazy: `function` runs when the returned task is first resumed, and an exception it throws is stored
in the task and rethrown at `co_await`. A function that returns `response` runs synchronously on the server's
event loop and must not block.

A service with a `const` member `as_handler()` that returns `http::handler`, such as
[`gateway::reverse_proxy`](../gateway/README.md#reverse_proxy), is adapted by calling that member, so mounting it
keeps its streaming and tunnel paths.

An ordinary callable that invokes another handler buffers the exchange. Use `wrap` to decorate one
handler or `router::use` to decorate all matches without buffering a stream.

### `middleware`, `wrap` and `router::use`

```cpp
struct middleware
{
    std::function<task<std::optional<response>>(request&)> before{};
    std::function<void(unsigned, header_map&)> head{};
};

[[nodiscard]] handler wrap(handler inner, middleware steps);
router& router::use(middleware steps);
```

```cpp
namespace h = pace::http;
h::middleware policy;
policy.before = [](h::request& req) -> pace::task<std::optional<h::response>> {
    if (req.header("X-Request-ID").empty()) {
        co_return h::text("Missing request ID", 400);
    }
    co_return std::nullopt;
};
policy.head = [](unsigned, h::header_map& fields) {
    fields.set("Cache-Control", "no-store");
};
h::router routes;
routes.use(std::move(policy)).get("/items", [] { return h::text("ok"); });
```

`use` covers existing and future exact, parameter, wildcard, regex, virtual-host and mount matches.
The first registration is outermost. Each `before` runs in registration order, after its router selects
the route and binds captures. For a streaming route it runs before the handler reads the body. For a
buffered route the server has already collected the body. Edit application fields in the request to pass
data to the handler. Changing the method, target or CONNECT protocol throws `std::invalid_argument`.
Returning a response skips later steps and the handler. Only entered steps, including the one that
returned the response, run `head`, in reverse order.

`head` edits the final fields, including a 101 or a successful extended CONNECT. Informational replies
and a raw takeover without a response have no final head to edit. Framing, hop-by-hop and negotiated
upgrade fields stay under protocol control. A failed edit cannot send the invalid head. The server can
still produce an error response before commitment.

A mounted router applies its own chain only to its matches, inside the parent's mount chain. An unmatched
request, including a custom 404 or 405 or automatic 204, skips that router's chain. Wrapping a whole handler explicitly
also covers its ordinary error responses. Register hooks on the router to access route captures in
`before`. Route copies and dynamic publication keep the selected chain through suspension. Workers share
the callbacks, so synchronize shared application state.

A wrapped `gateway::reverse_proxy` keeps its native streaming and direct HTTP/1 paths. Proxy header edits
run first, then middleware head edits, including before bounded relay. The existing direct-path conditions
still apply. A chain with no callbacks does nothing. A router without middleware adds no dispatch step.

## Errors

| Situation | Result |
|:--|:--|
| Invalid method, path or prefix (including invalid [parameter syntax](#reserved-characters)), duplicate route or duplicate mount | Registration throws `std::invalid_argument` and leaves the router unchanged |
| Callable with the wrong return type | Compile error |
| Exception from the selected handler | Propagates out of the returned task. A server answers 500 if no response head has been sent |
| No matching handler | 404, 405 or an automatic 204 for `OPTIONS` |

## `router_options`

Set `{.automatic_options = true}` on `http::router`, [`http::app`](app.md#app) or
[`http1::app`](../http1/app.md#app) to enable automatic replies in either routing mode. Explicit `options`
and `any` handlers take precedence. Generated 204 replies skip `method_not_allowed`.

A default `http::router` is static. Since 1.3.4, construct it with `{.dynamic = true}` to edit routes during service.
Pass either mode directly to a server or use `router::mount` or the app's `mount_routes`.
Mounts keep the full path and follow the outer router's normal precedence.

```cpp
#include <pace/http/app.hpp>

pace::http::router install_routes(pace::http::app& app)
{
    pace::http::router routes({.dynamic = true});
    app.mount_routes("/api", routes);
    routes.get("/api/status", [] { return pace::http::text("ready"); });
    return routes;
}

void refresh_items(pace::http::router& routes)
{
    routes.update([](pace::http::router& next) {
        next.remove("GET", "/api/items/:id");
        next.get("/api/items/:id", [](const pace::http::request& req) {
            return pace::http::text(std::string(req.path_param("id")));
        });
    });
}
```

- Dynamic copies share updates. Each successful route, mount or host registration or removal publishes
  immediately, including `any` and `remove_any`. Use a single `update` to import many routes or
  replace an existing path without repeated table copies or intermediate states.
- `update(edit)` synchronously edits a private static copy and commits the batch on success.
  An exception propagates and leaves the previous table in place. Do not retain the callback's reference.
  Dynamic writers are serialized. Recursive writes to the same dynamic router throw `std::logic_error`.
  Rollback covers only the table. Handlers and their captured state may still be shared.
- `snapshot()` returns a static copy of this table. Mounted dynamic children continue to receive updates.
  `publish(router)` replaces the entire table with a snapshot of its argument, keeping the destination
  routing mode and `automatic_options` setting.
  This can overwrite intervening changes. Use `update` for concurrent incremental edits.
- `router::remove(method, path)` removes an explicit method by path shape. `:id` and `{name}` are equivalent.
  `remove_any(path)` removes only the fallback for that shape. `remove("*", path)` removes the literal method.
  Removing an implicit HEAD leaves GET intact. Use `remove_regex(method, pattern)` or
  `remove_regex(method, prefix, pattern, suffix)` for explicit RE2 routes. Use `unmount(prefix)` for a mount
  and `remove_host(pattern)` for a virtual host. These operations return whether they removed an entry.
- In dynamic mode each worker checks the version at request head selection and refreshes its read-only snapshot on change.
  New requests on HTTP/1 keep-alive connections and new HTTP/2 and HTTP/3 streams see the new table.
  Active uploads, suspended handlers and streaming responses keep their original table. An idle worker retains
  its last snapshot until the next lookup or context destruction. Avoid mounting a table inside itself.

## Threads and concurrency

Configure a plain `router` before handing it to the server. Do not mutate the same object concurrently.
For online updates enable dynamic mode before handing the router to the server.
Dispatch itself only reads the table, so copies of one
router may dispatch concurrently on different worker threads. The handlers are shared between those threads;
any state they hold or capture must be synchronized by the application.

## Lifetime and ownership

The router owns its routes and the adapted callables, shared between copies. A server that receives a router by
value holds its own copy. Destroying the original is safe. Later edits reach this copy only in dynamic mode.

## Limits and defaults

| Item | Value |
|:--|:--|
| Literal path lookup | Direct comparison for one path, otherwise a hash lookup using the borrowed path, then a scan of its methods |
| Parameter and wildcard lookup | Registration stores prefix lengths in descending order in a vector. Lookup skips lengths too long for the path and checks only the suffix after a prefix hit |
| Regex lookup | Filter by fixed prefix and test candidates. Expressions without a fixed prefix may require a full scan |
| Mount lookup | Linear scan of the mounts, only when no route matches the path |
| Default response for an empty router | 404 `Not Found\n` |
| Automatic `OPTIONS` replies | Disabled |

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
TLS name identify different virtual hosts, the router answers 421. Request heads on every protocol expose their
connection metadata through [`request.connection`](README.md#connection_info). [TLS SNI routing](../tls/README.md#server-name-routing-sni)

For classic CONNECT, the authority identifies the tunnel destination. The router uses TLS SNI and the
listener's scheme default port to select the virtual host when SNI is available. Without SNI it uses the
default table. Extended CONNECT follows ordinary authority routing, including the SNI comparison.

## Reading and writing a body incrementally

Register a callable with signature `task<void>(request, body_reader&, body_writer&)` through the same
`add`, `route`, method shortcuts, `any` and `mount` methods, or pass the callable itself (or the router) to the server. The
handler starts after the request head arrives. The adapter keeps the callable and request head alive through
completion, including when the callable takes `const request&` or `request&&`. The head has an empty body.

Await `reader.read()` for an owned chunk. An empty string marks the end and makes `reader.trailers()` complete.
Use `reader.buffered_limit()` if your handler needs to collect the whole request. After intentionally
cancelling and joining an upload read, call `reader.abandon()` to let the server finish the response; HTTP/1 then
closes the connection if input remains. A peer failure or a body over a limit fails `read()` with
`http::protocol_error`.

Call `co_await writer.inform(head)` before `start()` to send an informational response such as 103 Early Hints.
The head carries fields only. Each exchange permits up to eight informational heads.
Call `co_await writer.start(response_head)` once, optionally passing the exact body length as a second argument.
Supply an empty body and trailer map in the head. Await each `writer.write(bytes)` while its bytes are valid.
The handler may alternate reads and writes. Returning completes the response. Each endpoint supports one
outstanding operation and is valid only until the handler returns. A call the server cannot honour fails with
`std::logic_error` from its task. The [`body_reader` and `body_writer` reference](README.md#body_reader) lists
every member, including `accept_tunnel`, `accept_datagrams`, `takeover` and `finish`.

Without a declared length, HTTP/1.1 uses chunked framing and HTTP/1.0 closes the connection. HTTP/2 and HTTP/3
use DATA frames. A received streamed body is bounded by the protocol's `max_streamed_body_bytes` when it is set;
past it, `read()` fails with `http::protocol_error` (`message_size`). The transports apply
backpressure to both directions. HTTP/1 uses a bounded drain when the handler completes a response with unread
request bytes. HTTP/2 and HTTP/3 send 500 if a handler fails before the response head and reset just that stream
after the head has been sent. See the [HTTP/1 server options](../http1/server.md#server_options) for deadlines.

## See also

- [HTTP messages](README.md) and [URL clients](clients.md)
- [HTTP/1 application](../http1/app.md): `http1::app` registers routes on an internal router
- [Gateway services](../gateway/README.md): `static_files` and `reverse_proxy` are mounted with `mount`
- Tutorial: [HTTP server](../../tutorial/03-http-server.md)
