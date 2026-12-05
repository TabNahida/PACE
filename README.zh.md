<!-- source-hash: cae37353ca10 -->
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

<p align="center"><a href="README.md">English</a> · 简体中文 · <a href="https://tabnahida.github.io/PACE/zh/">网站</a> · <a href="docs/README.zh.md">文档</a></p>

**PACE 是一个 C++20 协程网络库：TCP 与 UDP、TLS、DNS、QUIC、HTTP/1.1、HTTP/2、HTTP/3 和 WebSocket，
可以运行在单个线程、固定的工作线程池，或者由应用自己管理的线程上。**

<p align="center">
  <a href="docs/performance/README.zh.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/numbers-dark.svg">
      <img src="docs/assets/readme/numbers-light.svg" alt="PACE 1.0.0-rc.1 核心测量：协程切换、TCP 回显与 WebSocket 往返" width="100%">
    </picture>
  </a>
</p>

<p align="center">
  <a href="docs/performance/README.zh.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/tcp-echo-dark.svg">
      <img src="docs/assets/readme/tcp-echo-light.svg" alt="PACE 1.0.0-rc.1 上 PACE、Asio 与 libuv 的 TCP 回显吞吐量与延迟" width="100%">
    </picture>
  </a>
</p>

以上数据在 PACE 1.0.0-rc.1-3-g5380f402（1.0.0-rc.1 加上三处基准探针修正）上测得：同一台 Apple M6 笔记本，同一次运行，各库使用相同的客户端。在这台机器上，TCP 回显
负载中 libuv 领先；在 Linux 上的 [0.5.0 测量](docs/performance/tcp.zh.md)中，PACE 吞吐量最高，Asio 尾延迟最低。
这些数字只描述这些负载在这些机器上的表现，不代表全面的优劣。[测量方法与原始数据 →](docs/performance/README.zh.md)

<p align="center">
  <a href="docs/performance/comparisons.zh.md">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="docs/assets/readme/comparisons-dark.svg">
      <img src="docs/assets/readme/comparisons-light.svg" alt="同一台 Linux 主机上 PACE 与 nginx、H2O、OpenSSL、MsQuic、ngtcp2 和 quiche 的对比" width="100%">
    </picture>
  </a>
</p>

在同一台 Linux 主机上，PACE 在全部 16 个 HTTP/1.1 和 HTTP/2 用例中每秒处理的请求都多于 nginx，明文 HTTP/1.1 也多于
H2O；它的网关处理带缓存的反向代理请求是 nginx 的 2.6 倍。H2O 在 TLS 和 HTTP/2 上领先，nginx 和 H2O 在 HTTP/3 上领先，
nginx 在不带缓存的反向代理上领先。OpenSSL 完成 X25519 握手快 9–26%，MsQuic、ngtcp2 和 quiche 的 QUIC 下载更快。
[全部对比 →](docs/performance/comparisons.zh.md)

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

客户端调用会阻塞当前线程，默认截止时间 30 秒，返回的响应自己持有全部数据；在协程里用
`co_await pace::http::async_get(url)` 可以得到同样的结果而不阻塞线程。服务端在调用线程上运行事件循环，直到被停止。
两者都只用到包的默认模块。[一步步写出这两个程序 →](docs/tutorial/02-http-client.zh.md)

## 模块

只启用需要的部分。每个模块都有自己的伞头，并且是 `pace` 包的一个 config，和 Boost 各个库的用法一样；
`<pace/pace.hpp>` 包含所有已启用的模块。

