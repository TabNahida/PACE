# Gateway services

[简体中文](README.zh.md) · [Reference](../README.md)

## Overview

`serve_gateway` dispatches HTTP and SOCKS5 on a TCP listener. `static_files` serves files, `reverse_proxy`
forwards to fixed upstream servers with load balancing, and `response_cache` stores bounded response snapshots.

| Header | Package config |
|:--|:--|
| `<pace/gateway.hpp>` (content in `<pace/gateway/services.hpp>`: `static_files`, `reverse_proxy`, `response_cache` and their options; `<pace/gateway/edge.hpp>`: `serve_gateway`, `gateway_options`, `ech_frontend_options`, `ech_backend_route`; and the [multi-protocol server](../http/app.md)) | `http1` (on by default) |

Enable the gateway with the `http1` package config. The named module is `pace.gateway` and the names are in
`pace::gateway`; the messages, handlers and router they work with are in `pace::http`. Enable `dns = true` for
upstream hostnames.

Both services convert implicitly to `http::handler`. Mount them with [`http1::app::mount` and
`http1::app::proxy`](../http1/app.md) or with [`router::mount`](../http/router.md), which adapts a
`reverse_proxy` through its `as_handler()` and so keeps its streaming and tunnel paths. Tunnels relay bytes in both
directions.

## Synopsis

```cpp
#include <pace/gateway.hpp>
#include <pace/http1.hpp>

#include <iostream>

int main()
{
    pace::gateway::static_files_options files;
    files.cache.max_bytes = 64 * 1024 * 1024; // enable the local file cache
    pace::gateway::static_files assets("/assets", "./public", files);

    pace::gateway::reverse_proxy_options proxy;
    proxy.balance = pace::gateway::load_balance::least_connections;
    pace::gateway::reverse_proxy api("/api", {"http://127.0.0.1:9001", "http://127.0.0.1:9002"}, proxy);

    pace::http::router routes;
    routes.mount("/assets", assets).mount("/api", api);
    routes.get("/health", [] { return pace::http::text("ok\n"); });

    pace::run([&](pace::io_context& io) { return pace::http1::serve(io, {"127.0.0.1", 8080}, routes); });
    std::cout << assets.cache_statistics().hits << " cache hits\n";
}
```

## Types

### `static_files`

```cpp
class static_files
{
public:
    static_files(std::string prefix, std::filesystem::path directory, static_files_options options = {});
    task<http::response> operator()(http::request incoming) const;
    [[nodiscard]] http::response serve(const http::request& incoming) const;
    [[nodiscard]] http::handler as_handler() const;
    bool invalidate(std::string_view path) const;
    void clear_cache() const;
    [[nodiscard]] gateway::cache_statistics cache_statistics() const;
};
```

Serves regular files below `directory` for request paths below `prefix`. The constructor opens `directory`, which
must exist. Copies share one service, including its cache.

When you register `static_files` directly, the router uses `as_handler()` to run it synchronously.
A custom handler can call `files.serve(req)` to borrow the request for one call without changing its target,
headers or body. The task returned by `files(req)` still owns the request and service and reads only when run.
Both entry points share the cache, path checks and conditional request handling. A cache miss can block the
calling thread on disk I/O.

- The service answers `GET` and `HEAD`; other methods get 405 with `Allow: GET, HEAD`. A path outside `prefix`
  gets 404. The part after the prefix is percent-decoded once and mapped to a file.
- A directory is served through its `index` file, without a redirect and without a listing. Link to directories with
  a trailing `/` so that relative links in the page resolve.
- Responses carry `Content-Type` from the file extension, `ETag`, `Last-Modified`, `Accept-Ranges: bytes`,
  `X-Content-Type-Options: nosniff` and, when set, `Cache-Control`. The ETag is a hash (XXH64 of the content) plus
  the size, so it changes with any edit, including one that keeps size and timestamp. It is not a cryptographic
  checksum.
- `If-None-Match` (weak or strong tags, or `*`) and, without it, `If-Modified-Since` (equal to `Last-Modified`,
  exact text) produce 304.
- `GET` honours one byte range, `bytes=a-b`, `bytes=a-` or `bytes=-n`, with 206 and `Content-Range`; an
  unsatisfiable range gets 416. Several ranges, other units and an `If-Range` that does not match the ETag or
  `Last-Modified` exactly are ignored, and the full file is sent. `HEAD` ignores `Range`.
- `clear_cache()` empties the local cache; `cache_statistics()` reads its counters.

**Path safety.** Rejected with 400: invalid percent escapes, `.` and `..` segments, control bytes, backslashes,
Windows alternate data streams (`:`), segments ending in a dot or space, segments that are not UTF-8, and hidden
segments (starting with `.`) unless `allow_dotfiles` is set. File names are UTF-8 on every platform. Symbolic
links are never followed, neither as the file nor as an intermediate directory; on Windows reparse points are
rejected too and the opened file's final path is checked against the root. Windows also applies the hidden-segment
rule to the names in that final path, so an 8.3 short name such as `GIT~1` for `.git` gets 404 unless
`allow_dotfiles` is set. The configured `index` is exempt from the hidden-segment rule. Missing files and anything
other than a regular file get 404. The root directory itself is trusted: publish
only a directory whose whole content may be served.

**Reads.** Files are read synchronously on the event loop and returned as a buffered body, up to
`max_file_bytes`. A larger file gets 500 with the body `File exceeds the configured size limit`: the request is
valid and the limit is the server's, so no 4xx status fits. There is no `sendfile`, asynchronous disk I/O or streaming. By default, a cache
hit copies the body. Enable `share_cached_body` to share immutable content. Keep served files small; a large or cold file set belongs on a dedicated
file server. With the cache disabled, each request opens the file, reads its current metadata and hashes the bytes
it serves. Each thread reuses the formatted `Last-Modified` date when successive timestamps match.

**Local cache.** When `options.cache.max_bytes` is nonzero, the cache stores successful 200 responses by decoded URL path.
The query string does not affect the key. A nonempty `Cache-Control` or `Pragma` request field bypasses lookup and
insertion. `options.cache_control` controls the response field sent to clients independently of this local cache.

With the default `revalidate = false`, the cache trusts each entry until eviction, explicit invalidation or TTL
expiry. On a local POSIX filesystem with reliable metadata, set `revalidate = true` to compare device, inode,
length, modification time and status change time. The default `revalidate_interval` of zero checks on every
lookup. Only versions stable across the read are stored. A freshly changed file is read directly until a full
second has passed beyond its change timestamp. On Windows revalidation bypasses the cache.

A positive interval allows a cached response to survive a replacement, edit or deletion until the next check.
The interval starts at the last successful metadata check on that file, using a monotonic clock. Hits do not
restart the interval. An unchanged file can keep the same immutable body after verification. The original TTL
still limits its lifetime. A negative interval throws `std::invalid_argument`. Leave caching disabled on
filesystems that return stale metadata if changes must be visible immediately.

