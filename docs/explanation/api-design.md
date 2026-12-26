# API design: short calls, explicit ownership

[简体中文](api-design.zh.md) · [Explanation](README.md)

PACE offers two levels of API over the same machinery. Short calls cover the common cases in one line: fetch a
URL, serve a few routes, run one task to completion. The explicit API underneath (`io_context`, `task`,
sockets, listeners, protocol clients and servers) stays public and fully usable, and the short calls are written
on top of it rather than beside it. Neither level adds a framework dependency, an implicit worker pool, a hidden
global context or a macro DSL. This page explains the choices behind the short calls and what each one costs.

## Direct calls and their coroutine forms

A one-shot client call (one that talks to a peer and returns owned data: a response, a datagram, a list of
addresses) has a blocking form named after the operation and a coroutine form with the same name and an `async_`
prefix:

| Blocking, on a plain thread | Coroutine, inside a context | Module |
|---|---|---|
| `http::get`, `http::post`, `http::fetch` | `http::async_get`, `http::async_post`, `http::async_fetch` | unified HTTP client |
| `http1::get`, `post`, `fetch`; the same in `http2` and `http3` | `http1::async_get`, `async_post`, `async_fetch`; the same in `http2` and `http3` | HTTP/1, HTTP/2, HTTP/3 |
| `tcp::exchange`, `udp::exchange` | `tcp::async_exchange`, `udp::async_exchange` | net |
| `dns::resolve` | `dns::async_resolve` | DNS |

The blocking form creates a context on the calling thread, runs the coroutine form to completion and returns an
owned result, so a program that only needs a response does not see the reactor at all. It takes
`blocking_options` (`<pace/runtime/blocking.hpp>`) with a cancellation token and a total deadline of 30 seconds
by default, because a blocking call without a deadline can hang a thread that has no other way out. It throws
`std::logic_error` when called on a thread that is already running a PACE context: blocking there would stall
every coroutine on that reactor, so the coroutine form is the only correct choice. The coroutine forms take
no implicit deadline; they inherit cancellation and deadlines from the operation boundary they run in.

The prefix marks exactly that pairing. A free one-shot call is named `async_<name>` even while it has no blocking
twin, so that a blocking `<name>` can be added later without a rename. Three kinds of call carry no prefix and never
get a blocking twin with the same name:

- member functions of objects bound to a context: streams, listeners, connections, clients and resolvers
  (`stream.read_some`, `connection.request`, `client.get`);
- free functions that return such an object rather than data, which is useless outside a running context
  (`tcp::connect`, `tls::connect`, `udp::open`);
- runtime waits and scopes (`sleep_for`, `yield`, `wait_for_signal`, `with_deadline`, `with_task_group`, `on`).

Whether a call blocks is therefore visible in its name: an unprefixed free function that returns data blocks, and
everything that returns a `task` is either `async_` or one of the three kinds above.

The URL calls own their arguments, parse the URL lazily and choose DNS and TLS according to the build: a hostname
needs `dns = true` and `https` needs `tls = true`, numeric `http` URLs work with the default package. They keep the
protocol limits of the explicit API and add no retries, redirects, cookies or decompression, so their behavior is
exactly that of one exchange. See the [tutorial](../tutorial/02-http-client.md) and the
[client reference](../reference/http/clients.md).

## One-shot entry

`pace::run(factory)` (`<pace/runtime/run.hpp>`) creates a context on the calling thread, runs the task the factory
returns, stops the context when that task finishes and returns its value:

```cpp
const auto response = pace::run([](pace::io_context& io) {
    return pace::http1::async_get(io, pace::tcp::endpoint{"127.0.0.1", 8080}, "/health");
});
```

Without it, every program repeats the same scaffolding: construct a context, spawn a task that stores its result
somewhere and stops the context, run the context, then rethrow any stored exception. `run` does exactly that and
nothing more. The context is still passed explicitly, so the code inside the factory is the same code that would
run on a runtime worker. The factory is owned until shutdown finishes, which makes a capturing coroutine lambda
safe here, where invoking it directly would leave its captures dangling. The cost is one wrapper coroutine for the
entry, not another thread. Entry completion cancels background roots; it is not a structured join of everything
spawned. Use [task groups](../reference/runtime/structured-concurrency.md) to join concurrent work, and explicit
contexts and listeners when application lifetimes require them.

## Ordinary handlers and asynchronous handlers

