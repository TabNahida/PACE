<!-- source-hash: 1a48aa66aaa1 -->
# 构建选项

[English](build-options.md) · [参考](README.zh.md)

## 包 config

应用以 xmake 包的形式从 xmake 官方仓库使用 PACE；和 Boost 的各个库一样，每个模块都是 `pace` 包的一个 config：

```lua
set_languages("cxx20")
add_rules("mode.debug", "mode.release")
add_requires("pace", {configs = {tls = true, http2 = true}})

target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

| Config | 默认值 | 作用 |
|:--|:--|:--|
| `http_client` | `true` | 启用任一 HTTP 协议时提供统一的 URL API 和按源复用的客户端 |
| `http1` | `true` | HTTP/1.0 与 HTTP/1.1、`http1::app` 和网关服务 |
| `websocket` | `true` | WebSocket |
| `webtransport` | `true` | 启用 `http3` 时构建基于 HTTP/3 的 WebTransport |
| `tls` | `false` | PACE TLS 1.2/1.3 和 ECH；同时启用 HTTP/1、HTTP/2 和 WebSocket 的 TLS 形式 |
| `dns` | `false` | 自研异步 DNS；URL 客户端随之支持主机名解析 |
| `proxy` | `false` | SOCKS5 服务端与出站代理链，自动启用 DNS |
| `socks5_gssapi` | `false` | 启用代理及系统 Kerberos GSS-API / SSPI |
| `quic` | `false` | QUIC，启用 PACE TLS |
| `http2` | `false` | HTTP/2 |
| `http3` | `false` | HTTP/3；会启用 QUIC |
| `crypto` | `"openssl"` | `"openssl"`（OpenSSL 3.5）、`"openssl4"`（OpenSSL 4.0，1.1.0 起）或 `"aws-lc"` |
| `certificate_compression` | `"none"` | TLS 1.3 证书压缩编解码器：`"zlib"`、`"brotli"` 和 `"zstd"`，以逗号分隔，按服务端偏好排序，例如 `"brotli,zlib"` |
| `uring` | `false` | Linux io_uring 套接字后端 |
| `modules` | `false` | C++ 命名模块 |
| `profiling` | `false` | 侵入式的每线程阶段计时 |
| `resource_profile` | `"throughput"` | [1.2 教程](../tutorial/18-resource-profiles.zh.md) · `throughput`、`balanced`、`low-memory`、`low-cpu` |
| `cxxstandard` | `"cxx20"` | 可选，指定编译 PACE 库本身的语言标准。可选值为 `"cxx20"`、`"cxx23"` 和 `"cxxlatest"` |

`add_packages("pace")` 会提供 include 路径、`PACE_HAS_<MODULE>` 定义、按顺序排列的库以及系统库。包为每个启用的模块
安装一个静态库（`libpace_http1.a` 等，就像 Boost 安装 `libboost_*`），应用不需要写出它们的名字。
`add_requires("pace 1.0.0", …)` 可固定到某个版本。xmake 官方仓库提供正式版本。

### 测试预发布版或指定提交

[repo-xmake](https://github.com/TabNahida/repo-xmake) 只列出正式版。测试预发布版时，填写不带 `v` 前缀的版本号，包配方会从 Git 获取对应标签。

```lua
add_repositories("tab-repo https://github.com/TabNahida/repo-xmake.git")
add_requires("tab-repo@pace 1.5.0-beta.1", {alias = "pace"})
```

要固定到某次提交，可将 `1.5.0-beta.1` 换成完整的 40 位提交 SHA。已有的 `configs` 可与 `alias` 一起保留，构建目标中继续使用 `add_packages("pace")`。

[包工作流](../../.github/workflows/package.yml)
通过其中的 `packages/p/pace/xmake.lua` 在 Linux、macOS 和 Windows 上安装每一个提交，并为 Android 和 iOS 链接一个使用方程序。交叉构建照常选择平台，例如 `xmake f -p android --ndk=<path> --ndk_sdkver=30` 或
`xmake f -p iphoneos`；包定义从 1.0.0-beta.3 起支持 Android 和 iOS。

### 选择 C++ 标准

PACE 的头文件要求 C++20 或更高版本。一般可以省略 `cxxstandard`。在 Xmake 3.1 中，
`set_languages("cxx23")` 指定应用的语言标准，不会自动设置依赖包的 `cxxstandard` 选项。
例如，使用兼容的工具链时，C++23 应用可以包含 PACE 头文件并链接默认的 C++20 包。

如果使用命名模块，或希望库与应用以相同标准编译内联函数和模板，可以共用一个变量。
Xmake 会单独缓存显式选择 C++23 构建的包。

```lua
local std = "cxx23"
set_languages(std)
add_requires("pace", {configs = {cxxstandard = std}})
```

本页其余部分介绍从源码检出构建 PACE：开发 PACE 本身，以及它的测试、示例和基准测试。

加密 DNS 需要 `dns = true` 和自研 TLS，后者可由 `tls = true` 或 QUIC 启用。
DoH 还需要 `http2 = true, tls = true` 或 `http3 = true`（`PACE_HAS_DOH`），DoQ 还需要 QUIC（`PACE_HAS_DOQ`）。
同时编译 HTTP/3 和 TCP TLS 时，统一客户端支持 HTTP/3 发现。启用 `dns = true` 可通过 HTTPS 记录发现
HTTP/3 和 TCP 路径。TCP TLS 与 QUIC 共用 `tls::config`。HTTP/3 可以应用 DNS 提供的 ECH 配置。
所有可用绑定都提供 ECH 时，连接需使用兼容的传输。若同时编译 HTTP/3 和 HTTP/2，DoH 可让 HTTP/3
与基于 TLS 的 HTTP/2 竞速。DoH 使用客户端证书时需要 HTTP/2。参见 [DNS](dns/README.zh.md) 和
[客户端](http/clients.zh.md)参考。

## 概述

PACE 使用 [xmake](https://xmake.io) 2.9.8 或更新版本构建（CI 使用 3.0.9 和 3.1.1）。选项通过 `xmake f` 设置，并一直
保留到下一次 `xmake f`；`-c` 会先清除之前的配置。库选项与包 config 同名。

```sh
xmake f -c -m release --tls=y --http2=y -y
xmake -y
xmake test -v
```

构建由以下文件描述：

| 文件 | 内容 |
|:--|:--|
| [`xmake.lua`](../../xmake.lua) | 项目、语言标准、sanitizer 与 fuzz 编译标志，以及对下列文件的引入 |
| [`xmake/options.lua`](../../xmake/options.lua) | 库的选项 |
| [`xmake/packages.lua`](../../xmake/packages.lua) | 固定版本的第三方包 |
| [`xmake/targets.lua`](../../xmake/targets.lua) | 每个模块一个库目标，以及聚合目标 `pace` |
| [`xmake/modules.lua`](../../xmake/modules.lua) | C++ 命名模块目标 `pace_module` |
| [`xmake/checks.lua`](../../xmake/checks.lua) | 头文件自包含检查 |
| [`xmake/tests.lua`](../../xmake/tests.lua)、[`examples.lua`](../../xmake/examples.lua)、[`benchmarks.lua`](../../xmake/benchmarks.lua)、[`fuzz.lua`](../../xmake/fuzz.lua) | 测试、示例、基准测试和 fuzzer，各自带有自己的选项 |

构建模式为 `debug`、`release` 和 `releasedbg`（`-m`）。运行时与网络模块不需要任何第三方库；每个可选模块只引入
它自己的包。

## 库选项

| 选项 | 默认值 | 作用 |
|:--|:--|:--|
| `--http_client=y/n` | `y` | 构建统一 HTTP 客户端 |
| `--http_request_cache=y/n` | `y` | 允许复用已解析的请求字段和响应头编码。设为 `n` 时，逐条解析 HTTP/1 请求、解码 HTTP/2 和 HTTP/3 字段，并按每次响应生成长度字段和帧头。常量字段、Date、HPACK 和 QPACK 表、临时缓冲区、路由查找提示及静态文件的内容和元数据仍可复用。 |
| `--http1=y/n` | `y` | HTTP/1.0 与 HTTP/1.1 模块，包括 [`http::app` 和网关服务](../tutorial/19-gateway.zh.md)（`pace_http1`） |
| `--websocket=y/n` | `y` | WebSocket 模块（`pace_websocket`） |
| `--p2p=y/n` | `n` | [独立 P2P](p2p/README.zh.md) 提供 UDP ICE、TURN/UDP 和 TCP 直连。检查使用密码学模块，业务数据可用明文 |
| `--webrtc=y/n` | `n` | 实验性 SDP、mDNS、ICE、DTLS 1.2 以及[有序、无序和部分可靠的数据通道](webrtc/README.zh.md)。自动构建 P2P 和 DNS，无需 TLS 或 HTTP。参见[本机浏览器示例](../../examples/webrtc/README.zh.md) |
| `--webtransport=y/n` | `y` | WebTransport 模块（`pace_webtransport`），在 `--http3=y` 时构建 |
| `--tls=y/n` | `n` | PACE TLS 1.2/1.3、ECH 与 HTTPS（`pace_tls`）；同时启用 HTTP/1、HTTP/2 和 WebSocket 的 TLS 形式 |
| `--dns=y/n` | `n` | 原生异步 DNS（`pace_dns`）；URL 客户端随之能解析主机名 |
| `--quic=y/n` | `n` | QUIC（`pace_quic`），启用 PACE TLS |
| `--http2=y/n` | `n` | HTTP/2（`pace_http2`）；HTTPS 还需要 `--tls=y` |
| `--http3=y/n` | `n` | HTTP/3（`pace_http3`）；会启用 QUIC |
| `--proxy=y/n` | `n` | SOCKS5 服务端和出站代理链（`pace_proxy`）；会启用 DNS |
| `--socks5_gssapi=y/n` | `n` | SOCKS5 的 Kerberos GSS-API 或 SSPI 认证；会启用代理 |
| `--mldsa_backend=native/botan` | `native` | 仅切换 ML-DSA-65 确定性签名实现。需要 TLS、QUIC、P2P 或 WebRTC |
| `--crypto=openssl/openssl4/aws-lc` | `openssl` | PACE TLS 和 P2P 使用的密码学提供方（`pace_crypto`） |
| `--certificate_compression=none/<codecs>` | `none` | TLS 1.3 证书压缩算法，按服务端偏好顺序用逗号分隔：`zlib`、`brotli`、`zstd` |
| `--cxxstandard=cxx20/cxx23/cxxlatest` | `cxx20` | C++ 语言标准 |
| `--modules=y/n` | `n` | 构建 C++ 命名模块（`pace_module`） |
| `--sanitizers=y/n` | `n` | AddressSanitizer 与 UndefinedBehaviorSanitizer |
| `--resource_profile=throughput/low-memory/low-cpu/balanced` | `throughput` | [每个 context 的默认资源档位](runtime/io-context.zh.md#资源档位)，创建时可覆盖 |
| `--profiling=y/n` | `n` | 侵入式的按线程阶段计时，仅用于诊断 |
| `--uring=y/n` | `n` | Linux io_uring 套接字后端（liburing） |
| `--fuzz=none/libfuzzer/replay` | `none` | fuzz 目标 |
| `--header_check=y/n` | `n` | 单独编译每个公共头文件 |

每个启用的模块会为依赖它的目标定义 `PACE_HAS_<MODULE>`，如 `PACE_HAS_QUIC`、`PACE_HAS_HTTP2` 和
`PACE_HAS_HTTP3`。`--quic=y` 或 `--http3=y` 会启用 PACE TLS，使用 `--crypto` 指定的 OpenSSL 或
AWS-LC。启用 DNS 和 PACE TLS 时会提供 `PACE_HAS_DNS_ENCRYPTED`。
参见[平台支持](platform-support.zh.md)和 [DNS over TLS 参考](dns/README.zh.md#dns-over-tls)。

只构建运行时和网络时，关闭默认开启的模块：

```sh
xmake f -c -m release --http1=n --websocket=n -y
```

构建全部模块：

```sh
xmake f -c -m release --tls=y --dns=y --quic=y --http2=y --http3=y -y
```

### 包

某个选项第一次需要时，xmake 会获取以下固定版本，可能需要网络访问：

| 包 | 版本 | 使用者 |
|:--|:--|:--|
| Botan | 3.14.0 | 显式指定 `--mldsa_backend=botan` 时才引入 |
| OpenSSL、AWS-LC | 3.5.7（`openssl4` 为 4.0.3）、5.12.0 | 提供 PACE TLS 的密码学原语和 X.509，由 `crypto` 选择 |
| liburing | 2.12 | Linux 上的 `--uring` |
| zlib、Brotli、Zstandard | 1.3.2、1.2.1、1.5.7 | `--certificate_compression` 中列出的压缩算法 |
| doctest | 2.5.3 | `--tests`（仅测试程序） |
| Asio、libuv | 1.34.2、1.52.1 | `--benchmarks`（仅对比基准测试） |

在 Windows ARM64 上，xmake-repo 的 `openssl3` 包定义以修正后的栈探测编译选项构建 OpenSSL。参见 [Windows ARM64 OpenSSL](../contributing/windows-arm64-openssl.zh.md)。

`openssl` 仍使用 OpenSSL 3.5 长期支持版本。`openssl4` 面向已经链接 OpenSSL 4、需要 PACE 共用同一个 libcrypto 的应用；CI 只在 Linux 和 macOS 上测试它。Windows ARM64 上构建会拒绝它，因为 `openssl4` 包定义没有那项栈探测修正。

## 目标

以下是源码构建中的目标。使用包时只需 `add_packages("pace")`，不会用到这些名字。

| 目标 | 类型 | 内容 | 依赖 | 包 |
|:--|:--|:--|:--|:--|
| `pace_runtime` | static | 任务、`io_context`、定时器、取消、结构化并发、工作线程 | — | `--uring` 时为 liburing |
| `pace_net` | static | TCP、UDP、地址、流辅助函数 | `pace_runtime` | — |
| `pace_http` | static | HTTP 消息与路由器 | `pace_net` | — |
| `pace_crypto` | static | 密码学原语与 X.509 | — | OpenSSL 或 AWS-LC 的 libcrypto |
| `pace_tls` | static | TLS 记录层、握手和流 | `pace_net`、`pace_crypto` | — |
| `pace_dns` | static | DNS 解析器 | `pace_net` | — |
| `pace_dns_encrypted` | static | DoT、DoH 和 DoQ 客户端 | `pace_dns`、`pace_tls`，以及已启用的 HTTP/2 + TLS、HTTP/3 或 QUIC 传输 | — |
| `pace_quic` | static | QUIC | `pace_net`、`pace_tls` | — |
| `pace_http1` | static | HTTP/1、`http1::app`、网关 | `pace_net`、`pace_http`，启用时加 `pace_proxy`、`pace_tls`、`pace_dns`、`pace_http2`、`pace_http3` | — |
| `pace_http2` | static | HTTP/2 | `pace_net`、`pace_http`，启用时加 `pace_tls`、`pace_dns` | — |
| `pace_http3` | static | HTTP/3 | `pace_net`、`pace_http`、`pace_quic`，启用时加 `pace_dns` | — |
| `pace_proxy` | static | SOCKS5、HTTP CONNECT、CONNECT-UDP、CONNECT-IP、出站代理链，以及支持代理的 HTTP/2 和 HTTP/3 URL 适配器 | `pace_net`、`pace_dns`、`pace_http`，启用时加 `pace_tls`、`pace_http2`、`pace_http3` | — |
| `pace_http_client` | static | 统一 URL 客户端与按源站复用连接 | `pace_net`、`pace_http`，以及已启用的 HTTP、DNS、TLS 和代理模块 | — |
| `pace_websocket` | static | WebSocket | `pace_net`、`pace_http`，启用时加 `pace_proxy`、`pace_tls`、`pace_http2`、`pace_http3` | — |
| `pace_p2p` | static | UDP 候选收集、检查和提名，TCP 直连 | `pace_net`、`pace_crypto` | — |
| `pace_webrtc` | static | WebRTC 信令、mDNS、ICE、DTLS、SCTP 和 DCEP | `pace_p2p`、`pace_dns` | — |
| `pace_webtransport` | static | 基于 HTTP/3 的 WebTransport | `pace_net`、`pace_http`、`pace_quic`、`pace_http3`，启用时加 `pace_proxy`、`pace_tls`、`pace_dns` | — |
| `pace` | 仅头文件 | 所有启用的模块，以及 `<pace/pace.hpp>` | 上述已启用的全部目标 | — |
| `pace_module` | static | C++ 命名模块（`--modules=y` 时） | `pace` | — |

模块目标只编译 `src/<module>/`，只安装自己的头文件（`include/pace/<module>/` 和总头文件 `<pace/<module>.hpp>`），
只链接它需要的模块和包。`xmake build pace_tls` 只构建运行时、网络和 TLS。选择 `pace_net` 永远不会链接 OpenSSL、
DNS 或 HTTP 代码，即使同一项目中的其他目标启用了它们。不存在单一的 `libpace.a`：手写的链接命令必须列出所用的
每个模块及其依赖。

依赖是公开的：依赖某个模块的目标会继承它的包含路径、宏定义、包和系统库（POSIX 上为 `pthread`；Windows 上为
`ws2_32` 和 `bcrypt`）。

## 从源码只依赖一个模块

在本仓库中（测试、示例、基准测试），或在引入了 PACE 检出目录的项目中，依赖你所用的最窄的目标，并包含其总头文件：

```lua
target("my_application")
    set_kind("binary")
    add_files("main.cpp")
    add_deps("pace_http2")       -- or "pace" for every enabled module
