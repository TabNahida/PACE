# Changelog

## Unreleased

## 1.5.0-beta.1 — 2027-01-01

The first 1.5 beta adds a build option for independent HTTP message processing and
changes how the servers schedule replies, retain buffers and report errors.
**Rebuild PACE and all consumers together**, including applications built with alpha.2.
See the [migration guide](docs/migration/1.4-to-1.5.md) and its
[Chinese translation](docs/migration/1.4-to-1.5.zh.md).

### HTTP and gateways

- Add the [`--http_request_cache` build option](docs/reference/build-options.md). The default
  of `y` keeps field reuse enabled. With `n`, parse each HTTP/1 request and decode each HTTP/2
  and HTTP/3 field section independently. Generate lengths and framing for each reply.
  HPACK and QPACK tables, constant fields, Date, scratch buffers, route hints and static file
  data and metadata remain reusable.
- Read complete HTTP/1 pipelines from the TCP receive window and send ready replies in order
  from the connection task. Allocate auxiliary deadlines and relay storage on demand.
  Report stalled batch writes as timeouts on both readiness and early flush paths.
- Return HTTP/1 head-limit and partial-EOF errors to the session without unwinding the
  reader coroutine. Keep 431 and 400 responses distinct from an idle connection closing.
- Check fresh methods and paths before reusing an exact route. Await eligible asynchronous
  handlers directly while keeping path parameters valid across suspension.
- Dispatch ready HTTP/2 streams in order and unlink cancelled requests. Group eligible small
  replies within TLS write limits, keep HPACK and DATA in service order and revisit blocked
  streams after credit changes.
- Frame HTTP/2 provider views without a persistent 16 KiB staging array per connection.
  Reserve space for record framing in bulk TLS batches. Reject outgoing values with leading
  or trailing whitespace. Reuse the current HPACK dynamic table for eligible trailers.
- Reuse bounded storage for HTTP/2 and HTTP/3 request fields and targets. Validate pseudo-fields
  against their protocol rules and reject malformed HTTP/3 response field sections.
  Write validated HTTP/2 fields directly into request storage. Account for combined
  header and trailer limits before encoding.
- Let QUIC retain the bytes of completed buffered HTTP/3 replies while the server releases
  request state. Track late resets and ACK gaps until transport retirement. Combine contiguous
  immutable DATA slices within flow control, batch and fairness limits.
- Recycle vacant HTTP/3 stream nodes in a bounded worker pool and trim idle pools.
  Keep file metadata distinct when reusing header encodings for equal-sized resources.

### QUIC and UDP

- When Linux listeners enable `balance_initial` and eBPF is unavailable, try classic
  reuseport socket selection. Honor the destination connection ID after a listener closes
  and retain the existing in-process fallback.
- Defer individual STREAM records for queued runs of shared data. Fill eligible packet tails
  from contiguous slices of the same body and retain the backing storage through retransmission.
  Share temporary blocks across deep STREAM queues when the worker pool is busy.
  Release these blocks as the queued writes complete and trim surplus frame storage after bursts.
- Compact stream and recovery indexes, track the first out-of-order ACK range inline and
  reclaim spare send storage on idle workers. Reply to fresh delivery probes after the send
  queue drains.
- Reuse Linux UDP batch storage and submit the first segmentation group earlier for eligible
  window-limited transfers. Preserve unsent packets on partial submissions. Recheck queue
  capacity and charge the final datagram size after a packet transform.

### Runtime, WebSocket and TLS

- Index submitted socket operations per reactor and shrink idle indexes. Share HTTP/1
  cancellation watches within a listener group. Schedule HTTP/1 phase deadlines in an
  indexed queue per reactor and copy buffered HTTPS uploads directly from verified records.
- Process complete short WebSocket messages in place within the batch budget. Report abnormal
  EOF and truncated frames through `receive_batch(as_result, ...)` as `std::errc::protocol_error`
  after attempting a Close frame.
- Allow AWS-LC builds to seal eligible large, unpadded TLS 1.3 application records directly
  from the caller's buffers.

## 1.5.0-alpha.2 — 2026-12-31

This second preview focuses on HTTP serving, QUIC scheduling and memory use during bursts.
**Rebuild PACE and its consumers together**, including projects built with alpha.1.
Public layouts changed. Users of structured bindings for `quic::cc::sample` should account
for the trailing `fresh_rtt` field. See the [migration guide](docs/migration/1.4-to-1.5.md)
and its [Chinese translation](docs/migration/1.4-to-1.5.zh.md).

### HTTP and gateways

- Serve mounted static files through a synchronous handler. Add `static_files::serve`,
  `as_handler()` and thread-safe `invalidate(path)`. Invalidation reaches service copies and
  worker caches and prevents an older load from repopulating the entry. Responses already
  in flight keep their data.
- Add `revalidate_interval` for cached files. With revalidation enabled, the default of zero
  preserves per-request checks. A positive interval can delay visibility of changes or
  deletions. Cache hits extend neither the interval nor the entry's TTL.
- Configure HTTP/1 upstream persistence and upgrade forwarding with `http1_connection_policy`
  per proxy or route. The default retains the previous behavior.
- Reuse validated HTTP/1 request fields and response prefixes, batch replies already available
  in a pipeline, and send eligible short replies from the consumed receive window on Linux.
  Account for competing workers when moving idle keep-alive connections.
- Reduce HTTP/2 request and response header work. When a write stops partway through a
  shared DATA frame, copy only the unsent suffix that needs independent storage.
- Reuse eligible static QPACK field sections and immutable response bodies in HTTP/3.
  Retry blocked streams when they can make progress. Keep a stalled stream's deadline
  active while other streams continue sending.

### Runtime, WebSocket, TLS and QUIC

- Reclaim cold coroutine frames, protocol buffers and stream nodes during worker maintenance.
  Allow a worker to register a nonblocking allocator callback with `io_context::set_idle_reclaimer`.
- Add `receive_batch(as_result, ...)` for WebSocket and reduce submission overhead for
  batched reads and writes on Linux.
- Allow TLS and QUIC servers to honor client cipher ordering with `cipher_order`. Server
  preference remains the default. The server's allowed suites and credentials still apply.
- Count each new RTT sample once during QUIC CUBIC slow start. Send a pending ACK promptly
  when the last STREAM packet cannot carry it.
- Combine multiple QUIC segmentation groups in one Linux UDP submission. Reuse bounded
  worker storage for deep queues and release unpinned blocks when traffic subsides.
  Charge per-packet fallbacks to the same writer budget.
- Limit queued QUIC stream data on paths where one batch can cover the stream window.
  Under local queue pressure, pause bulk writes once half a batch is ready and at least half
  a window remains unacknowledged. Keep reporting stalls caused by a lack of peer credit.
  For buffered HTTP/3 responses on paths that can carry two larger DATA frames in one packet,
  reduce framing work while preserving incremental streams, partial writes and fairness turns.
- Add opt-in `balance_initial` to QUIC listener groups and HTTP/3 listeners. With Linux kernel
  routing, distribute new handshakes by connection count and keep established connections on
  their original workers.

## 1.5.0-alpha.1 — 2026-12-30

This first preview of 1.5 adds WebSocket batch I/O, multi-worker HTTP on Windows, and new
HTTP gateway and QUIC controls. The standalone `paced` application has moved out of the build.
Use this pre-release to test compatibility and performance before upgrading deployments.

The documented 1.x library API remains source compatible. **Rebuild PACE and all consumers together.**
Include both sides of APIs that pass or return `pace::task<T>`.
Public layouts have changed, including `http::response`, `http::router`, `dns::record` and `tls::config`.
See [upgrading from 1.4](docs/migration/1.4-to-1.5.md) · [简体中文迁移指南](docs/migration/1.4-to-1.5.zh.md).

### Application handoff

