<!-- source-hash: a97592cb939f -->
# 1. 安装 PACE，构建第一个程序

[English](01-install-and-first-program.md) · [学习路线](README.zh.md)

本章建立一个属于你自己的项目，以 xmake 包的形式安装 PACE，写一个小型 HTTP 服务器，并用 curl 验证它。后续各章都在这个项目里继续添加程序。

本教程适用于 PACE 1.3.0。使用旧包时请先选择[教程版本](README.zh.md#教程版本)。包仓库提供对应版本后，可按[第 18 章](18-resource-profiles.zh.md)固定 1.3.0。

## 安装 xmake 和编译器

构建 PACE 需要 [xmake](https://xmake.io/) 2.9.8 或更新版本，以及一个 C++20 编译器：GCC、Clang 或 MSVC。CI 在 Linux、macOS、Windows 和 64 位 FreeBSD 上构建；具体配置见[平台支持](../reference/platform-support.zh.md)。

- Linux 和 macOS：按 xmake 官网的说明安装 xmake，编译器用系统包管理器或 Xcode 命令行工具提供的即可。
- Windows：安装 xmake 和带 C++ 工作负载的 Visual Studio，然后在具备 Visual Studio C++ 环境的 shell 中操作。
- FreeBSD：从上游安装 **xmake-io**。FreeBSD 中名为 `xmake` 的包是另一个工具。[CI 工作流](../../.github/workflows/ci.yml)里有固定版本的源码安装示例。

用 `xmake --version` 检查安装结果。此外还需要 git（xmake 用它获取包描述），以及用来访问下面服务器的 curl。

## 创建项目

按以下结构建立目录：

```text
hello/
  xmake.lua
  main.cpp
```

编写 `xmake.lua`：

```lua
set_project("hello")
set_languages("cxx20")
add_rules("mode.debug", "mode.release")
add_requires("pace")

target("hello")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

`pace` 包已收录在 xmake 官方仓库中，项目不需要写 `add_repositories`。`add_requires("pace")` 引入带默认模块的包：运行时、TCP 和 UDP、HTTP/1.1 及统一 HTTP 客户端，以及 WebSocket。`add_packages("pace")` 为目标提供头文件路径、特性宏定义、按顺序排列的库和平台库。不要把 PACE 的 `.cpp` 文件复制进你的目标，也不要手写链接命令。

## 编写第一个程序

编写 `main.cpp`：

<!-- program: examples/tutorials/01_hello.cpp -->
```cpp
#include <pace/http/app.hpp>

#include <iostream>

int main()
{
    try
    {
        pace::http::app app;
        app.get("/health", [] { return pace::http::text("ok\n"); });
        app.post("/echo", [](pace::http::request request) { return pace::http::text(std::move(request.body)); });
        app.listen({"127.0.0.1", 8080});
        std::cout << "Listening on http://127.0.0.1:8080\n";
        app.run();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

`http::app` 是 PACE 的 HTTP 服务器，它保存路由。`get` 和 `post` 为某个方法和某个精确路径注册处理函数。`http::text` 生成一个纯文本响应，响应拥有自己的 body；`/echo` 的处理函数把收到的 body 原样返回。`listen` 在 `127.0.0.1:8080` 上添加一个监听器，`app.run()` 在当前线程上为它提供服务，直到你按下 Ctrl-C；之后它把正在处理的请求做完再返回。这个程序里没有协程；[第 3 章](03-http-server.zh.md)会说明协程从哪里开始出现。

## 构建并运行

在 `hello` 目录下：

```sh
xmake f -m release -y
xmake -y
xmake run hello
```

`xmake f` 用来配置项目。第一次配置时，xmake 会下载 PACE 并把它构建成包；之后使用相同 config 的项目会复用已安装的副本。在第二个终端中：

```sh
curl -i http://127.0.0.1:8080/health
curl --data-binary hello http://127.0.0.1:8080/echo
```

预期先得到状态 200 和 `ok`，然后是 `hello`。用 Ctrl-C 停止服务器。保留这个项目：下一章会用你自己写的程序向这个服务器发请求。

如果找不到 PACE 的头文件，检查 `add_packages` 一行。如果 `<pace/tls.hpp>` 之类的头文件能编译，但其中的类型不存在，请打开该模块的 config（见下一节）后重新配置。如果 curl 连不上，说明服务器没有运行，或者 8080 端口已被其他程序占用；后一种情况下服务器会报告绑定错误。

## 启用需要的模块

每个模块都是 `pace` 包的一个 config。程序用到哪些就启用哪些，它们所依赖的模块会自动带上。

| 程序用到 | Config |
|:--|:--|
| 任务、定时器、运行时 | 始终包含 |
| TCP 和 UDP | 始终包含 |
| `http::app`、HTTP/1 客户端和服务器、静态文件与反向代理 | `http1`（默认开启） |
| 统一 HTTP 客户端（`http::get`、`http::client`） | `http_client`（默认开启） |
| WebSocket | `websocket`（默认开启） |
| TLS | `tls = true` |
| DNS | `dns = true` |
| QUIC | `quic = true` |
| HTTP/2 | `http2 = true`（HTTPS 另加 `tls = true`） |
| HTTP/3 | `http3 = true`（同时启用 QUIC） |

```lua
add_requires("pace", {configs = {tls = true, dns = true}})
```

修改 config 后要重新配置再构建；xmake 会安装与之匹配的一份包。包含 `<pace/pace.hpp>` 可使用所有已启用的模块，也可以只包含某个模块的伞头，例如 `<pace/http1.hpp>`。启用某个模块的 config，在适用时也会把它接入 HTTP/1：`dns = true` 后 URL 客户端可以使用主机名，`tls = true` 后可以使用 `https://`。启用 `http2 = true` 后，HTTPS 客户端可以协商 HTTP/2。第一次构建需要 OpenSSL 等第三方库的配置时，xmake 会下载相应依赖。QUIC 和 HTTP/3 会自动启用 PACE TLS。`{http1 = false, websocket = false}` 得到只含运行时、TCP/UDP 和共享 HTTP 类型的包，不依赖任何可选库。

[构建选项](../reference/build-options.zh.md#包-config)列出了所有 config。

## 构建配套程序

大多数章节都会提到 PACE `examples/` 目录中的一个配套程序，它是本章练习的完整、可自检的版本。在你的项目之外另建一个 PACE 检出目录来构建它们：

```sh
git clone https://github.com/TabNahida/PACE.git
cd PACE
xmake f -m release --examples=y -y
xmake -y
xmake run tutorial_tasks
```

`tutorial_tasks` 输出 `Hello, PACE` 后退出。`xmake test` 运行 PACE 的正确性测试。介绍可选模块的章节会给出需要追加到 `xmake f` 的选项；源码构建的选项与包 config 同名（`tls = true` 对应 `--tls=y`）。

## C++ 命名模块（`import pace`）

除了头文件，PACE 也可以通过 C++20 命名模块使用。模块默认关闭；启用 `modules` config，并为目标开启模块扫描：

```lua
add_requires("pace", {configs = {modules = true}})

target("hello_module")
    set_kind("binary")
    add_files("module_main.cpp")
    add_packages("pace")
    set_policy("build.c++.modules", true)
```

`import pace;` 导入本次构建启用的所有模块，相当于 `#include <pace/pace.hpp>`。每个库模块还有自己的命名模块 `pace.<module>`：`pace.runtime`、`pace.net`、`pace.http`、`pace.http1`、`pace.gateway`、`pace.tls`、`pace.dns`、`pace.quic`、`pace.http2`、`pace.http3` 和 `pace.websocket`。每个命名模块只导出自己的名字，所以使用 TCP 的程序要同时导入 `pace.net` 和 `pace.runtime`。下面的程序只需要运行时：

<!-- program: examples/tutorials/01_module.cpp -->
```cpp
#include <coroutine>
#include <iostream>
import pace.runtime;

pace::task<int> answer()
{
    co_await pace::yield();
    co_return 42;
}

int main()
{
    std::cout << pace::run(answer) << '\n';
}
```

把 `import pace.runtime;` 换成 `import pace;` 即可导入全部内容。源文件用到的标准库头文件要放在 `import` 之前包含；不需要包含任何 PACE 头文件。模块不导出宏，xmake 仍然通过 `add_packages("pace")` 传递特性宏定义和链接依赖。

命名模块只是同一组静态库之上的导入接口：包含 PACE 头文件的翻译单元和导入 PACE 模块的翻译单元使用相同的类型，可以链接在一起。构建模块需要 Clang 并在 `PATH` 中提供与之匹配的 `clang-scan-deps`，或者使用 GCC 16 及以上版本；低于 16 的 GCC 会直接报错。MSVC 和 Apple Clang 的模块构建尚未验证。更换编译器、C++ 标准或模块选项后需要重新构建，也不要在不同工具链之间共享已构建的模块接口。已验证的工具链见[构建选项](../reference/build-options.zh.md)。

下一章：[2. 发送 HTTP 请求](02-http-client.zh.md)