```cpp
pace::gateway::static_files_options options;
options.cache.max_bytes = 32 * 1024 * 1024;
options.revalidate = true;
options.revalidate_interval = std::chrono::milliseconds{100};
pace::gateway::static_files files("/assets", "./public", options);

// After replacing ./public/app.js, expire it on all workers sharing files.
files.invalidate("/assets/app.js");
```

`invalidate(path)` takes the mounted URL path including the prefix. It applies the same percent decoding,
segment validation and slash normalization as a request. It ignores the query and throws `std::invalid_argument`
for a fragment, a path outside the mount or an invalid path. A directory and its configured index file are
invalidated together. Other URL keys, including separately served compressed siblings, need separate calls.
The return value says whether an entry was removed. Even a miss prevents an older read from publishing
that file later. Use `clear_cache()` after replacing a whole tree. Both calls apply to service copies and their
worker caches. Responses already in flight can finish with their original bytes.

An uncached response owns the file bytes used for its ETag until the send completes. A concurrent edit can
affect the next request. A client reading a backpressured response continues to receive the original bytes.

### `static_files_options`

```cpp
struct static_files_options
{
    std::string index = "index.html";
    std::size_t max_file_bytes = std::size_t{8} * 1024 * 1024;
    bool allow_dotfiles = false;
    std::string cache_control = "no-cache";
    cache_options cache{};
    bool revalidate = false;
    bool share_cached_body = false;
    std::chrono::milliseconds revalidate_interval{0};
};
```

| Member | Meaning |
|:--|:--|
| `index` | File served for a directory: one file name, no separators, `%`, `.` or `..`. Empty means a directory gets 404 |
| `max_file_bytes` | Largest file served; larger files get 500 |
| `allow_dotfiles` | Serve path segments that start with `.` |
| `cache_control` | `Cache-Control` value sent to clients; empty sends none. Independent of the local cache |
| `cache` | The local cache; disabled while `cache.max_bytes` is 0 |
| `revalidate` | Verify cached files using metadata. Defaults to false |
| `share_cached_body` | Share immutable content on cache hits. Defaults to false |
| `revalidate_interval` | Time between metadata checks with revalidation enabled. Defaults to 0 ms for every request |

With `share_cached_body` enabled, read fresh files and cache hits through `response::body_view()`. A range copies only
the selected bytes. Replacing a file or clearing the cache leaves in-flight responses intact. Storage retained by
a sender after eviction can temporarily increase memory use beyond the cache budget.

### `reverse_proxy`

```cpp
class reverse_proxy
{
public:
    reverse_proxy(std::string prefix, std::vector<std::string> upstreams, reverse_proxy_options options = {});
    task<http::response> operator()(http::request incoming) const;
    [[nodiscard]] http::handler as_handler() const;
    void clear_cache() const;
    [[nodiscard]] gateway::cache_statistics cache_statistics() const;
};
```