- Remove the standalone `paced` executable, its build option, TOML configuration, packaging and toml++
  dependency. The C++ gateway remains in PACE. Keep existing deployments on matching binaries and
  configuration while checking the [PACEND handoff](https://github.com/TabNahida/PACEND/issues/1).

### HTTP and gateways

- Allow `http::app` and `http1::app::run_workers` to serve TCP connections on multiple workers
  on Windows. Each endpoint uses one listener and hands new sockets to workers before their first I/O (#154).
- Add HTTP method helpers, a per-path `any` fallback, optional automatic OPTIONS replies, middleware
  and custom 404 and 405 handlers. A handler error callback can replace a response before it starts.
- Add header editing, URL parsing, percent encoding, query and form fields, and cookie helpers.
  Add separate request and response header callbacks to the reverse proxy.
- Add `app.observe_writes` for one completion report per observed request, with timing, byte counts
  and abort status. Existing `app.observe` callbacks keep their timing.
- Allow static file services to revalidate cached files and share immutable response bodies.
  In-flight responses retain their original content across replacement and cache eviction.
- Add `run_options::on_worker_start` for thread-local setup and application-defined CPU affinity.
  Reuse parsed Host and SNI names on the same thread. Each request still checks its site and certificate.
- Adapt HTTP/1 request reads and reuse bounded header storage. Once a buffered handler returns,
  ordinary replies can release request headers before the write finishes. POSIX applications can opt in to
  moving idle plain HTTP/1 connections between workers. Add a configurable window for relaying
  fixed-length HTTP/1 responses and a Linux relay option to defer splice until the buffer grows.
- Send short plaintext HTTP/1 replies from a single buffer when the body fits in spare header space.
- Keep graceful shutdown callbacks in the connection's coroutine frame to avoid a separate
  allocation and lookup on each disconnect.
- Reuse eligible HTTP/2 response headers while the fields and HPACK table still match. A TCP
  writer can group small replies ready in the same dispatch batch, subject to flow control.
- Reduce HTTP/2 stream memory by keeping only the incoming message for each endpoint and
  sharing one set of outgoing trailers. Decode Huffman strings in batches in HPACK and QPACK.
- Decode short Huffman literals directly into separate name and value buffers in QPACK.
  Larger fields continue to use a reusable string and the same field limits.
- Keep HTTP/2 streams in opening order and build an index on demand for out-of-order
  lookups. Stream references remain stable as other streams close.
- Gather consecutive HTTP/2 DATA frames from the same response without charging its storage
  twice. For large buffered responses, write from the original bytes when the transport can
  consume them immediately. Keep the remaining frames available for short writes.
- Finish decoding a continued HTTP/2 field section after local cancellation. Later streams
  can still use the updated HPACK table.
- Account for bidirectional DATA progress when limiting HTTP/2 PINGs, so grpc-go can probe
  bandwidth during short request and reply exchanges ([#114](https://github.com/TabNahida/PACE/issues/114)).
- Keep only the incoming message in each HTTP/3 stream. Leave the content type empty when
  the peer omits Content-Type, including on HEAD responses.
- Order ready HTTP/3 streams by priority and stream ID. Rotate incremental replies and preserve
  fairness turns for senders waiting at lower priorities.
- Hold large HTTP/3 bodies in their original buffers while multiple streams have
  unsent data queued. A local pause leaves other streams eligible for service
  and does not trigger a send timeout.
- Accept origin TLS settings in HTTP/1, HTTP/2 and HTTP/3 URL calls through `client_options::tls`.
  Clarify HTTP/3 and WebTransport address selection, CONNECT, early data and callback scope.

### Runtime, WebSocket and QUIC

- Use finer size classes in the per-context cache for small coroutine frames and allocator nodes.
  Reuse cancellation slots and remove one allocation per registered callback. Keep replacement
  timers and cancellation callbacks active when releasing the old callback registers a new one.
- Avoid an atomic reference count update at each level when a child task inherits cancellation.
  Explicit bindings and tokens returned by `this_task::cancellation()` retain independent ownership.
- Add `receive_batch` and `send_batch` to WebSocket streams. Reuse message slots and unmask
  complete buffered frames as they are copied. One reader and one writer can run concurrently
  on transports that support it.
- Combine consecutive unsent QUIC `MAX_STREAMS` updates for the same direction, including when
  the advertised limit grows to a wider encoding. Keep retransmissions intact.
- Allocate the QUIC packet's frame list once for the live frames that fit. Completed frames
  and frames abandoned by reset still leave the send queue in order.
- Count a burst detected in one QUIC loss pass once when deciding whether to restart path MTU
  discovery. Each lost packet still contributes separately to congestion control and retransmission.
- Make QUIC DATAGRAM queue limits configurable. Add a receive overflow policy, queue statistics and a receive overload
  that fills a caller-provided buffer. Use `stream::stop_sending` to stop receiving on a stream while
  keeping its send direction available.

### TLS, cryptography and DNS

- Report negotiated TLS parameters on TLS and QUIC connections and expose the requested server name
  on QUIC. TLS alert failures now carry the alert description and origin in a `std::system_error` subtype.
- Let servers advertise acceptable CA names in certificate requests. Add certificate inspection and
  PBKDF2-HMAC with SHA-256, SHA-384 and SHA-512.
- Decode NS, SOA, CAA and TLSA records and retain unknown RDATA. The alternatives in
  `dns::record::data` stay the same for existing visitors.

## 1.4.1 — 2026-12-29

- Batch checks for idle, plain HTTP/1.1 upstream connections when a Linux epoll worker
  handles concurrent proxy requests. Each connection is still checked for pending input,
  closure and errors before reuse. Single checks retain the one-byte peek
  ([#94](https://github.com/TabNahida/PACE/issues/94)).
- Keep the epoll read subscription when an h2c driver wakes to send a response. Retire
  unused subscriptions on repeated readiness. Explicit cancellation, socket closure
  and descriptor reuse still invalidate the old wait
  ([#95](https://github.com/TabNahida/PACE/issues/95)).
- Fix installed HTTP/2 headers for applications that enable HTTP/2 without TLS.

## 1.4.0 — 2026-12-29

This release improves QUIC scheduling on shared connections and HTTP/2 response delivery.
The public 1.x API remains source compatible. **Rebuild PACE and its consumers together**
because the layout of `quic::cc::cubic` changed. See the [migration guide](docs/migration/1.3-to-1.4.md).

- Adapt QUIC loss detection per path after a late ACK confirms a spurious 1-RTT loss.
  Expire reordering evidence after two seconds and clear it on migration. When several
  packets are declared lost together, queue their outstanding frames in send order.
- When `request_ack_frequency` is enabled and negotiated, request a shorter ACK delay
  after loss in a small window. Keep the packet count threshold and peer delay limits.
- Rotate ready STREAM frames among producers and give queued DATAGRAMs an earlier turn
  during bulk transfers. Flow-control limits and per-stream delivery order are unchanged.
- Have CUBIC slow its startup growth when the minimum RTT rises across flights and restart
  a stale window after the path drains. Keep room for two segments on ordinary loss.
  Bound BBRv1 packet conservation to the flight that entered recovery.
- Let an eligible HTTP/2 server gather up to 128 KiB of already-ready bulk DATA and control
  bytes from multiple streams over TLS 1.3. Keep the initial 64 KiB budget and respect queue,
  record, frame and flow-control limits ([#92](https://github.com/TabNahida/PACE/issues/92)).
- Handle a marked wake of an idle h2c reader without throwing an exception. Shutdown,
  unmarked cancellation and socket errors still propagate
  ([#93](https://github.com/TabNahida/PACE/issues/93)).

## 1.3.11 — 2026-12-28

- Keep QUIC BBRv1 bandwidth history through sparse application-limited traffic in `probe_bw`.
  A sustained reduction in delivery rate still ages out the previous peak
  ([#90](https://github.com/TabNahida/PACE/issues/90)).
- Add `quic::stream::drain_to(max_pending)` for cancellation-aware backpressure on a bulk
  stream sharing a connection. Zero behaves like `drain()`. Scheduling and flow-control
  defaults are unchanged ([#91](https://github.com/TabNahida/PACE/issues/91)).

## 1.3.10 — 2026-12-27

- Bound repeated h2c reads after a would-block result during bulk writes. Check input again
  when output stalls, flow-control credit runs low or the burst limit is reached
  ([#88](https://github.com/TabNahida/PACE/issues/88)).
- Keep QUIC BBRv1 probing through sparse delivery rounds and after a download changes
  direction. A sustained bandwidth plateau still ends startup
  ([#89](https://github.com/TabNahida/PACE/issues/89)).
- Share a bounded HTTP/2 write across ready streams. Borrowed DATA is sent, sealed or copied
  before its producer resumes. OpenSSL can seal large TLS 1.3 records from gathered slices.
- Reuse 32 KiB origin windows for multiplexed HTTP/2 responses and 64 KiB for a lone stream.
  Refresh the stream idle deadline on progress without replacing the timer for each chunk.
- Reduce rounding overhead for coroutine frames and reactor allocator nodes without increasing
  the per-reactor cache budget.

## 1.3.9 — 2026-12-27

- Construct an owning `net::ip_address` from 4 or 16 network-order octets with
  `ip_address::from_bytes()`. Both `std::uint8_t` and `std::byte` spans preserve the original family
  ([#86](https://github.com/TabNahida/PACE/issues/86)).
- On Linux epoll, try one nonblocking read when an HTTP/2 gateway resumes a fixed-length
  response from a plain HTTP/1.1 upstream. This avoids re-registering an already readable
  socket after a short read. A would-block result resumes the usual readiness wait
  ([#87](https://github.com/TabNahida/PACE/issues/87)).

## 1.3.8 — 2026-12-27

- Fit multiplexed HTTP/2 DATA into the remaining TLS write budget, accounting for frame headers,
  queued control bytes and gathered bodies. Only payload consumes flow-control credit
  ([#81](https://github.com/TabNahida/PACE/issues/81)).
- Stream cleartext HTTP/2 responses in borrowed slices of up to 64 KiB. The frame queue owns the
  bytes before the writer resumes, including across partial sends. CONNECT handling is unchanged
  ([#82](https://github.com/TabNahida/PACE/issues/82)).
- Apply the dual-stack UDP interface index to IPv6 and mapped IPv4, including explicit resets
  ([#83](https://github.com/TabNahida/PACE/issues/83)).
- Parse and format IP addresses, prefixes and host/port pairs with the net module alone
  ([#84](https://github.com/TabNahida/PACE/issues/84)).
- Add local Unix byte streams with cancellation, deadlines and OS peer credentials where supported
  ([#85](https://github.com/TabNahida/PACE/issues/85)).

## 1.3.7 — 2026-12-27

**Upgrade note.** Rebuild gateway consumers because `reverse_proxy_options` and the
`request_observer` virtual interface changed. Existing observers can keep implementing `finish`.

- Edit filtered final origin headers with `reverse_proxy_options::http1_response_headers` while retaining
  bounded relay on the direct POSIX HTTP/1.1 proxy path ([#80](https://github.com/TabNahida/PACE/issues/80)).
- Observe downstream write completion or abort with `request_observer::finish_http1`. On this path
  [paced access logs](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md) now include `bytes_sent`, `body_bytes_sent` and `relayed`.
  The byte counts include partial writes accepted by TCP and exclude informational responses.
- Send small fixed-length 200 responses from the connection's header buffer when the complete body
  arrives with the upstream head. Responses eligible for bounded relay still use it.

## 1.3.6 — 2026-12-27

**Upgrade note.** Rebuild gateway consumers because the layout of `reverse_proxy_options` changed.

- Opt into bounded relay on the direct POSIX HTTP/1.1 proxy path with `reverse_proxy_options::relay_threshold`
  or the matching [paced setting](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md). Zero preserves buffered replies. After a relayed 200
  starts, truncation closes the connection and marks the request aborted ([#78](https://github.com/TabNahida/PACE/issues/78)).
- Account for DATA headers when growing the HTTP/1 origin read window for HTTP/2 over TLS. This avoids
  a separate small write on full batches while preserving flow control, record limits and the ordinary
  HTTP/1 and h2c read windows ([#79](https://github.com/TabNahida/PACE/issues/79)).

## 1.3.5 — 2026-12-27

**Upgrade note.** Rebuild gateway consumers because the layout of `reverse_proxy_options` changed.

- Read large fixed-length HTTP/1 responses directly into their destination, including through wrapped proxies.
  Reserve storage for bodies up to 1 MiB only after receiving a substantial prefix ([#75](https://github.com/TabNahida/PACE/issues/75)).
- Batch streamed HTTP/2 responses over TLS in borrowed slices of up to 64 KiB. Keep DATA frame limits,
  stream scheduling and flow control in the HTTP/2 engine ([#76](https://github.com/TabNahida/PACE/issues/76)).
- Set a fixed upstream `Host` or `:authority` with `reverse_proxy_options::upstream_authority` or the
  [paced proxy setting](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md). The upstream URL still determines the connection address
  and TLS peer name ([#77](https://github.com/TabNahida/PACE/issues/77)).

## 1.3.4 — 2026-12-26

**Upgrade note.** Rebuild HTTP and gateway consumers because the layouts of `router`, `request`,
`upstream_route` and `request_outcome` changed. If an observer unpacks `request_outcome` with a
four-element structured binding, switch to named fields such as `outcome.status` and `outcome.cache_hit`.

- Enable [dynamic updates](docs/reference/http/router.md#router_options) with `http::router routes({.dynamic = true})`.
  Static routers remain the default. Change individual registrations, apply a batch or publish a complete table.
  Each HTTP/1 request and each HTTP/2 or HTTP/3 stream keeps the table it selected, including on existing connections.
- Reuse a worker-local snapshot reference for sequential buffered requests on dynamic routers.
  Overlapping requests keep independent references across updates.
- Remove individual methods, patterns, mounts and virtual hosts from a router. Mount either type of table
  on `http::app`, an HTTP site or `http1::app` with `mount_routes`.
- Enable [response caching for application-routed proxies](docs/reference/gateway/README.md#application-routing-and-connection-reuse)
  with an explicit `upstream_route::cache_scope` ([#74](https://github.com/TabNahida/PACE/issues/74)).
  Authorize every request before cache lookup. Keep connection reuse independent and stream misses with bounded fills.
- Distinguish a cache miss from a bypass in `request_outcome` with the new `cache_miss` flag.

## 1.3.3 — 2026-12-25

**Upgrade note.** Rebuild HTTP consumers because the layouts of `request` and `router` changed.

- Match named path segments with `/users/:id` and `/users/{id}` in the HTTP router, app and sites.
  Capture the rest of a path with `/files/*` and read it with `request::path_param("*")`.
  Read raw captures through `request::path_param` and `request::path_capture`.
- Enable explicit [RE2 routes](docs/reference/http/router.md#reserved-characters) with
  `--http_regex=y`. Literal, named and wildcard routes run before RE2 and need no extra dependency.
  Use `/users/{id:[0-9]{2,4}}` to constrain a named segment or
  `get_regex(prefix, pattern, suffix, fn)` to run RE2 only on the middle of a path.
- Prefer read-only request references for generic reference handlers and overloaded handlers.
  By-value and explicit rvalue handlers can still move the request body.
- Avoid shared reference-count updates when multiple workers dispatch the same pattern
  to read-only buffered handlers. Saved requests retain their captures.
- Keep construction of 404 and 405 responses out of the successful dispatch path.

## 1.3.2 — 2026-12-24

- Expose `http::parse_listen_endpoint` and `http::app::observe` so applications such as
  [paced](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md) can parse numeric listener addresses and track requests,
  upstream pools and connection counts through public headers.
- Balance newly accepted TCP connections across gateway workers sharing a listener.
  Avoid redundant epoll reads after draining a connection.
- Reduce allocations on HTTP/2 and HTTP/3 streams and avoid starting an HTTP/1 upload
  for a completed request with no body or trailers.
- Reuse buffered HTTP/1 response storage and grow the read window for fixed-length uploads.
  Complete ready TCP writes inline and yield between large transfers so other requests
  on the same worker can make progress.
- Reduce copying on pooled HTTP/1 upstream connections by adapting the first read
  to the previous response's header and body sizes.
- Reduce interference from access logging by reusing two bounded buffers and waking
  the writer less often under load. Keep the 10 ms coalescing window and drain on shutdown.
- Check [minimal and full standalone paced builds](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md#using-pace-from-a-separate-build)
  against the installed PACE package in CI.

## 1.3.1 — 2026-12-20

- Filter remote ICE endpoints before checks, responses and nomination, including trickle and TURN (#71).
- Isolate multiplexed reverse proxy streaming to avoid MSVC 14.52 x64 C4737 in optimized builds (#72).
- Refresh STUN mappings from an application's single UDP reader with
  [`binding_transaction`](docs/reference/p2p/README.md#sharing-a-udp-reader-with-stun) (#73).
- Keep HTTP clients and their callers in sync when WebRTC or proxy support enables DNS implicitly.

## 1.3.0 — 2026-12-19

- Build the optional [paced server](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md) with `--paced=y`. Check TOML before
  listening, serve sites and small files, forward requests to pooled upstreams and inspect
  Prometheus metrics and bounded JSON access logs. TLS, HTTP/2 and HTTP/3 follow the build flags.
  Set `max_requests_per_connection` for all three HTTP versions. Check `paced --features`
  or [package a local build](https://github.com/TabNahida/PACE/blob/v1.4.1/apps/paced/README.md#package-a-local-build) with its examples and notices.
- Speed up HTTP Host recognition and exact-site dispatch. Preserve malformed numeric host errors
  and IPv6 authority handling. The [Host benchmark](benchmarks/results/paced-linux-2026-12-19/README.md)
  measures local parsing and routing.
- Read split, fixed-length HTTP/1 responses into the destination body in bounded windows.
  See the [Linux comparisons](benchmarks/results/paced-1.3.0-linux/README.md) for measurements
  against the previous read path, nginx and a Pingora proxy.
- Enable `TCP_NODELAY` on HTTP/2 server sockets for both cleartext TCP and TLS. This allows a
  response to follow a small frame on another stream without waiting for a delayed acknowledgement.
- Enable [standalone P2P](docs/reference/p2p/README.md) with `--p2p=y`. Use direct TCP or UDP ICE,
  incremental candidates, consent checks, TURN/UDP and live ICE restart. Application data on
  these transports is plaintext unless the caller adds encryption.
- Enable experimental [WebRTC DataChannels](docs/reference/webrtc/README.md) with `--webrtc=y`.
  Exchange authenticated SDP, resolve mDNS candidates and run mutual DTLS 1.2, SCTP and DCEP.
  Channels support ordered and unordered messages, optional retry or lifetime limits and stream reuse.
  The [browser interoperability report](tests/results/webrtc-1.3.0/README.md) includes ICE restarts
  with a working direct path, two isolated NATs, packet loss and TURN permission renewal.
- For deterministic ML-DSA-65 signatures, optionally build `--mldsa_backend=botan` alongside the
  selected crypto provider. Query `supports_mldsa65_signing` for availability.
- [Rebuild all consumers](docs/migration/1.2-to-1.3.md) against matching headers and libraries.
  Both `http::request` and `relay_options` have new fields.
- Accept application fields on HTTP/1.1 and HTTP/2 CONNECT and expose refusal status via
  `proxy::connect_refused::status()` (#67). Existing `reply::denied` checks still work.
- Bind a SOCKS5 UDP association to a named relay on a custom path with explicit sender
  verification and no local lookup (#68).
- Configure copy buffers per relay direction (#69). The default stays at 16 KiB.
  See the [Linux measurements](benchmarks/results/relay-buffers-linux/README.md).
- Opt into server-side SOCKS4/4a CONNECT with separate parsing and reply helpers (#70).
  USERID is unverified and SOCKS5 listeners keep their existing behavior.

## 1.2.3 — 2026-12-18

- Allow applications to authorize every reverse proxy request before pool selection and supply the
  upstream stream or QUIC connection (#66). Set `reverse_proxy_options::route` to separate reuse by
  application scope, meter traffic through WebSocket upgrades and gRPC streams, lower body limits
  and edit response headers. Rejections and failed factories never trigger a direct dial.
- Existing proxies keep their default behavior. Rebuild consumers because the layout of
  `gateway::reverse_proxy_options` changed. See the [gateway tutorial](docs/tutorial/14-gateway.md).

## 1.2.2 — 2026-12-18

- Fix sustained QUIC downloads on short-RTT connections. Idle pacing credit now uses the same time
  resolution as a packet charge. See the [macOS measurements](docs/performance/protocols.md) for
  throughput, CPU time and the increase in loaded RTT (#61).
- Use `http1::basic_connection::request_upgrade` on a connected stream, including TLS over
  `any_stream`. A validated 101 returns an owned tunnel with any read-ahead. Ordinary refusals
  follow HTTP framing and reuse rules (#63).
- Allow HTTP/2 bandwidth probes during outbound DATA progress. Idle and queued-control limits remain.
  Set `max_active_pings_per_window` equal to `max_pings_per_window` for the old strict cap.
  Rebuild consumers with the updated `http2::limits` layout (#64).
- Preserve gRPC Trailers-Only responses through the HTTP/2 reverse proxy (#65).
- Fix MSVC x64 C4737 when compiling the HTTP/1 streaming reverse proxy.

## 1.2.1 — 2026-12-18

- **Check wildcard listeners before upgrading.** `http::app::listen` and `listen_tls` now accept both IPv4 and
  IPv6 on `0.0.0.0` or `::` where available, including HTTP/3. New clients may be able to reach your service.
  For separate same-port listeners set `.family = pace::http::listen_family::ipv4` and `::ipv6`.
  `on_listening` reports each bound address. Concrete addresses and low-level sockets keep their behavior (#60).
- Stream HTTP/1 uploads and responses with `http::request_stream` over TCP, TLS, proxy and application streams.
  The mounted reverse proxy streams uploads to HTTP/1 origins and forwards event streams requested with
  `Accept: text/event-stream`. Incomplete exchanges retire the connection (#62).
- Measure native QUIC loopback downloads with `pace_quic_transport download`. The Darwin comparison
  did not show a consistent gain from changing the per-packet send path (#61).

## 1.2.0 — 2026-12-12

- Select `--resource_profile=throughput|balanced|low-memory|low-cpu` or override the build default with
  `io_context(backend, profile)` or `runtime(workers, backend, profile)`. Throughput remains the default.
  Balanced keeps the throughput frame cache and bounds storage held by connections and ports. Low memory
  also releases large idle HTTP/2 and WebSocket buffers and limits each reactor's frame cache to 32 KiB.
- The development-only `low-power` / `resource_profile::low_power` setting is now `low-cpu` /
  `resource_profile::low_cpu`. It reduces unnecessary wakeups and HTTP/1 timer work and batches DNS TCP
  reads and writes. Low CPU and low memory reuse default UDP receive windows when possible. All profiles
  keep the same timeout and datagram limits.
- Compare CPU time per operation, throughput, p99 latency and resident memory with the
  [performance matrix](docs/performance/resource-profiles.md). [Chapter 18](docs/tutorial/18-resource-profiles.md)
  covers package defaults and per-context overrides. The tutorial site also offers tagged versions for 1.1, 1.0 and 0.6.

## 1.1.2 — 2026-12-12

PACE 1.1.2 publishes the [QUIC Interop Runner results](tests/interop/quic/results/2026-12-12-ci.md)
for five peers and adds a per-role matrix to GitHub Actions summaries. Package CI now builds and runs
C++20 and C++23 applications against the same default C++20 package. The build guide explains when
to set the optional `cxxstandard` override. The library implementation and public API are unchanged
from 1.1.1.

## 1.1.1 — 2026-12-12

PACE 1.1.1 adds an opt-in workaround for peers that accept QUIC DATAGRAMs but omit the transport parameter (#59).
For a known compatible peer, set `quic::transport_options::assume_peer_max_datagram_frame_size` before creating
the connection or listener. For example, 1200 is a frame limit including framing. Check `max_datagram_size()`
for the payload that fits the current path. An advertised value, even zero, takes precedence. The default remains
off. Receive limits, HTTP Datagram negotiation and 0-RTT behavior are unchanged.

## 1.1.0 — 2026-12-12

PACE 1.1.0 adds WebTransport over HTTP/3, CONNECT-IP, an HTTP/1 forward proxy, multi-worker QUIC listeners
and HTTP/3 connection handoff. HTTP, DNS and proxy clients can use application-supplied transports. TLS 1.3
supports post-handshake client authentication, and the crypto module adds ML-DSA-65 and an OpenSSL 4 option.
When upgrading from 1.0, review the three entries marked **Behaviour change** in the candidate notes below
for HTTP/3 worker selection, TLS ticket lifetimes and QUIC retransmission limits.

The library implementation is unchanged since 1.1.0-rc.1. The custom DNS transport tests now retry TCP and
UDP port collisions, and the HTTP/2 interop job downloads nginx before timing its startup.

## 1.1.0-rc.1 — 2026-12-12

This first release candidate for 1.1 adds WebTransport over HTTP/3, CONNECT-IP, an HTTP/1 forward proxy and
multi-worker QUIC listeners. Applications can supply their own streams and datagram transports to HTTP, DNS and
proxy clients, or take over a QUIC connection after an HTTP/3 exchange. TLS 1.3 gains post-handshake client
authentication, and the crypto module adds ML-DSA-65 and an OpenSSL 4 build option. When upgrading from 1.0,
review the three changes marked **Behaviour change** below for HTTP/3 worker selection, TLS ticket lifetimes
and QUIC retransmission limits.

- QUIC clients can move to another route without path validation, as Hysteria 2 port hopping does against quic-go
  servers running with `DisablePathManager`, which never answer PATH_CHALLENGE (#58).
  `connection_base::switch_route(local, remote, linger)` sends from `local` (port 0: a new socket) to `remote` at once,
  with a fresh connection ID when the server has issued a spare one, and keeps RTT and congestion state unless the local
  address changes. The local address may change freely, but only the server's port: RFC 9000 has no server migration, so
  a `remote` with another address than the current server's, its IPv4-mapped IPv6 form included, throws
  `std::invalid_argument`. The route left behind, its socket and server address, lingers for `linger`: it takes that
  address's answers still in flight and answers its PATH_CHALLENGE with the connection ID that route used, refuses other
  addresses, and then closes, retiring that connection ID. It closes early when the server's connection IDs run short
  for the next switch (keep `linger` at most about twice the hop interval), and at once when the connection closes.
  `switch_ports(ports, interval, linger)` hops that way, from a new socket at every hop. Both are client only, wait for
  handshake confirmation, and refuse injected ports and servers that disabled active migration with
  `operation_not_supported`. A new server port is outside RFC 9000 too and needs a server that follows the client's
  address change (a DNAT'ed port range, or a PACE listener with `add_port`, which validates the client's new address
  itself). `migrate()` and `hop_ports()` still validate first.
- A TLS 1.3 `tls::stream` leaves TLS one direction at a time, as XTLS Vision does (#56). `leave_read()` stops reading
  TLS at the record boundary that `read_record()` reached and returns the transport bytes read but not processed;
  `read_raw(buffer)` then reads the transport. `leave_write()` stops encrypting; `write_raw(data)` then writes to the
  transport. Each requires no other operation in its own direction, writes nothing, and leaves the other direction
  in TLS, KeyUpdate included, until it switches too. After `leave_write()` the stream sends no TLS record:
  `shutdown_write()` sends the transport's FIN, `close_gracefully()` and `close()` no `close_notify`, a requested
  KeyUpdate goes unanswered and a CertificateRequest fails the read. `close_gracefully()` waits for no
  `close_notify` after either switch and, after the raw FIN, discards input until EOF so that queued bytes still
  reach the peer; `detach()` still works. TLS 1.2 throws
  `std::system_error(operation_not_supported)`. The record state (suite, secrets, sequence numbers) is not exported.
- ML-DSA-65 (FIPS 204) signatures in `pace::crypto` (`<pace/crypto/mldsa.hpp>`, #57), for REALITY's optional
  post-quantum server proof. `mldsa65_public(seed)` returns the 1952-byte public key of a 32-byte key generation
  seed, `mldsa65_sign(seed, message, context = {}, mode = mldsa_signing::hedged)` a 3309-byte pure-mode signature,
  and `mldsa65_verify(public_key, message, signature, context = {})` checks one. Signing is hedged (fresh randomness,
  as FIPS 204 recommends) by default; `mldsa_signing::deterministic` uses zero randomness, byte for byte Go's
  `crypto/mldsa` `SignDeterministic`, on OpenSSL 3.5 and 4 and throws `std::system_error(operation_not_supported)`
  with AWS-LC, whose public interface signs only hedged. Contexts are at most 255 bytes: a longer one throws
  `std::length_error` when signing and fails verification. All three providers use only their public interfaces.
  Tests cover NIST ACVP key generation and signature vectors, Wycheproof's seed-based signing and verification
  vectors and a Go cross-check (deterministic signatures byte for byte on OpenSSL, hedged round trips on AWS-LC),
  and that two hedged signatures of one message differ.
- A TLS 1.3 server can be built as a REALITY-style server (#55). `tls::config::finalize_server_hello` runs on a TCP
  server before each ServerHello (not a HelloRetryRequest) is sent, with a `tls::server_hello_builder`:
  `use_template(server_hello)` sends another server's ServerHello byte for byte with this server's key share written
  into it, after checking that it selects TLS 1.3, a cipher suite and group this server can run with the ClientHello,
  the client's session ID and only extensions PACE honours; `force_signature_scheme(scheme)` signs CertificateVerify
  with a scheme the client did not offer; `set_flight_layout({flight_record...})` puts the encrypted first flight in
  records padded to given wire sizes, sized from `flight()` and `max_record_size()`; `add_padding_records(after_finished,
  after_client_finished)` adds empty padded application_data records. These break RFC 8446 on purpose and are
  opt-in: without the hook the server sends what it did before. QUIC servers refuse the hook. On the client,
  `config::unoffered_signature_schemes` accepts such a CertificateVerify scheme, and `config::verify_validity_period =
  false` lets a pin or `verify_peer` accept a certificate outside its validity period (such as a REALITY
  certificate dated 0001-01-01) while still checking everything else; CA verification always checks validity.
- `pace::async_mutex` and `pace::async_event` (`<pace/runtime/sync.hpp>`) synchronize coroutines on one
  `io_context`, which libraries did before with `scheduler_access::schedule` and the promise's token, neither part of
  the API. `async_mutex` is a FIFO mutex that a task holds across suspensions: `co_await lock()`, `co_await
  scoped_lock()` for a move-only `async_mutex::guard`, `try_lock()`, and `unlock()`, which hands the mutex to the
  oldest waiter and queues its resumption on the context, never inline, so no later `lock()` or `try_lock()`
  overtakes it. `async_event` is an auto-reset event for one waiter: `set()` wakes the pending `wait()` the same way
  or is remembered for the next one, and a second concurrent `wait()` throws `std::logic_error`. Waiters live in the
  awaiting frames. One cancelled while it waits throws its token's error and leaves the queue; one cancelled after
  the handoff passes the mutex, or the signal, on; the context's stop and the destruction of the mutex or event
  resume waiters with `operation_canceled`. The SOCKS5 server's UDP association orders its sends with an
  `async_mutex`.
- HTTP/3 serves an "authenticate, then switch" protocol such as Hysteria 2 behind an ordinary web site.
  `http3::serve_until_handoff(transport, handler, options)` serves a connection like `serve_connection()` (concurrent
  requests, streaming handlers, tunnels, timeouts) until a buffered handler returns a 2xx response with the new
  `http::response::handoff` set, and returns the connection once that response has been acknowledged; unmarked 2xx
  responses are ordinary, and a connection that ends without a switch, or whose switching response the peer resets,
  returns `std::nullopt`. At the switch requests still in progress are cancelled and reset with `H3_REQUEST_CANCELLED`,
  and later client streams stay in QUIC's queue for the application. No GOAWAY is sent: the request limit's GOAWAY waits
  until no buffered request that may still switch is in progress, and is sent only if none did; until then further
  requests are refused with `H3_REQUEST_REJECTED`. `exchange_for_handoff`, `serve_for_handoff`, `serve_until_handoff`
  and `serve_connection` gain overloads that borrow a `quic::basic_connection<Policies>&`, so the caller keeps the typed
  connection: it feeds an `io::injected` connection with `inject()` during the exchange and reaches `congestion()`
  afterwards; the `handed_off_connection` then refers to it. Destroying a `handed_off_connection` no longer resets
  HTTP/3's control and QPACK streams, which made the peer close the connection. Fixed: QUIC DATAGRAMs that arrived while
  a handoff completed (the peer's first ones after the switch) were read as HTTP Datagrams and lost; the handoff calls
  now leave DATAGRAMs in the connection's queue and omit `SETTINGS_H3_DATAGRAM` so the peer's HTTP/3 layer also
  leaves them to the application (#54). Before a switch, datagram tunnels on `serve_until_handoff` use capsules.
  On ordinary connections HTTP/3 reads DATAGRAMs as HTTP Datagrams only once both ends have
  sent `SETTINGS_H3_DATAGRAM` (they wait for the peer's SETTINGS and are dropped when those do not offer HTTP
  Datagrams). A `serve_for_handoff` whose response stream the peer reset or stopped before acknowledging it no longer
  hands the connection off.
- QUIC: `transport_options::keep_alive` sends a PING when nothing has arrived from the peer for that long (at least
  every half of the idle timeout), keeping idle connections and the NAT binding of their active path open; the idle
  timeout still closes a connection whose peer has gone. `listener_base::add_port(local)` binds further UDP sockets
  that feed the same listener, new handshakes included, so a server listens on a port range that clients hop across; a
  connection answers from the port its client's packets arrive on. (The preferred address of `set_preferred_address`
  still takes only packets for connection IDs the server issued.) `connection_base::connect()` accepts an empty name
  when `tls::config::allow_empty_peer_name` lets a pin or `verify_peer` authenticate the server alone, or under
  `insecure_skip_verify`, as TLS does.
- `crypto::digest(hash, message, output)` writes a digest into caller storage, and `hash_context::finish(output)` and
  `reset()` reuse one context for message after message, so a per-packet hash allocates neither a result nor a state.
- The SOCKS5 server comes apart for inbounds that route sessions themselves. `proxy::accept_request(tcp::stream,
  pre_read, auth, options)` (and an `any_stream` overload) negotiates and authenticates, reads the command within the
  handshake bounds and returns a `proxy::server_request`: the control stream, the command, the target exactly as sent,
  the authenticated user and the client's address (the trusted PROXY header's client included); nothing is connected.
  Malformed requests, unknown commands and address types and timeouts are answered with their reply codes and thrown;
  `pre_read` replays the bytes a shared port peeked. `proxy::send_reply(control, status, bound)` answers when the
  application chooses, with `to_reply()` mapping an outbound's error. `proxy::server_udp_association::open(request,
  udp_relay_options)` binds the relay, replies, and hands out the client's datagrams with their destinations and
  sources (sender-filtered, reassembled or fragment-dropping, GSS-unprotected) and `send_to(bytes, peer)` back to
  the client; it ends with its control connection and is a `datagram_transport<server_udp_association, proxy::address>`.
  The client's endpoint is the declared one when that is an IP literal with a port, and otherwise the one the
  application `accept_client()`s, so a neighbour behind the same address cannot take an association over. `proxy::serve()`
  is now built on these pieces, with unchanged behaviour except that `report` is now also called when the failure
  reply to a request cannot be written.
- The SOCKS5 and HTTP CONNECT clients run over a transport the application holds, as an outbound that reaches its
  proxy through another one does: `proxy::open(any_stream, cmd, target, auth, options)` runs the same SOCKS5 handshake
  as `open(proxy, ...)` (methods, limits, timeouts, reply codes) over any stream, and `proxy::http_connect(any_stream,
  target, login, options)` the chain's HTTP CONNECT exchange (HTTP/2 when the stream's ALPN selected `h2`), returning
  a `proxy::stream` that replays the bytes read past the response head; chains now use the same code. `proxy::stream`
  gains a constructor from `any_stream`. `udp_association::attach(connection, any_datagram_transport<address>)` sends
  an association's packets through a caller's datagram path, with the same fragmentation, reassembly, sender
  filtering and end on control close; it resolves nothing, so a relay named by a host name must be resolved by the
  caller (except over a `udp_path`); `proxy::udp_path` is such a
  path over a `udp::socket` (an egress-bound socket, for example) that resolves host names and reports their replies
  under the name. `udp_association::receive_from(std::span<std::byte>)` and `context()` make an association a
  `datagram_transport<udp_association, proxy::address>`, so associations nest.
- `http::request` reports the form its target arrived in: `form` (`http::target_form`: `origin`, `absolute`,
  `authority`, `asterisk`), and for an absolute-form HTTP/1 target the scheme and the authority as received in
  `target_scheme` and `target_authority`. The HTTP/1 server still turns `GET http://host/path` into `/path` plus
  `Host`, so a forward proxy can now tell it from an origin-form request with the same `Host`;
  `http1::request_head::form` gives admission the same answer. HTTP/2 and HTTP/3 report `authority` for CONNECT
  without `:protocol`, `asterisk` for `*` and `origin` otherwise. An HTTP/1 `OPTIONS` whose absolute URI has neither
  path nor query now gets the target `*` instead of `/` (RFC 9112 section 3.2.4), and the asterisk form with a method
  other than `OPTIONS` gets 400, as on HTTP/2 and HTTP/3.
- `body_writer::accept_tunnel(head, tunnel_ownership)` and `takeover(tunnel_ownership)`: with
  `http::tunnel_ownership::owned`, an HTTP/1 tunnel owns the TCP or TLS transport and the bytes the server had
  buffered, and outlives the handler. The server's connection task then ends without closing it, and the
  connection no longer counts toward `max_connections` or takes part in a graceful or forced stop. HTTP/2 and
  HTTP/3 refuse an owned tunnel with `std::logic_error`. The existing calls keep borrowing the connection until the
  handler returns.
- `pace::base64::encode` and `decode` (RFC 4648, standard and URL alphabets, padding optional on input, strict
  otherwise), and `http::parse_basic_authorization`, `http::basic_authorization` and `http::basic_credentials`, whose
  `matches` compares against an account in constant time, for Basic credentials in `Authorization` and
  `Proxy-Authorization`. WebSocket keys, DoH GET queries and the proxy
  client's Basic proxy authorization use the same encoder; what they send is unchanged.
- `http1::serve_proxy` (`<pace/http1/forward_proxy.hpp>`), a ready-made HTTP forward-proxy server that connects
  nothing itself: it reads each request with the HTTP/1 server's limits and timeouts, checks Basic
  `Proxy-Authorization` with `proxy_server_options::verify` (a plain function or a coroutine; 407 with
  `Proxy-Authenticate` otherwise), and hands the first CONNECT or absolute-form request to the application as an
  `http1::proxy_request`: the target as sent (`proxy_target`, port defaulted from the scheme), the user, the owned
  client connection, the request head, and for a forwarded request `forwarded_head`, the head in origin form with
  Host first, the hop-by-hop fields removed and `Connection: close` (or `Connection: Upgrade`), with the body
  following unchanged. CONNECT's 200 is sent before the handler runs, or by the handler through
  `proxy_request::answer` (`defer_connect_answer`), which also lets it report 502 or 504 or send a block page.
  `into_stream()` gives the session as one `any_stream`; for a forwarded request it carries exactly the forwarded
  head and one framed body to the origin and discards what the client sends after it, passes 1xx answers, and marks
  the origin's final head `Connection: close` without its hop-by-hop fields, rebuilding every head from its checked
  parts and passing exactly one framed body, so a pipelining or keep-alive client never sends a later request (or
  its credentials) to that origin nor takes its later replies for another host's; an upgrade opens both ways only
  after the origin's 101. The session's connection is private (`answered()`, `is_open()`, `context()`), and its
  framing is taken from the request when the connection is taken over. Origin-form and `https://` requests get
  400 unless `forward_origin_form` or `forward_https` is set. A `pre_read` overload serves a mixed SOCKS and HTTP
  port, and a `tls::stream` overload a proxy reached over https://. The HTTP/1 server now sends the reason phrase
  "Proxy Authentication Required" with 407, and a connection it closes after refusing a request with an unread
  body no longer fails `serve_connection` with `operation_canceled` when the client keeps it open past the 100 ms
  grace period.
- `pace::any_stream` (`<pace/net/any_stream.hpp>`) holds any `byte_stream` as one owning, move-only type and is a
  `byte_stream` itself, so an API can take a stream from another layer (a proxy tunnel, a TLS stream, an application
  stream) without becoming a template. Each operation forwards the wrapped stream's task through one virtual call,
  with no frame or allocation of its own; `close_gracefully`, `is_open`, `supports_concurrent_io`,
  `selected_protocol` and Linux splice in `pace::relay` are forwarded when the wrapped type has them (one declared
  with another signature is a compile-time error), a `tls::stream` over it keeps the interruptible reads of a wrapped
  TCP or proxy stream, and `target<T>()` reaches the wrapped stream. It takes rvalues only, so a copyable stream is
  never copied by accident. Its fallback `close_gracefully` never resets a QUIC or WebTransport stream, which would
  discard the FIN and data it queued. An `http::tunnel` over a `proxy::stream` or `any_stream` now splices too. Its datagram counterpart, `pace::any_datagram_transport<Peer>`
  (`<pace/net/datagram_transport.hpp>`), holds any model of the new `datagram_transport<T, Peer>` concept
  (`send_to(bytes, peer)`, `receive_from(buffer)` reporting a `received_datagram<Peer>`, `close()`, `context()`),
  with `Peer` naming the far end: `udp::endpoint`, which `udp::socket` already models, or a protocol's own address
  type.
- `http1::basic_connection<any_stream>` is instantiated, so the persistent HTTP/1 client runs over any byte stream
  the application holds: plain `http` over the stream itself, and `https` over a client `tls::stream` built on it
  (the generic `tls::stream` constructor) and then wrapped. The ALPN check of `tls::stream` applies through the
  wrapper, and the caller's cancellation or an early final response closes the stream, so an exchange ends even
  over a stream that ignores task cancellation. On every transport, a stream that reports `supports_concurrent_io()`
  false now gets the whole request body before the response is read: `basic_connection<tls::stream>` over such a
  transport used to fail a request with a body with `operation_not_supported`. The `static_assert` for other
  transports now points to `any_stream`.
- DNS queries can leave through the application's own outbound (a proxy protocol client, a tunnel, a socket bound to
  an interface): `dns::custom_transport` holds `open_datagram`, returning an `any_datagram_transport<udp::endpoint>`
  to a server, and `open_stream`, returning an `any_stream`. `dns::custom_dns_transport(via)` is a
  `resolver_options::upstream` for plaintext DNS through it (UDP, retried over its stream when truncated, or TCP
  only), and the new `via` member of `dot_options`, `doh_options` and `doq_options` runs DNS over TLS, DNS over HTTPS
  (HTTP/2) and DNS over QUIC over the application's streams and datagram paths, opportunistic plaintext fallback
  included. A stream or path that ignores task cancellation is closed when its query is cancelled or expires.
  Port 53 is now accepted in `resolver_options::servers` with a plaintext upstream (`custom_dns_transport`,
  `proxy::udp_dns_transport`), which used to throw `std::invalid_argument`.
- `dns::resolver::exchange(message)` forwards a complete DNS query of any type, with its flags and EDNS options,
  through the configured upstream, transport, tries and fallback, and returns the reply bytes as they arrived with
  the query's ID, for a DNS hijack that relays client queries. NOERROR and NXDOMAIN return at once; other RCODEs try
  the remaining servers and the last such reply is returned. Only the reply's structure is checked, so record data
  that `query()` rejects is passed on; zone transfers (AXFR, IXFR) are refused. It is not cached.
- `dns::resolution::ttl`: the smallest TTL of the addresses and the CNAMEs leading to them, or the remaining
  lifetime on a cache hit, so a caller with its own cache no longer needs `query()` per family.
- The `crypto` option gains `openssl4`, which builds PACE TLS against OpenSSL 4.0.3 from xmake-repo's `openssl4`
  recipe, for applications that already link OpenSSL 4. `openssl` stays on OpenSSL 3.5.7, the long-term support
  release. It is refused on Windows ARM64, where that recipe lacks the stack-probe correction. With OpenSSL 4 the
  validity check behind pins and `verify_peer` uses `X509_check_certificate_times` instead of the deprecated
  `X509_cmp_current_time`, and a peer name that OpenSSL 4 refuses in the verification parameters, such as a
  one-character label, is verified against the leaf after the chain.
- A peer name containing `*` is now rejected as a verification name with every provider, like one with a leading dot.
  OpenSSL 3 used to match it literally against the same pattern in a certificate.
- `websocket::accept_handler` also serves the RFC 6455 HTTP/1.1 Upgrade: registered on a `GET` route of
  `http::app`, `http1::app` or a `router`, it validates `Sec-WebSocket-Key`, the version and the `Upgrade` and
  `Connection` tokens, answers 101 with `Sec-WebSocket-Accept` and runs the same `tunneled_handler` on the
  upgraded connection, with the same `authorize`, subprotocol selection and limits as extended CONNECT. Register
  one handler on `CONNECT` and `GET` to serve `ws://`, `wss://`, HTTP/2 and HTTP/3 clients from one route. An
  invalid handshake gets 400, a WebSocket version other than 13 gets 426. Routes that are not WebSocket routes keep
  the 1.0 rule: an Upgrade request gets their ordinary answer with `Connection: close`.
- `websocket::tunneled_stream`, `tunnel_transport`, `tunneled_handler` and `accept_handler` no longer need HTTP/2 or
  HTTP/3: every build with the `websocket` module has them, so HTTP/1-only builds can serve `ws://` routes. The
  `websocket` module now links the shared `http` module.
- `gateway::reverse_proxy_options` gains `preserve_host`, which sends the client's `Host` or `:authority` upstream,
  and `forwarded` (`gateway::forwarded_headers`: `none`, `forwarded`, `x_forwarded`, `both`), which adds RFC 7239
  `Forwarded` and `X-Forwarded-For`, `-Proto` and `-Host` describing the client, for HTTP/1.1, HTTP/2 and HTTP/3
  on either side and with PROXY-protocol client addresses. Inbound fields of those kinds are replaced, unless the
  peer is in the new `trusted_proxies` networks, whose fields the proxy extends with its own hop. The defaults keep
  the 1.0 behaviour. With `preserve_host`, the client's host is normalized (case, trailing dot, default port) and
  HTTP/2 and HTTP/3 upstream sessions are kept per authority, for at most `max(1, max_idle_connections)`
  authorities per upstream and worker. Forwarding fields spelled with `_` (`X_Forwarded_For`) are removed like
  their dashed forms, and IPv4-mapped client addresses are written as IPv4.
- A `tunneled_stream`'s reads and writes now follow the session's own cancellation and deadlines, so
  `with_deadline(…, socket.receive())` ends a receive that waits on an idle HTTP/2 or HTTP/3 extended CONNECT stream;
  before, only the end of the request cancelled it.
- An HTTP/1.1 response that carries an `Upgrade` field without switching protocols names `upgrade` in its
  `Connection` field (RFC 9110 section 7.8).
- QUIC's protocol core no longer performs I/O: the engine drives it with datagrams, timers and application commands,
  and tests run two cores against each other over a simulated network with a virtual clock, loss, reordering and
  duplication. QUIC frames have one type each. The API and the behaviour on the wire are unchanged.
- TLS 1.3 post-handshake client authentication (RFC 8446 §4.6.2). `tls::config::post_handshake_auth` makes a
  client offer it and answer a later CertificateRequest, and lets a server ask after the handshake:
  `stream::request_client_certificate()` sends the request and returns whether a certificate verified under the
  configured policy; `session::request_client_certificate()` and `client_certificate_pending()` do the same for
  the sans-I/O session, and `post_handshake_auth_available()` reports whether the client offered it. Over TCP only,
  never on HTTP/2 (RFC 8740) or QUIC (RFC 9001). `tls::extension_type::post_handshake_auth` places the extension in
  a ClientHello template. A template that lists code point 49 without the flag still sends it as given, and the
  client now answers a server's request with an empty Certificate instead of failing.
- The native TLS interop job runs the negative BoGo families (downgrade and version negotiation, unexpected and
  malformed messages, client authentication, signatures, key shares, renegotiation refusal, OCSP, ECH decoding and
  outer extensions, PSK binders, resumption and 0-RTT) and more tlsfuzzer scripts, including TLS 1.3
  post-handshake authentication. `tests/interop/bogo_config.json` lists the cases PACE answers differently by
  design, with reasons.
- TLS answers malformed peers with the alerts the RFCs name. A key share that is not a valid point is
  `illegal_parameter` (it was `internal_error`). A key change that does not end its record, a second
  HelloRetryRequest and a handshake message under the wrong keys are `unexpected_message`, and plaintext
  application data during the handshake too. A HelloRetryRequest that changes nothing, `pre_shared_key` that is
  not last, PSK identity and binder counts that differ, a TLS 1.3 ClientHello with a compression method other than
  null, an unoffered ALPN selection and early data accepted under another cipher suite are `illegal_parameter`. A TLS 1.3-only endpoint facing TLS 1.2 or a ClientHello
  `legacy_version` of SSL 3.0 or below gets `protocol_version`; `supported_groups` without `key_share` (or the
  reverse) gets `missing_extension`. An unsolicited `server_name` acknowledgement is `unsupported_extension`, a
  Finished or EndOfEarlyData of the wrong length and an empty PSK binder list are `decode_error`, and a protected
  record whose plaintext can only exceed the limit is `record_overflow` (it was `bad_record_mac`). A repeated
  extension is `decode_error` whatever its first copy says. TLS 1.2 refuses renegotiation with `no_renegotiation`
  instead of `unexpected_message`, and rejects an alert level other than warning or fatal with `illegal_parameter`.
- A TLS server acknowledges the client's server name with an empty `server_name` extension in full handshakes
  (RFC 6066 §3). A second ClientHello after a HelloRetryRequest must keep the first one's PSK when it is a ticket
  of this server for a cipher suite with the retry's hash (RFC 8446 §4.1.2): dropping it is `illegal_parameter`,
  and dropping `pre_shared_key` altogether `missing_extension`.
- An ECH server answers a ClientHelloInner with bad padding, a bad `ech_outer_extensions` list, no inner ECH
  extension or no TLS 1.3 with `illegal_parameter`, and a second ClientHello without ECH after accepting it with
  `missing_extension` (RFC 9849); a client rejects `retry_configs` after acceptance with `unsupported_extension`.
- A TLS 1.3 server skips early data offered without a PSK as rejected early data instead of failing the handshake
  (RFC 8446 §4.2.10), and stops skipping undecryptable records once the second ClientHello after a
  HelloRetryRequest has arrived. A compatibility ChangeCipherSpec is dropped whatever its legacy record version, as
  RFC 8446 §5.1 says to ignore that field. A client whose server accepted early data protects an alert with its early traffic keys
  until EndOfEarlyData, which the server is still reading.
- Socket operations and readiness waits cost less on every backend. The reactor finds a descriptor's record by
  index in a paged table instead of a hash lookup (memory stays proportional to the context's live descriptors,
  and pages are freed when they empty), `io_context::stopped()` and the empty-error, empty-token and
  no-registration cases of a wait no longer call into the library, and a task no longer copies an empty
  cancellation token on every `co_await`. On Linux (epoll, one server thread, Xeon E5-2683 v4) TCP echo over 8
  connections uses 17–28% fewer user cycles per message (about 1,400 instead of 1,700) and serves 2–3% more
  requests per second. WebSocket echo of 64-byte messages uses 11–17% fewer user cycles, and over 8 connections
  serves 3–5% more round trips per second.
- WebSocket messages cost less to receive and send. A message that `send()` has written lends its storage to the
  next `receive()`, so an echo loop no longer allocates; an unfragmented binary frame of at least 4 KiB that is
  whole in the read-ahead (and fills at least half of it) becomes the received message's storage, unmasked as it
  moves, when such a spare can take the read-ahead's place, instead of being copied out; masking uses 16-byte
  vector operations (SSE2, NEON); and frame headers are checked outside the receive coroutine. Over TCP a stream
  reads and writes the socket from its own coroutine frame instead of awaiting `tcp::stream::read_some` and
  `write_all`, which it still uses with io_uring and for the rest of a frame that one send does not take; it checks
  the task's cancellation and deadline before each read and frame as before. A stream keeps at most one spare
  buffer per message type, no larger than its read-ahead's wanted size (68 KiB at most), and drops spares above
  8 KiB when the read-ahead shrinks back to that size. On Linux (epoll, one server thread) echo of 64-byte messages uses 15–20% fewer
  user cycles and 23–25% fewer instructions per message (about 2,250 cycles instead of 2,800 over 8 connections),
  echo of 16 KiB messages a third fewer of each, and round trips per second rise 1–3%.
- Completion backends (io_uring, IOCP) track submitted socket operations in a per-descriptor list instead of a
  hash multimap.
- WebTransport over HTTP/3 (draft-ietf-webtrans-http3-17, compatible with drafts 15 and 16): the new
  `webtransport` module (package config `webtransport`, on by default, built with `http3`) has
  `webtransport::session` and `stream`, `accept_handler` for a `CONNECT` route of an HTTP/3 server that sets the new
  `http3::server_options::webtransport`, and `connect` for clients. Sessions carry bidirectional and unidirectional
  streams and datagrams, negotiate application protocols, check `Origin`, and close with `WT_CLOSE_SESSION` and
  `WT_DRAIN_SESSION`; stream reset codes map to the `WT_APPLICATION_ERROR` range, and resets use RESET_STREAM_AT
  so that the stream header stays reliable. Sessions require the peer's `reset_stream_at` transport parameter.
  A client session whose CONNECT stream the server ends or resets together with the response ends at once, with the
  code and message of a `WT_CLOSE_SESSION` that came first; a server answers a `WT_CLOSE_SESSION` and FIN that came
  with the request with FIN rather than a reset.
  WebTransport over HTTP/2 and WebTransport flow control are not implemented.
- CONNECT-IP (RFC 9484) in the proxy module: `proxy::chain::connect_ip` opens an `ip_tunnel` through an
  `https://` (HTTP/2, HTTP/1.1) or `masque://` (HTTP/3) proxy, and the `proxy::connect_ip` handler serves tunnels
  to an application callback. Tunnels exchange `ADDRESS_ASSIGN`, `ADDRESS_REQUEST` and `ROUTE_ADVERTISEMENT`,
  check every packet against assignments, routes and the request's scope (on the proxy, the client's own routes and
  assignments count only when `approve_client_routes` or `approve_client_addresses` approves them), answer refused packets with ICMP, and
  need a 1280-byte MTU over QUIC. A malformed capsule ends the tunnel: `receive()` and `wait_for_configuration()`
  then throw `http::protocol_error` at every call, also when the connection read the capsule before the call (on an
  HTTP/3 proxy the stream reset cancels the handler: shield its calls to see the cause). `chain::connect_ip` returns a
  tunnel that the proxy ended right after its 2xx response, by a malformed capsule, a reset or the end of the stream,
  on every HTTP version; it throws `std::system_error` for connection, TLS and response failures, `reply::denied` for
  other statuses and `message_size` for a QUIC path that cannot carry 1280-byte packets. `ip_tunnel::close()` also
  releases the stream and the client's connection after the tunnel ended. Request
  IDs go up to 2^62 - 1, the largest variable-length integer: `request_addresses()` and `assign()` refuse a batch with
  a larger one with `std::invalid_argument` and change nothing. Servers deny requests without `authenticate` or
  `authorize`. `proxy::chain` gains `connect_ip_path`.
- HTTP/3 reads a stream that a WebTransport peer opened before acting on a `STOP_SENDING` for it, and HTTP Datagram
  tunnels keep capsules other than DATAGRAM for the protocol that observes them.
- A server tunnel whose two directions both ended in order no longer reports its handler as cancelled when it is
  closed afterwards, as a datagram tunnel is when destroyed, so HTTP/3 no longer resets its stream after the FIN.
- `quic::transport_options` gains flow-control fields: `initial_max_data` and `initial_max_stream_data` set the
  connection and stream receive windows a QUIC endpoint advertises, and also bound its own send buffers;
  `max_data_window` and `max_stream_data_window` bound their growth; `initial_max_streams_bidi` and
  `initial_max_streams_uni` set the initial stream limits. The defaults (4 MiB, 256 KiB, 16 MiB, 1 MiB, 64, 64)
  are the 1.0 values. HTTP/3 takes them through its `quic::transport_options`.
- QUIC implements ACK Frequency (draft-ietf-quic-ack-frequency-14, provisional code points): endpoints advertise
  `min_ack_delay` (`transport_options::min_ack_delay`, 1 ms; empty disables it) and follow a peer's
  ACK_FREQUENCY and IMMEDIATE_ACK frames. With the new `transport_options::request_ack_frequency`, off by default,
  a sender asks for at most one acknowledgement per ten packets and four per congestion window, at least four per
  round trip, and IMMEDIATE_ACK on probe timeouts. qlog records the frames under `urn:pace:qlog:ack-frequency-1`.
- QUIC implements Stream Resets with Partial Delivery (draft-ietf-quic-reliable-stream-reset-11): endpoints
  advertise `reset_stream_at`, the new `stream::reset_at(code, reliable_size)` resets the sending direction while
  still delivering the first `reliable_size` bytes, a peer's RESET_STREAM_AT delivers those bytes before
  `peer_reset()` reports it (also when they are all of the stream's bytes: HTTP/3 then sees a reset, not the end of
  the stream), and `connection_base::reset_stream_at_supported()` tells whether the peer accepts it.
- QUIC fixes left over from 1.0. An ACK-only packet stamps its ACK Delay as the socket takes it, in a two-byte field
  that holds about 131 ms (an ACK that waits longer is built anew), and a 1-RTT ACK sealed before the writer blocked
  is sent anew, so the peer's RTT estimate no longer counts the time an ACK waited in the send queue. A connection's
  first CONNECTION_CLOSE joins a full transmit queue. A PATH_RESPONSE queued on a port the client stopped using
  still leaves, alone, before the port closes. An ACK that names a packet whose asynchronous write is still in
  progress settles it only once the write has left, and closes the connection with `PROTOCOL_VIOLATION` if the
  write fails or would block. After the UDP writer was blocked, pacing, the probe timeout and RTT samples count from
  the moment the waiting datagrams leave. No probe timeout runs while the writer waits; on a multipath connection a
  path whose socket stays unwritable for three probe timeouts fails and its data moves to the others. On Linux with
  io_uring, a full socket send buffer returns to the writer, which checks the congestion window again before it
  retries.
- Resetting a QUIC stream with data queued or in flight no longer walks every queued and in-flight packet: its share
  of the send buffer returns at once, and its frames are dropped when they come up for sending or retransmission.
- `quic::basic_listener_group` (`quic::listener_group`) serves one UDP port from every worker of a `runtime`:
  `group[i]` is worker i's listener. Each worker issues connection IDs that end with its index, and each datagram
  reaches the worker that owns its connection, also after NAT rebinding, migration or on a new multipath path. On
  Linux an eBPF program, loaded with raw `bpf()` calls when the process has CAP_BPF or CAP_SYS_ADMIN, steers
  datagrams to the owning worker's `SO_REUSEPORT` socket; otherwise, and on other systems, the receiving worker
  forwards them in the process, and `routing_diagnostic()` says why. Without `SO_REUSEPORT` (Windows) one socket
  on the first worker receives and sends for all, and stays open until the last worker closes. The workers share
  Retry, NEW_TOKEN and stateless reset keys. `listener_group_options` selects kernel routing and single-socket mode;
  `forwarded_datagrams()` and `dropped_datagrams()` count the traffic between workers.
- **Behaviour change:** `http::app::run` with several workers serves HTTP/3 on every worker through a
  `quic::listener_group`; 1.0 served it on the first worker only. The new `http3_listen_options::workers`
  (`http3_workers::automatic`, `first`, `every`) chooses: `automatic`, the default, spreads wherever each worker can
  bind its own socket (`SO_REUSEPORT`: Linux, macOS, the BSDs) and keeps the first worker where the group would share
  one socket (Windows); `first` keeps the 1.0 behaviour everywhere.
- A TLS session refuses any handshake message but the peer's hello (a ClientHello on a server, a ServerHello on a
  client, and again after a HelloRetryRequest) with `unexpected_message` as soon as its type arrives. A TLS 1.2 or
  TLS 1.3 server then buffers a message above the 128 KiB hello limit, up to 2 MiB, only for a client Certificate it
  asked for, in the handshake or after it; every other message from a client is refused at its header when it claims
  more than 128 KiB (`decode_error`). Before, a client that had not authenticated could make a server buffer up to
  2 MiB, before or after its ClientHello.
- A client whose fingerprint template sends no `encrypted_client_hello` answers that extension in a
  HelloRetryRequest or EncryptedExtensions with `unsupported_extension` (RFC 8446 §4.2). A client that sent real or
  GREASE ECH handles it as before.
- **Behaviour change:** a TLS server bounds ticket chains by the full handshake that started them (RFC 8446
  §4.6.1). A ticket issued on a resumed connection lives only for what remains of the `ticket_keys` lifetime since
  that handshake and advertises the remainder; with less than a second left the server issues none (a TLS 1.2 server
  does not promise one). Before, every resumption issued a ticket with the full lifetime, so a client could resume
  forever.
- QUIC no longer counts the packets of a discarded Initial or Handshake space, or rejected 0-RTT packets, as
  acknowledged when it looks for persistent congestion (RFC 9002 §6.4 and §7.6.2): a run of losses across the end of
  the handshake is found.
- A QUIC server spends a client's NEW_TOKEN only when the handshake it validates starts: a client refused with
  CONNECTION_REFUSED for a full backlog or handshake table keeps its token, and its next attempt is validated.
- BBRv1 keeps the window of a persistent-congestion collapse when it leaves probe_rtt.
- HPACK sizes Huffman-decoded names and values to what they hold, so decoded fields take the memory the header
  limits count rather than up to twice that. QPACK, which shares the decoder, does the same for the entries its
  encoder stream inserts, and decodes an encoder-stream instruction only once all of it has arrived: a Huffman-coded
  name in an instruction that came a byte at a time was decoded again for every byte after it.
- **Behaviour change:** a QUIC connection closes when its peer keeps it alive but never acknowledges a packet that
  carries one frame (STREAM or CRYPTO data, or a control frame): once the frame has been declared lost 16 times,
  over at least the idle timeout (30 s when it is shorter or empty) since its first loss, the connection closes with
  NO_ERROR and its operations fail with `std::errc::timed_out`. Before, such a frame was retransmitted for as long
  as the connection lived. A lossy path retransmits a frame within a round trip or two and does not reach the limit.
  Likewise a peer that keeps sending packets of its own but acknowledges none of ours closes the connection once ten
  probe timeouts since the last new acknowledgment were each followed by packets from the peer (at least about
  1,000 probe timeouts with the backoff, at most about ten minutes while the peer sends once a minute), and at least
  the same period has passed without a new acknowledgment; a peer that goes quiet is still left to the idle
  timeout. The probe timeout's backoff now stops at one minute, so a connection also probes at least once a minute
  through a long outage. The close is recorded in qlog with the trigger `unspecified`.
- A QUIC receiver repeats an ACK frame in the ack-eliciting packets it sends anyway, at most every quarter round
  trip, until the peer has acknowledged a packet that carried one (RFC 9000 §13.2.4). Before, an ACK went out once
  when it was due, and when it was lost the peer's probes could go unanswered for many probe timeouts while data
  kept flowing the other way.
- A QUIC server takes the TLS caps on client handshake messages at the Handshake level too: a client it did not ask
  for a certificate may send messages of up to 128 KiB there, not 2 MiB.
- Added `pace::directory_watch` in `<pace/runtime/file_watch.hpp>`: a wait that completes when any entry of a
  directory is created, removed, renamed or written, including entries created after the watch was armed, for
  drop-in configuration directories (#47). It has `file_watch`'s `wait()` and `close()` contract; removing the
  directory, or renaming it except on Windows, ends the watch with `no_such_file_or_directory`. On macOS and FreeBSD
  writes are observed for the first 64 regular files in name order. On Windows, a `file_watch` whose directory is
  removed now also fails with `no_such_file_or_directory`, as on the other systems.

## 1.0.0 — 2026-12-08

PACE 1.0.0 freezes the source API that 1.0.0-rc.1 introduced: code written against it keeps compiling in every
1.x release. Since rc.1, a whole-project audit closed its findings before the freeze. Servers now time out
clients that stop reading (`send_timeout` on HTTP/1.1, HTTP/2 and HTTP/3) and can cap their connections. The
reverse proxy refuses ambiguous paths and survives origins that close pooled connections. A server that asks for
client certificates must say which ones it trusts, and `load_verify_file` trusts only the file it loads.
Certificate names match subject alternative names only. Raw descriptors survive close and reuse on epoll and
kqueue. QUIC hardens multipath, closing state, tokens and send errors. WebSocket messages cost less to receive
and send. The documentation moves to [pace.tab.homes](https://pace.tab.homes/), and `pace` installs from xmake's
official repository. Changes that need work when upgrading from a 1.0 pre-release are marked **Breaking** below
and listed in the [migration guide](docs/migration/0.6-to-1.0.md#since-100-beta3-the-api-freeze).

- The reverse proxy answers 400 for a path with a `.` or `..` segment (also spelled `%2e`, or followed by a
  `;parameter`), an encoded slash, backslash or NUL (`%2f`, `%5c`, `%00`), a raw backslash, a `%u` escape or
  escapes that are not UTF-8 (`%c0%ae`), without contacting an upstream.
  It forwards paths without normalizing them, so `/api/../admin` on a mount at `/api` used to reach an upstream
  that normalizes as `/admin`, outside the mount prefix and the upstream's base path.
- The reverse proxy no longer fails when an origin has closed a pooled HTTP/1.1 connection. An idle cleartext
  connection the origin closed is discarded before reuse. When a pooled connection fails before any response byte
  arrives, a `GET`, `HEAD`, `PUT`, `DELETE`, `OPTIONS` or `TRACE` request is sent once more on a new connection;
  other methods get 502. Neither case starts the origin's cooldown. Before, the request got 502 and the next
  one 503.
- Reverse proxy passive ejection is harder to trigger. A response over `max_response_bytes` no longer starts a
  cooldown. A response timeout on an HTTP/1.1 origin starts one only as the third consecutive timeout; a
  connection that cannot be established in time still starts one at once. When every origin is cooling, they are
  tried anyway instead of answering 503, so a proxy with one origin never ejects it. A healthy origin that is
  only busy still gives 503 and is not bypassed for a cooling one.
- The reverse proxy answers 400 instead of throwing `std::invalid_argument` for a request that cannot be written
  for the upstream protocol, such as a target with a space.
- `static_files` answers 500 instead of 413 for a file above `max_file_bytes`, and 400 for a path segment that is
  not UTF-8. On Windows, `allow_dotfiles = false` also hides dotfiles reached through their 8.3 short names
  (`/GIT~1/config`), which get 404.
- `proxy::access_request` gains `phase` (`access_phase::request` or `access_phase::datagram`), so a SOCKS5 policy
  can tell the setup of a UDP association, whose target is the client's declared source, from the check of each
  datagram's destination.
- SOCKS5 BIND keeps waiting for the expected peer until `bind_timeout` when another peer connects first, and
  closes the stray connection, including one that resets as it connects. Before, the first stray connection
  failed the BIND with `reply::denied`.
- A SOCKS5 server resolves CONNECT host names through one resolver for all its connections instead of a new one
  for each request.
- **Breaking:** a TLS or QUIC server whose `client_auth` is `request` or `require` must set `trust`, a pin,
  `verify_peer` or `insecure_skip_verify`. Without one it used to verify client certificates against the system
  roots, admitting any certificate a public CA issued; creating the stream, session or handshake now throws
  `std::invalid_argument`, for the listener's configuration and for each virtual host.
- **Breaking:** `tls::load_verify_file` and `load_verify_pem` on a configuration whose `trust` is empty produce a
  store with only the loaded certificates. They used to add them to the system roots, so a server that loaded the
  CA of its clients also accepted any client certificate a public CA issued. To trust a private CA in addition to
  the system roots, use `crypto::trust_store::system_default()->with_roots_from_pem_file(path)`, or set `trust` to
  `system_default()` before loading.
- **Breaking:** `tls::config::accept_early_data` is `bool(std::span<const std::byte>,
  std::chrono::system_clock::time_point)`. The time is the wall-clock end of the ticket's replay window, at most
  20 s away, which a store outside the process can use; it was a `steady_clock` time holding the ticket's expiry.
- **Breaking:** certificate names match subject alternative names only, with OpenSSL and with AWS-LC. A
  certificate without DNS names no longer matches by its subject's common name, and a peer name with a leading
  dot no longer matches every subdomain. `crypto::matches_identity` returns false for such a name,
  `trust_store::verify_server` throws `std::invalid_argument`, and so does creating a TLS client with one.
- A `tls::ticket_keys` ring replaces a key after 2^36 tickets instead of 2^24. On a busy server the old count
  rotated the key twice within a ticket lifetime, so tickets stopped resuming before they expired.
- A TLS 1.2 client accepts a server that acknowledges `status_request` and sends no CertificateStatus, as RFC 6066
  allows; it used to fail the handshake with `unexpected_message`.
- `tls::serve_ech_frontend` takes a `hello_timeout` after its relay options, 5 seconds by default; a value that
  is not positive throws `std::invalid_argument`.
- A TLS client rejects a delegated credential whose algorithm is an `rsa_pss_rsae` scheme (RFC 9345 §4).
- Reading a PEM private key file no longer leaves copies of the key behind: the file is read without a stream
  buffer, into storage that is sized up front and wiped if it has to grow. An unreadable file reports the
  operating system's error for the failed open instead of always `permission_denied`.
- `http::app` and `gateway::serve_gateway` reject a TLS configuration that asks for client certificates without a
  verification policy when they start, instead of dropping each connection.
- The reference describes 0-RTT single use as implemented: a ticket ring refuses a ticket's early data until a
  replay of its ClientHello would fail the age check, at most 20 s, not for the ticket's lifetime.

- HTTP servers time out a peer that stops reading. `send_timeout` in `http1::`, `http2::` and
  `http3::server_options` (60 s by default, empty for no limit) bounds the time a response makes no progress.
  HTTP/1 closes a connection whose transport accepts nothing of a write (any byte counts over TCP, 64 KiB at a
  time over TLS). HTTP/2 resets a stream whose own flow-control window stays closed while data waits, ends a
  connection whose connection window stays closed with GOAWAY, and closes one whose transport takes no output.
  HTTP/3 resets a request stream that gets no flow-control credit. Streams that take turns behind a shared
  connection window, slow readers and long streamed responses are not affected. It replaces HTTP/1
  `write_timeout`, which was an absolute budget and off by default: rename the member, and note that pauses
  between a streaming handler's writes are no longer bounded by it.
- `http::listen_options` and `http::tls_listen_options` gain `max_connections` as their last member: the most TCP
  connections of a listener open at once, across workers. A connection accepted beyond it is closed. Empty (the
  default) is no limit.
- An HTTP/1 request with an `Upgrade` field that reaches a buffered route is answered over HTTP/1.1 instead of
  with 501, so `curl --http2` against a cleartext server works. A response to an Upgrade request that does not
  switch protocols carries `Connection: close`. `CONNECT` on a buffered route still gets 501.
- The HTTP/1 server answers `Expect: 100-continue` with `100 Continue` when it starts to read a request body that
  has not arrived, instead of 417. Other expectations still get 417.
- `router::add`, `get`, `post` and `mount` reject path pattern syntax with `std::invalid_argument`: `{` and `}`
  anywhere, and `:` or `*` at the start of a path segment. It is reserved for a later 1.x version; matching stays
  exact, and `/v1/items:batchGet` stays a valid path.
- A `Content-Type` field in the `headers` of a server response replaces `response::content_type` on HTTP/1,
  HTTP/2 and HTTP/3 instead of failing the response with a 500. Exactly one Content-Type is sent.
- HTTP/1, HTTP/2 and HTTP/3 servers add a `Date` field to every final response, formatted once per second and
  thread, unless the handler set one (its first is sent). A forwarded response keeps the Date of its origin, and
  HPACK sends `date` without adding it to the dynamic table.
- The reference says that `http::app` serves WebSocket only over extended CONNECT and how to serve the classic
  HTTP/1.1 Upgrade handshake next to it, and that `<pace/gateway.hpp>` is the header that declares `http::app`.
- The documentation site moves to [pace.tab.homes](https://pace.tab.homes/). The install guides use `pace` from
  xmake's official repository by default; repo-xmake remains the source for pre-releases.
- WebSocket streams do less work per message. `receive()` parses a frame from one transport read in a single
  coroutine and builds a binary message directly as bytes; a stream that receives data frames larger than its
  8 KiB read-ahead grows it to hold one whole frame, up to 68 KiB, and returns to 8 KiB after 16 consecutive
  data frames that fit it. A server writes a frame of 1 KiB or more over
  TCP as one gathered write, without copying the payload. UTF-8 validation checks ASCII eight bytes at a time.

- QUIC reports a congestion-window exception during UDP submission to the affected connection’s stream waiters
  and keeps the socket writer available to other connections.

- QUIC keeps streams open when the primary link fails while the peer is still validating a backup path.
- QUIC multipath no longer reads a connection ID from an abandoned path. When a peer abandoned the selected path
  while its replacement was still validating, the next acknowledgement was addressed with the CID of a path that
  had released all of them. Feedback now waits for a usable path, and a retirement always moves the selection off
  an unusable path when another one is usable.
- A QUIC client keeps an established connection through local UDP send errors such as `ENOBUFS`, `ENETUNREACH`,
  `EHOSTUNREACH`, `ENETDOWN` and `EPERM`. The datagram counts as lost and its frames are sent again, after 1 ms and
  then with a doubling delay up to 128 ms while sends keep failing; probe timeouts and the idle timeout decide. Such
  an error before the server has answered fails `connect()` at once with that error, and a socket that can no
  longer send closes the connection with its error. Both used to surface as `operation_canceled`.
- A QUIC path whose socket refuses datagrams of 1,200 bytes or less as too large closes with NO_VIABLE_PATH after
  about 1.3 s instead of retrying every millisecond. With another validated multipath path, only the failing path
  backs off and is abandoned, and a shortage of send buffers no longer abandons a path.
- A QUIC server keeps no closing state for a handshake that fails before the client's address is validated, and
  keeps closing state for at most 4,096 connections per listener. A flood of spoofed Initials with invalid TLS data
  could grow that table without limit. A peer that still sends to a connection without closing state, including one
  that timed out idle while the application holds a handle, gets a stateless reset.
- A QUIC listener drops the datagram, and keeps running, when its connection ID issuer or packet transform throws
  while it handles a datagram or sends a stateless reply. A packet I/O policy that throws something other than
  `std::system_error` from a send no longer stops the socket's writer.
- QUIC NEW_TOKEN tokens are valid for 2 hours instead of 30 seconds, under their own key, and validate one
  handshake each: a replayed token leaves the client under the 3x anti-amplification limit. Retry tokens keep
  their 30 seconds.
- `quic::stream::reset()`, `close()` and the destructor of a stream without `finish_write()` discard the data the
  peer has not acknowledged: no STREAM frame follows the RESET_STREAM, and the stream's share of the connection's
  send buffer is released at once. A stream whose data and FIN were acknowledged is no longer reset.
- `quic::basic_connection::congestion(path_id)` throws `std::invalid_argument` for a path that is still validating
  instead of returning a null reference. The reference is invalidated when the path is abandoned or, without
  `reset_path()`, when path 0 moves to a new peer address.
- QUIC issues the peer up to four connection IDs, bounded by its `active_connection_id_limit`, and also when the
  peer uses a zero-length connection ID, so such a peer can migrate.
- `quic::connection_base::peer_transport_error()` and `peer_application_error()` return the error code of the
  peer's CONNECTION_CLOSE. `quic::stream::peer_reset()` and `peer_stop()` return the codes of its RESET_STREAM and
  STOP_SENDING.
- The December 2026 Linux performance report and README figures add TCP and WebSocket echo comparisons and
  measurements against uWebSockets, Boost.Beast, Tokio, tokio-tungstenite, hyper, rustls, quinn, Go net/http,
  gorilla/websocket and Node.js ws.
- The reactor reuses inline FIFO storage for up to 64 ready continuations per context.
- Socket completion backends reuse descriptor registrations across operations, reducing heap allocations on
  repeated reads and writes.
- On macOS and FreeBSD the reactor reuses kqueue filters when a coroutine waits again on the same socket
  direction. This removes a registration syscall from repeated short TCP reads.
- `io_context::wait_readable`, `wait_writable` and `wait_ready` register with epoll or kqueue on every wait. A raw
  descriptor that was closed without `io_context::release_socket(fd)` and whose number was reused is awaited
  correctly, where a wait on the reused number could stay parked indefinitely. PACE's own sockets keep the cached
  registration. Calling `release_socket(fd)` before the close remains the documented way to end pending waits and
  drop the context's record of the descriptor; calling it after a third-party close resets the record as well.
  The reactor restores read readiness after kqueue rejects a write filter on the same descriptor.
- A context inherited across `fork()` rejects `run()` in the child with `std::errc::operation_not_permitted` on
  epoll and kqueue, as it already did on io_uring. Releasing a socket, stopping or destroying the inherited context
  in the child no longer removes the parent's epoll registrations, and on kqueue no longer closes an unrelated
  descriptor that took the queue's number.
- A loop that runs only tasks skips the poll again once its readiness waits have finished; it used to poll on
  every turn after the first raw wait. epoll registers a new descriptor with a single control call, and its batch
  size no longer grows when registered descriptors are closed without `release_socket`.
- The `on()` reference states when the caller does not wait for the work: when the caller's own context stops.
- `tcp::listener::accept()` drops a connection whose peer reset it before the accepted socket could be configured
  and keeps accepting. On macOS and FreeBSD such a peer made `accept()` throw `EINVAL`, which ended the caller's
  accept loop.
- The epoll reactor keeps drained sockets subscribed across waits on other sockets, reducing registration calls
  in the reverse proxy.
- Persistent epoll waits rotate ready sockets through smaller batches to share service more evenly across active peers.
- Linux io_uring workers use cooperative completion processing when supported and arm their own wakeup subscriptions.
- Linux io_uring checks ring ownership through a kernel-cleared fork marker, saving a `getpid()` syscall on each
  socket submission and wait. Systems that cannot create the marker keep the process-ID check.
- On Linux, io_uring tracks ordinary socket operations in a per-ring table, saving a heap allocation when the
  operation's slot is free. Concurrent operations that map to the same slot retain their distinct identities.
- TCP on macOS reads with `read` instead of `recv`.
- TLS streams reuse record buffers and batch up to 64 KiB of TLS 1.3 plaintext per TCP write.
  HTTP/1.1 and HTTP/2 can parse authenticated input in the TLS receive buffer, and HTTP/2
  hands a bounded batch of frames to the TLS writer. Buffered HTTP/1.1 responses and HTTP/2 server batches over TLS
  give other ready connections a turn before writing.
- A TLS stream waiting for input retains at most one record of transport scratch space after a bulk transfer.
- TLS 1.3 servers pack encrypted handshake messages into fewer records and compute the retry fingerprint only
  for a HelloRetryRequest. TLS ticket keys reuse their AES-GCM contexts across connections. The OpenSSL backend
  supplies the TLS 1.2 PRF parameters in one provider call.
- The HTTP servers run a handler with less work per request. HTTP/1, HTTP/2 and HTTP/3 lend the handler and the
  request to the call, so a buffered handler refers to both instead of moving the request through every router and
  adapter layer and taking a reference to itself; calling a `handler` or `router` directly still gives the task its
  own request and callable. The HTTP/1 server reads the clock once to start a request's deadlines, keeps one write
  deadline per connection instead of arming a timer for every response, and checks field names and token, URI and
  Host characters against lengths and tables. Static file cache hits skip `get_copy()`'s wrapper. On the Linux
  benchmark host, rc.1's one-worker HTTP/1 frontend executed 5–13% more user instructions per request than 0.6.1
  and used 1.00–1.33 times its CPU; a plain handler and static files now execute 2–6% fewer instructions than
  0.6.1, the cached proxy 0–1% more, and CPU per request is 0.93–1.08 of 0.6.1.
- HTTP/1 connections reuse receive storage for message heads. POSIX TCP gathers fixed-length heads and bodies
  into one write. Uncached gateways carry validated fields through bodyless HTTP/1 forwarding and can reuse
  completed body allocations for static and proxied replies.
- The HTTP/1 client copies a complete fixed-length body directly out of the receive buffer and reuses that
  buffer to encode bodyless requests. The server can reuse one small response buffer per worker.
- HTTP/2 shares one record between framing and request handling. On plaintext TCP, buffered responses can send
  DATA and its frame header together without copying the body. Repeated initial request headers can reuse
  validation on the same connection.
- HTTP/2 starts buffered handlers on the connection’s reactor and writes each DATA payload directly from the
  response body into its output batch. Small header blocks can borrow HPACK table entries during validation,
  and repeated managed response fields can reuse their encoding. With eight streams per connection on the Linux
  comparison host, one-worker plaintext throughput rose from 164k to 240k requests/s for 64-byte bodies and
  from 130k to 174k requests/s for 4 KiB bodies.
- HTTP/3 servers allocate less per request by decoding pseudo-fields separately, reusing stream table nodes,
  and keeping short response frames inline. Complete QUIC receive chunks carry their FIN indication into HTTP/3.
- HTTP/3 avoids probing idle QUIC streams for data while checking them for resets, stop requests and FIN.
- HTTP/3 queues frame headers and body bytes together in QUIC and attaches FIN to the final accepted slice.
  A server connection can reuse the encoded header section for buffered responses with identical generated fields.
- HTTP/3 servers start buffered handlers in the dispatch turn and can queue an immediately available response
  before yielding to the reactor.
- Uncached static files skip cache-key construction and reuse the formatted modification date when timestamps match.
- A gateway reverse proxy with a cache answers a fresh hit on an HTTP/1 `GET` without a body through the buffered
  handler path instead of setting up a streamed exchange, and copies the hit straight into the reply. On the
  Linux benchmark host this cut the one-worker frontend's CPU per cached response by 4–10% in pinned paired runs.
  Misses, `HEAD`, conditional and other uncacheable requests, requests with a body, HTTP/2 and HTTP/3, and cached
  responses with trailers still stream as before. A routed request is also moved once less on its way to the
  handler.
- Native QUIC on Linux probes larger UDP payloads on jumbo paths. QUIC also reduces allocation during ACK
  encoding and in-order STREAM delivery, reuses completed packet buffers, and processes consecutive PADDING
  frames together.
- Native Linux QUIC can send larger paced batches on paths with confirmed delivery, gather reliable frames
  directly into a protected datagram, and resume a short request after socket readiness with fewer reactor polls.
- Native QUIC can encrypt directly into shared UDP send buffers and batch AES header protection. CUBIC and
  NewReno now use sub-millisecond RTT measurements when calculating the pacing rate. QUIC reuses armed
  timers when recovery deadlines move later and recycles send queue storage on the worker.
- Linux QUIC batches several UDP segmentation groups in one send and includes a shorter final datagram in each
  group when the route and ECN marking match.
- QUIC batches stream-count credit updates while the peer has spare slots, reducing control-only traffic on
  connections that open many short streams.
- Multiplexed protocols can queue a multi-packet QUIC stream write in one pass when flow control and local
  buffering permit it. Small queued frames can share the first packet of a larger write.
- Native QUIC can carry a due ACK with eligible stream data and batch header protection for packets containing
  multiple reliable frames. On Linux an idle native writer can submit a ready batch in the same reactor turn.
  Backlogged connections can start MTU discovery after their initial window is acknowledged. An empty receive
  buffer can take ownership of a compact in-order STREAM payload.
- QUIC can queue a large MTU probe behind data when its pacing deadline and congestion window allow it.
  A stalled UDP socket leaves send storage available to other sockets on its worker. Linux can batch packets
  from several connections sharing a socket. Stream waiters receive connection failures from a flush during
  `drain()` in single-datagram mode.
- Build OpenSSL for Windows ARM64 with xmake-repo's `openssl3` recipe, which now uses MSVC's default stack-probe
  threshold there (xmake-io/xmake-repo#11401). The `pace-openssl3-arm64` package in `xmake/packages.lua` is removed.
  See [Windows ARM64 OpenSSL](docs/contributing/windows-arm64-openssl.md).
- `scripts/run_gateway_benchmarks.py --baseline` accepts a gateway from before 1.0, which reports only the
  backend it probed instead of one backend per serving worker, so a release can be measured against 0.6.1
  with the same runner, load generator and origins.
- The WebSocket benchmark validates each echoed payload through a view again instead of copying it into a
  string, so its round trips measure the same work as in 0.6.1.
- The QUIC transport benchmark trusts only its test CA instead of the platform roots plus the test CA, so its
  peak RSS no longer includes the system trust store, which the 0.6.1 probe did not load.

## 1.0.0-rc.1 — 2026-12-05

First release candidate, with the API that 1.0 freezes. Every module's source API was reviewed against the 1.0 rules
in [API design](docs/explanation/api-design.md): binary data is `std::byte` everywhere, errors follow one taxonomy
(peer input throws `std::system_error`, misuse a `std::logic_error`), options and argument order follow one
convention, and graceful closes take one linger. The HTTP namespaces are split by version (`pace::http1`,
`pace::http2`, `pace::http3`), the gateway services move to `pace::gateway`, and the new `pace::http::app` serves
HTTP/1.1, HTTP/2 and HTTP/3 with virtual hosts, graceful drain and certificate reload. Independent reviews of the
QUIC transport and the TLS state machine were fixed, every peer-facing decoder is fuzzed, and the
[security model](docs/explanation/security.md) is documented. The [migration guide](docs/migration/0.6-to-1.0.md)
lists every source change from 0.6.

- Expose the PACE version. `<pace/version.hpp>`, included by `<pace/runtime.hpp>`, defines `PACE_VERSION_MAJOR`,
  `PACE_VERSION_MINOR`, `PACE_VERSION_PATCH`, `PACE_VERSION_PRERELEASE`, `PACE_VERSION_STRING` and the comparable
  `PACE_VERSION_NUMBER` (major × 1000000 + minor × 1000 + patch), and `pace::header_version` holds the same values
  as a `pace::version_info`. `pace::version()` returns the version the linked library was built with, so a program
  can detect headers and a library from different releases. `import pace.runtime;` exports the function, the type
  and the constant; module users include `<pace/version.hpp>` for the macros. Code that has both
  `using namespace pace;` and `using namespace pace::proxy_protocol;` in scope now names the PROXY protocol
  version type as `proxy_protocol::version`.
- Check in CI that `set_version` in `xmake.lua` and the macros in `<pace/version.hpp>` name the same version
  (`scripts/check_version.py`).
- Document the 1.0 API rules in [API design](docs/explanation/api-design.md), [Ownership](docs/explanation/ownership.md)
  and [Errors](docs/reference/errors.md): 1.0 freezes the source API but promises no ABI; names in `detail`
  namespaces, `*_access` structs and awaiter members are not public; naming, argument order, options, duration,
  `[[nodiscard]]` and `async_` rules; the moved-from and `close()` rules; and the error taxonomy (peer input is always
  a `std::system_error`, misuse a `std::logic_error`). The errors page no longer mentions OpenSSL.
- Settle the runtime's cancellation vocabulary: `cancellation_token::stop_possible()` and `stop_requested()` are now
  `can_be_cancelled()` and `cancelled()`. `cancellation_source` gains a non-explicit default constructor and copies
  when moved, so a moved-from source keeps working.
- Make operation boundaries take what they add first and the work last: `with_options(options, work)` and
  `with_task_group(options, factory)`, like `with_deadline` and `with_cancellation`. Remove `task_group::run`; use
  `with_task_group(factory)`.
- Require `co_await std::move(handle)` for a `join_handle`, as for a `task`: awaiting consumes it.
- `channel::blocking_send` takes `blocking_options` and, like every blocking call, gives up after 30 seconds by
  default with `std::system_error(timed_out)`. `blocking_call` defaults its options. `channel` gains the
  `send_awaiter` and `receive_awaiter` aliases, and closing a moved-from channel does nothing.
- Mark awaiter types, `channel::try_send`, `blocking_send` and `try_receive`, and the runtime's accessors
  `[[nodiscard]]`, so a forgotten `co_await` such as `pace::sleep_for(1s);` warns.
- Replace `backend_name()` and `signal_name()` with `std::string_view to_string()` overloads found by
  argument-dependent lookup. Remove `initialize_winsock()`; use `initialize_sockets()`.
- Move the runtime's implementation coroutines (`run_entry`, `scoped_operation`, `call_on`, `run_on_target`,
  `run_group_child`, `drain_group`) into `pace::detail`. `import pace.runtime;` now also exports
  `cancellation_registration`, `initialize_sockets` and, on Windows, `create_windows_socket`.
- `io_context::local_state` and `runtime::shared_state` take a `unique_function` factory. `task<T>::awaiter`'s
  constructor is explicit.
- Use `std::byte` for binary data in every module. Views are `std::span<const std::byte>`, owned bytes
  `std::vector<std::byte>`, and `std::string` carries text only. `crypto::bytes` and `crypto::buffer` are removed, and
  every crypto, TLS and QUIC signature, key, nonce, digest and `secret_buffer` uses `std::byte`. Owned reads
  (`read_exact(size)`), `udp::packet::data`, the TCP, UDP and TLS `exchange` calls, PROXY protocol TLVs and payloads,
  the ClientHello fields, `tls::stream` and HTTP/1 pre-read prefixes, QUIC early requests, HTTP datagrams, the SOCKS5
  wire codecs, proxy handoffs and DNS TXT and SvcParam values move from strings to bytes. Calls that take bytes copy
  them before returning their task. `pace::as_text` is renamed `pace::as_string_view`, and
  `pace::write(stream, std::vector<std::byte>)` writes owned bytes. HTTP bodies keep `std::string`; binary
  WebSocket messages became bytes with the WebSocket freeze below. See the [migration guide](docs/migration/0.6-to-1.0.md#bytes).
- Freeze the net API. `pace::client_options` no longer carries `timeout`, `cancellation` or `deadline`: coroutine
  calls inherit the enclosing boundary (`with_deadline`, `with_options`), and the blocking `tcp::exchange`,
  `udp::exchange`, `udp::send` and `tls::exchange` take `blocking_options` before their `client_options`.
  `tcp::connect_options::pre_connect` is a `std::function`, so options can be copied and reused. `udp::open(io, family)`
  and `udp::open(family)` replace `udp::open(client_options)`. `socket_options` is shared by TCP and UDP:
  `udp::bind_options` keeps `ipv6_only`, `packet_info` and `coalesce` and moves `interface_index`, `dont_fragment` and
  `transparent` into `.socket`, which also gives UDP `mark` and `routing_table`; TCP-only fields on UDP throw
  `std::invalid_argument`. The keepalive and user timeouts are `std::chrono` durations without unit suffixes
  (`keepalive_idle`, `keepalive_interval`, `user_timeout`), and non-positive values throw `std::invalid_argument`.
  `relay_options::idle_timeout` and `linger` are optional durations that must be positive.
  `udp::incoming_datagram::result` is renamed `received`, and `tcp::listener` gains `is_open()`.
- `tcp::stream::remote_endpoint()` (and `tls::stream::remote_endpoint()`) throws `std::logic_error` while a PROXY
  header is still pending, instead of returning the proxy's address; await `prepare_proxy_header()` or a first read.
  `original_destination()` now looks up the socket's own peer even after a PROXY header.
  `proxy_protocol::parse` reports invalid peer bytes as `std::system_error(protocol_error)` instead of
  `std::invalid_argument`.
- `<pace/net.hpp>` no longer includes `<pace/proxy/chain.hpp>`; include `<pace/proxy.hpp>` for the proxied
  `tcp::connect` and `tls::connect` overloads. Handle factories (`adopt`, `listen`, `bind`, `open`), the blocking
  exchanges, the PROXY codec, the UDP accessors and the buffer helpers are `[[nodiscard]]`. `udp::send_check`, the
  relay helper coroutines and the PROXY policy moved out of the public namespaces.
- Freeze the crypto API. `<pace/crypto/provider.hpp>` is renamed `<pace/crypto/primitives.hpp>`. `signature` is
  renamed `signature_scheme` and `group` `named_group`; `public_key_digest` becomes `spki_sha256` and returns the
  `std::array<std::byte, 32>` that `tls::config::spki_pin` takes; `trust_store(bool)` becomes
  `trust_store(trust_roots)`; `aes_block`, `aes_cbc` and `legacy::aes_cfb128` take the direction before the key; and
  `legacy::new_sha1`, `new_md5` and `new_hmac_sha1` become `sha1_context`, `md5_context` and `hmac_sha1_context`.
  `hpke::open` returns an empty optional when authentication fails instead of throwing.
- New `crypto::constant_time_equal`, and `secret_buffer::operator==` is constant-time in the contents.
  `key_exchange` is movable and `aead` move-assignable; `aead` and `xchacha20_poly1305` publish `nonce_size` and
  `tag_size`. A moved-from `hpke` or `key_exchange` throws `std::logic_error` instead of crashing.
- Crypto errors follow the error rules: an invalid peer key share, encapsulated key or certificate chain throws
  `std::system_error(protocol_error)` (`trust_store::verify_server` no longer throws an undocumented type); malformed
  certificates, keys and PEM from the caller throw `std::invalid_argument`; and the PEM file loaders, which now take
  `std::filesystem::path`, report an unreadable file as `std::system_error` with the operating system's code. Every
  function whose only effect is its result is `[[nodiscard]]`, and the crypto reference documents every exported name.
- `certificates_from_pem` throws `std::invalid_argument` for a CERTIFICATE block that does not parse, and
  `verify_signature` and the signing-callback `credentials` constructor throw it for a certificate whose public key
  does not decode; each threw `std::runtime_error`, which the `crypto_keys` fuzz target found. A peer leaf whose key
  does not decode, or that the provider cannot set up for the negotiated scheme, now fails the handshake's signature
  check (`decrypt_error`) instead of raising `std::runtime_error`.
- Freeze the TLS API. `tls::config` replaces `hybrid`, `key_exchange_group` and `tls13_cipher` with the preference
  lists `groups` and `tls13_ciphers`, and the two client-certificate bools with
  `client_auth = tls::client_authentication::{none, request, require}`; `quic_parameters` leaves the configuration and
  goes to the QUIC overloads of `handshake13::client` and `handshake13::server`. `session_ticket` is opaque, with
  `peer_name()`, `alpn()`, `lifetime()` and `max_early_data()`, and `ticket_keys` keeps only `rotate()` and
  `lifetime()` public. `ech_retry` becomes `ech_retry_error`, a `std::system_error` with `retry_configs()`.
  `session::alpn()` and `handshake13::alpn()` become `selected_protocol()`, `client_hello_builder::hello_retry()`
  becomes `hello_retried()` and `stream::try_early_handshake` becomes `handshake_with_early_data`. The two-string
  `stream::connect` and `stream::handshake` overloads are removed in favour of `config::server_name`.
  `load_verify_file` and `use_certificate_chain` take `std::filesystem::path`. See the
  [migration guide](docs/migration/0.6-to-1.0.md#tls).
- TLS errors follow the error rules: a malformed ClientHello in `parse_client_hello`, `inspect_client_hello` or
  `serve_ech_frontend`, and a malformed reply from an ECH backend, throw `std::system_error(protocol_error)` instead
  of `std::invalid_argument`; invalid PEM in `load_verify_pem` and a malformed ECHConfig given to `ech_key` throw
  `std::invalid_argument`; `session::write_early` and `client_hello_builder::resize_session_id` throw
  `std::invalid_argument` instead of `std::length_error`. A server rejects a `server_names` table that
  `add_server_name` did not build.
- `tls::accept(tcp::stream, config)` owns its configuration, so a stored or spawned accept task no longer dangles,
  and `tls::stream` constructors take their configuration by value. `inspect_client_hello` takes the bytes already
  read as `std::span<const std::byte>` and copies them. `tls::connect(endpoint, name, client_options)` retries one
  authenticated ECH reconfiguration, like the overload that owns its configuration. The outputs and accessors of
  `session` and `handshake13`, `parse_client_hello`, the ECH helpers and the ClientHello presets are
  `[[nodiscard]]`, and a moved-from `session` or `handshake13` answers its accessors instead of crashing.
  Implementation types (`tls_transport`, `tls_driver`, `client_hello_draft`, `forward_tls_record`) moved to
  `tls::detail`; `stream::release_tcp()` is private.
- Freeze the QUIC API. `basic_endpoint` is renamed `basic_listener`, and the policy-independent classes are
  `quic::stream`, `quic::connection_base` and `quic::listener_base`; the engine types moved from `quic::native` to
  `quic::detail`, and `<pace/quic/engine_impl.hpp>` is renamed `<pace/quic/custom_policies.hpp>`.
  `transport_options` is an aggregate (`versions`, `initial_version`, `handshake_timeout`, `require_retry`,
  `tokens`, `idle_timeout`, `active_migration`, `initial_max_path_id`, `max_datagram_frame_size`, `qlog`) with
  `quic::version` instead of raw version numbers and a public `quic::token_cache`. Coroutine calls lose their
  defaulted timeouts: `connect`, `connect_early`, `connect_early_batch`, `accept` and `quic::connect` use
  `transport_options::handshake_timeout`, and path validation in `add_path`, `rebind`, `migrate` and `hop_ports` ends
  after three probe timeouts. `connect_early_batch` takes `quic::early_fin` instead of a `bool`, `peer_endpoint()`
  becomes `remote_endpoint()`, `negotiated_version()` returns `std::optional<quic::version>`, `congestion()` takes a
  path ID (path 0 by default) and `cid::lb_config` takes `cid::lb_options`. See the
  [migration guide](docs/migration/0.6-to-1.0.md#quic).
- qlog is configured in one place: `transport_options::qlog` traces connections of every policy set, where `set_qlog`
  used to be ignored unless the policies selected `trace::qlog`. The policy member `trace` is renamed `tracer`.
  Policy sets are checked with the published concepts `path_scheduler`, `path_policy`, `datagram_transform`,
  `connection_id_generator`, `packet_tracer`, `datagram_port` and `policy_set` (and `cc::controller`, which now
  requires a default constructor), with a readable `static_assert` per member instead of a silent fallback to the
  default. `<pace/quic.hpp>` no longer includes the test network simulator, which is no longer public.
- QUIC accessors and factories are `[[nodiscard]]`, statistics are value-initialized, a moved-from stream or
  connection answers `context()`, `is_open()` and `close()`, an oversized `send_datagram` throws
  `std::system_error(message_size)` instead of `std::length_error`, and a failing qlog writer reports
  `std::system_error(io_error)`.
- Freeze the DNS API. `dns::result` is renamed `dns::resolution` (it collided with `pace::result<T>`), `dns::options`
  is renamed `dns::resolver_options`, and the one-shot coroutine `dns::resolve(...)` is renamed
  `dns::async_resolve(...)`; the new blocking `dns::resolve(hostname, family, blocking_options, resolver_options)`
  runs a lookup on a plain thread. `resolver_options::servers` is a `std::vector<std::string>` instead of a
  comma-joined string, `tries` is a `std::optional<unsigned>` (empty: the platform's attempts with the default
  servers, otherwise 2) that replaces `use_system_attempts`, `tcp_only` becomes
  `plaintext = dns::plaintext_transport::tcp`, `shared_cache` is a `std::optional<dns::cache>`, and the fields are
  grouped (`servers`, `upstream`, `plaintext`, `timeout`, `tries`, `tcp_idle_timeout`, `randomize_case`, `max_ttl`,
  `shared_cache`). `set_system_servers(std::string_view)` becomes `set_default_servers(std::vector<std::string>)`,
  with `default_servers()` to read it back. `dot_profile` becomes `privacy_profile`, and DNS over TLS takes
  `dot_options{profile, plaintext_port}` like DoH and DoQ take theirs. `record::ttl` is a `std::chrono::seconds`.
  See the [migration guide](docs/migration/0.6-to-1.0.md#dns).
- DNS failures have names: `enum class dns::errc` (`no_data`, `format_error`, `server_failure`, `not_found`,
  `not_implemented`, `refused`, `bad_response`) converts to `std::error_code` in `dns::error_category()`, so
  `error.code() == dns::errc::not_found` replaces comparing with the number 4. `dns::resolver` is movable, its
  accessors and the transport factories are `[[nodiscard]]`, and its header documents that `cancel()` must run on
  the owning context.
- Freeze the proxy API. The open-relay check of the SOCKS5 server is derived from the authentication policy type:
  `serve_listener(..., bool requires_authentication)`, `proxy::authenticator` and the six-argument
  `http::serve_gateway(..., authenticator, bool)` are removed, and `serve`, `serve_gateway`, `open` and
  `chain::append` accept any `proxy::authentication_policy`, checked with `static_assert`s that name the missing
  member. The new concepts `authentication_policy` and `command_aware_method` join `authentication_method`.
  `proxy::side` is renamed `role`, `stream::peer_endpoint()` is renamed `remote_endpoint()`, `handshake_limits` is
  renamed `handshake_options` with `max_*_bytes` sizes and `*_timeout` durations (`chain::limits` and
  `server_options::limits` become `handshake`), and `protection` is renamed `gss_protection`. See the
  [migration guide](docs/migration/0.6-to-1.0.md#proxy).
- Safer SOCKS5 and CONNECT-UDP defaults. The SOCKS5 server serves CONNECT only unless
  `server_options::allowed_commands` enables BIND or UDP ASSOCIATE. `access_decision{}` denies; set
  `allow = true` to grant. An empty CONNECT-UDP `authorize` allows authenticated callers and denies the rest, as an
  empty SOCKS `authorize` is only accepted for authenticated or loopback servers. Established SOCKS relays and
  split-mode ECH relays end after 5 minutes without traffic (`relay.idle_timeout`; empty disables it).
  `chain::from_environment` ignores uppercase `HTTP_PROXY` while `REQUEST_METHOD` is set (httpoxy) and takes the
  URL scheme (`"http"`, `"https"`) instead of `bool secure`.
- Proxy policy callbacks may be coroutines: `server_options::authorize` and `authorize_endpoint`, CONNECT-UDP's
  `authorize`, `authorize_endpoint` and `authenticate`, and `password_method::verify` are
  `proxy::policy_callback`s that accept a plain function or one returning `task<T>`. `verify` receives a
  `password_request` with the credentials and the client endpoint, and `before_write` receives the whole
  `access_request`. `bytes_per_second` is a `std::optional` (0 no longer disables it).
- `proxy::connect_options::proxy` is a `std::reference_wrapper<const chain>`: `{.proxy = chain}` keeps compiling,
  a temporary chain no longer does, and the options are assignable. `chain::connect` and `associate` take
  `client_options` like the proxied `tcp::connect`. The SOCKS5 codec moved to the documented
  `proxy::socks5::wire` namespace (`response` and `request` are now `reply_frame` and `request_frame`), the client
  steps `dial`, `request_command`, `negotiate_method` and `read_frame` moved to `proxy::detail`, and the RFC 1961
  packet helpers of `proxy::stream` are private. `in_subnet` takes `std::string_view` and answers false for a
  hostname, `reply` converts to `std::error_code`, and `address{}` has an empty host (encoded as `0.0.0.0`).
- Proxy errors follow the error rules: an oversized UDP send or CONNECT-UDP payload throws
  `std::system_error(message_size)`, an invalid MTU or a caller's own frame above its handshake bound throws
  `std::invalid_argument`, and the SOCKS5 encoders reject invalid caller values with `std::invalid_argument`, all
  instead of `std::length_error` or `protocol_error`. A CONNECT-UDP proxy reply head above 16 KiB throws
  `std::system_error(message_size)` instead of `std::length_error`.
- Split the HTTP namespaces. `pace::http` keeps what every HTTP version shares (messages, headers, handlers, the
  router and the unified client), and the HTTP/1 names move to a real `pace::http1` namespace like `pace::http2`
  and `pace::http3`: `limits`, `client_options`, `server_options`, `serve`, `serve_connection`, the persistent
  clients (renamed below), `app` and the HTTP/1 one-shot and URL calls. `pace::http1` is no longer an alias
  of `pace::http`. See the [migration guide](docs/migration/0.6-to-1.0.md#http-namespaces).
- `http::get`, `post`, `fetch` and their `async_` forms are the unified client's calls (`<pace/http_client.hpp>`)
  with the same declaration and meaning in every build: they used to be the HTTP/1 calls, taking HTTP/1 limits,
  when HTTP/1 was built and the unified calls otherwise. The calls that take limits, client options or a
  `tls::config` are in `http1::`. The blocking unified calls are `[[nodiscard]]`.
- Remove the undocumented `http::async_fetch(io, endpoint, tls::config, peer_name, request, limits)` overload,
  whose parameter order, ownership and behaviour differed from the documented one. The documented
  `http1::async_fetch(io, config, endpoint, peer_name, request, limits, options)` now sends GET, HEAD and OPTIONS
  as TLS early data when `config.max_early_data` is nonzero, with the same single retry after a 425 reply.
- Move the router's and URL calls' implementation helpers (`handler_access`, `streaming_route`, `select_stream`,
  `immediate_response`, `url_calls`, …) into `pace::http::detail`; `router::stream_for` is private.
  `<pace/http1.hpp>` no longer includes the gateway services or the runtime's `run` and `runtime` headers, and
  `http1::app` is declared in `<pace/http1/app.hpp>`.
- HTTP errors follow the error rules on every version: `http::protocol_error` (and `request_refused`) derive from
  `std::system_error`, with code `protocol_error`, or `message_size` when the peer exceeded a limit. HTTP/2 no longer
  throws `std::runtime_error`, and HTTP/2 and HTTP/3 no longer throw `std::length_error`, for peer input; caller-built
  headers over a limit throw `std::invalid_argument`, and so does a TLS stream without the required ALPN. A streaming
  handler reading a malformed HTTP/1 body sees an `http::protocol_error`. `websocket::protocol_error` is a
  `std::system_error` too (`message_size` for close code 1009).
- Split the HTTP options by purpose. Each version has receive `limits`, `client_options` (taken last by its one-shot
  and URL calls) and `server_options` (taken last by every `serve` and `serve_connection`, replacing the `limits`
  overloads). `http1::client_options::auto_upgrade_http2` is `allow_http2` and `proxy` is always declared;
  `http2::client_options` holds the proxy and `http3::client_options` the QUIC transport and proxy that used to sit in
  `limits`. HTTP/3 Datagrams follow QUIC DATAGRAM negotiation (`enable_datagrams` is gone);
  `max_qpack_table_bytes` is `max_dynamic_table_bytes` and `max_peer_resets_per_second` is `max_resets_per_window`
  with `abuse_window`; `max_request_body_bytes` is gone, and `max_body_bytes` bounds only received bodies. HTTP/2
  limits default to 8 informational responses and 8 KiB / 32 trailer fields instead of unlimited.
- The fields of `http2::limits`, `http3::limits` and `http::pool_options` are grouped by purpose, so a designated
  initializer that names them in the old order no longer compiles; the
  [migration guide](docs/migration/0.6-to-1.0.md#http) lists the new order.
- Servers have finite timeouts by default. HTTP/1 closes a connection whose next request head has not arrived within
  60 seconds (`header_timeout`) and bounds each request to 5 minutes (`request_timeout`); HTTP/2 and HTTP/3 send
  GOAWAY after 60 seconds without open streams (`idle_timeout`) and reset a request that has not arrived within
  5 minutes (`request_timeout`). All are `std::optional` durations. HTTP/1 arms its deadline timers lazily, about once
  per timeout period instead of once per request.
- `serve_connection` has one error contract on every version: it returns when the peer ends the connection (or it
  idles out), and transport and protocol errors in the middle of a request and cancellation propagate. HTTP/1 used to
  swallow them. A peer that resets the connection while HTTP/1 drains it after a response that closes it ends the
  connection normally.
- Reshape the unified client: `pool_options::upgrades` (`http::upgrade_policy`) replaces the three `auto_upgrade`
  flags, `h1_close_policy`/`h1_close_linger` replace the embedded `close`, `tls_config` and `dns_config` are `tls` and
  `dns`, and `idle_timeout` is an optional duration. `http::client` is movable and has `close()` and `is_open()`.
- HTTP/1 has one streaming-response mechanism: `server_handler`, `server_response`, `streaming_response` and
  `body_source` are removed in favour of streaming handlers. The persistent client is `http1::connection` /
  `secure_connection` / `basic_connection<T>` with `request()`, and `http1::app::handler()` is `routes()`.
  `http2::connection` takes an `http::scheme` instead of a `bool secure`, and `http3::handed_off_connection` exposes
  `transport()`.
- `http::handler` is a class instead of a `std::function`: it converts from buffered and streaming callables, routers
  and services, and carries a router's streaming routes wherever it is passed. `http::streaming_handler` is gone,
  `http::request_stream` replaces the identical HTTP/2 and HTTP/3 types, `body_reader` and `body_writer` are opaque
  (`trailers()`, `buffered_limit()`; misuse fails from the returned task), a borrowing tunnel is made with
  `tunnel::borrow`, and routes reject a backslash as mounts do.
- Content-Type has one source, `response::content_type`: received responses no longer repeat it in `headers`, every
  server rejects a response whose `headers` contain it, and no Content-Type is sent on 204. `response::version`
  defaults to empty.
- Move the gateway services from `pace::http` to `pace::gateway`, matching `<pace/gateway.hpp>` and
  `pace.gateway`: `static_files`, `reverse_proxy`, `response_cache`, `serve_gateway` and their options.
  `static_options` and `proxy_options` are renamed `static_files_options` and `reverse_proxy_options`,
  `ech_backend` is renamed `ech_backend_route`, and the services' `cache_stats()` is renamed `cache_statistics()`.
  The `make_handler(reverse_proxy)` overload is removed: `http::make_handler` and `router::mount` adapt any service
  with an `as_handler()` member through it. `response_cache::get` and `get_copy` are `const` and return
  `std::optional<cache_hit>` and `std::optional<cache_copy>` with the response and its age instead of writing the
  age through a pointer. See the [migration guide](docs/migration/0.6-to-1.0.md#gateway).
- `gateway::gateway_options::http2` is an `http2::server_options`, like `http1` an `http1::server_options`, instead of
  `http2::limits`: write `{.http2 = {.bounds = limits}}` where `{.http2 = limits}` was.
- The reverse proxy bounds tunnels and idle streams by default: `max_tunnels` is 32 per upstream and worker (it was
  unlimited), an established tunnel closes after 5 minutes without traffic and a streamed response after 60 seconds
  without progress, and a tunnel to an HTTP/1 upstream keeps its `max_connections` slot until it closes. The
  tunnel and stream timeouts are `std::optional` durations (empty disables, a set value must be positive) instead
  of 0 meaning off, `idle_timeout` is in milliseconds, and the options are grouped by purpose.
- `reverse_proxy_options::upstream_tls` takes a `tls::config` for HTTPS, HTTP/2 and HTTP/3 upstreams, copied by the
  service, so private roots, client certificates, pins and verification policies apply to upstreams. It replaces
  `upstream_ca_file`.
- New `pace::http::app` (`<pace/http/app.hpp>`, included by `<pace/gateway.hpp>`, exported by `pace.gateway`), an
  nginx-style multi-protocol server configured in C++. Cleartext listeners serve HTTP/1.1 and h2c, or redirect to
  https with `308`; TLS listeners serve HTTP/1.1 and HTTP/2 by ALPN and optionally HTTP/3 on the same port number,
  advertised with `Alt-Svc`. Sites (`app.site({"example.com", "*.example.org"})`) have their own routes, static
  mounts, reverse proxies and certificates: requests are routed by `Host` or `:authority`, certificates are chosen
  by SNI, and a request the connection's certificate does not cover is answered `421`. `run()` serves on worker
  threads, stops gracefully on `SIGINT` and `SIGTERM` (console events on Windows) with a bounded drain, and reloads
  certificate files on `SIGHUP` without a restart, keeping the old certificates when a reload fails; `serve()` is
  the embeddable task, and `stop()` and `reload_certificates()` work from any thread. Misconfiguration throws
  `std::invalid_argument` before anything is bound. The beta.3 `http::app` is `http1::app`, which stays the
  HTTP/1-only application; see the [migration guide](docs/migration/0.6-to-1.0.md#http-namespaces). Example:
  `examples/multi_site_server.cpp`; guide: [run a multi-protocol server](docs/guides/multi-protocol-server.md).
- The HTTP/1 server sends the reason phrases of 303, 307 and 308.
- Report a misused customization point with one message that names the requirement. QUIC policy sets are checked
  member by member (for example `QUIC congestion_control: needs a member std::uint64_t pacing_rate() const`, or a
  missing member type named), and so are SOCKS5 authentication methods and policies, HTTP handlers (a wrong
  result type, a wrong parameter, an `as_handler()` that does not return `http::handler`), relay observers and the
  route of `tls::serve_ech_frontend`; nothing else is instantiated after the message, so it is the only error.
  Assigning an unsuitable callable to a `proxy::policy_callback` fails with a message instead of a failed
  conversion (the constructor accepts any callable and rejects it in its body), and `pace::relay` no longer
  constrains its observer: both report through `static_assert`. `http1::basic_connection` and
  `websocket::basic_stream` with a transport PACE does not build them for fail to compile instead of to link. A new
  reference page, [Customization points](docs/reference/customization-points.md), shows a minimal implementation of
  each, compiled and run by `tests/customization/`; `tests/compile_fail/` and `scripts/check_compile_fail.py` check
  every message with GCC and Clang in CI, and `scripts/check_snippets.py` keeps the page in step with the tests and
  compiles every complete program in the documentation.
- The HTTP/1 server and the WebSocket server handshake check the whole `Host` grammar (RFC 9112 section 3.2): a
  request with a `Host` that is not `uri-host[:port]` (a path, userinfo, a bad port or an unterminated IPv6 literal,
  for example) is answered with 400, like an HTTP/1.1 request without `Host` or any request with two `Host` lines;
  an HTTP/1.0 request may still omit it. The HTTP/1 client rejects such a `Host` with `std::invalid_argument`. The
  [`http::app` reference](docs/reference/http/app.md#virtual-hosts) states which requests reach the default site.
- Freeze the WebSocket API: a message holds a `std::string` (text) or a `std::vector<std::byte>` (binary) in
  `payload`, and `send_binary`, `ping` and `pong` take bytes. The WebSocket over HTTP/2 and HTTP/3 is one type,
  `tunneled_stream`, opened with `websocket::connect(connection, …)` and served with `websocket::accept_handler(…)`,
  replacing the `http2_*`/`http3_*` names.
- HTTP Datagram tunnels count received datagrams dropped on a full queue (`datagram_tunnel::dropped_incoming()`), and
  an oversized datagram throws `std::system_error` with `message_size`.
- Fix builds with HTTP/3 but without HTTP/2: `<pace/websocket.hpp>` now declares the HTTP/3 WebSocket API, which
  `import pace.websocket;` already exported, and `<pace/gateway.hpp>` compiles without the proxy module. CI builds
  HTTP/1, HTTP/3 and WebSocket without HTTP/2.
- Check in CI that every namespace-scope name in a public header is exported by a named module or visibly internal
  (`scripts/check_exports.py`). It found the proxied `tcp::connect` overloads exported by no module (`import pace.net;`
  now exports them in builds with the proxy module) and `crypto::header_protection` documented but not exported
  (`import pace.crypto;` exports it). The runtime's `promise_base`, `cancellation_state` and the awaiter type of
  `this_task::cancellation()`, `http::datagram_inbox`, `tls::handshake12` and `reactor_signal` moved into `detail`
  namespaces.
- Check the documentation against code that builds and runs. Every complete program of the README and the tutorial
  chapters is a file in `examples/tutorials/` that the page shows verbatim (`<!-- program: PATH -->`, checked by
  `scripts/check_snippets.py`); `--examples=y` builds them, and the Linux and macOS CI jobs run
  `scripts/run_tutorials.py`, which starts each server on its chapter's loopback port and checks what the chapter
  promises. The chapters' shorter excerpts are regions of compiled sources, mostly in `examples/tutorials/excerpts/`.
  `scripts/check_reference.py`, run by `docs.yml`, fails when a public header is named by no reference page or an
  exported name appears in none; `scripts/reference_allowlist.txt` lists the exceptions with their reasons. The checks
  found chapter 13's HTTP/3 client offering no ALPN, and chapters 3 and 7 calling `http::async_get` without
  `<pace/http_client.hpp>`.
- Finish the `[[nodiscard]]` sweep: `io_context::timer_handle`, `io_context::cancellation_handle` and
  `cancellation_registration` are `[[nodiscard]]` types (discarding one cancels the timer or the registration at
  once), the non-const `result::value()` overloads are marked, and so are the remaining `const` queries of the QUIC
  congestion controllers, path policies and datagram transforms and `crypto::key_exchange::private_key`.
- Graceful closes take a linger, one rule for every transport: `close_gracefully` on TCP, TLS, proxy
  and WebSocket streams and HTTP/2 connections takes `std::chrono::milliseconds linger = 100ms`, the longest it
  waits for the peer's side of the close; zero closes without waiting and a negative linger throws
  `std::invalid_argument` (it used to mean zero on streams). HTTP/2's two `close_gracefully` overloads are one, and
  `http1::client_options::close_timeout` is `close_linger` (`pool_options::h1_close_linger`).
  `tls::stream::shutdown(linger)`, which duplicated `close_gracefully(linger)`, is removed; a custom TLS transport's
  cleanup hook is `close_gracefully(std::chrono::milliseconds)` instead of `shutdown`, so TLS over a `proxy::stream`
  now closes it gracefully too.
- Every field of a public aggregate (messages, options, records, results) has a default member initializer, so a
  designated initializer that leaves fields out, such as `http::response{.status = 404}`, no longer warns under
  Clang 19's `-Wmissing-designated-field-initializers`; scalar fields that were left indeterminate are now zero.
- A buffered HTTP handler built from a lambda or from a type in an anonymous namespace no longer makes GCC warn
  `-Wsubobject-linkage` in the translation unit that registers it, and registering a route no longer makes GCC 16
  warn `-Warray-bounds` at `-O2`.
- The fuzz targets that feed a server over loopback TCP (`http1_server`, `http2_server`, `websocket_server`) retry a
  connect that stalls or finds no free port instead of reporting a timeout: the nightly `http1_server` timeouts were
  such stalls on the CI host, not a server bug. A server that is still running 3 seconds after the client closed now
  aborts the input with the step it is stuck in, where it used to be cancelled silently. The loopback harness also
  drops its side of each connection on close instead of leaving it in TIME_WAIT, which ran macOS out of ephemeral
  ports.
- Fuzz the remaining peer-facing decoders. New libFuzzer targets cover the shared HTTP field and URL parsers
  (`http_fields`: Priority, absolute URLs, CONNECT authorities, Host and virtual-host patterns, HTTP/2 and HTTP/3
  field checks, Cookie joining, Capsule-Protocol, HTTP/3 datagrams), the HTTP/2 client (`http2_client`), both sides
  of the WebSocket handshake (`websocket_handshake`, `websocket_client`), the static file service with a check that
  nothing outside its directory is served (`gateway_static`), proxy URLs, CONNECT-UDP templates, CIDR blocks and the
  proxy environment (`proxy_config`), the TLS server and client handshakes (`tls_server_handshake`,
  `tls_client_handshake`), compressed certificates (`tls_certificate_compression`), OCSP staples (`tls_ocsp`), key
  shares, PEM bundles and private keys (`crypto_keys`), and QUIC Initial packets, Retry tags, frames at every
  encryption level and client transport parameters (`quic_packet`). Each has a seed corpus, and the nightly fuzz
  workflow runs every target, `header_map` and `http_connect` included, for 30 minutes in its own job.
- Document the [security model](docs/explanation/security.md): assets, trust boundaries, attackers per protocol, the
  default limits, timeouts and policies that bound each protocol, what is out of scope, secure configuration and
  how PACE is tested. `SECURITY.md` explains how to report a vulnerability privately through GitHub and which
  versions receive fixes. `scripts/check_docs.py` checks `SECURITY.md` and its Chinese page like the README.
- Fix the findings of the independent pre-1.0 reviews of the QUIC transport and the TLS state machine (see
  [Independent reviews](docs/explanation/security.md#independent-reviews-10)); each fix has a regression test.
  - Security: a QUIC listener runs handshakes inside its engine and queues a connection for `accept()` only once its
    handshake completes, so silent Initials (PING and PADDING) no longer fill the accept queue and lock out new
    clients, and one slow peer no longer delays the connections behind it. `transport_options::handshake_timeout`
    now bounds each server handshake from the client's first Initial; a failed or expired handshake never reaches
    `accept()`, which therefore no longer throws for one. At most 256 handshakes may be in progress; beyond 64 from
    unvalidated addresses, or when a limit is full, new clients are first sent a Retry; a validated client that
    still finds no room takes the oldest slot of the address group (IPv4 address or IPv6 /64) holding the most
    handshakes, or is refused with CONNECTION_REFUSED instead of being dropped silently.
  - Security: QUIC rejects a RETIRE_CONNECTION_ID (or PATH_RETIRE_CONNECTION_ID) for a CID whose NEW_CONNECTION_ID
    frame has not been sent yet with PROTOCOL_VIOLATION (RFC 9000, Section 19.16), and no longer retransmits a
    retired CID, so a peer can no longer make the endpoint issue CIDs and queue frames without bound by retiring
    them in a chain.
  - Security: QUIC retires a stale peer CID once while its RETIRE_CONNECTION_ID awaits acknowledgement, instead of
    once per stale NEW_CONNECTION_ID frame, and closes with CONNECTION_ID_LIMIT_ERROR when a peer leaves more than 32
    retirements on one path unacknowledged (RFC 9000, Section 5.1.2).
  - Security: QUIC answers only the last PATH_CHALLENGE of a packet, and on a validated path sends the PATH_RESPONSE
    under congestion control and pacing, so a packet full of challenges no longer draws one padded datagram per
    frame.
  - Security: out-of-order QUIC STREAM data is limited to 8192 fragments per connection rather than per stream, and
    data that continues a waiting fragment extends it, so one-byte frames at scattered offsets can no longer hold
    tens of megabytes of heap per connection.
  - Security: QUIC buffers at most 128 KiB of CRYPTO data at the Initial and 1-RTT levels (2 MiB at Handshake, for
    certificate chains), so a ClientHello is capped at 128 KiB as over TCP, and at most 256 out-of-order CRYPTO
    fragments per level; beyond either the connection closes with CRYPTO_BUFFER_EXCEEDED. CRYPTO data left at a
    level when TLS moves to the next keys, or arriving there afterwards, is a PROTOCOL_VIOLATION (RFC 9001,
    Section 4.1.3).
  - Security: with qlog enabled, packets dropped before authentication, and replayed duplicates, no longer add
    tuples to the trace, and unauthenticated drop events are rate-limited, so spoofed junk cannot grow a trace
    without bound.
  - QUIC servers discard every client Initial carried in a datagram under 1200 bytes, not only the first one
    (RFC 9000, Section 14.1).
  - QUIC reports a Retire Prior To above the sequence number of a NEW_CONNECTION_ID or PATH_NEW_CONNECTION_ID frame
    as FRAME_ENCODING_ERROR (RFC 9000, Section 19.15) instead of PROTOCOL_VIOLATION.
  - QUIC updates 1-RTT keys after 2^21 packets, once an acknowledgement allows it, and closes with
    AEAD_LIMIT_REACHED at 2^22 packets when it never does, instead of failing the forced key update with
    INTERNAL_ERROR (RFC 9001, Section 6.6).
  - Security: TLS caps a ClientHello or ServerHello at 128 KiB on the session and handshake engine paths, as
    `inspect_client_hello` already did; other handshake messages keep the 2 MiB limit that certificate chains need.
    A server session now decrypts an ECH ClientHello once instead of twice.
  - A TLS server that did not accept ECH now ignores a re-encrypted ECH payload in the second ClientHello after
    HelloRetryRequest (RFC 9849, Sections 6.1.5 and 7.1.1) instead of failing with `illegal_parameter`, so a client
    with a stale ECHConfig receives `retry_configs`. Every other extension must still match the first ClientHello.
  - Security: a TLS server that rejects 0-RTT derives the trial-decryption epoch once instead of for each skipped
    record.
  - Security: Brotli certificate decompression memory is bounded by the declared length: a stream whose window or
    tables would need more than about twice that length plus 3 MiB fails with `bad_certificate` instead of
    allocating up to 16 MiB.
  - Security: a ClientHello that allows TLS 1.2 now lists `rsa_pkcs1_sha256` and `rsa_pkcs1_sha384` last in
    signature_algorithms, and every TLS 1.2 client rejects a ServerKeyExchange signed with a scheme its ClientHello
    did not offer with `illegal_parameter` (previously only templates enforced this).
  - Security: more than 32 empty records or compatibility ChangeCipherSpec records in a row, or more than 32
    KeyUpdates without application data between them, now fail with `unexpected_message`, as in BoringSSL and
    OpenSSL.
  - TLS sends the RFC 8446 alerts: `unexpected_message` for an authenticated record with no non-zero octet, an
    unknown inner content type, an empty handshake or alert, or a protected record with another outer type (was
    `bad_record_mac`); `missing_extension` for a TLS 1.3 ServerHello without key_share (was `internal_error`);
    `illegal_parameter` for a non-empty certificate_request_context (was `unexpected_message`);
    `unexpected_message` for early data beyond the accepted or skipped limit (was `decode_error`).
  - A ClientHello with pre_shared_key but no psk_key_exchange_modes now fails with `missing_extension` (RFC 8446,
    Section 4.2.9) instead of falling back to a full handshake, and a second ClientHello after HelloRetryRequest may
    drop PSK identities but not change or add them (`illegal_parameter`).
  - Security: the 0-RTT single-use record keeps a ticket only until a replay of its ClientHello would fail the
    ±10 s age check (at most 20 s) instead of until the ticket expires, so a full record (65,536 tickets) recovers
    within seconds rather than refusing early data for up to 7 days. Early data stays single-use (RFC 8446,
    Sections 8.2 and 8.3).
  - A TLS server caches its 32 most recent CompressedCertificate bodies (up to 4 MiB) instead of compressing on
    every handshake.
  - Security: pins (`certificate_pin`, `spki_pin`) and `verify_peer` now also require the peer leaf to be within its
    validity period (`bad_certificate`), as resumption already did.
  - **Behavior change:** a TLS client with a pin or `verify_peer` and an empty peer name now throws
    `std::invalid_argument` unless the new `tls::config::allow_empty_peer_name` is set; previously an empty name
    silently skipped the name check. See the [migration guide](docs/migration/0.6-to-1.0.md#tls).
  - Document that `request_ocsp` is soft-fail: a server without a staple is accepted, and must-staple is not
    enforced.
- One-shot HTTP/3 calls send their QUIC CONNECTION_CLOSE before they complete. `http3::async_exchange` and
  `async_get`, the HTTP/3 URL calls (also through a `masque://` proxy, whose connection they now close gracefully),
  `serve_connection`, `serve_for_handoff` after a rejection and `http3::connection::close_gracefully()` return once
  the packet has been written to the socket, after at most a 100 ms linger. The close used to be only queued, so a
  context that stopped right after the call (a `pace::run` entry returning) never sent it and the peer waited for its
  30-second idle timeout. `quic::connection_base::close()` keeps its semantics, and its documentation now says that
  it only queues the packet. Through `masque://` the inner close travels as an HTTP Datagram that can reach the
  proxy in the same read as the reset of its CONNECT-UDP stream. The HTTP/3 session handled that reset first and
  discarded the datagram, and the cancelled relay dropped datagrams it had already received, so the origin still
  waited. HTTP/3 now delivers a datagram that arrives with its stream's reset or end, or the connection's close,
  before the stream ends, and the `connect_udp` relay sends what it has received within a 100 ms linger. A proxy
  farther than the linger could not drain in time either: the call gave up on `close_gracefully()` and never sent
  the outer close, so the proxy waited too. `close_gracefully()` now closes at once when it is cancelled, by a
  deadline for instance, and still waits up to 100 ms more for the CONNECTION_CLOSE to be written. An HTTP/3 server
  also delivers datagrams that arrived in the same read as the peer's CONNECTION_CLOSE before it ends the handlers.
- The HTTP/3 server ignores a client's `SETTINGS_ENABLE_CONNECT_PROTOCOL`, as the HTTP/2 server does, and still
  rejects a value above 1. It used to close the connection with H3_SETTINGS_ERROR, so picoquic clients, which send
  the setting, could not connect.
- `proxy::connect_udp_template` rejects a pattern with no separator between its variables that an expanded host or
  port never contains, such as `{target_host}{target_port}`: such a path splits in more than one place, so a parsed
  target could expand to a path that no longer parses. Found by fuzzing.
- On Windows, where environment names ignore case, `proxy::chain::from_environment` also ignores `http_proxy` while
  `REQUEST_METHOD` is set: there it reads the CGI-controlled `HTTP_PROXY` (httpoxy, CVE-2016-5385).

## 1.0.0-beta.3 — 2026-12-04

Third beta: the APIs downstream proxy and VPN projects asked for, before the P10 API freeze. `pace::crypto` adds the
hashes, MACs, ciphers, key exchanges and raw Ed25519 that Shadowsocks, VMess, WireGuard, IKEv2 and REALITY need, with
older algorithms under `pace::crypto::legacy` (#40). TLS clients can send a browser's ClientHello from versioned
Chrome, Firefox, Safari, iOS and Edge presets and rewrite it in a hook before it is sent (#38), and TLS can hand the
transport back at a record boundary with the bytes it has read but not decrypted (#39). Every module builds for
Android and iOS, and the `pace` package installs there (#42).

- Let native TLS clients send a browser's ClientHello: `tls::config::fingerprint` takes a declarative
  `tls::client_hello_template` (cipher suites, ordered extensions, GREASE positions, Chrome-style permutation),
  checked against the configuration when the client starts. Add versioned presets in `tls::fingerprints`
  (`chrome_155`, `chrome_133`, `chrome_131`, `firefox_148`, `safari_26_3`, `safari_16_0`, `ios_14`, `edge_106`)
  and moving `chrome`, `edge`, `firefox` and `safari` aliases, with data from uTLS. A template's ALPN list is for
  reference: the client sends `config.alpn`, which must be set when the template lists protocols. Templates that
  offer certificate compression codecs the build cannot decode are rejected with a message naming the
  `certificate_compression` build option, and templates offer a PSK only with `psk_dhe_ke`. Clients answer a
  server that negotiates ALPS with their own settings, ignore solicited OCSP and certificate timestamp answers and
  answers to other extensions they sent without interpreting them (such as trust anchor IDs), and fail with
  `handshake_failure` when a server picks an offered TLS 1.3 suite, group or signature scheme PACE does not
  implement.
- Verify RFC 9345 delegated credentials on clients that offer `delegated_credentials` (as `firefox_148` does):
  the leaf must allow delegation, the credential must be valid for at most 7 days and its key signs
  CertificateVerify.
- Add `tls::config::finalize_client_hello`, called before each ClientHello enters the transcript. Its
  `tls::client_hello_builder` can rewrite the random and the session ID of the first ClientHello and exposes the
  key shares, their ephemeral private keys and the message with the session ID zeroed, for REALITY-style
  authentication. After a HelloRetryRequest the random and session ID are read-only.
- `certificate_compression` takes a comma-separated list of codecs, and adds zstd: for example
  `certificate_compression = "zlib,brotli,zstd"`. Clients offer and decode every listed codec; servers use the
  first one the client offers. A client rejects a CompressedCertificate with an algorithm it did not offer.
- Keep `pre_shared_key` last and drop `early_data` when a second outer ClientHello after a rejected ECH carries a
  retry cookie.
- Build every module for Android and iOS. On iOS, the system trust store asks the Security framework to evaluate
  chains that the store's own roots do not anchor, and DNS reads the active network's servers through libresolv.
  On Android, the system trust store reads the system CA directory without the CAs the user disabled (user-installed
  CAs are not trusted, as for applications targeting API 24), and DNS lookups that need system
  servers fail with `std::errc::not_supported` until the application supplies them. CI compiles all protocols for
  both platforms and links a package consumer.
- Add `dns::set_system_servers()` to replace the platform's DNS servers for resolvers without `options.servers`,
  including those PACE creates internally. Android applications pass the servers from `LinkProperties`.

- Let TLS leave the record layer at a record boundary: `tls::stream::read_record()` reads exactly one
  application-data record, and `tls::stream::detach()` returns the transport with every byte TLS has not processed.
  `tls::session` adds `receive_record()`, `session_output::consumed` and `detach()`.

- Require canonical, non-identity, prime-order public keys for raw Ed25519 verification.
- Add constant-time BLAKE2s MAC verification for 16- and 32-byte tags and mark MAC, signature and AEAD verification results `[[nodiscard]]`.
- Return wiping buffers for HMAC, derived keys and shared secrets, clear BLAKE scratch and XChaCha20 subkeys, and derive MODP secrets at fixed width.
- Limit HKDF info to 32 KiB across both providers and keep SHA-2 expansion subject to the provider's HKDF checks.
- Wipe discarded bytes during `secret_buffer` mutations and store MODP exponents in OpenSSL's secure heap when enabled.
- Install the vendored BearSSL, BLAKE2 and BLAKE3 licences with the crypto library.
- Apply the same XChaCha20 input limits on both providers before processing the packet.
- Consume CFB128, hash and HMAC contexts after provider update failures. Document retryable size errors and fresh, unpredictable CBC and CFB128 encryption IVs.

- Add provider-independent crypto for proxy and VPN protocols, including SHA-512, BLAKE2 and BLAKE3,
  incremental hash and HMAC, HKDF, AES block and CBC, XChaCha20-Poly1305, IKE MODP and ECP exchanges,
  and raw Ed25519. Expose SHA-1, MD5, PBKDF2-HMAC-SHA1 and AES-CFB128 in `pace::crypto::legacy`.

## 1.0.0-beta.2 — 2026-12-04

Second beta: PACE runs on its own protocol engines and finishes the gateway and performance work (P9). QUIC,
HTTP/2, HTTP/3 and TLS over TCP use PACE's implementations; ngtcp2, nghttp2, nghttp3 and libssl are removed, and
OpenSSL's libcrypto or AWS-LC only supplies cryptographic primitives. The gateway adds HTTP/2 and HTTP/3 upstreams, a
shared SOCKS5 port and split-mode ECH. Linux sockets can complete through io_uring and Windows sockets through IOCP,
and native QUIC batches datagrams with UDP segmentation offload and paced bursts. The `pace` package now comes from
[repo-xmake](https://github.com/TabNahida/repo-xmake). Same-host comparisons with nginx, H2O, ngtcp2, quiche, MsQuic
and OpenSSL are in [Comparisons](docs/performance/comparisons.md).

- Publish the `pace` package recipe for every release in [repo-xmake](https://github.com/TabNahida/repo-xmake) and
  remove the package recipes from this repository. Add `tab-repo https://github.com/TabNahida/repo-xmake.git`
  instead of the PACE repository.
- Add the package config `cxxstandard` (`cxx20`, `cxx23`, `cxxlatest`) so applications can build PACE with their
  own C++ standard.
- Publish same-host HTTP, QUIC and TLS comparisons with pinned CPUs, raw trials and reproduction scripts.
- Add ngtcp2 to the HTTP/3 and QUIC comparisons and rerun both workloads with the updated PACE transport.
- Add quiche 0.28.0 to the same-host QUIC and HTTP/3 comparisons.
- Reduce HTTP/3 receive-loop work and avoid allocations for consecutive QUIC ACK ranges and single-chunk receive queues.
- Coalesce adjacent unread QUIC stream fragments into bounded chunks and release unread data and flow-control
  credit on local reset.
- Admit HTTP/3 control and QPACK streams independently of the pending request queue.
- Publish the HTTP/3 server comparison with v0.6.1 and nginx, including CPU profiles and UDP datagram counts.
- Reuse small coroutine frames on the running context's thread, with a 128 KiB cache limit. Preserve extended
  alignment with compiler support for aligned allocation, and bypass the pool in sanitizer builds.
- Scan HTTP/1 headers with NEON or SSE4.2 and parse buffered heads without a temporary copy.
- Decode HPACK and QPACK Huffman strings a byte at a time.
- Protect QUIC packets in a single buffer in the normal transport path and reduce TLS key derivation overhead.
- Preserve QUIC migration credit when packet construction or protection fails.
- Allow QUIC's pacer to accumulate up to one initial congestion window of send credit, reducing scheduling overhead on bulk streams.
- Bound queued QUIC 1-RTT packets to 12,000 bytes per path during UDP stalls, check congestion against
  the protected size including ACKs, and limit PTO exemptions to the selected probes.
- Keep queued QUIC packets on their original UDP binding across rebinds and let other sockets send while one
  writer is blocked.
- Retain blocked PTO probes until admission, skip reset stream data in probes, and invalidate queued Initial
  packets when the client discards its keys.
- Use the protected packet size when arming QUIC send timers and keep deferred retry wakeups.
- Recheck the QUIC congestion window before UDP submission and requeue reliable frames when it shrinks.
- Reject QUIC ACKs for packets still awaiting UDP submission or present in the recent local rejection history.
- Requeue reliable QUIC frames and clear old queue backpressure on migration. Preserve validation responses
  on UDP bindings that remain open.
- Fit QUIC Initial CRYPTO fragments around Retry tokens and bound retries when the minimum datagram cannot be sent.
- Reset deferred QUIC PTO probes when Version Negotiation restarts the handshake.
- Start QUIC path MTU probe attempts at submission and use definitive local size errors to narrow the search.
- Bound QUIC packet-number gap history and release UDP queue wait registrations when connections stop.
- Trim older QUIC Initial ACK ranges when a long Retry token leaves too little payload space.
- Recheck QUIC loss deadlines at UDP submission when another binding delivered a newer packet first.
- Cancel stale QUIC candidate writes after activation even when another candidate is already probing.
- Ignore ECN feedback from QUIC ACKs that cover pruned packet-number history while settling verified sends.
- Preserve completed HTTP/3 responses when stopping a CONNECT-UDP relay resets its HTTP/2 tunnel stream.
- Share an application-owned UDP socket with QUIC using `quic::io::injected::share(socket)`. Both sources wait
  for the same send permit.
- Enable the QUIC transport benchmark on macOS and run the HTTP gateway benchmark from exported source trees.
- Send trailer-free buffered HTTP/1 proxy replies up to 16 KiB in one write after forwarding any informational
  heads. Send larger bodies from their original buffer. Avoid temporary allocations in the usual keep-alive
  and upstream-selection paths.
- Close HTTP/1 connections when a buffered proxy write fails. Allow one explicit `body_writer::finish()`
  call after a successful buffered reply, and preserve the public writer layout.
- Reduce request and reply moves when forwarding buffered HTTP/1 proxy exchanges.
- Remove response `Content-Type` before forwarding or caching when an origin names it in `Connection`.
- Validate the backend of every PACE gateway benchmark worker and discard CPU and memory measurements when a
  frontend process snapshot is incomplete or changes. Scope revision and source hashes to the measured checkout,
  and record the QUIC baseline probe's transport settings.
- Pin and record gateway benchmark transport settings per binary, sample frontend CPU before the load
  generator tears down connections, and use the measured checkout's metadata in the outer baseline report.
- Let the Linux gateway benchmark pin the frontend, each origin and the load generator to separate CPU
  sets, and record those sets with each trial.

- Use Linux io_uring socket completions for TCP and UDP, with multishot accepts where supported, operation-level readiness fallback, and epoll when ring setup fails.
- Use overlapped socket I/O on the Windows IOCP backend. Complete cancellations before releasing socket buffers.
- Batch native Linux QUIC datagrams and use UDP segmentation and coalescing when supported.
- Release in-flight credit and repacketize reliable QUIC frames when the writer rejects a datagram locally.
- Use Linux splice for plain HTTP/1 upgrade tunnels and unthrottled SOCKS5 TCP relays.
- Preserve ciphertext when a read over a plain SOCKS5 tunnel is cancelled, and switch Linux splice relays to copying at TCP urgent marks.
- Keep pending socket requests alive through shutdown and report lost io_uring completions. Reject inherited io_uring contexts after `fork()`.
- Use request-scoped release notifications for experimental `PACE_TCP_ZEROCOPY=uring` sends. Other sockets use ordinary sends.
- Handle synchronous IOCP success inline, including TCP sockets configured by `pre_connect` hooks. Preserve UDP truncation flags and finish processing dequeued IOCP batches after errors.

- Report cancellation when a pending TCP write resumes after the stream closes, even if readiness or a socket
  completion has already queued its resumption.
- Fix HTTP/1 request handling in GCC builds, including on shared gateway listeners.
- Restore Windows builds of the OpenSSL and AWS-LC certificate validation code.
- Finish in-flight HTTP/2 pool writes before closing the TLS transport.
- Enforce level 2 certificate strength for both peers and OCSP responders on OpenSSL and AWS-LC.
- Verify received OCSP staples with pins and callbacks, and use the selected virtual host's staple in TLS 1.2.
- Send `close_notify` before exhausting a TLS 1.2 AES-GCM key and report the limit on further writes.
- Offer and accept TCP TLS early data only for HTTP/1.1. Drive early flights concurrently on duplex transports.
- Preserve fatal alerts behind pending TLS writes and report a failed ECH outer authentication as a certificate error.
- Cache authenticated ticket chains under the current trust policy and use a full handshake if a cached certificate fails.
- Apply the SNI-selected host's TLS version and support optional client authentication with `request_client_certificate`.
- Inherit compatible TLS policy for direct and upgraded HTTP/3, including client credentials.
- Isolate in-process libssl peers and diagnostics behind the `libssl_test_peers` test build option.

- Use PACE TLS 1.2 and 1.3 for TCP and QUIC. Configure both with `tls::config` and use `tls::stream`
  on TCP and other byte streams. Remove `tls::context`, `tls::native_stream`, `native_tls` and libssl
  linkage from PACE libraries and packages.
- Use `gateway_options::tls` for local TLS termination, including shared-mode ECH and split-mode ECH backends.
- Apply DoH TLS settings directly to the shared TLS configuration, including client certificates.

- Build QUIC, HTTP/2 and HTTP/3 with PACE's own engines. Remove the backend selection options and the ngtcp2,
  OpenSSL QUIC, nghttp2 and nghttp3 engines. QUIC and HTTP/3 enable PACE TLS 1.3 automatically.
- Configure QUIC credentials, trust and ALPN with `tls::config` and tune the transport with
  `quic::transport_options`. Set `http3_tls` for the unified HTTP client's HTTP/3 connections.
- Send QUIC through CONNECT-UDP using injected packet I/O. Set `proxy::chain::quic_transport` for the outer
  MASQUE connection.
- Support client-certificate authentication in PACE TLS 1.2 and 1.3, including mutual TLS over HTTP/3.
- Omit client credentials when opportunistic DoH or DoQ retries without server verification.
- Carry HTTP/3 through IPv6 MASQUE hops and wait for outer path MTU discovery within the proxy request deadline.
- Apply QUIC transport settings and shared address-validation tokens to HTTP/3 URL calls and the unified client.
- Keep the original engine configuration when installing published alpha and beta.1 packages.
- Reject removed backend options before installing packages.
- Report malformed PEM and mismatched file credentials as `std::system_error` with `protocol_error`.
- Allow concurrent TLS reads and writes over full-duplex transports.
- Use HTTP/2 over TLS or cleartext and HTTP/3 upstreams in the reverse proxy, with stream-aware pooling,
  GOAWAY retries, duplex bodies and trailers.
- Apply independent inactivity and lifetime limits to gateway streams after the response head.
- Finish complete HTTP/2 and HTTP/3 responses after an upstream stops the upload.
- Count live tunnels in upstream load, try other eligible origins on saturation, and preserve healthy
  sessions across stream resets and QUIC credit waits.
- Forward bounded informational responses across HTTP/1.1, HTTP/2 and HTTP/3.
- Preserve HEAD and 304 representation lengths and apply response limits independently of uploads.
- Forward extended CONNECT to HTTP/2 and HTTP/3 upstreams and bridge WebSocket handshakes to HTTP/1.1.
- Forward extended CONNECT rejection bodies and trailers.
- Serve SOCKS5, HTTP/1.1, HTTP/2 prior knowledge and HTTPS on one PROXY-aware TCP listener.
- Route split-mode ECH by inner or outer SNI and forward client addresses to TLS backends with PROXY protocol.
- Bound incomplete first HTTP request heads and silent ECH backends on shared listeners, and skip rejected
  early records on ECH retry.
- End `http3::serve` with `timed_out` when its own deadline expires. It used to retry `accept` without
  suspending, which kept the thread busy and never returned.

## 1.0.0-beta.1 — 2026-12-02

First beta: native HTTP/3, automatic HTTP/3 upgrades, encrypted DNS and MASQUE (P8). HTTP/3 runs on PACE's own frame
engine and dynamic QPACK by default, with nghttp3 kept as an option, and carries duplex streams, extended CONNECT and
WebSocket. The unified HTTPS client discovers HTTP/3 through Alt-Svc and DNS HTTPS records and races QUIC against
TCP. DNS adds DNS over HTTPS and DNS over QUIC. HTTP Datagrams and CONNECT-UDP proxy UDP, DNS and QUIC over HTTP/3,
HTTP/2 and HTTP/1.1. See the [CONNECT-UDP guide](docs/guides/connect-udp.md).

- Send HTTP Datagrams over HTTP/3 QUIC DATAGRAM or RFC 9297 capsules, with capsule tunnels for HTTP/1.1 and HTTP/2.
- Proxy UDP and DNS using CONNECT-UDP, serve authorized UDP sessions from the HTTP router, and carry HTTP/3 origin traffic through a MASQUE tunnel.
- Expose QUIC DATAGRAM on the ngtcp2 backend.
- Authorize resolved CONNECT-UDP destinations, normalize numeric targets, and release HTTP/2 and HTTP/3 stream slots when a UDP session ends.
- Route HTTP/1.1 absolute-form requests by URI authority and path, and accept comma-separated CONNECT-UDP template variables and ports with leading zeros.
- Validate Capsule-Protocol parameters and CONNECT-UDP Context IDs, skip large unknown capsules, and report malformed capsules to datagram receivers.
- Preserve HTTP/3 CONNECT rejections with a body, reset streams that receive datagrams without datagram semantics, and exclude GOAWAY cleanup from the peer reset budget.
- Pin the loopback bridge to the inner QUIC socket, check both directions before tunneling QUIC, and let ngtcp2 discover intermediate path MTUs.

- Use native HTTP/3 and dynamic QPACK by default. Select `http3_backend = "nghttp3"` to retain nghttp3.
- Stream HTTP/3 request and response bodies concurrently on a shared connection, and open CONNECT and WebSocket tunnels.
- Route HTTP/3 by authority and QUIC SNI, returning 421 when they select different virtual hosts.
- Drain HTTP/3 connections with GOAWAY, schedule responses by RFC 9218 priority, and bound per-connection buffering and peer resets.

- Deliver HTTP/3 response FINs during GOAWAY drain and finish one-shot uploads unless the peer requests a stop.
- Preserve early HTTP/3 responses after `STOP_SENDING(H3_NO_ERROR)` and expose retryable HTTP/2 and HTTP/3 refusals as `http::request_refused`.
- Cancel HTTP/2 and HTTP/3 handlers on request reset and retain their body budget until they exit.
- Send `H3_REQUEST_CANCELLED` for an abrupt HTTP/3 WebSocket shutdown and reject trailers on established CONNECT streams.
- Enforce HTTP/3 priority stream limits, reserve a turn for waiting low-urgency responses, and normalize push ID errors.
- Apply decoded QPACK limits before copying fields, reject acknowledgments for unwritten inserts, and confine local blocked-byte exhaustion to the affected stream. The nghttp3 fallback uses static QPACK in both directions.

- Discover HTTP/3 alternatives through Alt-Svc and DNS HTTPS records in the unified HTTPS client.
- Race QUIC and TCP/TLS handshakes, reuse the winning protocol and back off after QUIC failures.
- Add DNS over HTTPS GET and POST over HTTP/2 and HTTP/3, with bootstrap addresses, connection reuse and HTTP freshness limits.
- Add DNS over QUIC with a stream per query, connection reuse and opt-in replay-safe early data.
- Add peer verification status accessors to TLS and QUIC client contexts.
- Preserve applicable TCP TLS trust on automatic HTTP/3 upgrades and require ECH when all usable HTTPS records advertise it.
- Honor DNS HTTPS bindings for TCP, probe HTTP/3 after backoff, and handle combined Alt-Svc clear and misdirected HTTP/3 routes.
- Bound HTTP/3 setup and retry eligible requests on TCP when QUIC fails.
- Race DoH transports, honor client certificates and TLS version selection over HTTP/2, and retry failed background bootstrap lookups.
- Retry DoQ peer closes during stream opening and retire connections that omit FIN after a complete response.
- Preserve buffered uploads on eligible HTTP/3 retries and retry an explicitly refused DoH query once.
- Resume queued HTTP/3 requests when acknowledgments free a stream slot.
- Fix static linking of HTTP/2 and HTTP/3 engines when proxy-aware URL adapters are enabled.
- Keep DNS HTTPS address hints valid through asynchronous TCP and QUIC connection setup.

## 1.0.0-alpha.6 — 2026-12-02

Sixth pre-release: HTTP semantics, native HTTP/2, the proxy module and the edge gateway (P7). HTTP/2 runs on PACE's
own frame engine and HPACK by default, with nghttp2 kept as an option, and multiplexes duplex streams, extended
CONNECT and WebSocket. The proxy module adds a SOCKS5 server and SOCKS5/HTTP CONNECT client chains. The gateway
routes by virtual host, relays Upgrade and CONNECT tunnels and accepts PROXY protocol v1/v2. See the
[edge gateway tutorial](docs/tutorial/16-edge-gateway.md) and the [migration guide](docs/migration/0.6-to-1.0.md).

- Route HTTP requests by virtual host and path. TLS supports wildcard SNI and answers 421 when SNI and authority select different hosts.
- Relay HTTP/1 Upgrade and HTTP/2 WebSocket CONNECT through HTTP/1 upstreams, including ordinary upstream refusals.
- Accept classic and extended CONNECT as byte streams and let HTTP/1 handlers take over connections with their buffered bytes.
- Finish duplex HTTP/2 responses with application trailers.
- Accept trusted PROXY v1 and v2 headers on TCP listeners and forward them to gateway or SOCKS upstreams.
- Pool HTTP connections by origin and proxy route. HTTPS proxy hops can negotiate HTTP/2 CONNECT.
- Avoid colliding with a local UDP listener when the Windows DNS resolver selects a random source port.
- Fix xmake package linking for the shared HTTP router and HTTP/2 proxy support.
- Give reverse proxy tunnels independent idle, lifetime and concurrency limits. Keep upstreams available after refused upgrades.
- Route classic CONNECT by TLS SNI or the default virtual host and require an explicit destination port on HTTP/2.
- Serve HTTP/1 and HTTP/2 over TLS inside CONNECT tunnels and allow established HTTP/2 tunnels to exceed HTTP body limits.
- Report HTTP/2 peer resets to tunnel I/O as connection resets and send CONNECT_ERROR on server tunnel transport failures.
- Retire idle proxied HTTP/1 connections on EOF and retry an idempotent request once after an early failure on a reused connection.
- Send authenticated absolute-form HTTP/1 requests to HTTP proxies for cleartext origins and reuse proxy connections across origins.
- Read PROXY headers on each accepted connection so a slow header cannot block new accepts.
- HTTP/2 servers drain accepted requests after reaching the connection quota and refuse new streams with `REFUSED_STREAM`.
- HTTP/2 clients multiplex buffered requests up to the stream limit and honor raised body limits on HTTPS upgrades.
  Servers use `REFUSED_STREAM` when the aggregate request-body budget is exhausted before dispatch.
- HTTP/2 graceful close sends GOAWAY after the last streamed response is consumed. Completed server exchanges
  survive a TCP reset during shutdown after a graceful peer GOAWAY.
- HTTP/3 batches available QUIC input for streaming handlers, reducing ACK waits during streamed uploads and echoes.
- TLS shutdown preserves the socket error code when TCP I/O fails.

- HTTP/1, HTTP/2 and HTTP/3 support an optional per-direction total for streamed bodies. HTTP/2 WebSocket
  tunnels can exceed the buffered-body limit, and an incomplete WebSocket close handshake cancels the tunnel.
- HTTP/2 advertises larger configurable receive windows, returns streaming credit on consumption or discard,
  and bounds buffered request bodies across a server connection. Oversized bodies and invalid trailers reset only their stream.
- HTTP/2 sends bodyless streaming response heads while uploads continue, completes zero-credit uploads and
  trailers, and prevents queued requests from opening after GOAWAY. Closing a retired connection cancels its driver.
- HTTP/2 bounds queued control output and counts peer-induced resets. The native engine validates request URI
  components, applies HPACK table limits at SETTINGS acknowledgment, and gives waiting DATA streams a turn.
- HTTP/2 and HTTP/3 join Cookie fields and preserve the never-indexed flag when receiving and forwarding fields.
- HTTPS pools redistribute queued requests after an HTTP/1 ALPN selection. One-shot HTTPS upgrades apply trailer
  limits and the requested close policy.

- HTTP/2 uses PACE's frame engine and HPACK by default, with bounded field sections, control-frame limits,
  SETTINGS timeouts and RFC 9218 response priorities. Select `http2_backend = "nghttp2"` to use nghttp2.
- `http2::connection::request()` multiplexes buffered and duplex streaming requests on one connection.
- HTTP/2 supports extended CONNECT and carries WebSocket client and server streams on the same connection.
- HTTPS connection pools and one-shot URL helpers offer HTTP/2 by default when it is built alongside HTTP/1.
  They retain HTTP/1 keep-alive when the peer selects HTTP/1.
- Native QUIC includes the peer's maximum ACK delay in ECN validation before handshake confirmation.

- The shared HTTP router accepts streaming handlers that read request chunks while writing a response over HTTP/1, HTTP/2 or HTTP/3.
- `http::client` pools connections by origin, with HTTP/1 keep-alive and independent HTTP/2 and HTTP/3 streams. URL helpers accept an explicit protocol. The connected TCP client is now `http::connection_client`.

- HTTP handler adapters retain plain coroutine callables and streaming request references through completion.
- HTTP/1 `serve` and `serve_connection` accept shared handlers with `server_options`. Streaming routes apply
  the request deadline to reads and the write deadline to the response. Early replies close gracefully with
  unread input.
- HTTP/1 clients read responses while uploading and retire connections after early final responses or unsolicited
  data. The shared pool watches idle HTTP/1 connections for EOF and enforces a configurable idle timeout and cap.
- HTTP/2 and HTTP/3 isolate stream failures and cancellation, let accepted requests finish after graceful GOAWAY,
  and send each URL's own authority on pooled requests. HTTP/2 also interrupts writes stranded by EOF and
  exhausted flow credit.

- HTTP messages use an ordered, case-insensitive `header_map` for headers and trailers across all three protocols.

- Serve SOCKS5 CONNECT, BIND and UDP ASSOCIATE with access policies, rate limits and optional Kerberos message protection.
- Route TCP, TLS, WebSocket and HTTP clients through SOCKS5 or HTTP CONNECT chains. HTTP/3 uses SOCKS UDP associations.
  [Proxy reference](docs/reference/proxy/README.md)
- Replay a shared listener’s pre-read bytes when handing a connection to the HTTP/1 server.
- Require loopback for unauthenticated SOCKS5 listeners that lack an authorization policy, with explicit opt-in
  for an open relay. Apply policy to numeric destinations after rewrites and DNS and normalize mapped IPv4 addresses.
- Learn a SOCKS5 UDP source only after forwarding an authorized datagram. Support attaching the client socket
  that declared its endpoint, and bound the packet count and wire size of each send through nested UDP tunnels.
- Release SOCKS5 BIND listeners on control disconnect and reclaim cancelled rate-limit waits.
- Keep SOCKS5 TCP relays open while they wait for a user's rate limit. Drop excess UDP datagrams at the backlog limit.
- Apply SOCKS5 stage deadlines from the first operation through the reply and enforce handshake frame limits
  on writes. Allow authenticated UDP gaps and reordering under Kerberos while rejecting replays.
- Accept reordered Kerberos-protected SOCKS5 UDP packets on Windows by using the SSPI confidentiality-only
  context option and checking authenticated RFC 4121 sequences in a replay window.
- Share one deadline and cancellation token across proxied WebSocket tunnel setup and Upgrade.
- Match numeric `NO_PROXY` rules by address value and validate complete HTTP CONNECT response heads.
- Accept HTTP CONNECT status lines that end immediately after the status code.
- Read HTTP CONNECT responses with bounded stack use and preserve tunnel bytes received with the response head.
- Native QUIC includes the peer's maximum ACK delay in ECN validation before handshake confirmation.

- Applications install PACE as an xmake package: this repository is also a package repository, and each module is
  a config of the `pace` package (`add_requires("pace", {configs = {tls = true}})`, then `add_packages("pace")`).
  The documentation no longer asks applications to include a checkout or name `pace_*` targets.
  [Package configs](docs/reference/build-options.md#package-configs)
- The C++ named module interfaces of disabled modules no longer need those modules' headers, so `import pace`
  works from an installed package.
- The ngtcp2 QUIC backend no longer stops sending stream data until the 30-second idle timeout when its pacing
  deadline passes between two writes of one flush. Transfers stalled this way failed with `ERR_IDLE_CLOSE`.
- The ngtcp2 QUIC backend sends the raised stream and connection limits when an application releases a stream
  that has already closed. A peer waiting to open a stream no longer idles out with `ERR_IDLE_CLOSE`.

## 1.0.0-alpha.5 — 2026-12-01

Fifth pre-release: the native QUIC transport (P6). The opt-in engine (`--quic_backend=native`) runs QUIC v1/v2
on the PACE TLS 1.3 engine and PACE UDP sockets, with migration, multipath, DPLPMTUD, ECN and qlog. The ngtcp2 and
OpenSSL backends are unchanged. See the [QUIC reference](docs/reference/quic/README.md#transport).

- Add the opt-in native QUIC v1/v2 backend. It runs the PACE TLS 1.3 handshake over PACE UDP sockets,
  supports Retry, replay-protected early streams and RFC 9221 DATAGRAM, and exposes per-connection
  congestion policies and transport statistics. Native listeners can issue routable QUIC-LB CIDs and
  rotate their routing configuration while serving existing connections. Native clients and listeners can
  record per-connection qlog traces to files, streams, or callbacks using `trace::qlog`.
  Native clients can migrate open streams to a validated UDP path. Servers handle NAT rebinding
  automatically, and qlog correlates path validation and migration events with their address tuples.
  Native DPLPMTUD adjusts STREAM and DATAGRAM payloads to the active path. The current UDP payload
  limit is available in transport statistics, and qlog records MTU probes and estimates per tuple.
  Native QUIC validates ECT(0) on each active path, reports ACK_ECN counters, and delivers validated
  CE feedback to congestion control. qlog records each ECN state transition and its cause.
  Native peers can negotiate RFC 10069 and independently validate additional paths. qlog records
  path IDs, validation results and path-specific control frames. STREAM and DATAGRAM sends support minimum-RTT and
  primary/backup scheduling with independent per-path recovery. A surviving path carries outstanding
  reliable frames after a failure. qlog records scheduling and failover decisions.
  [QUIC reference](docs/reference/quic/README.md#transport)
- Native listeners on a wildcard address reply from the local address each datagram reached, including Retry,
  version negotiation, stateless resets and extra paths. A send failure on the shared port no longer closes the
  listener, and Windows sockets ignore the ICMP port-unreachable reports of departed peers.
- Native QUIC bounds 0-RTT by the remembered transport parameters rather than the server's TLS `max_early_data`
  (also for the ngtcp2 backend with native TLS). Native listeners reject unusable TLS settings at construction.
- The native transport coalesces queued frames into shared packets and carries pending 1-RTT ACKs on data
  packets. It interoperates with quic-go, ngtcp2, quiche, msquic and picoquic in the upstream interop runner;
  the remaining failures are attributed to the peers. [Results](tests/interop/quic/results/2026-12-01-ci.md)

## 1.0.0-alpha.4 — 2026-11-29

Fourth pre-release: the native DNS stack (P5). The built-in resolver replaces c-ares and adds typed records,
a shared cache, search-list handling, Happy Eyeballs connects and DNS over TLS. See the
[DNS reference](docs/reference/dns/README.md).

- The [native DNS resolver](docs/reference/dns/README.md) replaces c-ares, supports concurrent record queries,
  caches positive and negative answers across runtime workers, and reuses TCP connections for truncated replies.
  Concurrent cache misses share one upstream query across workers with independent caller deadlines.
  TCP fallbacks support pipelining and close after a configurable idle interval. Hostname TCP connects and
  HTTP/1, HTTP/2 and HTTP/3 URL clients race IPv6 and IPv4.
- DNS over TLS on the native TLS engine defaults to strict authentication and offers an explicit opportunistic
  profile. DoT reuses connections, pads queries and honors EDNS0 keepalive. Set `dns::options::tcp_only` for
  direct plaintext TCP.
- DNS queries expose typed A, AAAA, CNAME, PTR, TXT, MX, SRV, HTTPS and SVCB records. HTTPS and SVCB expose
  ALPN, port, IP hints and the ECH configuration list. The decoder validates compression and record lengths.
- **DNS behavior change:** lookups using system servers now honor the search list and `ndots`. Use a trailing dot
  for an exact name. The default retry count can inherit the system setting. Hosts entries take precedence over
  search domains. Localhost names resolve to loopback and onion names return NXDOMAIN locally.
  Dual-stack connects race addresses of the same search candidate. A successful address lookup can return
  while the other family is retrying. Plaintext DNS retries without EDNS when a server rejects the extension.
- **DNS source compatibility:** use named fields in code that previously unpacked `dns::options` with a
  three-member structured binding.
  [Migration guide](docs/migration/0.6-to-1.0.md)
- Dual-stack DNS lookups now refresh a slow address family after returning the available addresses. Cache hits
  report the remaining lifetime, and randomized wire queries preserve the application's name casing.
- The resolver replaces stalled TCP pipelines, ignores unrelated UDP headers, accepts compressed SRV targets
  and escaped label characters, and ignores SVCB AliasMode parameters and malformed unrelated record data.
  DoT rejects trailing dots in authentication names at configuration time.
- Windows DNS discovery uses the global search list and primary DNS suffix, filters legacy site-local
  placeholders and deduplicates servers. Linux falls back to `/dev/urandom` when `getrandom` is unavailable.

## 1.0.0-alpha.3 — 2026-11-29

Third pre-release: the crypto provider and the native TLS 1.2/1.3 engine with ECH (P4). Everything is opt-in;
the libssl `tls::stream` is unchanged apart from how it finds platform roots. See the
[TLS reference](docs/reference/tls/README.md#configuration).

- P4 adds an opt-in native TLS 1.2/1.3 engine (`--native_tls=y`) with build-time OpenSSL and AWS-LC providers
  (`--crypto=openssl|aws-lc`). The [TLS reference](docs/reference/tls/README.md#configuration) covers configuration
  and the transport interfaces.
  - X25519MLKEM768 plus X25519 key shares by default, HelloRetryRequest with a retry cookie, KeyUpdate (TLS 1.3
    AES-GCM writers rekey automatically before the record limit), RFC 8701 GREASE in every ClientHello list and
    RFC 7685 padding.
  - Session tickets for both versions with key rotation; opt-in 0-RTT with single-use tickets and a replay hook.
    HTTP/1 and HTTP/3 servers answer unsafe methods sent early with 425 and mark the rest with
    `request.early_data`, which the gateway forwards as `Early-Data: 1`.
  - ECH (RFC 9849) for TCP and QUIC, including GREASE ECH, retry configurations, key rotation and a split-mode
    frontend, `tls::serve_ech_frontend`, that routes by the inner server name without terminating TLS.
  - `tls::config` configures TCP streams, QUIC listeners and connections, and HTTP/3 URL clients.
  - `pace::crypto` exposes the provider: AEAD, QUIC header protection, HKDF and the TLS 1.2 PRF, key exchange,
    HPKE, signatures, X.509 with OCSP staples, and credentials from PEM/DER keys (encrypted PEM with a password)
    or an external signing callback. Wycheproof vectors cover both providers.
- Both TLS stacks load platform roots from where each system keeps them: Linux distribution bundles and
  directories (or `SSL_CERT_FILE` / `SSL_CERT_DIR`), macOS anchors with admin and user trust settings, and the
  Windows ROOT store. Before, the packaged OpenSSL looked only in its own install prefix, which holds no roots.

## 1.0.0-alpha.2 — 2026-11-28

Second pre-release: the runtime and networking layer for 1.0 (P3). Byte streams share one interface in bytes,
direct clients take `client_options`, I/O can return `pace::result<T>`, and contexts gain channels, snapshots and
`pace::on`. GCC 13, Clang 16, Apple Clang 16 and MSVC 19.38 are the minimum compilers. See
[migrating from 0.6 to 1.0](docs/migration/0.6-to-1.0.md).

- Breaking: TCP, UDP and TLS direct clients now take a trailing `pace::client_options`. Pass
  `{.tls = &trust}` for a TLS configuration, `{.max_reply_size = n}` for a reply bound, or `{.context = &io}` to
  check that an async call runs on the expected reactor (`pace::on` moves work between contexts). The
  `io_context&` overloads of `tcp::connect`, `tcp::async_exchange` and `tls::connect` are gone. TLS gains blocking
  and async exact-length exchanges.
- Added `pace::file_watch` for awaitable file updates, including atomic replacement and recreation (#32).
- TCP connect/listen socket options, pre-connect hooks, TCP/UDP native socket adoption, NAT destination lookup,
  UDP packet information, batch I/O and optional UDP segmentation/coalescing (#29).
- Bidirectional relay for full-duplex byte streams, directional counts, half-close and inactivity deadlines,
  awaitable write throttling and optional Linux TCP splice. Handshaken TLS streams forward `close_notify` and
  bidirectional QUIC streams forward FIN while keeping the reverse direction open (#30).
- Upgraded ws/wss connections can use `websocket::message_stream` for duplex relay with an agreed empty-text EOF marker.
- UDP sockets support an explicit IPv4/IPv6 fragmentation policy at bind time or via `set_dont_fragment()`.
- TCP connect, accept, read and write and UDP datagram send/receive accept `pace::as_result` and return
  `task<pace::result<T>>` with the native error code, including cancellation and deadline expiry. A result task
  rethrows state misuse (`std::logic_error` other than length and argument errors) and unknown exceptions.
- Posts, timers and cancellation handlers accept move-only captures through `pace::unique_function`.
- Add cross-context communication (issue #31, `<pace/runtime/channel.hpp>`, `snapshot.hpp`, `on.hpp`):
  - `pace::channel<T>`, a bounded multi-producer, single-consumer queue owned by one context: non-blocking
    `try_send` from any thread with an `overflow_policy` (`reject` or `drop_oldest`), `co_await send()` with
    backpressure from any context, `blocking_send()` for plain threads, and `co_await receive()` on the owner.
    `close()` and the owner's shutdown wake every waiter; tokens, deadlines and `stop()` cancel waiting sends and
    receives.
  - `pace::snapshot<T>`, RCU-style publication of `std::shared_ptr<const T>` to every context of a runtime (or a
    list of contexts): `get()` reads the context's cached copy without locks or atomic read-modify-writes.
  - `co_await pace::on(context, work)` runs a task or factory on another context and resumes on the caller's,
    propagating the caller's cancellation, deadline and stop to the work.
  - `runtime::shard_index(key)` and `runtime::shard_for(key)`: a fixed key-to-context mapping.
- **Behavior change:** `task_group::cancel()` no longer makes the scope throw. The `operation_canceled` it causes in
  the body and the children is the requested outcome: the scope joins them and returns the body's value (or
  returns, for a `void` body), so "first to finish wins" works as a group the winner cancels. Cancellation of the
  enclosing operation and other exceptions still propagate; a value-returning body cancelled before producing a
  value still throws `operation_canceled`.
- `task_group::join()` closes the group as soon as it is called, even when it then throws because the group is
  already cancelled.
- Implementation helpers that were left in public namespaces when `detail` was removed are gathered into
  `entry_access`, `group_access` and `pace::http::handler_access`; the helper coroutines stay namespace-scope
  functions (`run_entry`, `scoped_operation`, `run_group_child`, `drain_group`, `invoke_shared_handler`,
  `invoke_copied_handler`, `immediate_response`) because GCC 16 cannot read class-scope coroutines back from a
  named-module interface. None of them is part of the API.
- **Breaking:** the minimum compilers are GCC 13, Clang 16, MSVC 19.38 and Apple Clang 16, each built and tested
  by the new Minimum compilers workflow; `<pace/runtime/requirements.hpp>` rejects older compilers and pre-C++20
  modes with a clear `#error`. GCC 12 miscompiles exceptions crossing coroutine suspension points.
- **Breaking:** byte streams have one interface, in bytes. TCP, TLS and QUIC streams take
  `read_some(std::span<std::byte>)` and `write_all(std::span<const std::byte>)` only (UDP:
  `send_to(std::span<const std::byte>, …)`, `receive_from(std::span<std::byte>)`; QUIC `try_read`/`try_write`
  likewise); the `char` / `std::string_view` overloads are removed. `<pace/net/buffer.hpp>` converts without
  copying: `pace::as_bytes(text)`, `pace::as_writable_bytes(buffer)`, `pace::as_text(bytes)`. Measured against the
  previous build with paired runs, TCP echo, WebSocket frames, HTTP/1 and HTTP/1 over TLS stay within 1%.
- `pace::byte_stream`, a concept for streams with `read_some`, `write_all`, `shutdown_write`, `close` and
  `context`; TCP, TLS and QUIC streams satisfy it, `pace::write` and `pace::read_exact` take any byte stream, and
  `tls::stream` runs over any byte stream (replacing `tls::tls_byte_stream`, `tls_closeable` and `tls_resettable`).
- `shutdown_write()` on TCP (FIN), TLS (close_notify, reading continues until the peer's) and QUIC streams (FIN);
  `quic::stream::close()` aborts both directions like `reset()`.
- **Breaking:** the 0.x names `pace::tcp_stream`, `pace::tcp_listener`, `pace::ipv4_endpoint`,
  `pace::listen_options` and `<pace/net/aliases.hpp>` are removed; use the `pace::tcp` names.
- A second TCP read, write or accept started while one in the same direction is suspended throws
  `std::logic_error` immediately, as UDP already did; it could otherwise take the first read's data or interleave
  its bytes with the first write.
- `tls::stream::context()` on a moved-from stream returns the context the stream belonged to instead of
  dereferencing null.
- The `pace.runtime` named module exports `blocking_call` and `operation_result`. `<pace/pace.hpp>` is installed
  with the `pace` target (now header-only, so that it installs it), which links every module the header
  includes, instead of with `pace_runtime`.
- Readiness waits on descriptors that are not sockets are supported and tested on every POSIX backend, io_uring
  included: pipes, pseudo-terminals and TUN devices (Linux `/dev/net/tun` with each `IFF_MULTI_QUEUE` queue, macOS
  `utun`, FreeBSD `/dev/tun*`). See [handles and signals](docs/reference/runtime/handles-and-signals.md) and the new
  [TUN devices guide](docs/guides/tun-devices.md).
- Add `io_context::wait_handle(HANDLE)` on Windows: awaits an event (such as Wintun's read event), process or other
  kernel object through a thread-pool wait, on both the IOCP and the WSAPoll backend. Cancellation and `stop()`
  unregister it.
- Add awaitable process signals (`<pace/runtime/signal.hpp>`): `process_signal`, `signal_set`, `wait_for_signal`,
  `deliver_signal` and `signal_name`. `SIGHUP`, `SIGINT`, `SIGTERM`, `SIGUSR1` and `SIGUSR2` on POSIX; console
  control events on Windows, and a service's stop through `deliver_signal`. Every set sees every delivery after its
  creation, deliveries between waits are kept, and the previous disposition comes back with the last set. Graceful
  shutdown is `co_await pace::wait_for_signal({interrupt, terminate}); group.cancel();`; the tutorial servers and
  chapter 9 use it.

## 1.0.0-alpha.1 — 2026-11-27

First pre-release on the way to 1.0: the library is reorganized by module, and the documentation is rewritten.
Behavior and signatures are unchanged; include paths, xmake targets and the named-module interface changed. See
[migrating from 0.6 to 1.0](docs/migration/0.6-to-1.0.md).

- **Breaking:** every module has its own directory under `include/pace/<module>/`, its umbrella header
  `<pace/<module>.hpp>` and its own static library target. `<pace/http.hpp>` is now the protocol-independent HTTP
  module (messages and routing); HTTP/1.1 is `<pace/http1.hpp>`. `<pace/networking.hpp>`, `<pace/extensions.hpp>`,
  `<pace/application.hpp>` and the `pace_extensions` / `pace_application` targets are removed.
- **Breaking:** the `pace::detail` namespace and `include/pace/detail/` are gone; internal headers live in `src/`.
- **Breaking:** one C++20 named module per library module (`pace.runtime`, `pace.net`, `pace.http`, `pace.http1`,
  `pace.gateway`, `pace.tls`, `pace.dns`, `pace.quic`, `pace.http2`, `pace.http3`, `pace.websocket`); each exports
  only its own names. `import pace;` still imports everything enabled.
- Add `pace::ascii` (`<pace/runtime/ascii.hpp>`) for case-insensitive ASCII comparison.
- Delete copy assignment from `response_cache`, `quic::listener` and `cancellation_registration`, which copied
  shared internals.
- Document every public declaration with `///` comments.
- Rewrite the documentation in English and Chinese: a 14-chapter tutorial in reading order, guides, a reference
  page per module in one template, design explanations, performance reports with their raw data, and a
  [documentation site](https://tabnahida.github.io/PACE/). The README opens with measurements generated from the
  0.6.1 baseline.
- Record a [0.6.1 performance baseline](benchmarks/results/baseline-0.6.1-macos-arm64/README.md) that later
  pre-releases are compared against.
- Switch the tests to doctest with a per-test watchdog; add libFuzzer targets for HTTP/1 and WebSocket parsing,
  external interoperability runs (curl, OpenSSL, h2spec), clang-tidy on changed lines, per-module and
  header-self-containment builds, and documentation checks in CI.

## 0.6.1 — 2026-11-26

- Run TLS over owned asynchronous byte streams, including QUIC bidirectional streams, in-memory transports and nested TLS. Replay pre-read bytes and exchange close notifications under backpressure (#33, #35).
- Add client verification by leaf certificate or SPKI SHA-256 pin, an application verification callback and explicit insecure mode. Set the SNI name independently of the verified peer name (#34).
- Inspect the server-side ClientHello before certificate selection. Select a context or hand the original transport and pre-read bytes back without sending a TLS response (#36).
- Harden socket readiness and bound reactor dispatch work. Preserve timeout reasons during reactor shutdown (#23, #24).

## 0.6.0 — 2026-11-18

- Use ngtcp2 by default when QUIC or HTTP/3 is enabled. Select the native OpenSSL transport with `--quic_backend=openssl`.
- Reduce root coroutine scheduling, timer cancellation and Linux socket setup costs. Task-group and HTTP waiters borrow state from their owning coroutine. See the [runtime and TCP measurements](benchmarks/results/runtime-network-2026-11-18/README.md) for component costs and multi-worker throughput.
- Add the optional C++20 named module and ngtcp2 QUIC backend. Drive QUIC deadlines and continuations through the PACE reactor.
- Reduce routing and cross-thread submission overhead. Publish [QUIC throughput, latency and memory measurements](benchmarks/results/quic-backends-2026-11-18/README.md).
- Publish [split-process TCP long-connection profiles](benchmarks/results/tcp-long-connections-2026-11-18/README.md) and add worker affinity and pipelining controls to the scaling benchmark.

## 0.5.0 — 2026-11-03

- Reduce HTTP/1 header allocation and bypass body-reader coroutines for complete buffered messages; preserve framing, body limits, pipelining and cancellation.
- Speed up static content validators (portable XXH64), file traversal, date formatting and HTTP/1 encoding; remove redundant body copies, buffer clearing and a proxy coroutine wrapper.
- Add reactor-local single-snapshot cache reads with mutation/TTL invalidation, isolated reader counters and borrowed context-service lookup to reduce hot-key contention and reference-count traffic.

- Add HTTP directory mounts, bounded static responses, validators and byte ranges.
- Add reverse proxies with per-reactor keep-alive pools, round-robin/least-connections balancing, deadlines and bounded shared response caching.
- Add sharded CLOCK caches and dense generation-checked reactor descriptor slots.
- Add selectable Linux io_uring and Windows IOCP socket-notification backends; retain native fallbacks.
- Add bilingual gateway tutorials, backend reference and reproducible local Linux nginx comparisons. Restore the README PACE/Asio/libuv comparison and publish a full report linking both library and nginx gateway measurements, including regressions.

## 0.4.0 — 2026-10-28

- Add structured task groups with owned factories, result handles, scope-owned resources and cancel-then-join error propagation; children cannot outlive the boundary.
- Add local cancellation sources/tokens, inherited task cancellation, shared monotonic deadlines and bounded cleanup shielding across runtime waits, DNS, QUIC and HTTP.
- Unify HTTP/1, HTTP/2 and HTTP/3 URL get/post/fetch and async_ forms; add http1 as an alias for http. **Breaking:** HTTP/2 and HTTP/3 transport get/exchange become async_get/async_exchange.
- **Lifetime change:** HTTP serve joins accepted connections on listener closure; HTTP/2 and HTTP/3 connections cancel and join active handlers before exiting.
- Add bilingual structured concurrency tutorials, complete concurrency contracts and unified-client migration guidance.

- Make HTTP URL `get`, `post` and `fetch` return responses directly without `pace::run`. **Breaking:** all former HTTP free-function coroutine overloads are now `async_get`, `async_post` and `async_fetch`; arguments stay unchanged.
- Add direct TCP/UDP `exchange`, async alternatives and send-only `udp::send`. Direct calls own their context on the calling thread, enforce a default cooperative 30-second total deadline and reject use inside a running PACE context.
- Teach the shortest direct clients first in English and Chinese; document exact contracts, tuning and the 0.3.1 migration in reference.

## 0.3.1 — 2026-10-28

- Add current-context TCP/QUIC listeners and UDP open/bind helpers, owned UDP packets, and shared owned write / exact-read helpers for TCP, TLS and QUIC.
- Add one-shot DNS lookup, verified TLS/QUIC connection helpers, WebSocket connect/upgrade/accept, and single-response HTTP/2 and HTTP/3 GET helpers.
- Teach the component helpers in English and Chinese with complete TCP, UDP, WebSocket, HTTP/2 and HTTP/3 programs; move HTTP recipes, build configuration and protocol tuning to reference.

## 0.3.0 — 2026-10-28

- Add no-argument and direct-task entry forms, current-context timers/yield, connected TCP streams and bounded exact reads.
- Add a small HTTP app, no-argument handlers, text/HTML/JSON response helpers, and URL GET/POST/fetch with optional asynchronous DNS and verified TLS.
- Add a package-based quick-start chapter in English and Chinese.
- Add `pace::run(factory)` for an owned, single-threaded coroutine entry with result and error propagation and background cancellation on completion.
- Add exact HTTP routing and owned adapters for synchronous/asynchronous handlers, plus an HTTP/1 serve overload that owns its listener.
- Replace the tutorial catalog with eleven progressive Markdown chapters in English and Chinese, including complete programs, expected results and lifetime explanations.

## 0.2.0 — 2026-10-23

- HTTP/1 clients complete fully framed responses without waiting for the peer's FIN; an explicit graceful close policy retains a configurable drain budget (#15).
- HTTP/2 and HTTP/3 dispatch bounded concurrent application handlers while a single driver owns each protocol session.
- HTTP/2 preserves completed requests after a TCP half-close and keeps TLS duplex transfers progressing under small socket buffers.
- WebSocket reads ahead into a bounded buffer, assembles data directly into the returned message, and reuses outgoing frame storage.
- Add cancellable combined read/write readiness waits for protocol drivers.
- Correct the Windows ARM64 OpenSSL build's stack-probe settings while retaining optimization, stack protection and all TLS algorithms.
- Expand remote checks to native 32/64-bit and ARM systems, Linux QEMU architectures including big-endian s390x, Android/iOS compilation, and MinGW.

## 0.1.1 — 2026-10-23

- TCP IPv6 endpoints, local/remote endpoint inspection, numeric interface scopes and explicit dual-stack listeners (#7). UDP, QUIC and HTTP/3 also support IPv6 endpoints.
- TLS server SNI certificate selection with independent fallback policies, immutable shared configuration, and application-supplied PEM trust bundles (#8).
- HTTP/1 request-head admission, per-request body limits, receive/write deadlines and owned, bounded streaming responses (#9).
- Cancellable callback timers release deadline state immediately; HTTP/1 phase deadlines and TCP/TLS/WebSocket close deadlines use scoped handles instead of polling or retaining sleeping tasks.
- README performance charts follow the introductory text in both languages; detailed protocol contracts and regression coverage accompany the new APIs.

## 0.1.0 — 2026-10-23

Initial PACE release: a C++20 coroutine networking library with independently
linkable runtime, networking, base extensions and application protocols.

- Runtime: per-worker reactors, tasks, timers, cross-thread submission and orderly shutdown.
- Networking: asynchronous TCP and UDP with Linux epoll, macOS/FreeBSD kqueue and Windows WSAPoll.
- Base extensions: optional TLS with OpenSSL, asynchronous DNS with c-ares and QUIC with OpenSSL 3.5.
- Application protocols: HTTP/1.1, HTTP/2, HTTP/3 and WebSocket clients and servers.
- Linux TCP optimization: persistent readiness interests and fewer redundant receive calls.
- Build: compact xmake options and separate library, test, example and benchmark modules.
- Documentation: runnable tutorials, protocol references and reproducible local Linux performance evidence.

QUIC and HTTP/3 require POSIX and are unavailable on Windows. Transport endpoints
currently use IPv4; DNS also resolves AAAA records. HTTP bodies are buffered.
HTTP/3 does not expose server push, CONNECT, WebTransport or 0-RTT. The 0.x API is
still evolving. See [platform support](docs/reference/platform-support.md), the protocol
references and [complete performance results](docs/performance/README.md).
