<!-- source-hash: 113414254476 -->
<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/banner-dark.svg">
    <img src="docs/assets/readme/banner-light.svg" alt="PACE — C++20 协程网络库" width="100%">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/TabNahida/PACE/actions/workflows/ci.yml"><img src="https://github.com/TabNahida/PACE/actions/workflows/ci.yml/badge.svg" alt="构建与测试"></a>
  <a href="https://github.com/TabNahida/PACE/actions/workflows/interop.yml"><img src="https://github.com/TabNahida/PACE/actions/workflows/interop.yml/badge.svg" alt="互操作"></a>
  <a href="https://github.com/TabNahida/PACE/actions/workflows/fuzz.yml"><img src="https://github.com/TabNahida/PACE/actions/workflows/fuzz.yml/badge.svg" alt="模糊测试"></a>
  <a href="https://github.com/TabNahida/PACE/releases"><img src="https://img.shields.io/github/v/release/TabNahida/PACE?color=0f766e" alt="最新版本"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-0f766e" alt="C++20">
  <img src="https://img.shields.io/badge/platforms-Linux%20%C2%B7%20macOS%20%C2%B7%20Windows%20%C2%B7%20FreeBSD%20%C2%B7%20Android%20%C2%B7%20iOS-0f766e" alt="Linux、macOS、Windows、FreeBSD、Android、iOS">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-0f766e" alt="MIT 许可证"></a>
</p>

<p align="center"><a href="README.md">English</a> · 简体中文 · <a href="https://pace.tab.homes/zh/">网站</a> · <a href="docs/README.zh.md">文档</a></p>

**PACE 是一个 C++20 协程网络库：TCP 与 UDP、TLS、DNS、QUIC、HTTP/1.1、HTTP/2、HTTP/3 和 WebSocket，
可以运行在单个线程、固定的工作线程池，或者由应用自己管理的线程上。**

<p align="center">
  <a href="docs/performance/README.zh.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/numbers-dark.svg">
      <img src="docs/assets/readme/numbers-light.svg" alt="Apple M6 上的 PACE 1.0.0-rc.1-36-g8dcf70cc：协程切换 4.5 ns，TCP 回显 25.9 万请求/秒，WebSocket 每秒往返 10.2 万次" width="100%">
    </picture>
  </a>
</p>

在 Apple M6 上，PACE 1.0.0-rc.1-36-g8dcf70cc 让出并恢复协程耗时 4.5 ns。单服务线程每秒处理 258,567 次 TCP 回显，
WebSocket 探针每秒完成 101,504 次 64 字节消息往返。[macOS 基线](benchmarks/results/perf-2026-12-macos-arm64/README.md)

<p align="center">
  <a href="docs/performance/comparisons.zh.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/comparisons-dark.svg">
      <img src="docs/assets/readme/comparisons-light.svg" alt="Linux 吞吐对比。上图为 PACE 和其他实现的部分用例，下图为 paced 1.3.1 和 1.3.2-dev 在 io_uring 与 epoll 上的反向代理测试。" width="100%">
    </picture>
  </a>
</p>

上图列出 PACE bb662d2a 在 Debian 13、Xeon E5-2683 v4 虚拟机上吞吐量中位数最高的部分用例。每组独立缩放，均包含同一工作负载下最快的外部实现。TLS 一组为使用 AWS-LC 构建的 PACE 94d9c5a6，rustls 使用的也是这一密码库。使用默认的 OpenSSL 后端时，PACE 在所有握手用例中均落后于 rustls。[完整对比](docs/performance/comparisons.zh.md)列出所有用例、实现和各轮范围。

下图对比了 `paced` 1.3.1 和 1.3.2-dev（ba504557），两个版本都使用四个绑核的 worker。io_uring 下 HTTP/2 吞吐提高 35.6%，每请求 CPU 时间降低 26.2%。针对 epoll 下 64 KiB 响应吞吐降低 3.0% 的现象，另做了[缓冲复用、内存分配和尾延迟复测](docs/performance/http-gateway.zh.md)。

## 30 秒示例

<table>
<tr><th>客户端</th><th>服务端</th></tr>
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

客户端调用会阻塞当前线程，默认截止时间 30 秒，返回的响应自己持有全部数据；在协程里用
`co_await pace::http::async_get(url)` 可以得到同样的结果而不阻塞线程。服务端是 PACE 的多协议服务器 `http::app`：
这个监听器使用 HTTP/1.1，包启用 `http2` 时还支持不加密的 HTTP/2（h2c）。`listen_tls` 可以添加支持 HTTP/2 的 TLS
监听器，启用 `http3` 后还会在同一端口号上提供 HTTP/3。`run` 在调用线程上提供服务，按 Ctrl+C 时平滑停止。
两个程序都只用到包的默认模块。[一步步写出这两个程序 →](docs/tutorial/02-http-client.zh.md)

