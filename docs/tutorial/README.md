# Tutorial

[中文](README.zh.md) · [Documentation](../README.md) · [API reference](../reference/README.md)

The tutorial is one path through PACE, read in order. You start with a project of your own and an HTTP server, make
requests to it without any coroutine, and then learn tasks, sockets, concurrency and shutdown before moving on to
the optional protocols. Every chapter gives complete files, the commands to build them and the output to expect,
and ends with something that runs.

## Tutorial versions

This edition targets **1.4.0**. The site offers a version switch on every chapter. For older projects, choose a tagged edition. The three 1.1 releases share one tutorial.

[1.3.11](https://github.com/TabNahida/PACE/blob/v1.3.11/docs/tutorial/README.md) · [1.3.2](https://github.com/TabNahida/PACE/blob/v1.3.2/docs/tutorial/README.md) · [1.3.1](https://github.com/TabNahida/PACE/blob/v1.3.1/docs/tutorial/README.md) · [1.3.0](https://github.com/TabNahida/PACE/blob/v1.3.0/docs/tutorial/README.md) · [1.2.3](https://github.com/TabNahida/PACE/blob/v1.2.3/docs/tutorial/README.md) · [1.2.2](https://github.com/TabNahida/PACE/blob/v1.2.2/docs/tutorial/README.md) · [1.2.1](https://github.com/TabNahida/PACE/blob/v1.2.1/docs/tutorial/README.md) · [1.2.0](https://github.com/TabNahida/PACE/blob/v1.2.0/docs/tutorial/README.md) · [1.1.2](https://github.com/TabNahida/PACE/blob/v1.1.2/docs/tutorial/README.md) · [1.0.0](https://github.com/TabNahida/PACE/blob/v1.0.0/docs/tutorial/README.md) · [0.6.1](https://github.com/TabNahida/PACE/blob/v0.6.1/docs/tutorial/README.md)

## Learning path

| Chapter | What you build and learn | Companion |
|:--|:--|:--|
| [1. Install PACE and build your first program](01-install-and-first-program.md) | Install xmake and a compiler, create `main.cpp` and `xmake.lua`, depend on one module, build and run; named modules | `tutorial_tasks` |
| [2. Make HTTP requests](02-http-client.md) | Direct `get`, `post` and `fetch`, a body, a timeout, HTTPS; when to use `async_*` | `tutorial_http_client` |
| [3. Build an HTTP server](03-http-server.md) | Routes, building responses, handlers that wait, awaiting another request | `tutorial_http` |
| [4. Tasks and timers](04-tasks-and-timers.md) | Return a result from a coroutine; ownership, exceptions and how `pace::run` ends | `tutorial_tasks` |
| [5. TCP](05-tcp.md) | `tcp::exchange`, an echo server, framing | `tutorial_tcp` |
| [6. UDP](06-udp.md) | Request and reply, send-only, an echo server | `tutorial_udp` |
| [7. Structured concurrency](07-structured-concurrency.md) | Task groups, a shared deadline, local cancellation | `tutorial_structured` |
| [8. Workers and threads](08-workers-and-threads.md) | Two event loops, application threads, submitting work across threads | `tutorial_workers` |
| [9. Orderly shutdown](09-graceful-shutdown.md) | Cancellation, stop accepting, drain, destroy in order | `tutorial_shutdown` |
| [10. TLS and DNS](10-tls-and-dns.md) | Resolve a name, verify a TLS peer, keep address and identity apart | `tutorial_dns`, `tutorial_tls` |
| [11. WebSocket](11-websocket.md) | Upgrade a TCP connection, exchange messages, close | `tutorial_websocket` |
| [12. HTTP/2](12-http2.md) | One GET, then a multiplexed batch | `tutorial_http2` |
| [13. QUIC and HTTP/3](13-quic-and-http3.md) | QUIC streams and FIN, then HTTP/3 on top | `tutorial_quic`, `tutorial_http3` |
| [14. Static files and a reverse proxy](14-gateway.md) | Mount a directory, proxy an API, caching, workers | |
| [15. Use and run a SOCKS5 proxy](15-socks5.md) | A SOCKS5 server with an access callback, an HTTP request through a proxy chain, UDP ASSOCIATE | |
| [16. An edge gateway](16-edge-gateway.md) | Virtual hosts behind HAProxy, a CONNECT listener, streaming upstreams, SOCKS5 and HTTP on one port | |
| [17. WebTransport](17-webtransport.md) | A WebTransport session over HTTP/3: a stream, a datagram, an orderly close | |
| [18. Choose a resource profile](18-resource-profiles.md) | Set defaults, override a context and read the benchmark matrix | `chapter18_profiles` |
| [19. Run a gateway on a named site](19-gateway.md) | Host selection, proxying, health checks and connection counts | `chapter19_gateway` |
| [20. Connect peers and a browser](20-peers.md) | UDP paths, ICE, two-way DataChannels and delivery guarantees | `webrtc_signaling` |

Apart from the HTTPS section of chapter 2, chapters 1 to 9 use only what the default build contains. Your own programs live in the practice project of
chapter 1 and run from there. The companion programs are complete, self-checking versions of the exercises in PACE's
`examples/` directory; build them from the PACE checkout after configuring with `--examples=y`, and run them with
`xmake run <name>`. They finish by themselves; the servers that keep listening (`tutorial_http serve`,
`tutorial_tcp serve`, `tutorial_websocket serve`) stop with Ctrl-C.

The complete programs that the chapters show are also in `examples/tutorials/`, exactly as printed. PACE's CI builds
them and runs `scripts/run_tutorials.py`, which starts each server, runs its client or sends the requests the chapter
describes, and checks the output. The shorter excerpts are copied from sources that compile, mostly in
`examples/tutorials/excerpts/`.

## Optional modules

Chapters 10 to 13 and 15 to 17 need modules that are off by default. Enable their configs in your project's `add_requires` and
configure again. For the companions, configure the PACE checkout with the source-build options of the same names
(`--tls=y` for `tls = true`). xmake downloads the third-party libraries the first time.

| Chapter | Package configs | Downloads |
|:--|:--|:--|
| 10. TLS and DNS | `tls = true, dns = true` | OpenSSL |
| 11. WebSocket | `websocket` (on by default) | |
| 12. HTTP/2 | `http2 = true`, plus `tls = true` for HTTPS | — |
| 13. QUIC and HTTP/3 | `quic = true` for QUIC only, `http3 = true` for both | OpenSSL or AWS-LC |
| 15. SOCKS5 | `proxy = true` (turns DNS on) | |
| 16. Edge gateway | `proxy = true` | |
| 17. WebTransport | `http3 = true` (`webtransport` is on by default) | OpenSSL or AWS-LC |

Chapter 19 uses the default HTTP/1.1 module. For chapter 20 build PACE from source with `--webrtc=y --websocket=y --examples=y`.

QUIC and HTTP/3 run on Linux, macOS, FreeBSD and Windows. The TLS and QUIC exercises use the public test certificates in
`tests/certs`, which are for local practice only. DNS resolves the numeric `127.0.0.1` by default and needs an
external network only for a real hostname. [Build options](../reference/build-options.md) and
[platform support](../reference/platform-support.md) give the exact configurations.

## After the tutorial

Once a chapter's exercise works, its reference page gives the defaults, limits and lifetime rules. The
[guides](../guides/README.md) hold task-oriented recipes, such as [HTTP recipes](../guides/http-recipes.md) and
[protocol tuning](../guides/protocol-tuning.md). For the reasoning behind the short client, entry and routing forms,
read [API design](../explanation/api-design.md).
