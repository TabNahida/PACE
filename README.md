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

<p align="center">English · <a href="README.zh.md">简体中文</a> · <a href="https://tabnahida.github.io/PACE/">Website</a> · <a href="docs/README.md">Documentation</a></p>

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
  <a href="docs/performance/tcp.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/tcp-echo-dark.svg">
      <img src="docs/assets/readme/tcp-echo-light.svg" alt="Linux epoll TCP echo at PACE 8dcf70cc. Median requests/s and p50 and p99 latency for PACE, Asio and libuv" width="100%">
    </picture>
  </a>
</p>

On the Debian 13 Xeon guest, PACE 8dcf70cc served 106,157 TCP echoes/s on epoll. Asio served 101,156 and libuv
91,806 using the same eight clients and 64-byte messages. The chart shows median throughput and p50 and p99 latency
over five trials. [TCP echo measurements](docs/performance/tcp.md)

<p align="center">
  <a href="docs/performance/comparisons.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/comparisons-dark.svg">
      <img src="docs/assets/readme/comparisons-light.svg" alt="Linux workloads led by PACE 72dee849. HTTP/1.1 through HTTP/3, full and resumed TLS handshakes, cached and uncached proxy, and static files" width="100%">
    </picture>
  </a>
</p>

The chart shows Linux workloads where PACE 72dee849 had the highest median rate. It includes 4 KiB HTTP
responses, full and resumed TLS 1.3 X25519 ECDSA handshakes, and single-worker io_uring gateway requests.
The [full comparison](docs/performance/comparisons.md) covers every case, including those where a peer leads or ties.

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
#include <pace/http1.hpp>

int main()
{
    pace::http1::app app;
    app.get("/hello", [] { return pace::http::text("Hello from PACE\n"); });
    app.run(8080);
}
```

</td>
</tr>
</table>

The client call blocks its thread with a 30-second default deadline and returns an owned response; inside a
coroutine, `co_await pace::http::async_get(url)` does the same without blocking. The server runs its event loop on
the calling thread until stopped. Both need only the package's default modules.
[Write them step by step →](docs/tutorial/02-http-client.md)

## Modules

Enable only what you use. Every module has its own umbrella header and is a config of the `pace` package, the
way Boost's libraries are; `<pace/pace.hpp>` brings in every enabled module.

| Module | Header | Builds on | Package config | Implementation today |
|:--|:--|:--|:--|:--|
| [Runtime](docs/reference/runtime/README.md) | `<pace/runtime.hpp>` | — | always | PACE: tasks, timers, epoll / kqueue / IOCP / io_uring reactors |
| [Networking](docs/reference/net/README.md) | `<pace/net.hpp>` | runtime | always | PACE: TCP, UDP |
| [TLS](docs/reference/tls/README.md) | `<pace/tls.hpp>` | net | `tls = true` | PACE, OpenSSL or AWS-LC libcrypto |
| [DNS](docs/reference/dns/README.md) | `<pace/dns.hpp>` | net | `dns = true` | PACE |
| [QUIC](docs/reference/quic/README.md) | `<pace/quic.hpp>` | net, PACE TLS | `quic = true` | PACE |
| [HTTP](docs/reference/http/README.md) | `<pace/http.hpp>` | runtime | with any HTTP | PACE: messages, routing |
| [HTTP/1.1](docs/reference/http1/README.md) | `<pace/http1.hpp>` | net, http | `http1`, default on | PACE |
| [HTTP/2](docs/reference/http2/README.md) | `<pace/http2.hpp>` | net, http | `http2 = true` | PACE |
| [HTTP/3](docs/reference/http3/README.md) | `<pace/http3.hpp>` | quic, http | `http3 = true` | PACE |
| [WebSocket](docs/reference/websocket/README.md) | `<pace/websocket.hpp>` | net | `websocket`, default on | PACE |
| [Gateway](docs/reference/gateway/README.md) | `<pace/gateway.hpp>` | http1 | with HTTP/1.1 | PACE: static files, reverse proxy, cache, balancing |

**On the way to 1.0:** TLS 1.2/1.3, QUIC, HTTP/2, HTTP/3 and DNS are implemented in PACE. TLS uses OpenSSL or AWS-LC for
cryptographic primitives and X.509. TCP and QUIC share `tls::config`. The API of each module is documented as it is today and
updated as each rewrite lands. For QUIC and HTTP/3 on Windows, select the native QUIC backend. See
[platform support](docs/reference/platform-support.md).

## Install

You need [xmake](https://xmake.io/) and a C++20 compiler; [platform support](docs/reference/platform-support.md)
lists the compilers and systems CI tests. The `pace` package lives in
[repo-xmake](https://github.com/TabNahida/repo-xmake): add that repository, require `pace` with the modules you
use, and link the package.

```lua
set_languages("cxx20")
add_rules("mode.debug", "mode.release")
add_repositories("tab-repo https://github.com/TabNahida/repo-xmake.git")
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

The default package includes HTTP/1.1 and WebSocket and needs no third-party library. Enabling HTTP/2
uses PACE's engine by default. xmake fetches library dependencies for features such as TLS and HTTP/3. `add_requires("pace 1.0.0-alpha.5", …)` pins a
release. xmake's own repository still serves the 0.6 releases; the 1.0 package moves there once the API is frozen.
C++20 named modules are available with `modules = true`: `import pace;`, or one module at a time such as
`import pace.runtime;` and `import pace.net;`. [Package configs and build options →](docs/reference/build-options.md)

## Documentation

| | |
|:--|:--|
| [Tutorial](docs/tutorial/README.md) | From the first program to HTTP/3 and a gateway, one runnable chapter at a time |
| [Guides](docs/guides/README.md) | Recipes for specific tasks: tuning, HTTP configuration |
| [Reference](docs/reference/README.md) | Every public type and function, its errors, threading and lifetime rules |
| [Explanation](docs/explanation/README.md) | Architecture, execution model, ownership and API design |
| [Performance](docs/performance/README.md) | Every measurement with its method, raw data and history |
| [Migration](docs/migration/README.md) | Upgrading between versions |
| [Security](docs/explanation/security.md) | Threat model, defaults and limits, secure configuration; report vulnerabilities as [SECURITY.md](SECURITY.md) describes |

The same documentation is published at [tabnahida.github.io/PACE](https://tabnahida.github.io/PACE/), in English
and Chinese.

## License

[MIT](LICENSE) · © 2026 Tab Nahida
