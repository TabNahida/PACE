<!-- source-hash: 51bb02b2b7d9 -->
# 3. 构建 HTTP 服务器

[English](03-http-server.md) · [学习路线](README.zh.md) · [上一章：HTTP 请求](02-http-client.zh.md)

本章在[第 1 章](01-install-and-first-program.zh.md)的服务器上继续扩展：`http::app` 如何应答请求、如何构造响应，以及处理函数如何在不阻塞服务器的前提下等待。继续修改 `hello` 项目的 `main.cpp`。每次修改后，先停止服务器，再用 `xmake -y hello` 和 `xmake run hello` 重新构建并运行。

## app 如何应答请求

第 1 章的 `main.cpp` 用下面几行搭起服务器：

<!-- snippet: tutorial-http-server-start -->
```cpp
pace::http::app app;
app.get("/health", [] { return pace::http::text("ok\n"); });
app.post("/echo", [](pace::http::request request) { return pace::http::text(std::move(request.body)); });
app.listen({"127.0.0.1", 8080});
app.run();
```

`http::app` 把在哪里监听和如何运行分开。`listen` 在 `127.0.0.1:8080` 上添加一个明文监听器；要监听所有网络接口，传入 `{"0.0.0.0", 8080}`。`run` 绑定所有监听器，在当前线程上提供服务，按 Ctrl-C 或收到 `SIGTERM` 时处理完进行中的请求再平滑停止。同一张路由表服务于包启用的每一种协议：包启用 `http2` 时，同一个监听器还接受不加密的 HTTP/2，`curl --http2-prior-knowledge http://127.0.0.1:8080/health` 就会使用它。[`http1::app`](../reference/http1/app.zh.md) 是更小的、只支持 HTTP/1 的服务器，成员同样是 `route`、`get`、`post`、`mount` 和 `proxy`。

请求在 app 中的流转如下：

```mermaid
flowchart LR
    clear["明文监听器"] -->|"HTTP/2 前言"| h2["HTTP/2"]
    clear -->|"其他字节"| h1["HTTP/1.1"]
    tls["TLS 监听器"] -->|"ALPN h2"| h2
    tls -->|"其他"| h1
    udp["与 TLS 监听器同号的<br/>UDP 端口上的 QUIC"] --> h3["HTTP/3"]
    h1 --> site["按 Host 或 :authority<br/>选择站点"]
    h2 --> site
    h3 --> site
    site --> router["路由器：先精确路径，<br/>再最长的挂载或代理前缀"]
    router --> handler["处理函数<br/>返回响应"]
    site -->|"错投或 Host 无效"| bad["421 或 400"]
    router -->|"无匹配"| miss["404 或 405"]
```

