# Reference

[简体中文](README.zh.md) · [Documentation](../README.md)

Every public header under `include/pace/`, one section per module. Each module page follows the same order:
overview, synopsis, types, functions, errors, threads and concurrency, lifetime and ownership, limits and
defaults. Headers under `src/` are internal and not documented here.

| Module | Umbrella header | Package config | Pages |
|:--|:--|:--|:--|
| Runtime | `<pace/runtime.hpp>` | always included | [overview](runtime/README.md) · [task](runtime/task.md) · [io_context](runtime/io-context.md) · [runtime](runtime/runtime.md) · [run](runtime/run.md) · [structured concurrency](runtime/structured-concurrency.md) · [I/O backends](runtime/io-backends.md) · [version](runtime/version.md) |
| Networking | `<pace/net.hpp>` | always included | [overview](net/README.md) · [TCP](net/tcp.md) · [UDP](net/udp.md) · [transports](net/transports.md) |
| TLS | `<pace/tls.hpp>` | `tls = true` | [TLS](tls/README.md) |
| Crypto | `<pace/crypto.hpp>` | `tls = true`, `quic = true` or `http3 = true` | [Crypto](crypto/README.md) |
| SOCKS5 | `<pace/proxy.hpp>` | `proxy = true` | [SOCKS5](proxy/README.md) · [CONNECT-IP](proxy/connect-ip.md) |
| DNS | `<pace/dns.hpp>` | `dns = true` | [DNS](dns/README.md) |
| QUIC | `<pace/quic.hpp>` | `quic = true` | [QUIC](quic/README.md) |
| HTTP | `<pace/http.hpp>` | always included | [overview](http/README.md) · [routing](http/router.md) · [URL clients](http/clients.md) |
| HTTP/1.1 | `<pace/http1.hpp>` | `http1` (on by default) | [overview](http1/README.md) · [server](http1/server.md) · [client](http1/client.md) · [forward proxy](http1/forward-proxy.md) · [`http1::app`](http1/app.md) |
| HTTP/2 | `<pace/http2.hpp>` | `http2 = true` | [HTTP/2](http2/README.md) |
| HTTP/3 | `<pace/http3.hpp>` | `http3 = true` | [HTTP/3](http3/README.md) |
| WebSocket | `<pace/websocket.hpp>` | `websocket` (on by default) | [WebSocket](websocket/README.md) |
| WebTransport | `<pace/webtransport.hpp>` | `webtransport` (on by default), with `http3 = true` | [WebTransport](webtransport/README.md) |
| P2P | `<pace/p2p.hpp>` | source `--p2p=y` | [Peer connections](p2p/README.md) |
| WebRTC | `<pace/webrtc.hpp>` | source `--webrtc=y` | [DataChannels](webrtc/README.md) |
| Gateway | `<pace/gateway.hpp>` | `http1` (on by default) | [gateway](gateway/README.md) |

`<pace/pace.hpp>` includes the umbrella header of every enabled module.

| Across modules | |
|:--|:--|
| [Errors](errors.md) | Exception types and error codes used everywhere |
| [Customization points](customization-points.md) | Every type and callable an application plugs in, its concept and a minimal implementation |
| [Build options](build-options.md) | Package configs, source-build options and targets, named modules, diagnostics |
| [Platform support](platform-support.md) | Systems, compilers, I/O backends, native handles |

## Rules every module shares

These hold for every API unless its page says otherwise; the [runtime overview](runtime/README.md) states them
precisely and [Explanation](../explanation/README.md) gives the reasons.

- **Ownership.** Tasks are lazy and consumed once. Parameters passed by value belong to the task; references,
  spans and string views are borrowed and must outlive it. A socket stays at a stable address until its operations
  finish, and the context outlives its sockets. [More](../explanation/ownership.md)
- **Threads.** One thread runs each context. Only `spawn`, `post` and `stop` may be called from other threads.
  [More](../explanation/execution-model.md)
- **Concurrency per object.** TCP allows one read and one write at a time; TLS, WebSocket and the HTTP clients
  allow one operation at a time. Each page states its limit.
- **Errors.** Exceptions, rethrown through `co_await`. [More](errors.md)
- **Cancellation.** `stop()` and cancellation tokens resume suspended operations with
  `std::errc::operation_canceled`; deadlines with `std::errc::timed_out`.
