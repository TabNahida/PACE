<!-- source-hash: 7ac31fe7933b -->
# 2. 发送 HTTP 请求

[English](02-http-client.md) · [学习路线](README.zh.md) · [上一章：第一个程序](01-install-and-first-program.zh.md)

发一个 HTTP 请求不需要协程、事件循环或 `run`：直接客户端会阻塞调用线程并返回响应。学习本章时，请在一个终端里保持[第 1 章](01-install-and-first-program.zh.md)的 `hello` 服务器运行。

## 编写客户端

在 `hello` 项目中保存为 `client.cpp`：

<!-- program: examples/tutorials/02_client.cpp -->
```cpp
#include <pace/http_client.hpp>

#include <iostream>

int main()
{
    try
    {
        auto reply = pace::http::get("http://127.0.0.1:8080/health");
        std::cout << reply.status << " " << reply.body;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

在 `xmake.lua` 中为它添加一个目标：

```lua
target("client")
    set_kind("binary")
    add_files("client.cpp")
    add_packages("pace")
```

用 `xmake -y client` 构建，再运行 `xmake run client`。预期输出 `200 ok`。

`get` 会建立连接、发送请求、读取完整响应并关闭连接，然后才返回。它阻塞当前线程，`reply` 拥有自己的状态码、头部和 body。404 这样的 HTTP 错误状态是一个响应，而不是异常：请检查 `reply.status`。连接错误和超时抛出 `std::system_error`，格式错误的响应抛出 `http::protocol_error`。客户端不会跟随重定向，也不会重试请求。

`pace::http::get` 来自统一客户端 `<pace/http_client.hpp>`。它使用 HTTP/1.1，包构建了 HTTP/2 时还会在 `https://` URL 上提供 HTTP/2；同一行代码在每种构建中都能使用。`pace::http1::get`（来自 `<pace/http1.hpp>`）、`pace::http2::get` 和 `pace::http3::get` 固定使用一个版本，并且还接受该版本的限制参数。

## 发送 body

把 `get` 那一行换成：

<!-- snippet: tutorial-http-client-post -->
```cpp
auto reply = pace::http::post("http://127.0.0.1:8080/echo", "hello", "text/plain");
```

重新构建并运行客户端，预期输出 `200 hello`。第三个参数是 `Content-Type`；省略时 body 以 `application/octet-stream` 发送。

## 选择超时

直接调用默认有 30 秒的总预算，涵盖建立连接、发送请求和接收响应。要让一次 GET 只用两秒，包含 `<chrono>` 并在 URL 后传入选项：

<!-- snippet: tutorial-http-client-timeout -->
```cpp
auto reply = pace::http::get("http://127.0.0.1:8080/health", {.timeout = std::chrono::seconds(2)});
```

预算用尽时，调用抛出 `std::system_error`，错误码为 `std::errc::timed_out`。停掉服务器再运行客户端，可以看到连接被拒绝时的报错。

## 使用其他方法

`fetch` 发送你自己构造的请求，例如一个 HEAD 请求：

<!-- snippet: tutorial-http-client-fetch -->
```cpp
pace::http::request request;
request.method = "HEAD";
auto reply = pace::http::fetch("http://127.0.0.1:8080/health", std::move(request));
```

预期输出 `200 `，body 为空。URL 提供请求目标和 `Host` 头部；你自己添加的 `Host` 头部会被拒绝。请求需要的其他内容通过 `request.headers` 和 `request.body` 设置。

## 访问主机名和 HTTPS

前面的 URL 都使用数字地址，默认构建即可支持。主机名 URL 需要 DNS，`https://` URL 需要 TLS。在 `xmake.lua` 中启用两者后重新配置；xmake 第一次会下载 OpenSSL：

```lua
add_requires("pace", {configs = {dns = true, tls = true}})
```

然后同样的调用就能访问公开的 HTTPS 服务器：

<!-- snippet: tutorial-http-client-https -->
```cpp
auto reply = pace::http::get("https://example.com/");
```

HTTPS 使用系统信任根验证服务器证书，并核对 URL 中的主机名。若要添加私有 CA，请把它载入一个
`tls::config`，再交给客户端：`pace::http::client client(io, {.tls = trust});`；也可以在某个版本自己的调用中
把它放在 URL 之前传入，例如 `pace::http1::get(trust, url)`。
[第 10 章](10-tls-and-dns.zh.md)介绍如何配置私有 CA 和本地 TLS 对端。

## 一次调用完成 TCP 和 UDP

TCP 和 UDP 也有同类的直接调用。配合[第 5 章](05-tcp.zh.md)的 TCP 回显服务器：

<!-- snippet: tutorial-http-client-tcp -->
```cpp
auto reply = pace::tcp::exchange({"127.0.0.1", 9090}, pace::as_bytes("ping"), 4);
```

配合[第 6 章](06-udp.zh.md)的 UDP 回显服务器：

<!-- snippet: tutorial-http-client-udp -->
```cpp
auto packet = pace::udp::exchange({"127.0.0.1", 9091}, pace::as_bytes("hello"));
if (packet.truncated)
{
    throw std::runtime_error("UDP reply truncated");
}
```

包含 `<pace/net.hpp>`；TCP 和 UDP 在包的每种构建中都有。两者都接受与 HTTP 调用相同的超时选项。TCP 需要给出回复的长度，因为 TCP 不保留消息边界；UDP 返回一个数据报及其发送方。

## 组合多项工作时改用异步

在 PACE 协程内部，使用 `async_get`、`async_post` 或 `async_fetch`：