Forwards requests under `prefix` to one of `upstreams`. Copies share the service and cache. Each base URL
uses the host, optional port and path syntax of [client URLs](../http/clients.md#url-rules).

| Scheme | Upstream protocol | Package config |
|:--|:--|:--|
| `http://` | HTTP/1.1 over TCP | `http1` |
| `https://` | HTTP/1.1 over TLS | `tls = true` |
| `h2://` | HTTP/2 over TLS with ALPN `h2` | `http2 = true, tls = true` |
| `h2c://` | HTTP/2 prior knowledge over TCP | `http2 = true` |
| `h3://` | HTTP/3 over QUIC | `http3 = true` |

The TCP cleartext schemes default to port 80, and the encrypted schemes default to 443. The gateway offers
only `h2` on an `h2://` connection, so an upstream that supports both HTTP versions negotiates HTTP/2.
Encrypted upstreams verify against the system roots. Set `upstream_tls` to a `tls::config` for private roots, a
client certificate, pins or another verification policy; the proxy copies it and sets the ALPN of each scheme.

**Forwarding.** With `strip_prefix`, the proxy removes the mount prefix and prepends the upstream's base path.
The method and query are preserved. By default the upstream address replaces `Host` or `:authority`.
Use `preserve_host` to keep the client's value or `upstream_authority` to set a fixed value.
The proxy removes hop-by-hop fields, fields named by `Connection`, `Forwarded` and
`X-Forwarded-*`, and adds the client-identity fields `forwarded` selects (below). To HTTP/2 and HTTP/3
it forwards `TE: trailers` when requested. On responses, a `Connection` option naming `Content-Type` removes
the content type before forwarding or caching. A mounted HTTP/2 or HTTP/3 upstream streams request and response
bodies concurrently. The proxy awaits downstream writes before reading more upstream data. Trailer fields
pass through, including on chunked HTTP/1.1 responses. The gateway uses `max_response_bytes` to bound the
total response body. Since 1.2.1 a mounted proxy streams uploads to HTTP/1.1 origins, the corresponding
responses and event streams requested with `Accept: text/event-stream`. Streaming uploads are never replayed.
Ordinary bodyless HTTP/1 requests buffer replies by default. Direct `operator()` calls and cache-enabled
GETs without an application route also buffer replies. A mounted proxy with both `route` and a cache
budget streams misses.
The response limit is independent of the downstream request limits. HEAD and 304 responses preserve the
upstream representation length when supplied. A 204 response has no body framing. The proxy forwards up to
eight informational heads in order before the final response. A 101 still follows the Upgrade path.

**Path scope.** The proxy forwards the path as received and does not normalize it. So that an upstream which
does normalize cannot be led outside the mount prefix and the upstream's base path, the proxy answers 400
(`Invalid path`) without contacting an upstream when the path has a `.` or `..` segment, spelled plainly or with
`%2e` in either case, also when a `;parameter` follows the dots; an encoded slash or backslash (`%2f`, `%5c`); or a
raw backslash; an encoded NUL (`%00`); a `%u` escape; or escapes that do not decode to UTF-8, such as the
overlong dot `%c0%ae`. Dots elsewhere in a segment (`/.well-known/`, `a..b`) and anything in the query pass. A request
that cannot be written for the upstream, such as an HTTP/2 target with a space sent to an HTTP/1.1 upstream, gets
400 (`Invalid request`).
[RFC 9110 §15.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-15.2)

For a gRPC Trailers-Only error, the HTTP/2 proxy ends the stream on HEADERS so the caller receives the
original status, message and trailing metadata. Responses with a body still send final trailers separately.

For a buffered reply without trailers, HTTP/1 writes the final head and bodies up to 16 KiB together. For
larger replies, it writes the head and then sends the body from its existing buffer. If a committed write
fails, the server closes the connection even when the handler catches the error.

For a streamed exchange, `timeout` ends at the final response head. After that head, `stream_idle_timeout`
measures inactivity in both directions and `stream_timeout` bounds the rest of the exchange. If the origin
stops accepting an upload after returning a complete response, the gateway finishes sending the response and
closes an HTTP/1 connection with unread request bytes.

**HTTP/1.1 upstream connections.** Set `options.http1_connection = gateway::http1_connection_policy::omit`
to suppress Upgrade and use implicit persistence. A route can override the proxy with
`upstream_route::http1_connection`. The decision applies to the whole exchange, including retries,
streamed uploads and direct relays. Downstream connections keep their own persistence rules.

| Policy | Ordinary HTTP/1.1 upstream request | Upgrade or extended CONNECT |
|:--|:--|:--|
| `automatic` (default) | Send `Connection: keep-alive`, allow pooling | Negotiate |
| `omit` | Omit `Connection`, allow pooling | Suppress |
| `close` | Send `Connection: close` on a fresh connection, never pool | Suppress |
| `upgrade_or_close` | Same as `close` | Negotiate |

A suppressed HTTP/1.1 offer becomes an ordinary request. PACE strips `Upgrade`, `Connection`
and the fields it names before invoking the header editor. An unsolicited 101 yields 502 and discards
the connection. A suppressed extended CONNECT returns 501 before any upstream dial. The route callback
sees the original head before PACE reads the body. A suppressed offer can stream an upload.
A routed HTTP/1.1 tunnel still requires a bodyless Upgrade request. Ordinary HTTP/2 and HTTP/3 streams
keep their usual pooling rules and never carry these hop fields. Invalid policy values throw
`std::invalid_argument` at construction or return 502 for a route override.

**Tunnels.** Use `router::mount` (or `http::make_handler`, which calls `as_handler()`), or pass
`reverse_proxy::as_handler()` to a server. `operator()` alone serves buffered requests only. An extended CONNECT from
HTTP/2 or HTTP/3 uses extended CONNECT on a multiplexed upstream that advertises support. The proxy returns
the upstream status and the negotiated WebSocket subprotocol and extensions. An unsuccessful extended CONNECT
forwards the response body and trailers. Without peer support, or for
an HTTP/1 Upgrade client, it opens a separate HTTP/1.1 connection to the same upstream address and port.
Provide HTTP/1.1 there when you need this fallback. For WebSocket fallback the proxy generates and validates
the HTTP/1 challenge and maps a successful 101 to 200 for extended CONNECT clients. Custom protocol tokens
pass through the Upgrade exchange.

A handshake uses a request slot and the request deadline. An established tunnel uses the tunnel inactivity
and lifetime limits instead. A tunnel to an HTTP/1 upstream holds its own upstream connection, so it keeps
counting against `max_connections` until it closes; a tunnel on a multiplexed HTTP/2 or HTTP/3 session is one of
its streams and releases the request slot. `max_tunnels` (32 by default) bounds handshakes and established
tunnels together, and an established tunnel that stays quiet for `tunnel_idle_timeout` (5 minutes by default) is
closed. Application routes can accept classic CONNECT via `body_writer::accept_tunnel()`.

**Fixed upstream authority.** Set `options.upstream_authority = "backend.example:8080"` to select a virtual host
without wrapping the proxy handler. Construction validates the host and optional port once and rejects combining
the option with `preserve_host = true`. The proxy sends the configured spelling. The upstream URL still controls
the dial address and TLS peer name. The route callback, cache key and forwarding fields use the downstream authority.

**Client identity.** By default (`forwarded_headers::none`) the upstream learns nothing about the client: inbound
`Forwarded` and `X-Forwarded-*` fields are removed and none are added, as in 1.0. `preserve_host` sends the client's
`Host` or `:authority` instead of the upstream's authority, to every upstream protocol (an HTTP/1.0 request without
`Host` gets the upstream's). The fields `forwarded` adds describe the downstream hop:

| Field | Value |
|:--|:--|
| `Forwarded` ([RFC 7239](https://www.rfc-editor.org/rfc/rfc7239)) | `for=<client>;proto=<http or https>;host=<Host>`; an IPv6 client is written `for="[2001:db8::1]"`, a host with a port is quoted, a request without connection information (a direct `operator()` call) gets `for=unknown` |
| `X-Forwarded-For` | The client address |
| `X-Forwarded-Proto` | `https` for TLS and HTTP/3 downstreams, else `http` |
| `X-Forwarded-Host` | The client's `Host` or `:authority`, when it sent one |

The client address is the downstream peer of the request: the address a trusted PROXY header reported on a listener
with [`proxy_protocol`](../net/tcp.md) configured, else the socket's peer (for HTTP/3, the QUIC path's); an
IPv4-mapped IPv6 address is written as IPv4. A PROXY header of the LOCAL command or of the UNKNOWN family reports no
client, so the peer is then the load balancer itself: if `trusted_proxies` lists the load balancer, the fields a
client sent on such a connection are kept.

**Trust.** Forwarding fields that a client sends are claims anyone can make, so the proxy never passes them through
as they arrived. Fields of a kind `forwarded` does not add are always removed. Fields of the kinds it adds are
removed and generated afresh, unless the client address is in `trusted_proxies`, numeric CIDR networks
(`"10.0.0.0/8"`, `"::1"`) of the proxies in front of this one. For a trusted peer the proxy appends its own hop:
`Forwarded: <theirs>, for=<peer>;…` and `X-Forwarded-For: <theirs>, <peer>`, and it keeps their
`X-Forwarded-Proto` and `X-Forwarded-Host`, which describe the original client; its other `X-Forwarded-*` fields are
still removed. Names are matched ignoring case and with `_` taken as `-`, since CGI, WSGI, PHP and Rack read
`X_Forwarded_For` as `X-Forwarded-For`. Other client-address fields, such as `X-Real-IP`, `True-Client-IP` or
`CF-Connecting-IP`, are not removed; an upstream must not trust them. List only the addresses of proxies you run:
everything to the left of the first untrusted address in these lists is as reliable as that address. The fields
are added to every upstream protocol and on the Upgrade and extended CONNECT paths.

**Authorities on HTTP/2 and HTTP/3 upstreams.** With `preserve_host` the proxy writes the client's host in one
spelling per authority: lower case, without a trailing dot or the downstream scheme's default port, an IPv6
address in canonical form. An HTTP/2 or HTTP/3 session carries one `:authority`, so the proxy keeps upstream
sessions per authority: at most `max(1, max_idle_connections)` authorities hold sessions per upstream and worker,
within `max_connections`. A request for another authority closes the least recently used idle session of another
authority to make room, or waits for one like a full pool. Each new authority costs a connection and its handshake,
and a client that cycles through host names can make the proxy reconnect for every one of them. Use
`preserve_host` with HTTP/2 and HTTP/3 upstreams on sites that accept a fixed set of names, or with HTTP/1.1
upstreams, whose pooled connections carry any `Host`.

**PROXY protocol.** Set `upstream_proxy_protocol` to send a V1 or V2 header before upstream TCP HTTP or TLS.
The header carries the client address and any trusted V2 TLVs. Each exchange opens a new TCP connection
when this option is set. Configure HTTP/3 upstreams without this option.
[Edge gateway tutorial](../../tutorial/16-edge-gateway.md)

**Balancing.** Each worker maintains its own connection pools and counters for each origin.

- `round_robin` rotates among available origins. `least_connections` counts active requests and established tunnels and rotates among ties.
- The proxy reuses sessions within the peer's stream limit and tries other eligible origins when a pool is full. An HTTP/3 session with no stream credit can wait for MAX_STREAMS within the acquisition deadline when another connection cannot help.
- Requests unprocessed because a connection is draining can be retried once on a fresh session, provided no upload bytes have been consumed and no response was sent.
- When no origin outside its cooldown can take a request, because each is at `max_connections` (or `max_tunnels` for an upgrade) or has no stream credit to wait for, the proxy returns 503. A reset of a single stream before its response head gives that request 502. A failure after the final head interrupts the downstream response.
- **Passive ejection.** A failed connection, a TLS failure, a transport error or a malformed response puts the origin into a cooldown of `fail_timeout`, on the worker that saw it. A connection that cannot be established before `timeout` counts as a connection failure. On an HTTP/1.1 origin, a request that reaches `timeout` on an established connection starts the cooldown only as the third consecutive timeout with no completed response between them; on HTTP/2 and HTTP/3 a request timeout never does. A response over `max_response_bytes` gets 502 and never starts a cooldown, because the origin answered. During a cooldown the proxy sends requests to the other origins, and a healthy origin that is only busy is never bypassed for a cooling one. When every origin is cooling, the proxy tries them anyway instead of answering 503, so a proxy with one origin keeps trying it.
- Each origin retains up to `max_idle_connections` idle connections. An idle connection older than `idle_timeout` is discarded before reuse, and so is a cleartext HTTP/1.1 connection the origin has closed or written to while idle.
- **Stale connections.** An origin may close an idle HTTP/1.1 connection just as the proxy reuses it. When a pooled connection fails before any response byte arrives, the proxy sends a `GET`, `HEAD`, `PUT`, `DELETE`, `OPTIONS` or `TRACE` request once more on a new connection. Other methods get 502 (`Upstream closed the connection`), since the origin may have processed the request. Neither case starts a cooldown.

**Proxy cache.** When `options.cache.max_bytes` is non-zero, the proxy caches a response only if all of these hold:

- the request is a `GET` with no body and a target of at most 4096 bytes, without `Authorization`, `Cookie`,
  `Range`, any `If-*` field, `Cache-Control` or `Pragma`;
- the response is a 200 whose `Cache-Control` contains `public` or `s-maxage`, without `private`, `no-cache`,
  `no-store` or an unrecognized directive, and without `Set-Cookie`, `Vary`, `Content-Range` or `Pragma`.

The default key is the downstream `Host` plus the full target with query. The lifetime is the smaller of the configured
TTL and the upstream's freshness, reduced by its `Date` and `Age`; cache hits carry an updated `Age`. This is a
deliberately small subset of HTTP caching, not a full RFC 9111 cache.

On POSIX, a plaintext HTTP/1.1 connection to an uncached route with built-in dialing and HTTP/1 upstreams can forward a bodyless
request directly after head validation.
It uses the parsed Connection nominations for both hops and forwards informational responses before the final head.
Requests with chunked input or an upgrade, and routes with a downstream streamed-body limit or write timeout, use the
streaming handler.

**Bounded response relay.** Set `options.relay_threshold = 131072` to relay large responses on this direct
path when the origin also uses plain HTTP/1.1. A bodyless GET qualifies if the final status is 200 and
the validated `Content-Length` reaches the threshold without exceeding `max_response_bytes`. Zero keeps
buffering by default. HEAD, chunked responses, caches and application routes retain their usual handling.

The proxy sends the filtered head and any available prefix with the original length. It waits for each downstream write
before reading up to `relay_window` more bytes. The default is 64 KiB. Values outside 1 to 262144 bytes
throw `std::invalid_argument` at construction. The buffer is capped by the bytes remaining after the prefix.
Changing the window leaves the relay threshold and response limit intact. For large transfers, try 128 or
256 KiB to reduce I/O calls. At 256 KiB, allow up to 192 KiB extra per active relay and check the impact
on small-request tail latency and memory use.

After the head, `stream_idle_timeout` and
`stream_timeout` apply. Downstream write failures do not put the origin into cooldown. An oversized declared
length still gets 502. Truncation or a timeout after commitment closes the connection and records status 200
with `aborted` set. Keep buffering if the proxy must replace a truncated reply with a 502.

**Editing response headers.** Set the callback on the proxy and register its native handler directly.
Wrapping the handler in a forwarding lambda selects the generic streaming path.

```cpp
pace::gateway::reverse_proxy_options options;
options.relay_threshold = 131072;
options.http1_response_headers = [](unsigned status, pace::http::header_map& fields) {
    if (status == 200) {
        fields.push_back({"X-Edge", "ok"});
    }
};
app.proxy("/", "http://127.0.0.1:9001", options);
```

On the direct path described above, the callback runs after validation and hop-by-hop filtering of the final
origin head, before commitment. It works with both buffering and bounded relay. Informational responses,
local error replies and the generic streaming path skip this callback. Workers may invoke it concurrently.
Avoid blocking or retaining references. Exceptions, invalid fields, hop-by-hop fields, framing fields or fields
named by `Connection` produce a local 500. The body may still fail later. Use the completion callback for
access logs. Rebuild consumers of the proxy options or observer interface after upgrading.

**Editing fields on all protocols.** Set `request_headers` or `response_headers` to apply the same policy
to HTTP/1, HTTP/2 and HTTP/3, including TLS, streaming uploads and bounded relay.

```cpp
pace::gateway::reverse_proxy_options options;
options.request_headers = [](const pace::http::request& original, pace::http::header_map& fields) {
    fields.remove("X-Client-ID");
    fields.set("X-Original-Target", original.target);
};
options.response_headers = [](unsigned status, pace::http::header_map& fields) {
    if (status == 200) {
        fields.set("X-Edge", "ok");
    }
};
```

`request_headers` runs for each upstream send after hop-by-hop filtering and forwarding policy.
Retries start with fresh fields. The read-only request retains its original target and fields. A streaming
request exposes the head at this point. Host, framing, Early-Data and upgrade negotiation stay under
protocol control. Cache hits and local rejections send no upstream request. The cache key uses the request
before edits. If edits select different representations, isolate them with `cache_scope` or disable caching.

`response_headers` runs before the final downstream head, including on cache hits, proxy errors such as
502, 503 and 504, and accepted upgrades. It skips interim responses. With `route`, the proxy callback runs
first and `upstream_route::response_headers` runs second. The cache holds the filtered origin response,
so edits such as `Set-Cookie` apply to the current reply only. A callback that throws or adds an invalid,
hop-by-hop, nominated or framing field gets a local 500 without a second edit. Callbacks run synchronously
on workers and may run concurrently. Avoid retaining references or blocking the worker.

The constructor throws `std::invalid_argument` if both `response_headers` and the direct-only
`http1_response_headers` are set. A proxy with both new callbacks empty keeps its existing dispatch path.

### Application routing and connection reuse

Since 1.2.3, `reverse_proxy_options::route` can inspect each original request head asynchronously before
pool selection. Its `upstream_route` lives until the exchange or tunnel ends. Copy fields needed by later
callbacks because forwarding rewrites the request. Rebuild consumers after upgrading for the new options layout.

For a fixed protocol, authority and base path, select the physical node in `route` and capture its address
by value in `connect` or `connect_quic`. A pool hit skips dialing. Include the node and transport identity in
`reuse_scope` or omit it to disable reuse. Decide separately whether objects can be shared across nodes.
Change `cache_scope` when content or permissions change. The application owns node discovery and scheduling.

- Set `rejection` to return a local response such as 403 unchanged, skipping pool lookup and dialing.
- Omit `reuse_scope` for a fresh connection. An explicit empty string is a reusable key. Each worker partitions
  reuse by origin and key. HTTP/2 and HTTP/3 also require matching `:authority`. Include downstream session,
  validated host, route revision and trust policy where relevant. Scopes share origin capacity and cooldown.
  A pooled transport must own its accounting state.
- Always provide the applicable factory on admission. For a new stream, `connect` takes an `upstream_target`
  and returns a connected `any_stream` on the current context. The configured `host` and `port` identify
  the destination. The forwarded HTTP authority is `authority`. The requested `protocol` is an
  `upstream_protocol` (`http1`, `http2` or `http3`). Upgrade fallback also calls `connect` for HTTP/1.
  The application resolves names and performs TLS and peer verification when `secure` is true.
  Secure HTTP/2 requires ALPN `h2`, h2c requires no ALPN and HTTP/1 accepts no ALPN or `http/1.1`.
  HTTP/2 and upgrades need full duplex. With HTTP/3 enabled, `connect_quic` returns a connected
  `quic::connection_base` on the current context with ALPN `h3`.
- Missing factories, failed connections and protocol mismatches normally return 502. Proxy timeout returns
  504 and parent cancellation propagates. There is no direct dial fallback. Safe retries use the same decision
  and factory. The proxy handles framing, trailers, multiplexing and bidirectional relay after an upgrade.
- `max_request_bytes` and `max_response_bytes` can tighten body limits. Known oversized uploads get 413
  before dialing. Streamed uploads are checked per chunk, so earlier chunks may reach the origin. Excess
  response data causes 502 before commitment or interrupts a committed stream. Setting a response cap also
  streams ordinary HTTP/1 GET replies through the mounted handler. Buffered `operator()` checks the route
  limit after buffering. Use `response_headers(unsigned status, http::header_map& fields)` after proxy
  filtering and before the final head is sent to replace fields such as `Alt-Svc`.
- With `route`, the constructor rejects `upstream_proxy_protocol` and `upstream_tls`.
  See the [tutorial example](../../tutorial/14-gateway.md).

**Routed caching (1.3.4).** Set a positive `options.cache.max_bytes` and return a nonempty
`upstream_route::cache_scope` after authorization. An absent or empty scope bypasses reads and writes.
The proxy runs `route` before every lookup, including on persistent connections and multiplexed streams.
Rejection, cancellation and per-request limits still apply. A cached body over the current response limit
returns 502. The proxy applies `response_headers` to each reply without storing the edits.

The scope is an opaque string independent of `reuse_scope`. Two sessions can share an object while using
separate connections. Include the tenant, logical origin and policy revision in the scope. Change it on
failover or revocation. Only group interchangeable replicas. A slow fill retains its original key.
The key also includes the scheme, downstream authority, target with query and `Accept` and `Accept-*` fields.

Only known bodyless GETs qualify. Upgrades, gRPC, requests with trailers and event stream requests bypass
the cache. For a streamed miss the proxy copies at most `max_object_bytes` of body while forwarding.
Concurrent fills share a separate reservation budget of `max_bytes`. If a reservation fails or the body
outgrows its allowance, forwarding continues. The proxy publishes only complete, eligible responses without
trailers. Rebuild consumers for the new layouts of `reverse_proxy_options`, `upstream_route` and `request_outcome`.

### `reverse_proxy_options`, `load_balance`, `forwarded_headers`, `http1_connection_policy`

```cpp
enum class load_balance
{
    round_robin,
    least_connections
};

enum class http1_connection_policy
{
    automatic,
    omit,
    close,
    upgrade_or_close
};

struct reverse_proxy_options
{
    load_balance balance = load_balance::round_robin;
    bool strip_prefix = true;

    std::size_t max_connections = 64;
    std::size_t max_idle_connections = 16;
    std::size_t max_tunnels = 32;
    std::size_t max_response_bytes = std::size_t{8} * 1024 * 1024;

    std::chrono::milliseconds timeout{30000};
    std::chrono::milliseconds idle_timeout{30000};
    std::chrono::milliseconds fail_timeout{1000};
    std::optional<std::chrono::milliseconds> stream_idle_timeout{std::chrono::seconds(60)};
    std::optional<std::chrono::milliseconds> stream_timeout{};
    std::optional<std::chrono::milliseconds> tunnel_idle_timeout{std::chrono::minutes(5)};
    std::optional<std::chrono::milliseconds> tunnel_timeout{};

    std::optional<tls::config> upstream_tls{}; // with PACE_HAS_TLS
    std::optional<proxy_protocol::version> upstream_proxy_protocol{};

    cache_options cache{};

    bool preserve_host = false;
    forwarded_headers forwarded = forwarded_headers::none;
    std::vector<std::string> trusted_proxies{};
    std::function<task<upstream_route>(const http::request&)> route{};
    std::optional<std::string> upstream_authority{};
    std::size_t relay_threshold = 0;
    std::function<void(unsigned, http::header_map&)> http1_response_headers{};
    std::function<void(const http::request&, http::header_map&)> request_headers{};
    std::function<void(unsigned, http::header_map&)> response_headers{};
    std::size_t relay_window = std::size_t{64} * 1024;
    http1_connection_policy http1_connection = http1_connection_policy::automatic;
};

enum class forwarded_headers
{
    none,
    forwarded,
    x_forwarded,
    both
};
```

The fields are grouped as selection, per-upstream bounds, timeouts, upstream transport, cache and client
identity; designated initializers follow that order. Every bound applies per upstream and per worker context. An empty optional
duration disables that limit; a set one must be positive.

| Member | Meaning |
|:--|:--|
| `balance` | Upstream selection, per worker context |
| `strip_prefix` | Remove the mount prefix before forwarding |
| `max_connections` | Concurrent requests and upgrade handshakes, plus established tunnels to HTTP/1 upstreams. Must be at least 1 |
| `max_idle_connections` | Idle keep-alive connections kept; at most `max_connections` |
| `max_tunnels` | Upgrade handshakes and established tunnels to any upstream protocol. 0 refuses every upgrade |
| `http1_response_headers` | Edit filtered final origin fields on the direct path |
| `request_headers` | Edit filtered fields before each upstream send |
| `response_headers` | Edit final fields on all protocols, including local replies and cache hits |
| `relay_threshold` | Minimum bytes for bounded relay of a fixed-length response. Zero disables it |
| `relay_window` | Maximum bytes per origin body read during relay, from 1 to 262144. Defaults to 65536 |
| `http1_connection` | HTTP/1.1 origin persistence and tunnel negotiation policy |
| `max_response_bytes` | Largest upstream body |
| `timeout` | Positive deadline through the buffered response, streamed response head or upgrade handshake. Expiry gives 504 |
| `idle_timeout` | Age after which an idle connection is discarded instead of reused; not negative |
| `fail_timeout` | Cooldown of an origin after a connection, transport or protocol failure, or three consecutive HTTP/1.1 timeouts (see passive ejection); not negative |
| `stream_idle_timeout` | Maximum inactivity after a streamed response head. Empty disables it |
| `stream_timeout` | Maximum elapsed time after a streamed response head. Empty (the default) disables it |
| `tunnel_idle_timeout` | Maximum inactivity on an established tunnel. Empty disables it |
| `tunnel_timeout` | Maximum lifetime of an established tunnel. Empty (the default) disables it |
| `upstream_tls` | Client TLS configuration for `https`, `h2` and `h3` upstreams, copied by the service; its ALPN is replaced per scheme. Empty verifies against the system roots |
| `upstream_proxy_protocol` | Optional PROXY header version sent to the upstream |
| `cache` | The shared proxy cache. A zero `cache.max_bytes` disables it |
| `preserve_host` | Send the client's `Host` or `:authority` upstream instead of the upstream's authority |
| `upstream_authority` | Fixed upstream `Host` or `:authority` with an optional port |
| `forwarded` | The client-identity fields to add: `none`, `forwarded` (RFC 7239 `Forwarded`), `x_forwarded` (`X-Forwarded-For`, `-Proto`, `-Host`) or `both`; see [client identity](#reverse_proxy) |
| `trusted_proxies` | Numeric CIDR networks of downstream peers whose own forwarding fields are kept and extended; ignored with `forwarded_headers::none` |

### `response_cache`

```cpp
class response_cache
{
public:
    explicit response_cache(cache_options options = {});
    ~response_cache();
    response_cache(const response_cache&) = delete;
    response_cache& operator=(const response_cache&) = delete;
    [[nodiscard]] std::optional<cache_hit> get(std::string_view key) const;
    [[nodiscard]] std::optional<cache_copy> get_copy(std::string_view key) const;
    void put(std::string key, http::response value, std::chrono::seconds ttl);
    void clear();
    [[nodiscard]] cache_statistics statistics() const;
};
```

A thread-safe cache of immutable responses by string key, split into independently locked shards and evicting with
the CLOCK algorithm. It stores whatever it is given; the HTTP rules above belong to the services that use it.

```cpp
struct cache_hit
{
    std::shared_ptr<const http::response> response;
    std::chrono::seconds age{};
};

struct cache_copy
{
    http::response response;
    std::chrono::seconds age{};
};
```

A hit carries the stored response (a shared snapshot, or an owned copy) and `age`, the time since it was stored.

| Member | Effect |
|:--|:--|
| `get(key)` | The stored snapshot and its age, or empty when missing or expired |
| `get_copy(key)` | An owned copy of the stored response and its age, or empty. On a running context it remembers the last snapshot it returned for this cache, so repeated hits on the same key skip the shard lock and the shared reference count. Outside a context it copies the result of `get` |
| `put(key, value, ttl)` | Stores `value` for `min(ttl, options.ttl)`. Ignored when the cache is disabled, `ttl` is not positive, the body is larger than `max_object_bytes` or the entry is larger than its shard's budget. Replaces an entry with the same key; evicts as needed |
| `clear()` | Removes every entry. Statistics are kept. Responses already returned stay valid |
| `statistics()` | Current counters |

A `clear` or a replaced entry is seen by the next lookup; a miss that races with `clear` may store its result
again afterwards, and concurrent misses on one key are not coalesced. `get_copy` keeps one snapshot per cache per
context, which can outlive its eviction until the next lookup on that context or the context's destruction; create
caches and cached services once, not per request.

### `cache_options`

```cpp
struct cache_options
{
    std::size_t max_bytes = 0;
    std::size_t max_entries = 1024;
    std::size_t max_object_bytes = std::size_t{1024} * 1024;
    std::chrono::seconds ttl{60};
    std::size_t shards = 16;
};
```

| Member | Meaning |
|:--|:--|
| `max_bytes` | Budget for stored entries, counting body, key and header fields. 0 disables the cache |
| `max_entries` | Number of entries; at least 1 |
| `max_object_bytes` | Largest body stored |
| `ttl` | Longest lifetime of an entry; not negative |
| `shards` | Number of shards, 1 to 256 (at most `max_entries` are used). Budgets and entries are divided equally among them, so uneven keys can leave part of the total unused |

`max_bytes` is not a limit on process memory: slot storage, allocator overhead and snapshots still held by
responses in flight or by `get_copy` come on top.

### `cache_statistics`

```cpp
struct cache_statistics
{
    std::uint64_t hits = 0, misses = 0, evictions = 0;
    std::size_t entries = 0, bytes = 0;
};
```

Hits (including `get_copy` hits from every context, live or destroyed), misses, evictions, current entries and
accounted bytes. Counters are summed shard by shard, so a sample taken during traffic is not one atomic snapshot.

## Listener addresses and observation

`pace::http::parse_listen_endpoint` accepts a numeric address such as `127.0.0.1:8080` or
`[::1]:8080` without DNS. It throws `std::invalid_argument` on invalid input.

Pass a shared `pace::gateway::observer` from `<pace/gateway/observer.hpp>` to `http::app::observe`
before serving. Each run retains its observer until workers stop. Pass `nullptr` to disable it
for subsequent runs. Its `connection_counts` holds independent atomic gauges for active TCP and QUIC
connections and cumulative counters for accepts, rejections and protocol failures.

Workers call `start(site, request)` concurrently. Site 0 is the default. Named sites follow in
registration order. Copy any borrowed fields you retain and avoid blocking the worker.
Return null to skip a request or return a unique `request_observer`.
Its `selected(prefix, index)` may run again on retry. Return the same shared `pool_counts` for
each route and zero-based upstream index to count open, idle and newly created HTTP/1 sockets.
Idle sockets count as open and retain the counters until closed.

Each record completes once. The direct HTTP/1.1 proxy calls `finish_http1(request_outcome, http1_transfer)`
after the downstream write finishes or aborts. Its default implementation calls `finish(request_outcome)`.
Override it to read `bytes_sent`, the final response bytes accepted by downstream TCP, including partial
writes and headers but excluding 1xx responses. `body_bytes_sent` counts payload only, excluding chunk
framing and trailers. `relayed` indicates that bounded relay started. Other paths call `finish` at handler exit.
The outcome reports the
status (zero if no final head was observed), connection reuse and whether the handler aborted.
`cache_hit` indicates a cached reply and `cache_miss` a lookup with no fresh entry. Both are false on
bypass or when a policy blocks a hit. A completed handler cannot guarantee delivery. Parse failures before dispatch have no
request record.

### Response write reports

With `app.observe_writes(sink)`, each non-null record receives one call to
`request_observer::complete(const request_report&) noexcept`. This mode preserves synchronous dispatch and
direct proxy forwarding. The last registration selects either this mode or `app.observe`, whose timing
remains unchanged. By default `complete` forwards direct HTTP/1 proxy reports to `finish_http1` and other
reports to `finish`.

- `started` follows a successful `start`. The steady clock also supplies `head_sent` for the final response
  head and `finished` for completion or abandonment. A head that was never fully handed off has a default
  timestamp. One combined write may complete both the head and body.
- `request_body_bytes` counts the buffered request, bytes consumed by an HTTP/1 streaming handler or
  DATA received on an HTTP/2 or HTTP/3 stream. `response_body_bytes` counts payload only, zero for HEAD
  and 304. `response_bytes` includes the final head, framing and trailers. Counts exclude interim 1xx
  responses, TLS, TCP, QUIC and separate control streams. Unknown counts are empty, including a partial
  write whose transport reports only failure.
- HTTP/1 waits for the TCP or TLS write, HTTP/2 for frames to enter its output queue and HTTP/3 for
  QUIC to accept the stream bytes. This does not confirm peer receipt. A reset or disconnect before
  handoff sets `outcome.aborted`. The reported status includes replacements from handler error callbacks.
  Retaining a copy of the request does not delay completion.
- `direct_http1` identifies direct HTTP/1 forwarding and `relayed` indicates bounded relay.
  Tunnel traffic is excluded from HTTP body counts. Return a null record to skip measurements.
  Keep logging callbacks nonblocking.

## Errors

| Situation | Result |
|:--|:--|
| Prefix not starting with `/`, or containing `?`, `#`, `\`, `%`, spaces or control characters | Constructor throws `std::invalid_argument` |
| Invalid `index` or `cache_control` | `static_files` constructor throws `std::invalid_argument` |
| Static directory cannot be opened | `static_files` constructor throws `std::system_error` |
| No upstream, `max_connections` 0, `max_idle_connections > max_connections`, `timeout` not positive, negative `idle_timeout` or `fail_timeout`, a set `stream_idle_timeout`, `stream_timeout`, `tunnel_idle_timeout` or `tunnel_timeout` that is not positive, a `forwarded` value outside the enumeration, a `trusted_proxies` entry that is not a numeric address or CIDR network | `reverse_proxy` constructor throws `std::invalid_argument` |
| Upstream URL invalid, with query or fragment, built-in dialer lacks TLS for HTTPS or DNS for host names | `reverse_proxy` constructor throws `std::invalid_argument` |
| `cache_options` with `shards` 0 or above 256, `max_entries` 0 or negative `ttl` | Constructor throws `std::invalid_argument` |
| Static request: bad method / unsafe path / missing file / file above `max_file_bytes` | 405 / 400 / 404 / 500 response |
| Proxy: path with a dot segment, an encoded slash, backslash or NUL, a `%u` escape or escapes that are not UTF-8; request the upstream protocol cannot express | 400 response |
| Proxy: no upstream outside its cooldown has capacity | 503 response |
| Proxy: connection, TLS or transport failure | 502 response |
| Proxy: malformed upstream response, one over `max_response_bytes`, or an interim response that cannot be forwarded | 502 response |
| Proxy: pooled connection closed by the origin under a request that is not safe to repeat | 502 response |
| Proxy: `timeout` reached | 504 response |
| Proxy: classic CONNECT or another extended CONNECT protocol | 501 or 405 response |
| Cancellation of the downstream request | Propagates as `std::system_error` |

The deadline can interrupt only operations that wait; it cannot stop synchronous work.

## Threads and concurrency

Services and caches may be shared by any number of worker contexts. The caches are internally synchronized;
`clear_cache`, `cache_statistics` and every `response_cache` member may be called from any thread. Proxy connection
pools, active counts and the round-robin position live in each context and are never shared, so the limits and
the balancing apply per worker. Static file reads run synchronously on the context that serves the request.

## Lifetime and ownership

`static_files` and `reverse_proxy` are copyable handles to shared state. The task returned by `operator()` owns a
reference to the service and the request, so the service object may be destroyed while requests are in flight.
Each context that used a proxy, or called `get_copy` on a cache, keeps that state until the context is destroyed:
configure a fixed set of services rather than creating one per request. Snapshots returned by `get` stay valid
while held, independently of the cache.

## Limits and defaults

| Item | Default |
|:--|:--|
| `static_files_options::index` | `index.html` |
| `static_files_options::max_file_bytes` | 8 MiB |
| `static_files_options::allow_dotfiles` | `false` |
| `static_files_options::cache_control` | `no-cache` |
| `reverse_proxy_options::balance` | `round_robin` |
| `reverse_proxy_options::strip_prefix` | `true` |
| `reverse_proxy_options::max_connections` | 64 per upstream per context |
| `reverse_proxy_options::max_idle_connections` | 16 per upstream per context |
| `reverse_proxy_options::relay_threshold` | 0 |
| `reverse_proxy_options::relay_window` | 65536 |
| `reverse_proxy_options::http1_connection` | `http1_connection_policy::automatic` |
| `reverse_proxy_options::http1_response_headers` | `{}` |
| `reverse_proxy_options::request_headers` | `{}` |
| `reverse_proxy_options::response_headers` | `{}` |
| `reverse_proxy_options::max_response_bytes` | 8 MiB |
| `reverse_proxy_options::timeout` | 30 s |
| `reverse_proxy_options::idle_timeout` | 30 s |
| `reverse_proxy_options::fail_timeout` | 1 s |
| `reverse_proxy_options::max_tunnels` | 32 per upstream per context |
| `reverse_proxy_options::stream_idle_timeout` | 60 s |
| `reverse_proxy_options::tunnel_idle_timeout` | 5 min |
| `reverse_proxy_options::stream_timeout`, `reverse_proxy_options::tunnel_timeout` | Empty (disabled) |
| `reverse_proxy_options::upstream_tls` | Empty (system roots, verification on) |
| `reverse_proxy_options::preserve_host` | `false` (the upstream's authority) |
| `reverse_proxy_options::upstream_authority` | empty |
| `reverse_proxy_options::forwarded` | `forwarded_headers::none` (inbound forwarding fields removed, none added) |
| `reverse_proxy_options::trusted_proxies` | Empty (no peer trusted) |
| `cache_options::max_bytes` | 0 (cache disabled) |
| `cache_options::max_entries` | 1024 |
| `cache_options::max_object_bytes` | 1 MiB |
| `cache_options::ttl` | 60 s |
| `cache_options::shards` | 16 |
| Cacheable proxy target | 4096 bytes |

The static ETag hash is adapted from [xxHash 0.8.3](https://github.com/Cyan4973/xxHash/tree/v0.8.3)
(BSD-2-Clause); its copyright and license are kept in `src/gateway/content_hash.hpp`. It adds no dependency.

## See also

- [HTTP/1 application](../http1/app.md), [routing](../http/router.md), [HTTP/1 server](../http1/server.md)
- [Gateway performance](../../performance/http-gateway.md)
- Tutorial: [gateway](../../tutorial/14-gateway.md), [workers and threads](../../tutorial/08-workers-and-threads.md)

## Shared TCP listener

```cpp
struct gateway_options
{
    std::chrono::milliseconds accept_timeout{5000};
    http1::server_options http1{};
    http2::server_options http2{};             // with PACE_HAS_HTTP2
    const tls::config* tls = nullptr;          // with PACE_HAS_TLS
    std::optional<ech_frontend_options> ech{}; // with PACE_HAS_TLS
};

task<void> serve_gateway(tcp::listener& listener, http::handler handle, gateway_options options = {});
// With PACE_HAS_PROXY:
template <class Auth = proxy::authentication<proxy::no_auth>>
task<void> serve_gateway(
    tcp::listener& listener,
    http::handler handle,
    gateway_options options,
    proxy::server_options socks,
    Auth auth = Auth(proxy::no_auth{})
);
```

Pass a bound `tcp::listener`, an HTTP handler or router, and `gateway_options` to `gateway::serve_gateway()`.
Configure `gateway_options::tls` with a borrowed server context offering `h2` and `http/1.1` to serve TLS.
Cleartext HTTP/2 uses the prior-knowledge preface. The gateway passes all classified bytes to the protocol
engine. The absolute `accept_timeout` covers PROXY parsing, classification, the TLS handshake and the first
HTTP request head. A shorter PROXY deadline takes precedence. Later HTTP/1 requests use the timeouts of
`gateway_options::http1` (by default `header_timeout` 60 s, which also closes idle keep-alive connections, and
`request_timeout` 5 min). HTTP/2 connections use `gateway_options::http2`: its `bounds`, an `idle_timeout` (60 s)
after which a connection with no open stream is closed with GOAWAY, and a `request_timeout` (5 min) that resets a
stream whose request has not fully arrived. The TLS configuration and listener must outlive the serve task.
TLS early data can be enabled for connections that negotiate `http/1.1`. The TLS handshake rejects
early data on `h2` resumptions, and HTTP/2 starts on the established connection.
The selected SNI virtual host supplies its TLS version policy, credentials and OCSP staple.

With `proxy = true`, pass `proxy::server_options` as a fourth argument and optionally pass an authentication
policy (any `proxy::authentication_policy`, such as `proxy::authentication<proxy::gss_method>`); its type decides
whether the open-relay check applies. The SOCKS5 server serves CONNECT only unless `allowed_commands` enables BIND or
UDP ASSOCIATE. A first byte of `0x05` selects SOCKS5 and `0x16`
selects TLS. Remaining traffic is parsed as cleartext HTTP. The SOCKS5 connection limit applies to the
whole shared listener. Non-loopback listeners require authentication, an access policy, or explicit opt-in.
[SOCKS5 reference](../proxy/README.md)

## Split-mode ECH

```cpp
struct ech_backend_route
{
    std::string host;
    tcp::endpoint endpoint;
    std::optional<proxy_protocol::version> proxy_protocol{};
};

struct ech_frontend_options
{
    tls::ech_keys keys;
    std::vector<ech_backend_route> backends;
    relay_options relay{.idle_timeout = std::chrono::minutes(5)};
};
```

With `tls = true`, configure `gateway_options::ech` with ECH keys and `ech_backend_route` entries. The
frontend matches the decrypted inner SNI, or the outer SNI if decryption fails, at effective port 443.
The separate backend table shares HTTP virtual-host matching rules, including case normalization, wildcard
suffixes, exact-match precedence and optional port matching. An empty pattern supplies a default backend.
Connections with no matching backend are closed.

Each entry supplies a numeric TCP endpoint and optionally a PROXY header version. Use the endpoint of a
local or remote TLS listener. For a PACE HTTP/1.1 backend, configure `gateway_options::tls` with a
borrowed `tls::config`. A backend receiving ClientHelloInner uses `ech_backend = true` and accepts
connections only from the trusted frontend. Route the public name to a TLS backend that serves its
certificate and publishes retry configs. The accept deadline bounds the backend's first handshake bytes,
including on outer-name routes. For HelloRetryRequest the frontend skips up to 1 MiB of rejected early
records before parsing the second ClientHello. The relay limits apply when encrypted forwarding starts; by default `ech_frontend_options::relay` ends a relay after 5 minutes without traffic. The backend negotiates ALPN with the client.
[TLS reference](../tls/README.md)

## HTTP/3 ingress

Pass the shared `http::router` to `http3::serve()` to use the same path and virtual-host configuration
over QUIC. The router returns 421 when the authority and QUIC SNI select different virtual hosts.
A streaming CONNECT route can accept a duplex tunnel with `body_writer::accept_tunnel()`.
[HTTP/3 reference](../http3/README.md)

## CONNECT-UDP

Mount `proxy::connect_udp(options)` in an HTTP router to relay UDP from HTTP/1.1 Upgrade and HTTP/2 or
HTTP/3 extended CONNECT. The handler validates the target, calls the configured authorization policy, and
resolves and binds the UDP socket before accepting the tunnel. See [CONNECT-UDP](../../guides/connect-udp.md).
