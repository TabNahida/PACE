<!-- source-hash: 9e931ed1fbca -->
# HTTP/1 应用

[English](app.md) · [HTTP/1](README.zh.md)

## 概述

`http1::app` 是只支持 HTTP/1 的小型应用，并不是 `http::app` 的精简版。它汇集路由、静态目录和反向代理，然后通过 HTTP/1 提供服务：用 `run` 在调用线程上运行，用 `run_workers` 在多个工作线程上运行，或用 `serve` 作为 task 运行在你已有的 context 上。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http1.hpp>`（内容在 `<pace/http1/app.hpp>`） | `http1`（默认开启） |

`<pace/http1.hpp>` 只声明 `mount` 和 `proxy` 的选项类型而不定义它们：要传入选项，请包含 `<pace/gateway.hpp>`。

`app` 只是 [`router`](../http/router.zh.md)、[`static_files`、`reverse_proxy`](../gateway/README.zh.md) 和 HTTP/1 [`serve`](server.zh.md) 之上的薄层。它不安装信号处理器，不会自行启动后台线程，也没有中间件、路径参数或 URL 解码。

**`http1::app` 还是 `http::app`。** [`http::app`](../http/app.zh.md) 是多协议服务器：多个明文与 TLS 监听器，支持 HTTP/1.1、HTTP/2 和
HTTP/3，各站点有自己的证书，收到信号时优雅停止，并可重新加载证书。它的站点具有同样的 `route`、`get`、`post`、`mount` 和
`proxy` 成员，路由可以原样在两者之间迁移。`http1::app` 仍是只支持 HTTP/1 的小型应用。

## 概要

```cpp
#include <pace/http1.hpp>

int main()
{
    pace::http1::app app;
    app.get("/", [] { return pace::http::text("hello\n"); })
        .post("/echo", [](pace::http::request request) { return pace::http::text(std::move(request.body)); })
        .mount("/assets", "./public")
        .proxy("/api", "http://127.0.0.1:9000");
    app.run(8080); // http://127.0.0.1:8080, until the process is stopped
}
```

## 类型

### `app`

```cpp
class app
{
public:
    app() = default;
    explicit app(http::router_options options);
    template <class Function>
    app& route(std::string method, std::string path, Function&& function);
    template <class Function>
    app& get(std::string path, Function&& function);
    template <class Function>
    app& post(std::string path, Function&& function);
    template <class Function>
    app& put(std::string path, Function&& function);
    template <class Function>
    app& patch(std::string path, Function&& function);
    template <class Function>
    app& del(std::string path, Function&& function);
    template <class Function>
    app& head(std::string path, Function&& function);
    template <class Function>
    app& options(std::string path, Function&& function);
    template <class Function>
    app& any(std::string path, Function&& function);