使用 [`http::app`](docs/tutorial/19-gateway.zh.md) 托管静态目录和代理 API。当前开发版移除了独立的 `paced` 程序，
详见[迁移说明](docs/migration/1.4-to-1.5.zh.md#迁移-paced-部署)和[与 nginx、Pingora 的 Linux 历史性能对比](docs/performance/http-gateway.zh.md)。

从源码启用 [P2P](docs/reference/p2p/README.zh.md) 可单独使用 UDP ICE、TURN/UDP 和 TCP 直连。与浏览器交换消息请用[实验性 WebRTC 数据通道](docs/tutorial/20-peers.zh.md)。

## 模块

只启用需要的部分。每个模块都有自己的伞头，并且是 `pace` 包的一个 config，和 Boost 各个库的用法一样；
`<pace/pace.hpp>` 包含所有已启用的模块。

| 模块 | 头文件 | 依赖 | 包 config | 实现 |
|:--|:--|:--|:--|:--|
| [运行时](docs/reference/runtime/README.zh.md) | `<pace/runtime.hpp>` | — | 始终 | PACE：任务、定时器、epoll / kqueue / IOCP / io_uring 反应器 |
| [网络](docs/reference/net/README.zh.md) | `<pace/net.hpp>` | runtime | 始终 | PACE：TCP、UDP |
| [密码学](docs/reference/crypto/README.zh.md) | `<pace/crypto.hpp>` | — | 随 TLS | OpenSSL 或 AWS-LC 的 libcrypto：密码学原语、X.509 |
| [TLS](docs/reference/tls/README.zh.md) | `<pace/tls.hpp>` | net、crypto | `tls = true` | PACE |
| [DNS](docs/reference/dns/README.zh.md) | `<pace/dns.hpp>` | net | `dns = true` | PACE |
| [QUIC](docs/reference/quic/README.zh.md) | `<pace/quic.hpp>` | net、PACE TLS | `quic = true` | PACE 自研 |
| [HTTP](docs/reference/http/README.zh.md) | `<pace/http.hpp>` | net | 启用任一 HTTP 时 | PACE：消息、路由 |
| [HTTP/1.1](docs/reference/http1/README.zh.md) | `<pace/http1.hpp>` | net、http | `http1`，默认开启 | PACE |
| [HTTP/2](docs/reference/http2/README.zh.md) | `<pace/http2.hpp>` | net、http | `http2 = true` | PACE 自研 |
| [HTTP/3](docs/reference/http3/README.zh.md) | `<pace/http3.hpp>` | quic、http | `http3 = true` | PACE 自研 |
| [WebSocket](docs/reference/websocket/README.zh.md) | `<pace/websocket.hpp>` | net | `websocket`，默认开启 | PACE |
| [WebTransport](docs/reference/webtransport/README.zh.md) | `<pace/webtransport.hpp>` | http3 | `webtransport`，启用 `http3` 时默认开启 | PACE：draft-ietf-webtrans-http3-17 |
| [P2P](docs/reference/p2p/README.zh.md) | `<pace/p2p.hpp>` | net, crypto | 源码 `--p2p=y` | UDP ICE, TURN/UDP, TCP |
| [WebRTC](docs/reference/webrtc/README.zh.md) | `<pace/webrtc.hpp>` | p2p, dns | 源码 `--webrtc=y` | DTLS 1.2, SCTP, DCEP, DataChannel |
| [HTTP 客户端](docs/reference/http/clients.zh.md) | `<pace/http_client.hpp>` | 已启用的 HTTP 模块 | `http_client`，默认开启 | PACE：URL 调用、按源站复用连接、升级到 h2/h3 |
| [代理](docs/reference/proxy/README.zh.md) | `<pace/proxy.hpp>` | net、dns | `proxy = true` | PACE：SOCKS5 客户端与服务端、HTTP CONNECT、CONNECT-UDP、CONNECT-IP |
| [网关](docs/reference/gateway/README.zh.md) | `<pace/gateway.hpp>` | http1 | 随 HTTP/1.1 | PACE：多协议服务器 `http::app`、静态文件、反向代理、缓存、负载均衡 |

TLS 1.2/1.3、QUIC、HTTP/2、HTTP/3 和 DNS 都由 PACE 实现；OpenSSL 或 AWS-LC 只提供密码学原语和 X.509 验证。
TCP 和 QUIC 共用 `tls::config`。QUIC 与 HTTP/3 在所有平台上都使用 PACE 自研的 QUIC 实现。公开 API 在 1.x 中保持稳定，详见
[平台支持](docs/reference/platform-support.zh.md)。

## QUIC 互通测试

PACE 在 GitHub Actions 中运行 [QUIC Interop Runner](https://github.com/quic-interop/quic-interop-runner)。
[2026-12-12 完整测试](https://github.com/TabNahida/PACE/actions/runs/48999104450)
共 220 项，**196 项通过**，7 项失败，Runner 将 17 项判为不支持。

| 对端 | PACE 客户端通过 | PACE 服务端通过 | 双向合计失败 | 双向合计不支持 |
|:--|--:|--:|--:|--:|
| quic-go | 19/22 | 19/22 | 1 | 5 |
| ngtcp2 | 21/22 | 22/22 | 1 | 0 |
| quiche | 17/22 | 17/22 | 3 | 7 |
| msquic | 19/22 | 18/22 | 2 | 5 |
| picoquic | 22/22 | 22/22 | 0 | 0 |

[完整矩阵与分组对照](tests/interop/quic/results/2026-12-12-ci.md) ·
[日常 CI](https://github.com/TabNahida/PACE/actions/workflows/quic-interop.yml?query=event%3Apush)
覆盖与 quic-go、ngtcp2、quiche 的 6 项双向 HTTP/3 测试。

## 安装

**PACE 1.x 保持[公开 API](docs/explanation/api-design.zh.md#兼容性) 的源码向后兼容。**
升级时，请用同一版本的 PACE 重新编译应用和所有使用 PACE 头文件的库。PACE 不保证二进制兼容性（ABI）。
具体步骤见[升级指南](docs/migration/README.zh.md)。

需要 [xmake](https://xmake.io/) 和支持 C++20 的编译器；CI 实际测试的编译器与系统见
[平台支持](docs/reference/platform-support.zh.md)。`pace` 包已收录在 xmake 官方仓库中，无需添加额外仓库：用所需模块作为
config 引入 `pace`，再链接这个包。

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

PACE 要求 C++20 或更高版本，包默认用 C++20 构建。通过头文件使用 PACE 时，即使用 C++23 编译应用，
通常也可以省略 `cxxstandard`。详见[选择 C++ 标准](docs/reference/build-options.zh.md#选择-c-标准)。

默认包包含 HTTP/1.1 和 WebSocket，不需要第三方库。启用 HTTP/2 时默认使用 PACE 的引擎。
启用 TLS、HTTP/3 等功能时，xmake 会获取对应的库依赖。`add_requires("pace 1.0.0", …)` 可固定到某个版本。预发布版本由
[repo-xmake](https://github.com/TabNahida/repo-xmake) 提供，每个版本也会先在那里发布；需要时用
`add_repositories("tab-repo https://github.com/TabNahida/repo-xmake.git")` 添加。C++20 命名模块用 `modules = true` 启用：`import pace;`，
或按模块导入，如 `import pace.runtime;` 和 `import pace.net;`。[包 config 与构建选项 →](docs/reference/build-options.zh.md)

## 文档

| | |
|:--|:--|
| [教程](docs/tutorial/README.zh.md) | 从第一个程序到 HTTP/3 和网关，每章都有能运行的程序 |
| [1.2 资源档位](docs/tutorial/18-resource-profiles.zh.md) | 选择资源策略，对照 [CPU、内存、延迟和吞吐矩阵](docs/performance/resource-profiles.zh.md) |
| [指南](docs/guides/README.zh.md) | 针对具体任务的做法：调优、HTTP 配置 |
| [参考](docs/reference/README.zh.md) | 每个公开类型和函数，及其错误、线程与生命周期规则 |
| [设计说明](docs/explanation/README.zh.md) | 架构、执行模型、所有权与 API 设计 |
| [性能](docs/performance/README.zh.md) | 每一次测量的方法、原始数据与历史 |
| [迁移](docs/migration/README.zh.md) | 版本升级指南 |
| [安全](docs/explanation/security.zh.md) | 威胁模型、默认值与限制、安全配置；报告漏洞请按 [SECURITY.zh.md](SECURITY.zh.md) 的说明进行 |

同一套文档也发布在 [pace.tab.homes](https://pace.tab.homes/zh/)，提供中英文两个版本。

## 许可证

[MIT](LICENSE) · © 2026 Tab Nahida