| 模块 | 头文件 | 依赖 | 包 config | 当前实现 |
|:--|:--|:--|:--|:--|
| [运行时](docs/reference/runtime/README.zh.md) | `<pace/runtime.hpp>` | — | 始终 | PACE：任务、定时器、epoll / kqueue / IOCP / io_uring 反应器 |
| [网络](docs/reference/net/README.zh.md) | `<pace/net.hpp>` | runtime | 始终 | PACE：TCP、UDP |
| [TLS](docs/reference/tls/README.zh.md) | `<pace/tls.hpp>` | net | `tls = true` | PACE、OpenSSL 或 AWS-LC 的 libcrypto |
| [DNS](docs/reference/dns/README.zh.md) | `<pace/dns.hpp>` | net | `dns = true` | PACE |
| [QUIC](docs/reference/quic/README.zh.md) | `<pace/quic.hpp>` | net、PACE TLS | `quic = true` | PACE 自研 |
| [HTTP](docs/reference/http/README.zh.md) | `<pace/http.hpp>` | runtime | 启用任一 HTTP 时 | PACE：消息、路由 |
| [HTTP/1.1](docs/reference/http1/README.zh.md) | `<pace/http1.hpp>` | net、http | `http1`，默认开启 | PACE |
| [HTTP/2](docs/reference/http2/README.zh.md) | `<pace/http2.hpp>` | net、http | `http2 = true` | PACE 自研 |
| [HTTP/3](docs/reference/http3/README.zh.md) | `<pace/http3.hpp>` | quic、http | `http3 = true` | PACE 自研 |
| [WebSocket](docs/reference/websocket/README.zh.md) | `<pace/websocket.hpp>` | net | `websocket`，默认开启 | PACE |
| [网关](docs/reference/gateway/README.zh.md) | `<pace/gateway.hpp>` | http1 | 随 HTTP/1.1 | PACE：静态文件、反向代理、缓存、负载均衡 |

**迈向 1.0：** TLS 1.2/1.3、QUIC、HTTP/2、HTTP/3 和 DNS 已由 PACE 实现。TLS 使用 OpenSSL 或 AWS-LC 提供的密码学原语和 X.509。
TCP 和 QUIC 共用 `tls::config`。各模块的 API 按当前状态记录，每完成一项重写就同步更新。Windows 上的 QUIC 与 HTTP/3 请选用自研 QUIC 后端，详见
[平台支持](docs/reference/platform-support.zh.md)。

## 安装

需要 [xmake](https://xmake.io/) 和支持 C++20 的编译器；CI 实际测试的编译器与系统见
[平台支持](docs/reference/platform-support.zh.md)。`pace` 包位于
[repo-xmake](https://github.com/TabNahida/repo-xmake)：添加这个仓库，用所需模块作为 config 引入 `pace`，再链接这个包。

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

默认包包含 HTTP/1.1 和 WebSocket，不需要第三方库。启用 HTTP/2 时默认使用 PACE 的引擎。
启用 TLS、HTTP/3 等功能时，xmake 会获取对应的库依赖。`add_requires("pace 1.0.0-alpha.5", …)` 可固定到某个版本。xmake 官方仓库
目前仍提供 0.6 系列；1.0 的包会在 API 冻结后迁入官方仓库。C++20 命名模块用 `modules = true` 启用：`import pace;`，
或按模块导入，如 `import pace.runtime;` 和 `import pace.net;`。[包 config 与构建选项 →](docs/reference/build-options.zh.md)

## 文档

| | |
|:--|:--|
| [教程](docs/tutorial/README.zh.md) | 从第一个程序到 HTTP/3 和网关，每章都有能运行的程序 |
| [指南](docs/guides/README.zh.md) | 针对具体任务的做法：调优、HTTP 配置 |
| [参考](docs/reference/README.zh.md) | 每个公开类型和函数，及其错误、线程与生命周期规则 |
| [设计说明](docs/explanation/README.zh.md) | 架构、执行模型、所有权与 API 设计 |
| [性能](docs/performance/README.zh.md) | 每一次测量的方法、原始数据与历史 |
| [迁移](docs/migration/README.zh.md) | 版本升级指南 |
| [安全](docs/explanation/security.zh.md) | 威胁模型、默认值与限制、安全配置；报告漏洞请按 [SECURITY.zh.md](SECURITY.zh.md) 的说明进行 |

同一套文档也发布在 [tabnahida.github.io/PACE](https://tabnahida.github.io/PACE/zh/)，提供中英文两个版本。

## 许可证

[MIT](LICENSE) · © 2026 Tab Nahida