<!-- snippet: tutorial-http-client-async -->
```cpp
pace::run(
    []() -> pace::task<void>
    {
        auto reply = co_await pace::http::async_get("http://127.0.0.1:8080/health");
        std::cout << reply.body;
    }
);
```

`pace::run` 在当前线程上创建事件循环，并把协程运行到结束。请求等待期间，事件循环可以处理其他工作。当程序本身已经在运行任务、处理连接或同时发出多个请求时，就该使用异步形式。阻塞调用在正在运行的 PACE 上下文中被调用时会抛出 `std::logic_error`，所以处理函数和协程里一律使用异步形式。异步调用不附加 30 秒预算；需要时请自行设置截止时间（[第 7 章](07-structured-concurrency.zh.md)）。

配套程序 `xmake run tutorial_http_client` 在本地监听器上用 HTTP/1 服务器提供一个协程处理函数，并用 `http::client` 检查它的分块响应和 trailer。[第 4 章](04-tasks-and-timers.zh.md)讲解任务和 `pace::run`。[HTTP/1](../reference/http1/README.zh.md) 和 [URL 客户端](../reference/http/clients.zh.md)列出了所有重载和默认值。

## 复用连接

在发出一组相关请求的协程中保留客户端。启用 HTTP/1 后，先后向同一源发出的两次请求可复用一条 TCP 连接。

<!-- snippet: tutorial-http-client-reuse -->
```cpp
#include <pace/http_client.hpp>

pace::task<void> read_pages(pace::io_context& io, std::string origin)
{
    pace::http::client client(io);
    auto first = co_await client.get(origin + "/first");
    auto second = co_await client.get(origin + "/second");
}
```

## 逐块读取 HTTP/1 响应

从 1.2.1 起，已有 [HTTP/1 连接](../reference/http1/client.zh.md) 时，可在协程中按需读取正文。
这里每次写完当前块才请求下一块。上传时还可设置 `flow.upload`，返回空串表示结束。

<!-- snippet: tutorial-http-client-stream -->
```cpp
#include <pace/http1.hpp>

#include <iostream>

pace::task<void> download(pace::http1::connection& connection)
{
    pace::http::request_stream flow;
    flow.receive = [](const pace::http::response&, pace::http::body_reader& reader) -> pace::task<void>
    {
        for (auto part = co_await reader.read(); !part.empty(); part = co_await reader.read())
        {
            std::cout << part;
        }
    };
    pace::http::request get{.method = "GET", .target = "/", .headers = {{"Host", "localhost"}}};
    auto reply = co_await connection.request(std::move(get), std::move(flow));
    std::cout << "HTTP " << reply.status << '\n';
}

```

## 在自定义流上切换协议

从 1.2.2 起，网关可以先按自己的路由连接上游，再把支持双向读写的流交给
`http1::basic_connection<any_stream>`。使用 TLS 时先完成握手。准备一个不带正文的 HTTP/1.1 请求，
填入 `Host` 和 `Upgrade`，省略 `Connection`。调用 `co_await client.request_upgrade(std::move(req))`。
结果中有 `tunnel` 时，用它转发后续字节。否则按普通响应处理 `response`。
[HTTP/1 客户端参考](../reference/http1/client.zh.md)说明了 WebSocket 校验与超时的范围。

## 使用 HTTP/3 通告

在 HTTP/1 或 HTTP/2 之外，为包启用 `tls = true` 和 `http3 = true`。用同一个 `http::client`
发送两次 HTTPS 请求。若首次应答包含 `Alt-Svc: h3=":443"; ma=600`，第二次请求即可尝试在 UDP 443 端口建立 QUIC。
启用 DNS 后，若 HTTPS 记录通告 `h3`，首次请求也可以使用 QUIC。

QUIC 默认先行 250 毫秒。若 UDP 报文被丢弃，客户端会启动 TCP/TLS，并使用先完成握手的连接。
查看 `response.version` 即可得知请求使用的协议。用 `pool_options::http3_race_delay` 调整先行时间，
或把 `pool_options::upgrades` 设为
`http::upgrade_policy::http2`（或 `none`）关闭发现。[客户端参考](../reference/http/clients.zh.md#http3-发现与回退)

使用默认选项时，客户端的每次调用按下面的方式选择连接（`version` 为 `http::protocol::http3` 的客户端直接使用 QUIC）：

```mermaid
flowchart TD
    call["client.get(url)"] --> origin["从 URL 得到源：<br/>scheme、主机和端口"]
    origin --> open{"有到这个源的已打开连接，<br/>且还能再承载一个请求？"}
    open -->|是| send["在这条连接上发送请求"]
    open -->|否| h3{"https，且 Alt-Svc 或<br/>DNS HTTPS 记录通告了 HTTP/3？"}
    h3 -->|否| tcp["新建 TCP 连接；<br/>https 再加 TLS，构建了 HTTP/2 时提供 h2"]
    h3 -->|是| race["先连 QUIC，250 毫秒后再连 TCP 和 TLS；<br/>先完成握手者胜出"]
    tcp --> send
    race --> send
    send --> reply["得到响应；记下其中的 Alt-Svc，<br/>供以后新建连接时使用"]
```

一条 HTTP/1.1 连接同一时间只承载一个请求，所以对同一个源的并发请求会打开更多连接；HTTP/2 和 HTTP/3
可以同时承载多个请求，上限是各自的流数限制。`upgrades` 设为 `none` 或 `http2` 时，或者经由代理路由时，
客户端不会走 HTTP/3 分支。

下一章：[3. 构建 HTTP 服务器](03-http-server.zh.md)
