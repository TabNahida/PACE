<!-- source-hash: f4ee9b089023 -->
# 14. 静态文件与反向代理

[English](14-gateway.md) · [学习路线](README.zh.md) · [上一章：QUIC 与 HTTP/3](13-quic-and-http3.zh.md)

`http::app` 还可以提供一个目录，并把某个路径前缀转发给其他服务器。这些网关服务随 `http1` config 提供（默认开启）。它们的选项位于命名空间 `pace::gateway`，由 `<pace/gateway.hpp>` 声明；`<pace/http/app.hpp>` 已经包含了它们。

## 挂载一个目录

创建 `public/index.html`，内容为 `<h1>Hello from PACE</h1>`。保存为 `gateway.cpp`，并添加一个使用 `add_packages("pace")` 的 `gateway` 目标：

<!-- program: examples/tutorials/14_gateway.cpp -->
```cpp
#include <pace/http/app.hpp>

int main()
{
    pace::http::app app;
    app.mount("/", "./public");
    app.listen({"127.0.0.1", 8080});
    app.run();
}
```

在包含 `public` 的目录中运行它（`xmake run` 在构建目录中启动程序，所以要在项目目录下使用 `xmake run -w . gateway`），然后打开 `http://127.0.0.1:8080/`。`mount` 在被调用时检查目录：如果那里没有 `./public`，它会抛出 `std::system_error`，而这个没有 `catch` 的程序随之终止。`/index.html` 返回同一个文件。如果改为挂载到 `/assets`，`/assets/index.html` 就映射到 `public/index.html`。目录之外的文件绝不会被提供，也不会生成目录列表。

## 添加反向代理

再运行一个 PACE 程序作为 9000 端口上的 API 服务器（`api.cpp`，另一个使用 `add_packages("pace")` 的目标）：

<!-- program: examples/tutorials/14_api.cpp -->
```cpp
#include <pace/http/app.hpp>

int main()
{
    pace::http::app origin;
    origin.get("/hello", [] { return pace::http::text("hello from the API\n"); });
    origin.listen({"127.0.0.1", 9000});
    origin.run();
}
```

在 `gateway.cpp` 中，在 `app.listen` 之前加上：

<!-- snippet: tutorial-gateway-proxy -->
```cpp
app.proxy("/api", "http://127.0.0.1:9000");
```

现在 `http://127.0.0.1:8080/api/hello` 返回 `hello from the API`。默认会去掉前缀，所以上游收到的是 `/hello`。更具体的 `/api` 挂载优先于 `/`，精确路由又优先于挂载。要把请求分摊到两个提供相同 API 的上游，传入两个 URL：

<!-- snippet: tutorial-gateway-balance -->
```cpp
app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"});
```

请求轮流发往各个上游（轮询），并复用空闲的上游连接。失败的交换不会在另一个上游上重放。

有了两个上游后，网关的服务方式如下：

```mermaid
flowchart LR
    client["curl"] --> app["127.0.0.1:8080 上的 http::app"]
    app -->|"/api/hello"| proxy["代理 /api：去掉前缀"]
    app -->|"/index.html"| files["挂载 /：./public 下的文件"]
    proxy -->|"/hello，轮流"| a[":9000 上的 API"]
    proxy -->|"/hello，轮流"| b[":9001 上的 API"]
```

## 由应用决定如何连接上游

从 1.2.3 起，可以把上面的 `app.proxy` 调用替换为以下代码。它只接受 GET，把响应正文限制为 1 MiB，
并用应用提供的 TCP 流访问同一个本地服务。试着运行 `curl -i -X POST http://127.0.0.1:8080/api/hello`，
即使已有空闲上游连接，也会收到本地返回的 403。