A handler that needs no wait should be an ordinary function. `http::make_handler` and `http::router`
(`<pace/http/router.hpp>`) adapt both `response(request)` and `task<response>(request)` callables, with or without
the `request` parameter, to `http::handler`, the one handler class shared by HTTP/1, HTTP/2 and HTTP/3. A streaming
callable `task<void>(request, body_reader&, body_writer&)` converts to the same class, and so does a router or a
service with `as_handler()`. `handler` is a PACE class rather than a `std::function`: it carries the streaming routes
of a router with it, so a server finds them however the router was passed, and the class can grow in 1.x without
changing what converts to it. Function pointers and trivially copyable empty callables are copied into each call, so
the common stateless lambda costs one allocation for the whole handler. Stateful callables are held through shared
storage: pending invocations survive destruction of the router, including move-only captures, and copies of a
handler observe the same state. That state is shared across worker contexts, so the application synchronizes it.
Router copies share their read-only route table and detach it on registration, so a server can copy its handler for
each accepted connection without copying routes.

The router chooses a case-sensitive path before looking up its method. It answers 404 and 405 (with
`Allow`) and falls back from HEAD to GET. A hash index groups methods by literal path, trading extra
storage for direct lookups. Only a literal miss triggers pattern matching. Registration indexes fixed
prefixes and compiles the remaining segments for parameters and terminal wildcards. Optional RE2 support covers
inline parameter constraints and explicit regex routes. If no path matches, `mount()` chooses the longest matching segment prefix.
All three HTTP servers use the same handler types and leave URL normalization to the application.

## Fewer listener declarations when control is unnecessary

`http1::serve(io, endpoint, handler)` owns its HTTP/1 listener. Binding happens when the task starts, so a bind
error propagates through the coroutine like any other failure. `http1::app` (`<pace/http1.hpp>`) goes one step
further: it collects routes, mounts and proxies, and `run(port)` serves them on the calling thread, binding
loopback when only a port is given. It snapshots its routes when serving starts and installs no signal handlers
and no worker threads; `run_workers` is the explicit opt-in to one listener per worker.

Use the `serve(listener, …)` overload for immediate bind results, port-zero lookup, TLS or stopping acceptance
independently. Every `serve` and `serve_connection` takes its version's `server_options` last, with finite
defaults: HTTP/1 closes a connection whose next request head has not arrived within 60 seconds and bounds each
request to 5 minutes; HTTP/2 and HTTP/3 close a connection without open streams after 60 seconds and reset a
request that has not arrived within 5 minutes. A shorter entry does not provide signal handling or graceful
connection draining; [graceful shutdown](../tutorial/09-graceful-shutdown.md) shows how to build both from the
explicit API. The tutorials teach both forms step by step, including their lifetime limits:
[learning path](../tutorial/README.md).

For streaming work, the router selects the handler after decoding the head. A `body_reader` exposes transport flow
control to the application and a `body_writer` can start the response while input is arriving; both are opaque
classes valid for one invocation. Repeated client calls on one context can share connections by origin.
[Router](../reference/http/router.md) · [Client](../reference/http/clients.md)

HTTP bodies are `std::string`: an opaque octet string that may hold any bytes, not only text. A text body needs no
conversion, and `pace::as_bytes(response.body)` views a binary one as `std::span<const std::byte>` without a copy.
Binary data that is not an HTTP body uses `std::byte`: a binary WebSocket message is a `std::vector<std::byte>`
(a text one a `std::string`), and HTTP Datagram payloads are bytes.

## Namespaces

Each module has one namespace, named after it, and a name means the same thing in every build that declares it.

| Namespace | Holds | Header, module |
|---|---|---|
| `pace` | The runtime and the names every module shares | `<pace/runtime.hpp>`, `pace.runtime` |
| `pace::tcp`, `pace::udp`, `pace::tls`, `pace::quic`, `pace::dns`, `pace::proxy`, `pace::websocket`, … | One protocol each | `<pace/net.hpp>`, `<pace/tls.hpp>`, … |
| `pace::http` | What every HTTP version shares: messages, headers, handlers, the router, the unified client with its URL calls `http::get`, `post`, `fetch` and their `async_` forms, and the multi-protocol server `http::app` | `<pace/http.hpp>` (`pace.http`), `<pace/http_client.hpp>` (`pace.http_client`), `<pace/http/app.hpp>` (`pace.gateway`) |
| `pace::http1`, `pace::http2`, `pace::http3` | One HTTP version each: its `limits`, client and server options, connections, `serve` and `serve_connection`, and URL calls that take that version's limits | `<pace/http1.hpp>`, `<pace/http2.hpp>`, `<pace/http3.hpp>` |
| `pace::gateway` | The gateway services: `static_files`, `reverse_proxy`, `response_cache` and the shared listener `serve_gateway` | `<pace/gateway.hpp>`, `pace.gateway` |