    app& mount_routes(std::string prefix, http::router routes);
    app& mount(std::string prefix, std::filesystem::path directory);
    app& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);
    app& proxy(std::string prefix, std::vector<std::string> upstreams);
    app& proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options);
    app& proxy(std::string prefix, std::initializer_list<std::string> upstreams);
    app& proxy(std::string prefix, std::initializer_list<std::string> upstreams, gateway::reverse_proxy_options options);
    app& proxy(std::string prefix, std::string upstream);
    app& proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options);

    void run_workers(std::size_t workers, tcp::endpoint endpoint, const server_options& options = {}) const;
    [[nodiscard]] task<void> serve(io_context& io, tcp::endpoint endpoint, server_options options = {}) const;
    [[nodiscard]] task<void> serve(tcp::listener& listener, server_options options = {}) const;
    void run(tcp::endpoint endpoint, server_options options = {}) const;
    void run(std::uint16_t port = 8080, server_options options = {}) const;

    [[nodiscard]] http::router routes() const;
};
```

**配置。** 注册接口都返回 `*this`，因此可以链式调用。应用默认使用静态路由，由应用处理 `OPTIONS`。
构造时可传入 [`router_options`](../http/router.zh.md#router_options)。例如，`http1::app app({.automatic_options = true});`
让已匹配路径上没有处理器的 `OPTIONS` 请求得到带 `Allow` 的 204 空响应。

| 成员 | 作用 |
|:--|:--|
| `route(method, path, function)` | 在字面路径或模式路径上注册 [`make_handler`](../http/router.zh.md#make_handler) 接受的缓冲或流式处理器 |
| `get`、`post`、`put`、`patch`、`del`、`head`、`options` | 注册 `GET`、`POST`、`PUT`、`PATCH`、`DELETE`、`HEAD` 或 `OPTIONS` |
| `any(path, function)` | 处理其余方法，优先级低于显式方法和 `HEAD` 回退到 `GET`，高于自动 `OPTIONS` |
| `mount_routes(prefix, routes)` | 挂载静态或动态 [`router`](../http/router.zh.md#router_options)，匹配时保留完整路径 |
| `mount(prefix, directory, options)` | 用挂载到路由器上的 [`static_files`](../gateway/README.zh.md#static_files)，为 `prefix` 之下的路径提供 `directory` 中的文件 |
| `proxy(prefix, upstreams, options)` | 用挂载到路由器上的 [`reverse_proxy`](../gateway/README.zh.md#reverse_proxy)，把 `prefix` 之下的请求转发到一个或多个上游基础 URL |

精确路由优先于挂载和代理，后两者之间前缀匹配最长者优先；完整的[匹配规则](../http/router.zh.md#类型)见路由页面。如需读取静态服务或代理服务的缓存统计、清空其缓存，请自己构造服务，改为挂载到 `router` 上。

**提供服务。**

| 成员 | 作用 |
|:--|:--|
| `serve(io, endpoint, options)` | 返回一个 task，开始运行时绑定 `endpoint` 后提供服务；见[服务器页面](server.zh.md#serve)中的 `serve(io_context&, tcp::endpoint, …)` |
| `serve(listener, options)` | 返回一个在你拥有的监听器上提供服务的 task；它借用该监听器 |
| `run(endpoint, options)` | 在调用线程上创建一个 context，在其上服务 `endpoint`，直到该 context 停止或服务失败才返回 |
| `run(port, options)` | 即 `run({"127.0.0.1", port}, options)`：仅回环地址。要监听其他网卡，请传入 `{"0.0.0.0", 8080}` 这样的端点 |
| `run_workers(workers, endpoint, options)` | 创建含 `workers` 个 context 的 `runtime`，每个 context 绑定一个监听 `endpoint` 的监听器并运行：context 0 在调用线程上，其余在 `workers - 1` 个新线程上。runtime 停止时返回 |
| `routes()` | 以 `router` 形式返回路由的副本，供 HTTP/2、HTTP/3、TLS 服务器或自定义适配使用 |

所有提供服务的成员都接受 [`server_options`](server.zh.md#server_options)：接收限制、准入，以及请求头、请求和写出超时，默认值与 `serve` 相同。

提供服务的成员和 `routes()` 都复制路由器。task 不借用应用，静态副本保留原路由表。
如需在线更新，请在构造应用时指定 `{.dynamic = true}`，再修改 `routes()` 返回的副本。
在途请求继续使用选定的处理器。

多于一个 worker 时，`run_workers` 以 `SO_REUSEPORT`（FreeBSD 上为 `SO_REUSEPORT_LB`）绑定每个监听器，由内核把连接分摊给它们；这在 Linux、macOS 和 FreeBSD 上可用。Windows 上只能用一个 worker。端口为 0 时，第一个监听器选取一个空闲端口，其余监听器绑定同一端口。

## 错误

| 情况 | 异常 |
|:--|:--|
| 方法、路径或前缀无效；路由或挂载重复 | 配置调用抛出 `std::invalid_argument` |
| 静态或代理选项无效，或上游 URL 无效 | `mount` 或 `proxy` 抛出 `std::invalid_argument`（见[网关错误](../gateway/README.zh.md#错误)） |
| `mount` 的目录无法打开 | `mount` 抛出 `std::system_error` |
| 绑定或监听失败 | `run`、`run_workers` 或 `serve(io, endpoint, …)` task 抛出 `std::system_error` |
| 在已经运行 PACE context 的线程上调用 `run` 或 `run_workers` | `std::logic_error` |
| `run_workers(0, …)` | `std::invalid_argument` |
| 在没有 `SO_REUSEPORT` 的平台上以多个 worker 调用 `run_workers` | `std::system_error`，错误码 `std::errc::operation_not_supported` |
| `server_options` 中有不为正的超时 | `run` 或 `serve` task 抛出 `std::invalid_argument` |

单个请求和连接的错误由服务器处理，不会离开 `run`；见[服务器页面](server.zh.md#错误)。

## 线程与并发

在提供服务之前于同一线程上完成配置；配置不做同步。`run` 阻塞调用线程，只在该线程上服务。`run_workers` 同时在 `workers` 个线程上服务：这时所有处理器、静态服务和代理都会在多个线程上并发运行，处理器之间共享的状态必须同步。网关服务本身已经做了同步（见[网关的线程说明](../gateway/README.zh.md#线程与并发)）。

如需从代码中停止 `run` 或 `run_workers`（例如收到信号时），请用 `serve` 配合你自己的 `io_context` 或 `runtime`，然后停止它（见[优雅关闭](../../tutorial/09-graceful-shutdown.zh.md)）。

## 生命周期与所有权

app 拥有它的路由器。`serve`、`run` 和 `routes` 持有它的副本而不借用 app，因此在 `serve` task 仍在运行时可以销毁 app。`serve(listener, …)` 借用监听器，监听器必须比 task 活得更久。处理器的捕获与持有它们的路由同生命周期。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `run` 的端口 | 8080 |
| `run(port)` 的地址 | `127.0.0.1` |
| `server_options` | 见[服务器页面](server.zh.md#限制与默认值) |
| 监听队列（backlog） | 1024 |
| worker 监听器 | 每个 context 一个，`workers > 1` 时使用 `SO_REUSEPORT` |
| `gateway::static_files_options`、`gateway::reverse_proxy_options` | 见[网关默认值](../gateway/README.zh.md#限制与默认值) |

## 参见

- [路由](../http/router.zh.md)、[HTTP/1 服务器](server.zh.md)、[网关服务](../gateway/README.zh.md)
- [`pace::run`](../runtime/run.zh.md)、[runtime 与 worker](../runtime/runtime.zh.md)
- 教程：[HTTP 服务器](../../tutorial/03-http-server.zh.md)、[worker 与线程](../../tutorial/08-workers-and-threads.zh.md)、[网关](../../tutorial/14-gateway.zh.md)