明文连接的头几个字节，或 TLS 握手协商出的 ALPN 协议，决定使用哪种协议。`Host` 字段（HTTP/2 和 HTTP/3 中是 `:authority`）决定站点；这个 app 没有自己的站点，所以它的路由构成默认站点，应答所有主机。随后站点的路由器选出处理函数，响应按连接所用的协议封帧。本章末尾的[添加 HTTPS](#添加-https) 会加上 TLS 监听器和 HTTP/3。

处理函数可以接受 `http::request`，也可以不带参数，返回一个 `http::response`。`http::text`、`http::html` 和 `http::json` 用你已有的字符串生成带相应内容类型的响应；`json` 不会替你做任何序列化。

对运行中的服务器试试这些请求：

- `curl -i http://127.0.0.1:8080/missing`：没有匹配的路由，路由器返回 404。
- `curl -I http://127.0.0.1:8080/health`：HEAD 使用 GET 的处理函数，响应发送时不带 body。
- `curl -i -X POST http://127.0.0.1:8080/health`：路径存在但不支持 POST，返回 405 并带上 `Allow: GET, HEAD`。
- `curl -i 'http://127.0.0.1:8080/health?probe=1'`：查询串不参与匹配；处理函数仍能在 `request.target` 中看到它。

路径按精确、区分大小写的方式匹配，不做百分号解码，也没有通配符。

## 自己构造响应

`http::text` 只是一个快捷方式。为了让后面的路由写得简短，在包含头文件之后加上 `namespace http = pace::http;`。然后把 echo 路由换成直接填写 `http::response` 字段的版本：

<!-- snippet: tutorial-http-server-echo -->
```cpp
app.post(
    "/echo",
    [](http::request request)
    { return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
);
```

运行 `curl -i --data-binary hello http://127.0.0.1:8080/echo`，预期得到 `hello` 和新的内容类型。移动 `request.body` 会把已缓冲的字符串交给响应，不做复制。`response` 还有 `status`、`headers` 和 `close` 字段。不要自己设置 `Content-Length` 或 `Connection`：这些分帧头部由服务器写出。其他方法使用 `app.route("PUT", "/echo", handler)`。

## 加入真正的挂起点

包含 `<chrono>`，再添加一个需要等待的路由：

<!-- snippet: tutorial-http-server-slow -->
```cpp
app.get(
    "/slow",
    []() -> pace::task<http::response>
    {
        co_await pace::sleep_for(std::chrono::milliseconds(5));
        co_return http::text("done\n");
    }
);
```

现在处理函数返回 `task<response>`，以 `co_return` 结束；app 两种形式都接受。等待期间，事件循环继续服务其他连接。`pace::sleep_for` 使用处理函数所在的事件循环。仅有协程语法并不会把工作移出事件循环：阻塞调用（例如同步的数据库查询）仍会阻塞这个循环上的所有连接。[第 8 章](08-workers-and-threads.zh.md)说明这类工作应放在哪里。

## 在处理函数中等待另一个请求

调用其他服务的处理函数使用异步客户端，这样等待期间事件循环仍在提供服务。包含声明它的
`<pace/http_client.hpp>`，再添加：

<!-- snippet: tutorial-http-server-proxy -->
```cpp
app.get(
    "/proxy",
    []() -> pace::task<http::response>
    {
        auto reply = co_await http::async_get("http://127.0.0.1:8080/health");
        co_return http::text("upstream said: " + reply.body, reply.status);
    }
);
```

`curl http://127.0.0.1:8080/proxy` 输出 `upstream said: ok`：处理函数向同一个服务器请求 `/health`，再用得到的回复构造自己的响应。请构造新的响应，不要把客户端的 `reply` 原样返回：`reply.headers` 保存着收到的全部头部，其中包括 `Content-Length`，它由服务器自己写出，出现在处理函数的响应中会被拒绝。[第 2 章](02-http-client.zh.md)的阻塞式 `http::get` 在这里会抛出异常，因为它拒绝在正在运行的 PACE 上下文中执行。异步调用没有默认截止时间；[第 7 章](07-structured-concurrency.zh.md)会加上它。

## 完整程序

加上本章的所有修改后，`main.cpp` 如下：

<!-- program: examples/tutorials/03_server.cpp -->
```cpp
#include <pace/http/app.hpp>
#include <pace/http_client.hpp>

#include <chrono>
#include <iostream>

namespace http = pace::http;

int main()
{
    try
    {
        pace::http::app app;
        app.get("/health", [] { return pace::http::text("ok\n"); });
        app.post(
            "/echo",
            [](http::request request)
            { return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
        );
        app.get(
            "/slow",
            []() -> pace::task<http::response>
            {
                co_await pace::sleep_for(std::chrono::milliseconds(5));
                co_return http::text("done\n");
            }
        );
        app.get(
            "/proxy",
            []() -> pace::task<http::response>
            {
                auto reply = co_await http::async_get("http://127.0.0.1:8080/health");
                co_return http::text("upstream said: " + reply.body, reply.status);
            }
        );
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

像上面那样用 curl 试试 `/health`、`/echo`、`/slow` 和 `/proxy`。PACE 的 CI 会构建这个文件并逐一检查这些路由。

## 用配套程序检查

在 PACE 源码目录中，`xmake run tutorial_http` 用一个带显式请求限制的 `http::app` 在空闲端口上提供 `/health`、`/echo` 和 `/slow`，用 `async_get` 请求 `/health?probe=1` 和 `/slow`，输出 `HTTP /health and /slow verified` 后退出。它用 `serve` 运行这个 app，即在 `pace::run` 的上下文中以任务形式运行同一个服务器，再用 `app.stop()` 结束它。`xmake run tutorial_http serve` 用 `app.run()` 在 8080 端口上保持同样的服务器，直到按下 Ctrl-C。

## 给流式路由设置截止时间

`listen` 的第二个参数是 `http::listen_options`，其中的 `http1` 成员是 `http1::server_options`，保存 HTTP/1 的限制和期限。
默认期限都是有限的：`header_timeout`（60 秒）限制等待每个请求头的时间，因此也会关闭空闲的 keep-alive 连接；
`request_timeout`（5 分钟）限制接收一个请求的时间，包括路由通过 `body_reader` 读取正文。`send_timeout`
（60 秒）会关闭客户端不再读取响应的连接；它衡量的是写出没有进展的时间，因此服务器发送事件等长时间响应不会被截断。把某个期限设为
`std::nullopt` 即可禁用。
[监听器选项](../reference/http/app.zh.md#listen_options)、[HTTP/1 服务器选项](../reference/http1/server.zh.md#server_options)

从 1.2.1 起，`app.listen({"0.0.0.0", 8080})` 和 `app.listen({"::", 8080})` 默认同时监听 IPv4 和 IPv6。
本章的回环示例仍只在本机可访问。只开放 IPv4 时写成
`app.listen({"0.0.0.0", 8080}, {.family = pace::http::listen_family::ipv4})`。
[`listen_tls`](../reference/http/app.zh.md#listen_options) 同样适用。

## 添加 HTTPS

提供 HTTPS 需要证书和 `tls = true` 包 config。之后用 `app.certificate(chain, key)` 和 `app.listen_tls(endpoint)` 添加 TLS 监听器，它提供 HTTP/1.1，启用 `http2` 时还提供 HTTP/2；启用 `http3` 后，其选项还可以在同一端口号上加上 HTTP/3。[第 10 章](10-tls-and-dns.zh.md)用本地测试证书配置 TLS；之后 [HTTP 实用配方](../guides/http-recipes.zh.md)给出 HTTPS 服务器，并涵盖连接复用、截止时间、body 限制、流式响应和客户端关闭策略，供应用需要时查阅。完整约定见[多协议服务器](../reference/http/app.zh.md)、[HTTP/1](../reference/http1/README.zh.md) 和[路由](../reference/http/router.zh.md)参考。

下一章：[4. 任务与定时器](04-tasks-and-timers.zh.md)
