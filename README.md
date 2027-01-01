<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/banner-dark.svg">
    <img src="docs/assets/readme/banner-light.svg" alt="PACE — C++20 coroutine networking" width="100%">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/TabNahida/PACE/actions/workflows/ci.yml"><img src="https://github.com/TabNahida/PACE/actions/workflows/ci.yml/badge.svg" alt="Build and test"></a>
  <a href="https://github.com/TabNahida/PACE/actions/workflows/interop.yml"><img src="https://github.com/TabNahida/PACE/actions/workflows/interop.yml/badge.svg" alt="Interop"></a>
  <a href="https://github.com/TabNahida/PACE/actions/workflows/fuzz.yml"><img src="https://github.com/TabNahida/PACE/actions/workflows/fuzz.yml/badge.svg" alt="Fuzz"></a>
  <a href="https://github.com/TabNahida/PACE/releases"><img src="https://img.shields.io/github/v/release/TabNahida/PACE?color=0f766e" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-0f766e" alt="C++20">
  <img src="https://img.shields.io/badge/platforms-Linux%20%C2%B7%20macOS%20%C2%B7%20Windows%20%C2%B7%20FreeBSD%20%C2%B7%20Android%20%C2%B7%20iOS-0f766e" alt="Linux, macOS, Windows, FreeBSD, Android, iOS">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-0f766e" alt="MIT license"></a>
</p>

<p align="center">English · <a href="README.zh.md">简体中文</a> · <a href="https://pace.tab.homes/">Website</a> · <a href="docs/README.md">Documentation</a></p>

**PACE is a C++20 coroutine networking library: TCP and UDP, TLS, DNS, QUIC, HTTP/1.1, HTTP/2, HTTP/3 and
WebSocket, on one thread, a fixed worker pool, or threads your application owns.**

<p align="center">
  <a href="docs/performance/README.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/numbers-dark.svg">
      <img src="docs/assets/readme/numbers-light.svg" alt="Apple M6, PACE 1.0.0-rc.1-36-g8dcf70cc. Coroutine switch 4.5 ns, TCP echo 259k requests/s, WebSocket 102k round trips/s" width="100%">
    </picture>
  </a>
</p>

On the Apple M6, PACE 1.0.0-rc.1-36-g8dcf70cc took 4.5 ns to yield and resume a coroutine. One server thread
handled 258,567 TCP echoes/s, and the WebSocket probe completed 101,504 round trips/s with 64-byte messages.
[macOS baseline](benchmarks/results/perf-2026-12-macos-arm64/README.md)

<p align="center">
  <a href="docs/performance/comparisons.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/comparisons-dark.svg">
      <img src="docs/assets/readme/comparisons-light.svg" alt="Linux throughput. Selected PACE peer comparisons above, paced 1.3.1 and 1.3.2-dev reverse proxy results on io_uring and epoll below." width="100%">
    </picture>
  </a>
</p>

The upper panel shows selected workloads where PACE bb662d2a had the highest median throughput on the Debian 13 Xeon E5-2683 v4 guest. Each group has its own scale and includes the fastest peer measured on that workload. The TLS group shows PACE 94d9c5a6 built with AWS-LC, the cryptography library rustls uses. With its default OpenSSL provider, PACE trailed rustls in every handshake case. The [full comparison](docs/performance/comparisons.md) gives every case, implementation and trial range.

The lower panel compares `paced` 1.3.1 with 1.3.2-dev (ba504557) using four pinned workers. HTTP/2 throughput on io_uring rose 35.6% while CPU time per request fell 26.2%. The 3.0% drop for 64 KiB responses on epoll prompted a [follow-up on buffer reuse, allocations and tail latency](docs/performance/http-gateway.md).

## 30-second example

<table>
<tr><th>Client</th><th>Server</th></tr>
<tr>
<td>

<!-- program: examples/tutorials/00_readme_client.cpp -->
```cpp
#include <pace/http_client.hpp>

#include <iostream>

int main()
{
    auto reply = pace::http::get("http://127.0.0.1:8080/hello");
    std::cout << reply.status << ' ' << reply.body;
}
```

</td>
<td>

<!-- program: examples/tutorials/00_readme_server.cpp -->
```cpp
#include <pace/http/app.hpp>

int main()
{
    pace::http::app app;
    app.get("/hello", [] { return pace::http::text("Hello from PACE\n"); });
    app.listen({"127.0.0.1", 8080});
    app.run();
}
```