```

```cpp
#include <pace/http2.hpp>        // or <pace/pace.hpp> for every enabled module
```

配置时必须启用该模块（此处为 `--http2=y`）。如果不安装包，而是要在另一个 xmake 项目中一起构建 PACE，把它的检出
放在你的源码树中并引入其根文件；根文件会加载自己的构建文件，并让路径始终相对于 PACE 的检出目录：

```lua
set_project("my_pace_application")
set_languages("cxx20")
add_rules("mode.debug", "mode.release")

includes("third_party/PACE")

target("my_application")
    set_kind("binary")
    add_files("main.cpp")
    add_deps("pace")
```

只需要库时配置 `--tests=n --examples=n`。库是 C++ ABI 代码，不是稳定的 C ABI：请用与应用相同的工具链和选项
（包括 profiling）构建它。

### 独立的配置

xmake 为每个项目目录保存一份配置。`-o <dir>` 只改变输出位置。要并存多份配置，为每份配置指定自己的
`XMAKE_CONFIGDIR`，并在每条命令中使用它：

```sh
export XMAKE_CONFIGDIR="$PWD/build/core-config"
xmake f -c -m release -o build/core --http1=n --websocket=n -y
xmake -y
xmake test -v
```

取消设置 `XMAKE_CONFIGDIR` 即回到默认配置。

## C++ 命名模块

`--modules=y` 构建 `pace_module`，它为每个库模块提供一个命名模块：`pace.runtime`、`pace.net`、`pace.crypto`、
`pace.tls`、`pace.dns`、`pace.quic`、`pace.http`、`pace.http1`、`pace.http2`、`pace.http3`、`pace.http_client`、`pace.websocket`、
`pace.p2p`、`pace.webrtc`、`pace.webtransport`、`pace.proxy`、`pace.gateway`，以及包含全部模块的 `pace`。每个模块只导出自己的名称，因此使用 TCP 的程序要同时导入两者：

```cpp
import pace.runtime;
import pace.net;
```

`import pace;` 相当于 `#include <pace/pace.hpp>`。对应库被禁用的模块仍然存在，只是不导出任何名称。`modules/` 中的
模块接口由 `scripts/generate_modules.py` 根据 `modules/exports.json` 生成。它们包装普通的头文件和库，因此模块使用者
和头文件使用者共享同一 ABI，可以在同一程序中混用。模块不导出宏：需要 `PACE_VERSION_*` 时，在 import 之前包含
`<pace/version.hpp>`（见[版本](runtime/version.zh.md)）。