`http::get(url)` is the same declaration in every build that has the unified client: it sends one request with
`pool_options{}.version` (HTTP/1.1 when it is built, offering HTTP/2 on `https://` when that is built too, else
HTTP/2, else HTTP/3) and takes no protocol limits. `http1::get(url, wait, limits, options)` and its HTTP/2 and
HTTP/3 counterparts choose the version explicitly. `http1::app` is the small HTTP/1 application; its `mount` and
`proxy` mount `gateway::static_files` and `gateway::reverse_proxy`. `http::app` serves every HTTP version the build
has, from one configuration, so it is in `pace::http`; it is declared in `<pace/http/app.hpp>` and exported by
`pace.gateway`, the module whose library implements it, and its TLS, HTTP/2 and HTTP/3 parts are absent from builds
without those modules.

Implementation support that a header has to declare lives in a `detail` namespace of its module (`pace::detail`,
`pace::http::detail`, …); see [Compatibility](#compatibility).

## Names

PACE spells names like the standard library: `lower_case` everywhere, template parameters in `CamelCase`. Each
protocol has its own namespace (`pace::tcp`, `pace::tls`, `pace::http2`, …) and `pace::` itself holds the runtime and
the names every module shares. Beyond that:

- **Endpoints and roles.** A connected object reports `local_endpoint()` and `remote_endpoint()`. Which end of a
  protocol an object plays is its `role` (`role::client`, `role::server`).
- **Configuration.** A struct that configures behaviour is `*_options`. `limits` is only for pure receive bounds,
  the sizes, counts and rates a peer can push against. `tls::config` keeps its name. Each HTTP version has its
  `limits`, a `client_options` taken last by its one-shot calls and a `server_options` (holding the `limits` as
  `bounds`) taken last by its servers.
- **Cancellation.** The spelling is "cancel", "cancelled", "cancellation", in identifiers and in prose; only the
  standard library's `std::errc::operation_canceled` differs. A `cancellation_source` is cancelled with
  `request_cancellation()` (or `request_timeout()`) and hands out tokens with `token()`; a `cancellation_token`
  answers `can_be_cancelled()`, `cancelled()`, `error()` and `expires()` and has `throw_if_cancelled()`; a
  `cancellation_registration` or `io_context::on_cancel` subscribes to one. Objects with pending work have a
  `cancel()` member.
- **Enum text.** An enum that has a textual form has `std::string_view to_string(E) noexcept` in its own namespace,
  found by argument-dependent lookup: `to_string(io.backend())`.
- **Argument order.** A boundary helper takes what the boundary adds first and the work last:
  `with_options(options, work)`, `with_deadline(when, work)`, `with_cancellation(token, work)`,
  `with_task_group(options, factory)`, `on(context, factory)`. A call that does the work itself takes its options
  last, with a default: `blocking_call(factory, options)`, `tcp::exchange(peer, request, size, options)`.

## Options, durations and sizes

Options are aggregates with public fields, set with designated initializers (`{.timeout = 5s}`); there are no setter
classes. Their fields are grouped by purpose and keep their relative order, so designated initializers keep
compiling; positional initialization is not supported, because later 1.x releases may add fields anywhere. A field
that only exists with an optional module (the HTTP/3 members of `http::pool_options`, say) is absent from builds
without it: naming it fails to compile there, and never silently means something else.

An options struct never holds a reference. Large configuration that an operation only borrows (`tls::config`,
`proxy::chain`, `quic::transport_options`) is a `const T*` field: null selects the documented default, and the
object must outlive the operation. Long-lived objects such as pools, listeners and servers copy or own what they keep.
The one borrowed field without a null state is `proxy::connect_options::proxy`, the route of the proxied `connect`
overloads: a `std::reference_wrapper<const proxy::chain>`. It is assignable, binds only a named chain (a temporary
does not compile), and has no default, so `tcp::connect(endpoint, {})` keeps selecting the direct overload.

Policy callbacks that a server consults on each request (`proxy::server_options::authorize`, CONNECT-UDP's
`authenticate`, a password check) are `proxy::policy_callback`s: they accept a plain function or a coroutine
returning `task<T>`, so a policy can wait for a database or a rate limiter without blocking the reactor.
Customization points that are types (QUIC policies, SOCKS authentication policies) are checked by published concepts
and `static_assert`s that name the missing member, never by silently falling back to a default. A misused
customization point fails with one message naming the requirement, not with errors from deep inside PACE; functions
whose name other overloads share stay constrained instead, so that `requires` expressions can test them.
[Customization points](../reference/customization-points.md) lists every one with a minimal implementation.

PACE has exactly one process-wide setting: `dns::set_default_servers`, which replaces the platform's DNS servers for
every resolver in the process (Android exposes none to native code). Everything else is configured per object.

Durations are `std::chrono` types, and their names carry no unit suffix (`timeout`, not `timeout_ms`). "No limit" or
"disabled" is an empty `std::optional<duration>`; zero or a negative duration never means unlimited, and a duration
that must be positive is rejected with `std::invalid_argument`. Sizes and counts are `std::size_t` with finite
defaults, and 0 never means unlimited either.

Coroutine forms take no implicit deadline and no defaulted timeout parameter: the enclosing boundary
(`with_deadline`, `with_options`) bounds them, or an explicit optional field when a protocol needs a handshake
timeout of its own (`quic::transport_options::handshake_timeout`, which a QUIC listener also applies to each
connection it accepts). Blocking calls take `blocking_options` with a 30-second budget, including
`channel::blocking_send`. Servers are the exception in the other direction: their request, idle and tunnel limits
default to finite values, because they are a policy against peers rather than a deadline on the caller.

A graceful close takes a **linger**, which is not a deadline either. `close_gracefully` on TCP, TLS, proxy and
WebSocket streams and HTTP/2 connections, and the HTTP/1 client's `graceful` close policy
(`http1::client_options::close_linger`, `http::pool_options::h1_close_linger`), take a `std::chrono::milliseconds`
linger of 100 ms by default: the longest the close waits for the peer's half of the closing handshake before it
closes anyway. Reaching it is normal completion, not an error (WebSocket reports it as `false`), so a protocol can
finish its close politely without the caller choosing a deadline; zero sends the local close without waiting, and a
negative linger throws `std::invalid_argument`. The enclosing boundary still bounds the whole call. QUIC and HTTP/3
take no linger: QUIC's closing period is defined by the protocol. (`relay_options::linger` is a different bound: how
long a relay keeps one direction open after the other has finished, an optional duration like the other limits.)