</td>
</tr>
</table>

The client call blocks its thread with a 30-second default deadline and returns an owned response; inside a
coroutine, `co_await pace::http::async_get(url)` does the same without blocking. The server is `http::app`, PACE's
multi-protocol server: this listener speaks HTTP/1.1, and also HTTP/2 without TLS (h2c) when the package enables
`http2`. `listen_tls` adds TLS listeners with HTTP/2 and, with `http3`, HTTP/3 on the same port number. `run` serves
on the calling thread and stops gracefully on Ctrl+C. Both programs need only the package's default modules.
[Write them step by step →](docs/tutorial/02-http-client.md)

Use [`http::app`](docs/tutorial/19-gateway.md) to serve files and proxy an API. The development tree removes
the standalone `paced` program. See the [migration notes](docs/migration/1.4-to-1.5.md#migrate-a-paced-deployment)
and [historical Linux comparisons](docs/performance/http-gateway.md) with nginx and Pingora.

Use [P2P](docs/reference/p2p/README.md) for standalone UDP ICE, TURN/UDP and direct TCP. For browser messaging, try the [experimental WebRTC DataChannels](docs/tutorial/20-peers.md).

## Modules

Enable only what you use. Every module has its own umbrella header and is a config of the `pace` package, the
way Boost's libraries are; `<pace/pace.hpp>` brings in every enabled module.

| Module | Header | Builds on | Package config | Implementation |
|:--|:--|:--|:--|:--|
| [Runtime](docs/reference/runtime/README.md) | `<pace/runtime.hpp>` | — | always | PACE: tasks, timers, epoll / kqueue / IOCP / io_uring reactors |
| [Networking](docs/reference/net/README.md) | `<pace/net.hpp>` | runtime | always | PACE: TCP, UDP |
| [Crypto](docs/reference/crypto/README.md) | `<pace/crypto.hpp>` | — | with TLS | OpenSSL or AWS-LC libcrypto: primitives, X.509 |
| [TLS](docs/reference/tls/README.md) | `<pace/tls.hpp>` | net, crypto | `tls = true` | PACE |
| [DNS](docs/reference/dns/README.md) | `<pace/dns.hpp>` | net | `dns = true` | PACE |
| [QUIC](docs/reference/quic/README.md) | `<pace/quic.hpp>` | net, PACE TLS | `quic = true` | PACE |
| [HTTP](docs/reference/http/README.md) | `<pace/http.hpp>` | net | with any HTTP | PACE: messages, routing |
| [HTTP/1.1](docs/reference/http1/README.md) | `<pace/http1.hpp>` | net, http | `http1`, default on | PACE |
| [HTTP/2](docs/reference/http2/README.md) | `<pace/http2.hpp>` | net, http | `http2 = true` | PACE |
| [HTTP/3](docs/reference/http3/README.md) | `<pace/http3.hpp>` | quic, http | `http3 = true` | PACE |
| [WebSocket](docs/reference/websocket/README.md) | `<pace/websocket.hpp>` | net | `websocket`, default on | PACE |
| [WebTransport](docs/reference/webtransport/README.md) | `<pace/webtransport.hpp>` | http3 | `webtransport`, default on with `http3` | PACE: draft-ietf-webtrans-http3-17 |
| [P2P](docs/reference/p2p/README.md) | `<pace/p2p.hpp>` | net, crypto | source `--p2p=y` | UDP ICE, TURN/UDP, TCP |
| [WebRTC](docs/reference/webrtc/README.md) | `<pace/webrtc.hpp>` | p2p, dns | source `--webrtc=y` | DTLS 1.2, SCTP, DCEP, DataChannel |
| [HTTP client](docs/reference/http/clients.md) | `<pace/http_client.hpp>` | the enabled HTTP modules | `http_client`, default on | PACE: URL calls, per-origin pooling, h2/h3 upgrade |
| [Proxy](docs/reference/proxy/README.md) | `<pace/proxy.hpp>` | net, dns | `proxy = true` | PACE: SOCKS5 client and server, HTTP CONNECT, CONNECT-UDP, CONNECT-IP |
| [Gateway](docs/reference/gateway/README.md) | `<pace/gateway.hpp>` | http1 | with HTTP/1.1 | PACE: multi-protocol server `http::app`, static files, reverse proxy, cache, balancing |

TLS 1.2/1.3, QUIC, HTTP/2, HTTP/3 and DNS are implemented in PACE; OpenSSL or AWS-LC provides only the
cryptographic primitives and X.509 verification. TCP and QUIC share `tls::config`. QUIC and HTTP/3 use PACE's own
QUIC implementation on every platform. The public API is stable across 1.x. See
[platform support](docs/reference/platform-support.md).

## QUIC interoperability

PACE runs the [QUIC Interop Runner](https://github.com/quic-interop/quic-interop-runner) in GitHub Actions.
In the [full run on 2026-12-12](https://github.com/TabNahida/PACE/actions/runs/48999104450),
**196 of 220 checks passed**, 7 failed and the runner marked 17 unsupported.

| Peer | PACE client passed | PACE server passed | Failed (both roles) | Unsupported (both roles) |
|:--|--:|--:|--:|--:|
| quic-go | 19/22 | 19/22 | 1 | 5 |
| ngtcp2 | 21/22 | 22/22 | 1 | 0 |
| quiche | 17/22 | 17/22 | 3 | 7 |
| msquic | 19/22 | 18/22 | 2 | 5 |
| picoquic | 22/22 | 22/22 | 0 | 0 |

[Full matrix and group controls](tests/interop/quic/results/2026-12-12-ci.md) ·
[Routine CI](https://github.com/TabNahida/PACE/actions/workflows/quic-interop.yml?query=event%3Apush)
checks HTTP/3 in both directions with quic-go, ngtcp2 and quiche.

## Install

**PACE 1.x maintains backward source compatibility** for the [documented public API](docs/explanation/api-design.md#compatibility).
When upgrading, rebuild your application and all libraries that use PACE headers against the same release.
Binary compatibility (ABI) is not guaranteed. See the [upgrade guides](docs/migration/README.md).

You need [xmake](https://xmake.io/) and a C++20 compiler; [platform support](docs/reference/platform-support.md)
lists the compilers and systems CI tests. The `pace` package is in xmake's official repository, so no extra
repository is needed: require `pace` with the modules you use and link the package.

```lua
set_languages("cxx20")
add_rules("mode.debug", "mode.release")
add_requires("pace", {configs = {tls = true, dns = true, http2 = true, http3 = true}})

target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

```sh
xmake f -m release -y
xmake -y
```

PACE requires C++20 or newer. The package defaults to C++20. Applications using the headers can usually
omit `cxxstandard` even when the application uses C++23. See [choosing the C++ standard](docs/reference/build-options.md#choosing-the-c-standard).

The default package includes HTTP/1.1 and WebSocket and needs no third-party library. Enabling HTTP/2
uses PACE's engine by default. xmake fetches library dependencies for features such as TLS and HTTP/3.

`add_requires("pace 1.0.0", …)` pins a stable release. [repo-xmake](https://github.com/TabNahida/repo-xmake)
lists only stable releases. To test a prerelease or a specific commit, [select its Git tag or full commit SHA](docs/reference/build-options.md#testing-a-prerelease-or-commit).

C++20 named modules are available with `modules = true`: `import pace;`, or one module at a time such as
`import pace.runtime;` and `import pace.net;`. [Package configs and build options →](docs/reference/build-options.md)

## Documentation

| | |
|:--|:--|
| [Tutorial](docs/tutorial/README.md) | From the first program to HTTP/3 and a gateway, one runnable chapter at a time |
| [1.2 resource profiles](docs/tutorial/18-resource-profiles.md) | Choose a policy and compare [CPU, memory, latency and throughput](docs/performance/resource-profiles.md) |
| [Guides](docs/guides/README.md) | Recipes for specific tasks: tuning, HTTP configuration |
| [Reference](docs/reference/README.md) | Every public type and function, its errors, threading and lifetime rules |
| [Explanation](docs/explanation/README.md) | Architecture, execution model, ownership and API design |
| [Performance](docs/performance/README.md) | Every measurement with its method, raw data and history |
| [Migration](docs/migration/README.md) | Upgrading between versions |
| [Security](docs/explanation/security.md) | Threat model, defaults and limits, secure configuration; report vulnerabilities as [SECURITY.md](SECURITY.md) describes |

The same documentation is published at [pace.tab.homes](https://pace.tab.homes/), in English
and Chinese.

## License

[MIT](LICENSE) · © 2026 Tab Nahida