依赖 `pace_module` 而不是 `pace`。以包的形式使用时，设置 `modules = true`，并为导入 PACE 的目标开启模块扫描；
包里带有全部模块接口文件：

```lua
add_requires("pace", {configs = {modules = true}})

target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
    set_policy("build.c++.modules", true)
```

命名模块需要 Clang（CI 使用 Clang 18 和 21）或 GCC 16 及更新版本；GCC 15 及更早
版本会报错终止，原因是编译器在模块中处理协程时的缺陷。头文件仍是主要接口；默认构建从不运行模块扫描器。

## 头文件自包含检查

`--header_check=y` 增加 `pace_header_check` 目标，它在独立的编译单元中编译 `include/pace/` 下的每个头文件。这样，
依赖了自己没有包含的头文件的头文件会在这里失败，而不是在使用者那里失败。被禁用模块的头文件编译为空。启用全部
模块来构建它：

```sh
xmake f -c -m release -o build/hc --tls=y --dns=y --quic=y --http2=y --http3=y --header_check=y -y
xmake -y
```

CI 还会在启用该检查的情况下单独构建每个模块，以发现悄悄依赖其他模块的模块。

## Sanitizer

`--sanitizers=y` 让所有目标（包括库本身）以 `-fsanitize=address,undefined -fno-omit-frame-pointer` 编译和链接。
在 `windows`（MSVC）平台上不起作用。请使用 debug 构建，并让失败成为致命错误：