## Awaiters and `[[nodiscard]]`

A function that returns an awaiter (`sleep_for`, `yield`, `wait_readable`, `channel::send`, `signal_set::wait`, …)
returns an opaque type: the only supported use is to `co_await` the returned object at once, on the context it
belongs to. Its members, constructors and layout are not part of the API, and neither are the members of promise
types. Tasks and join handles are consumed by awaiting them, so only an rvalue can be awaited:
`co_await std::move(work)`.

`[[nodiscard]]` marks awaiter types, `task`, handles (`join_handle`, `timer_handle`, …), results and error codes,
factory functions, verification results and non-void `const` accessors. Forgetting `co_await` or ignoring a status
therefore warns. Write `(void)` to discard one on purpose, for example a `join_handle` whose child the group joins
anyway, or a `try_send` status under `overflow_policy::drop_oldest`.

## Compatibility

**PACE 1.x maintains backward source compatibility across minor and patch releases.** Code that uses the
documented public API of an earlier 1.x release can be recompiled against a later 1.x release with the same
documented behavior. PACE reserves breaking changes for 2.0 and marks names with `[[deprecated]]` before removal.

There is **no ABI promise**. Class layouts, inline functions and symbols may change in any release, and the static
libraries and packages are built per release: rebuild the application with the PACE version it links.

The public API is what the named modules export (`import pace.<module>;`, generated from
[`modules/exports.json`](https://github.com/TabNahida/PACE/blob/main/modules/exports.json)), with the documented
members of those types. A header must declare more than that, and these names are not public even though a
`#include` sees them:

- anything in a `detail` namespace (`pace::detail`, `pace::crypto::detail`, …);
- `*_access` structs and anything documented as implementation support;
- the members of awaiter and promise types;
- which other headers a PACE header includes.

CI keeps the two in step: `scripts/check_exports.py` fails when a namespace-scope name in a public header is neither
exported nor in one of the first two groups.

Internal names can change without notice. PACE may add overloads, default arguments, members, enumerators and
options fields during 1.x. Use named fields for options and explicit parameter types when a specific overload
matters. Code that relies on the exact number of aggregate members, declares PACE names itself or takes a
function's address without specifying its type may need changes. See the
[1.3 upgrade guide](../migration/1.2-to-1.3.md) for an example involving generic HTTP handlers.