<!-- snippet: tutorial-gateway-route -->
```cpp
pace::gateway::reverse_proxy_options options;
options.route = [](const pace::http::request& req) -> pace::task<pace::gateway::upstream_route>
{
    pace::gateway::upstream_route route;
    if (req.method != "GET")
    {
        route.rejection = pace::http::text("Read only", 403);
        co_return route;
    }
    route.reuse_scope = "local-api-v1";
    route.max_response_bytes = 1024 * 1024;
    route.connect = [](const pace::gateway::upstream_target& target) -> pace::task<pace::any_stream>
    {
        pace::tcp::endpoint peer{target.host, target.port};
        auto socket = co_await pace::tcp::connect(peer);
        co_return pace::any_stream(std::move(socket));
    };
    co_return route;
};
app.proxy("/api", "http://127.0.0.1:9000", options);
```

这里的固定复用键只适用于单一策略的本地服务。多个租户共用上游时，先验证身份，再按租户、目标主机及策略版本分组。
省略 `reuse_scope` 可让每个请求独立建连。示例只适用于明文数字地址。加密上游需要应用完成证书验证和协议协商。
如需在已授权的会话之间共享公共响应，请设置缓存预算，并将 `route.cache_scope` 设为标识租户、源站和策略版本的键。
详见[网关参考](../reference/gateway/README.zh.md#应用路由与连接复用)。

## 开启有界缓存

缓存默认关闭。包含 `<chrono>`，把静态挂载换成：

<!-- snippet: tutorial-gateway-file-cache -->
```cpp
using namespace std::chrono_literals;
pace::gateway::static_files_options files;
files.cache.max_bytes = 16 * 1024 * 1024;
files.cache.ttl = 10s;
files.cache_control = "public, max-age=10";
app.mount("/", "./public", files);
```

现在 PACE 会把文件内容保留最多十秒，所以对文件的修改在这段时间内可能看不到。`cache_control` 为下游缓存设置 `Cache-Control` 头部；它并不会开启 PACE 自己的缓存。缓存预算和文件大小限制是两个独立的设置。

要改为配置代理：

<!-- snippet: tutorial-gateway-proxy-options -->
```cpp
pace::gateway::reverse_proxy_options proxy;
proxy.balance = pace::gateway::load_balance::least_connections;
proxy.timeout = 2s;
proxy.cache.max_bytes = 32 * 1024 * 1024;
proxy.cache.ttl = 10s;
app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"}, proxy);
```

只有符合条件的公共 GET 响应才会被存储。要让 `/hello` 可以缓存，让它的处理函数返回带有 `Cache-Control: public, max-age=10` 头部的响应。带 cookie 或 `Vary` 的响应，以及带凭据或 cookie 的请求，都会绕过这个共享缓存。

## 使用多个工作线程

在 Linux、macOS 和 FreeBSD 上，把 `app.run()` 换成：

<!-- snippet: tutorial-gateway-workers -->
```cpp
app.run({.workers = 4});
```

每个工作线程都有自己的事件循环、监听器和上游连接池；它们通过 `SO_REUSEPORT` 共享端口。这个调用会一直阻塞，直到按下 Ctrl-C 或收到 `SIGTERM` 并完成平滑停止，调用线程本身就是四个工作线程之一。Windows 没有 `SO_REUSEPORT`，在那里用多个工作线程调用 `run` 会抛出异常。要监听所有网络接口，给 `listen` 传入 `{"0.0.0.0", 8080}`。要由自己的代码停止服务器，调用 `app.stop()`，或者用 `app.serve()` 以任务形式运行同一个服务器（见[第 9 章](09-graceful-shutdown.zh.md)和[多协议服务器](../guides/multi-protocol-server.zh.md)）。

改一改挂载前缀，然后用 curl 发送 HEAD 请求和字节范围请求（`curl -r 0-3 http://127.0.0.1:8080/`）。比较 `files.cache.max_bytes = 0` 与开启缓存时的差别。[网关参考](../reference/gateway/README.zh.md)解释校验器、失效、并发、限制，以及它与完整 nginx 部署的区别。[I/O 后端](../reference/runtime/io-backends.zh.md)和[网关性能测量](../performance/http-gateway.zh.md)介绍进一步的调优。

下一章：[15. 使用和运行 SOCKS5 代理](15-socks5.zh.md)