```sh
xmake f -c -m debug -o build/asan --sanitizers=y -y
xmake -y
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 xmake test -v
```

## Profiling

`--profiling=y` 为 `pace_runtime` 及所有依赖它的目标定义 `PACE_ENABLE_PROFILING`，并记录按线程的阶段计时。它会
带来开销：请使用单独的构建目录，做性能对比时保持关闭。应用必须与库使用相同的设置构建。

## io_uring

在 Linux 上，`--uring=y` 把 liburing 链接进 `pace_runtime` 并定义 `PACE_HAS_IO_URING`。在其他平台上该选项不起作用。
启用它不会改变默认后端，默认仍是 epoll：用 `PACE_IO_BACKEND=io_uring` 或显式的 `io_context` 构造参数选择
io_uring。见 [I/O 后端](runtime/io-backends.zh.md)。

## Fuzzing

`--fuzz=libfuzzer`（Clang 与 libFuzzer）为每个已启用的模块构建 `tests/fuzz/` 中的 fuzz 目标，每个解析器或协议端点
一个 `pace_fuzz_<name>` 程序，并同时用 ASan 和 UBSan 插桩库代码。[安全模型](../explanation/security.zh.md#pace-如何测试)
列出了它们覆盖的内容。`--fuzz=replay` 用一个回放输入文件的小驱动程序构建相同的目标，因此任何工具链都能把
语料库作为回归测试运行。两种模式下 `xmake test` 都会回放 `tests/fuzz/corpus/` 中的种子语料。

```sh
xmake f -c -m debug -o build/fuzz --toolchain=clang --fuzz=libfuzzer -y
xmake -y
xmake run pace_fuzz_http1_server tests/fuzz/corpus/http1_server
```

## 测试、示例与基准测试

| 选项 | 默认值 | 构建内容 |
|:--|:--|:--|
| `--tests=y/n` | `y` | 已启用模块的 doctest 测试程序（`pace_*_tests`），以及供外部互操作对端使用的 `pace_interop_server` |
| `--libssl_test_peers=y/n` | `y` | 启用 `--tests=y` 时，在测试进程中使用 libssl 对端，并构建 OpenSSL 诊断程序 |
| `--examples=y/n` | `y` | `echo_server`、`http_server` 以及已启用模块的 `tutorial_*` 程序；`--tests=y` 时教程程序也作为测试运行 |
| `--benchmarks=y/n` | `n` | 与独立 Asio 和 libuv 的 TCP 对比（`pace_bench`） |
| `--components=y/n` | `n` | PACE 组件微基准测试 |
| `--scaling=y/n` | `n` | 工作线程数与执行模式的扩展性基准测试 |
| `--protocol_benchmarks=y/n` | `n` | 已启用模块的 HTTP、WebSocket 和协议探测程序 |

`xmake test -v` 运行所有已构建的测试程序和教程。基准测试方法见[性能](../performance/README.zh.md)。

## 参见

- [平台支持](platform-support.zh.md)
- [I/O 后端](runtime/io-backends.zh.md)
- [安装与第一个程序](../tutorial/01-install-and-first-program.zh.md)
- [CI 覆盖](../contributing/ci.zh.md)
