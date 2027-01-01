<!-- source-hash: b6052ad04cde -->
# 多协议服务器

[English](app.md) · [HTTP](README.zh.md)

## 概述

`http::app` 是一个用 C++ 配置的 nginx 风格服务器：若干 TCP 监听器提供 HTTP/1.1 与 HTTP/2，并可在 TLS 监听器的端口号上
提供 HTTP/3；请求按 `Host` 字段或 `:authority` 分发到各虚拟主机（站点），TLS 证书按 SNI 选择，收到 `SIGHUP` 时重新加载。
`run` 在工作线程上提供服务，收到 `SIGINT` 和 `SIGTERM` 时优雅停止；`serve` 是同一个服务器，作为 task 运行在你自己运行的
上下文上。

| 头文件 | 包 config |
|:--|:--|
| `<pace/http/app.hpp>`，由 `<pace/gateway.hpp>` 包含 | `http1`（默认开启）；TLS、HTTP/2 和 HTTP/3 部分分别需要 `tls`、`http2`、`http3` |

使用 `http::app` 时包含 `<pace/gateway.hpp>`；单独的 `<pace/http/app.hpp>` 和总头文件 `<pace/pace.hpp>` 也声明它。
`<pace/http.hpp>` 和 `<pace/http1.hpp>` 不声明：它们只到路由器和 [`http1::app`](../http1/app.zh.md) 为止。

这些名字位于命名空间 `pace::http`，由命名模块 `pace.gateway` 导出。应用建立在网关监听器（[`serve_gateway`](../gateway/README.zh.md#共用-tcp-监听器)）、
HTTP/1、HTTP/2 与 HTTP/3 服务器及其 `server_options`、[路由器](router.zh.md)和[网关服务](../gateway/README.zh.md)之上，
自己不实现任何协议。它没有配置文件格式。

构建中没有的功能在编译期就不出现在 API 中：没有 TLS 时没有 `listen_tls`、`tls_listen_options`、`certificate`、
`reload_certificates` 和 `run_options::on_reload`；没有 HTTP/2 时没有 `http2` 字段，监听器只提供 HTTP/1.1；没有 HTTP/3
时没有 `http3_listen_options` 和 `tls_listen_options::http3`。剩下的部分在每种构建中含义都相同。

### `http1::app` 与 `http::app`

| | [`http1::app`](../http1/app.zh.md) | `http::app` |
|:--|:--|:--|
| 协议 | HTTP/1.1 | HTTP/1.1、h2c、TLS 上的 HTTP/1.1 与 HTTP/2、HTTP/3 |
| 监听器 | 一个端点 | 任意多个：明文、TLS 或重定向 |
| 虚拟主机 | 通过 `router::host` | 站点，各有自己的路由和证书 |
| 信号 | 无 | `SIGINT`/`SIGTERM` 时优雅停止，`SIGHUP` 时重新加载证书 |
| 在代码中停止 | 停止你自己的上下文 | `stop()` |

两者都支持 `route`、相同的方法快捷接口、`any`、`mount` 和 `proxy`。`http1::app` 仍是小型的
HTTP/1 专用应用；`http::app` 并不取代它。

## 概要

```cpp
#include <pace/gateway.hpp>

int main()
{
    pace::http::app app;
    app.get("/", [] { return pace::http::text("default site\n"); });
    app.site({"example.com", "www.example.com"})
        .get("/", [] { return pace::http::text("example.com\n"); })
        .mount("/assets", "./public");
    app.site({"*.api.example.com"}).proxy("/", "http://127.0.0.1:9000");
    app.listen({"127.0.0.1", 8080});
    app.run(); // until SIGINT or SIGTERM
}
```

带 TLS、HTTP/3 和重定向（需要包含 TLS 与 HTTP/3 的构建）：

```cpp
pace::http::app app;
app.certificate("default.pem", "default-key.pem");
app.site({"example.com"}).certificate("example.pem", "example-key.pem").get("/", handler);
app.listen({"0.0.0.0", 80}, {.https_redirect = pace::http::https_redirect_options{}});
app.listen_tls({"0.0.0.0", 443}, {.http3 = pace::http::http3_listen_options{}});
app.run({.workers = 4});
```

## 类型

### `app`

```cpp
class app
{
public:
    app();
    explicit app(router_options options);
    app(app&&) noexcept;
    app& operator=(app&&) noexcept;

    // The default site
    template <class Function> app& route(std::string method, std::string path, Function&& function);
    template <class Function> app& get(std::string path, Function&& function);
    template <class Function> app& post(std::string path, Function&& function);
    template <class Function> app& put(std::string path, Function&& function);
    template <class Function> app& patch(std::string path, Function&& function);
    template <class Function> app& del(std::string path, Function&& function);
    template <class Function> app& head(std::string path, Function&& function);
    template <class Function> app& options(std::string path, Function&& function);
    template <class Function> app& any(std::string path, Function&& function);
    app& mount_routes(std::string prefix, router routes);
    app& mount(std::string prefix, std::filesystem::path directory);
    app& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);
    app& proxy(std::string prefix, std::vector<std::string> upstreams);   // and the five other proxy overloads
    app& certificate(std::filesystem::path chain, std::filesystem::path key);           // TLS builds
    app& certificate(std::shared_ptr<const crypto::credentials> identity);              // TLS builds
    [[nodiscard]] http::site& default_site() noexcept;

    http::site& site(std::vector<std::string> names);
    http::site& site(std::vector<std::string> names, router_options options);
    app& on_error(handler_error_callback callback);
    app& observe(std::shared_ptr<gateway::observer> sink);
    app& observe_writes(std::shared_ptr<gateway::observer> sink);

    app& listen(tcp::endpoint endpoint, listen_options options = {});
    app& listen_tls(tcp::endpoint endpoint, tls_listen_options options = {});           // TLS builds

    void run(run_options options = {}) const;
    [[nodiscard]] task<void> serve(serve_options options = {}) const;
    void stop();
    void reload_certificates();                                                         // TLS builds
};
```

**配置。** 直接设置在应用上的路由、挂载、代理和证书属于默认站点；这些成员的行为与 [`site`](#site) 上的相同，并返回
`*this`。`site(names)` 添加一个站点并返回它，该引用在应用存活期间一直有效。`listen` 和 `listen_tls` 添加监听器，一个应用
可以有任意多个。请在开始服务前于同一个线程上完成配置。需要在线修改路由时请使用动态路由器。

`http::app app({.automatic_options = true});` 让已匹配路径上没有处理器的 `OPTIONS` 请求得到带 `Allow` 的 204 响应。
默认站点和每个 `site(names)` 都继承应用的[路由选项](router.zh.md#router_options)。使用 `site(names, options)` 可为
单个站点指定两项设置。例如，`app.site({"manual.example"}, {})` 使用静态路由并关闭该站点的自动应答。
每个站点都有独立的路由表。启用 `.dynamic = true` 时，请保留 `site.routes()` 或 `app.default_site().routes()` 返回的副本以便在线更新。

**服务。**

| 成员 | 作用 |
|:--|:--|
| `run(options)` | 校验配置、加载证书，绑定监听器并启动 `options.workers` 个上下文（调用线程运行第一个），一直服务到优雅停止完成。处理信号（见[生命周期](#生命周期)） |
| `serve(options)` | 返回前校验配置并加载证书，然后返回一个 task：它开始时在当前上下文上绑定所有监听器，一直服务到优雅停止完成。不安装信号处理器。该 task 不借用应用。取消它会立即关闭所有连接 |
| `stop()` | 对这个应用正在进行的每个 `run` 和 `serve` 发起优雅停止，并立即返回。在没有任何 `run` 或 `serve` 进行时请求的停止会被记住：下一个 `run` 或 `serve` 绑定完监听器后立即优雅停止，因此另一个线程（例如服务控制处理器）发出的停止不会在开始服务之前的空档中丢失。多次这样的停止算作一次，由下一个 `run` 或 `serve` 消耗 |
| `reload_certificates()` | 为每个正在进行的 `run` 和 `serve` 重新读取所有以文件形式给出的证书；见[证书](#证书) |

`stop` 和 `reload_certificates` 是线程安全的，其他成员不是。被移出的应用只能被销毁或被赋值；此时 `stop` 与
`reload_certificates` 什么也不做。

启动前设置 `on_error`，可为所有监听器指定同一个[异常回调](README.zh.md)。单个协议的
`server_options::on_error` 优先，传入 `{}` 会清除应用层默认值。
`observe` 保留处理函数结束时的通知。改用 `observe_writes` 可以在响应完成或中断时取得
[写入报告](../gateway/README.zh.md)。两者共用一个观测器槽位，最后一次调用生效，传入 `nullptr` 停用。

### `site`

```cpp
class site
{
public:
    template <class Function> site& route(std::string method, std::string path, Function&& function);
    template <class Function> site& get(std::string path, Function&& function);
    template <class Function> site& post(std::string path, Function&& function);
    template <class Function> site& put(std::string path, Function&& function);
    template <class Function> site& patch(std::string path, Function&& function);
    template <class Function> site& del(std::string path, Function&& function);
    template <class Function> site& head(std::string path, Function&& function);
    template <class Function> site& options(std::string path, Function&& function);
    template <class Function> site& any(std::string path, Function&& function);
    site& mount_routes(std::string prefix, router routes);
    site& mount(std::string prefix, std::filesystem::path directory);
    site& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);
    site& proxy(std::string prefix, std::vector<std::string> upstreams);
    site& proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options);
    site& proxy(std::string prefix, std::initializer_list<std::string> upstreams);
    site& proxy(std::string prefix, std::initializer_list<std::string> upstreams, gateway::reverse_proxy_options options);
    site& proxy(std::string prefix, std::string upstream);
    site& proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options);
    site& certificate(std::filesystem::path chain, std::filesystem::path key);           // TLS builds
    site& certificate(std::shared_ptr<const crypto::credentials> identity);              // TLS builds

    [[nodiscard]] const std::vector<std::string>& names() const noexcept;
    [[nodiscard]] router routes() const;
};
```

站点由 `app::site` 创建并归应用所有；它不能复制，也不能单独创建。

| 成员 | 作用 |
|:--|:--|
| `route_regex`、`get_regex` | 用 `--http_regex=y` 构建后可注册 [RE2 路由](router.zh.md#reserved-characters) |
| `route(method, path, function)` | 在字面路径或模式路径上注册指定方法，处理器可为 [`make_handler`](router.zh.md#make_handler) 接受的任意对象 |
| `get`、`post`、`put`、`patch`、`del`、`head`、`options` | 注册 `GET`、`POST`、`PUT`、`PATCH`、`DELETE`、`HEAD` 或 `OPTIONS` |
| `any(path, function)` | 处理选定路径的其余方法，优先级低于显式方法和 `HEAD` 回退到 `GET`，高于自动 `OPTIONS` |
| `mount_routes(prefix, routes)` | 挂载静态或动态 [`router`](router.zh.md#router_options)，匹配时保留完整路径 |
| `mount(prefix, directory, options)` | 在 `prefix` 下挂载一个 [`static_files`](../gateway/README.zh.md#static_files) 服务 |
| `proxy(prefix, upstreams, options)` | 在 `prefix` 下挂载一个指向一个或多个上游基础 URL 的 [`reverse_proxy`](../gateway/README.zh.md#reverse_proxy) |
| `certificate(chain, key)` | 站点的 TLS 证书：PEM 证书链（叶证书在前）及其未加密的 PEM 私钥，开始服务时读取，每次重新加载时再读取 |
| `certificate(identity)` | 站点的 TLS 证书，已经加载好；重新加载时保留它 |
| `names()` | 规范化后的主机名；默认站点为空 |
| `routes()` | 路由的副本 |

这些配置成员就是 [`http1::app`](../http1/app.zh.md) 的成员，遵循同样的匹配规则。

### `listen_options`

**升级到 1.2.1 前请检查通配监听。** `listen` 和 `listen_tls` 在 `0.0.0.0` 和 `::` 上默认使用
`listen_family::automatic`，原本仅通过一种地址族可达的服务可能对另一种地址族开放。将
`.family` 设为 `pace::http::listen_family::ipv4` 或 `pace::http::listen_family::ipv6`
即可限制地址族。同端口分开监听时要分别指定。这里的 `family` 优先于 `tcp.ipv6_only`。
具体地址（含回环）、底层 TCP 和 UDP 以及调用者已打开的监听器保持原行为。

应用为每个地址族创建独立的套接字，IPv4 对端保留原生地址。端口 0 也会共用同一端口号，HTTP/3
使用对应的 UDP 端口。`on_listening` 按配置顺序报告实际端点，双栈先报 IPv4 再报 IPv6。
同一配置的连接上限在两个地址族之间共享。自动模式遇到系统不支持或不可用的地址族时仅使用可用的一族。
显式单栈不可用或固定端口冲突会使启动失败并释放已绑定的套接字。

```cpp
struct listen_options
{
    pace::tcp::listen_options tcp{};
    std::chrono::milliseconds accept_timeout{5000};
    pace::http1::server_options http1{};
    pace::http2::server_options http2{};                     // HTTP/2 builds
    std::optional<https_redirect_options> https_redirect{};
    std::optional<std::size_t> max_connections{};
    listen_family family = listen_family::automatic;
    bool rebalance_http1 = false;
};
```

明文监听器：HTTP/1.1，在构建了 HTTP/2 时还在同一端口上提供先验知识方式的 HTTP/2（h2c）。
在 1.0 中，构建了 HTTP/2 时明文监听器总是启用 h2c，没有关闭它的选项（以后可以兼容地增加开关）。不提供从 HTTP/1.1
升级（`Upgrade: h2c`）的方式：提出这种升级的请求（例如 `curl --http2` 发出的请求）会以 HTTP/1.1 应答，并带 `Connection: close`。

**WebSocket。** WebSocket 路由运行 [`websocket::accept_handler`](../websocket/README.zh.md#扩展-connect)。注册在
`GET` 上时，它提供 RFC 6455 HTTP/1.1 Upgrade 握手（明文监听器上的 `ws://`，协商了 `http/1.1` 的 TLS 监听器上的
`wss://`）；注册在 `CONNECT` 上时，它提供扩展 CONNECT（HTTP/2 上的 [RFC 8441](https://www.rfc-editor.org/rfc/rfc8441)、
HTTP/3 上的 [RFC 9220](https://www.rfc-editor.org/rfc/rfc9220)）。把同一个处理器注册在两者上即可服务所有客户端：

```cpp
const auto chat = pace::websocket::accept_handler(session, {"chat"}, authorize);
app.route("CONNECT", "/chat", chat).get("/chat", chat);
```

处理器校验 Upgrade，应答 101，并在 HTTP/1.1 连接上运行会话；`authorize`（因而 `Origin` 策略）、子协议选择和
`limits` 与扩展 CONNECT 上相同。无效握手得到的应答见 [`accept_handler`](../websocket/README.zh.md#扩展-connect)。
不是 WebSocket 路由的路由会忽略 `Upgrade` 请求：它得到该路由普通的 HTTP/1.1 应答（没有匹配的路由时为 404 或 405），
并带 `Connection: close`。因此只注册了 `CONNECT` 的路由对 `ws://` 客户端仍像 1.0 一样应答 405；加上 `GET` 路由即可
服务它。

| 字段 | 含义 |
|:--|:--|
| `tcp` | 套接字设置（[`tcp::listen_options`](../net/tcp.zh.md)）：backlog、仅 IPv6、套接字选项、受信任的 PROXY 协议。POSIX 上应用为多个工作线程启用 `reuse_port`。Windows 上显式设置 `reuse_port = true` 会报错 |
| `accept_timeout` | 从接受连接，经过协议识别，到收到第一个请求头的时间；必须为正 |
| `max_connections` | 该监听器同时打开的 TCP 连接数上限，跨所有工作线程计数。超出上限后接受的连接会被立即关闭，不作应答。为空（默认）：不限。设置的值必须非零 |
| `http1`、`http2` | 各服务器的限制和超时（[HTTP/1](../http1/server.zh.md#server_options)、[HTTP/2](../http2/README.zh.md)） |
| `https_redirect` | 设置后，每个请求都以重定向到 https 作答，而不是提供服务 |
| `rebalance_http1` | 允许繁忙的 POSIX 工作线程在缓冲请求之间转交空闲的 HTTP/1 连接，默认为 false |

### `https_redirect_options`

```cpp
struct https_redirect_options
{
    std::uint16_t port = 443;
};
```

重定向监听器对每个请求（无论方法）都回答 `308 Permanent Redirect` 和 `Location: https://<host>[:port]<target>`：
去掉端口的请求主机（IPv6 地址带方括号），`port`（443 时省略），以及请求目标。没有有效 `Host` 的请求得到 400。`port`
不能为零。

### `tls_listen_options`

```cpp
struct tls_listen_options
{
    pace::tcp::listen_options tcp{};
    std::chrono::milliseconds accept_timeout{5000};
    pace::http1::server_options http1{};
    pace::http2::server_options http2{};                     // HTTP/2 builds
    pace::tls::config tls{};
    std::optional<http3_listen_options> http3{};             // HTTP/3 builds
    std::optional<std::size_t> max_connections{};
    listen_family family = listen_family::automatic;
};
```

TLS 监听器：HTTP/1.1，在构建了 HTTP/2 时还有 HTTP/2，由 ALPN（`h2`、`http/1.1`）选择。仅限 TLS 构建。

| 字段 | 含义 |
|:--|:--|
| `tcp`、`accept_timeout`、`http1`、`http2`、`max_connections` | 与 `listen_options` 相同；`accept_timeout` 还约束 TLS 握手，`max_connections` 不计入 HTTP/3 连接 |
| `tls` | 所有站点共用的 TLS 设置：版本、密钥交换组、密码套件、会话票据、客户端认证、ECH 密钥、密钥日志。证书和 ALPN 由应用选择，因此 `identity`、`select_identity`、`server_names` 和 `alpn` 必须为空，`missing_sni` 和 `unknown_sni` 必须为 `use_default`。会被复制 |
| `http3` | 设置后，还在与 TCP 端口号相同的 UDP 端口上通过 QUIC 提供 HTTP/3 |

### `http3_listen_options`

```cpp
struct http3_listen_options
{
    pace::http3::server_options server{};
    pace::quic::transport_options transport{};
    std::optional<std::chrono::seconds> alt_svc_max_age = std::chrono::hours(24);
    http3_workers workers = http3_workers::automatic;
    bool balance_initial = false;
};

enum class http3_workers { automatic, first, every };
```

仅限 HTTP/3 构建。

| 字段 | 含义 |
|:--|:--|
| `server` | HTTP/3 的限制和超时（[HTTP/3](../http3/README.zh.md)） |
| `transport` | 监听器的 QUIC 设置（[QUIC](../quic/README.zh.md)） |
| `alt_svc_max_age` | TCP 监听器在其 HTTP/1 与 HTTP/2 响应上添加 `Alt-Svc: h3=":<port>"; ma=<seconds>`（处理器自己设置了 `Alt-Svc` 时除外），让客户端发现 HTTP/3。为空：不添加 `Alt-Svc`。不能为负 |
| `workers` | `run` 的哪些工作线程提供 HTTP/3：`every` 经 QUIC 监听器组由每个工作线程提供；`first` 与 PACE 1.0 一样只在第一个工作线程上用一个 UDP 套接字提供；`automatic`（默认）在每个工作线程都能绑定自己套接字的系统（`SO_REUSEPORT`：Linux、macOS、各 BSD）上为 `every`，其他系统（Windows）上为 `first`。见[工作线程与 HTTP/3](#工作线程与-http3) |
| `balance_initial` | Linux 内核路由生效时，根据各工作线程已分配的连接数分派新握手。开启后也允许回退到经典 BPF。默认关闭。见[工作线程与 HTTP/3](#工作线程与-http3) |

HTTP/3 响应不带 `Alt-Svc`。端口为 0 时，应用选一个空闲 TCP 端口，并在相同端口号上绑定 UDP。

### `run_options`

```cpp
struct run_options
{
    std::size_t workers = 1;
    std::optional<std::chrono::milliseconds> drain_timeout = std::chrono::seconds(30);
    std::function<void(std::span<const tcp::endpoint>)> on_listening{};
    std::function<void(std::exception_ptr)> on_reload{};      // TLS builds
    std::function<void(std::size_t)> on_worker_start{};
};
```

| 字段 | 含义 |
|:--|:--|
| `workers` | 工作线程数，不能为零。每个线程运行自己的 `io_context` |
| `drain_timeout` | 请求停止之后，正在处理的请求最多还能占用多久，之后关闭剩余的连接。为空：一直等它们完成。设置的值必须为正 |
| `on_listening` | 绑定完成后、开始服务前调用一次，参数是按 `listen` 顺序排列的已绑定端点（端口 0 已解析）。在其中发起的连接会在监听队列中等待 |
| `on_reload` | 每次由 `SIGHUP` 触发的重新加载结束后，在第一个工作线程上调用：成功时参数为空指针，否则为错误。它不能阻塞；它抛出的异常会被忽略 |
| `on_worker_start` | 在 `on_listening` 返回后，每个工作线程在自己的 `io_context` 上调用一次，收到从 0 开始的编号。可用于初始化线程本地缓存或设置亲和性。各线程可并发调用，各自返回后即可开始服务。抛出异常会停止整个应用，`run` 会重新抛出首个错误。 |

### `serve_options`

```cpp
struct serve_options
{
    std::optional<std::chrono::milliseconds> drain_timeout = std::chrono::seconds(30);
    std::function<void(std::span<const tcp::endpoint>)> on_listening{};
};
```

与 `run_options` 中的同名字段相同，用于 `serve`。

## 虚拟主机

**名字。** 站点有一个或多个名字：精确的 DNS 名（`example.com`）、通配符（`*.example.com`，匹配 `.example.com` 前面的
一个或多个标签，但不匹配 `example.com` 本身）以及 IP 地址。匹配时不区分大小写，忽略末尾的点和端口；名字中不能带端口。
两个站点使用同一个名字是错误。精确名字优先于通配符，较长的通配符优先。

**路由。** 请求交给声明了它 `Host` 字段（HTTP/1）或 `:authority`（HTTP/2、HTTP/3）中名字的站点。确切规则按顺序如下：

1. 没有可用 authority 的请求在到达应用之前就被协议层拒绝：没有 `Host` 的 HTTP/1.1 请求，带两行 `Host` 或 `Host` 不是
   `uri-host[:port]` 的任何 HTTP/1 请求（400，RFC 9112 第 3.2 节），以及既没有 `:authority` 也没有 `Host` 的 HTTP/2 或
   HTTP/3 请求（格式错误的请求，流被重置）。
2. 经典 `CONNECT` 给出的是被代理的目标，而不是本服务器，因此它的站点按 TLS SNI 选择（明文监听器上为默认站点）。
3. 不是 DNS 名字或 IP 地址（可带端口）的主机（例如 `my_host`、`a..example`）得到 400。
4. 有效的主机交给声明它的站点；没有站点声明的有效主机交给默认站点，也就是直接设置在应用上的路由。
5. 不带 `Host` 的 HTTP/1.0 请求是唯一不带主机到达应用的请求，交给默认站点。

**证书。** 在 TLS 监听器上（TCP 或 QUIC），证书按 SNI 以同样的名字规则选择：声明该 SNI 名字的站点的证书。没有证书的站点、
没有站点声明的名字以及不带 SNI 的握手，都使用默认站点的证书；默认站点也没有证书时，这些握手失败。TLS 监听器要求至少有
一个站点有证书。

**错误投递的请求。** TLS 客户端可能在为一个主机建立的连接上发送另一个主机的请求（HTTP/2 的连接复用就会这样）。应用按主机
路由，并在连接协商的证书不服务于该主机所属站点时回答 `421 Misdirected Request`：如果该站点使用这张证书（它自己的，或在它
没有证书时使用的默认证书），或者这张证书对该主机名有效，就提供服务；否则回答 421，客户端会在持有正确证书的连接上重试。
HTTP/1 在 421 之后关闭连接。明文监听器从不回答 421。

## 生命周期

**绑定。** `run` 和 `serve` 先校验整个配置并加载证书文件，然后绑定所有监听器，全部绑定后调用一次 `on_listening`。校验或
加载失败时什么也不会绑定。

**优雅停止。** `SIGINT`、`SIGTERM`（在 `run` 中）和 `stop()` 发起优雅停止：所有 TCP 监听器关闭，新的连接被拒绝；HTTP/2 与
HTTP/3 连接收到 GOAWAY 并完成已打开的流；保持连接（keep-alive）且正在等待下一个请求的 HTTP/1 连接被关闭，正在处理的
请求以 `Connection: close` 作答；停止期间到达的 HTTP/3 连接立即收到 GOAWAY。停止前刚被接受的连接仍会在 `accept_timeout`
内得到第一个请求的回答。所有连接结束后，`run` 或 `serve` 返回。已升级的连接和隧道（WebSocket、`CONNECT`）不会因停止本身
而中断。经过 `drain_timeout` 后，剩余的连接被关闭。第二个 `SIGINT` 或 `SIGTERM` 会立即关闭它们。

**重新加载。** 在 `run` 中，`SIGHUP` 重新加载证书，并把结果报告给 `on_reload`。

**Windows。** `run` 在 Ctrl+C、Ctrl+Break、关闭控制台、注销和关机时优雅停止（即 [`process_signal`](../runtime/handles-and-signals.zh.md)
背后的控制台控制事件）。Windows 没有 `SIGHUP`：调用 `reload_certificates()`，或用
`pace::deliver_signal(pace::process_signal::hangup)` 触达 `run` 的处理器。服务控制处理器调用 `stop()`。

## 证书

以文件形式给出的证书在开始服务时读取，每次重新加载时再读取；以已加载的 `crypto::credentials` 给出的证书保持不变。重新加载
在改变任何东西之前先加载所有文件：成功后，每个工作线程和监听器上新的 TLS 与 QUIC 握手都使用新证书，已建立的连接保留原来的
证书。只要有一个文件无法加载，所有站点都保留之前的证书，错误被报告出来：`reload_certificates()` 抛出它，`SIGHUP` 之后
则传给 `on_reload`。启用 HTTP/3 时，每张证书都必须能签署 TLS 1.3 握手（ECDSA、RSA-PSS 或 Ed25519 密钥），开始服务时和
每次重新加载时都会检查。

## 工作线程与 HTTP/3

Windows 上，第一个工作线程为每个绑定端点独占一个 TCP 监听套接字。新连接只能在首次 I/O 前分配给其他工作线程。
POSIX 上，多个工作线程通过 `SO_REUSEPORT`（FreeBSD 上为 `SO_REUSEPORT_LB`）共享端口，由内核选择监听套接字。

接收连接的工作线程在首次读取前，比较同一绑定地址和端口下各线程正在服务及排队的连接总数。
本线程连接数最少时优先留在本地，否则转交给连接数更少的线程。每个线程在每个绑定端点最多排队接收 64 条转交连接。
队列已满或关闭时由本线程直接处理。转交保留原接收截止时间，仍受监听器全局连接上限约束。
默认情况下，已开始服务的连接固定在同一线程。HTTP/2 连接无论承载多少个流都只计为一条连接。

明文 TCP 监听器可用 `app.listen(endpoint, {.rebalance_http1 = true})` 统计每个线程上连续完成请求的连接数。
负载持续不均时，工作线程可在缓冲响应发送完毕、没有未处理的预读数据后转交连接。新线程保留已处理的请求数，
排队时间计入下一个请求头和整个请求的超时预算。接收队列已满或已关闭时，原线程继续处理连接。
开启后，同一连接的不同请求可能访问不同的线程本地状态。如果处理函数依赖线程亲和性，请保持默认设置。

该选项适用于 POSIX 上的多工作线程 `run`。设置了 HTTP/1 准入回调的监听器、流式交换、隧道、TLS、HTTP/2 和
HTTP/3 保持原有的工作线程分配方式。

`http3_listen_options::workers` 单独控制 HTTP/3。设为 `every` 时，每个 HTTP/3
端口使用跨工作线程的 [`quic::listener_group`](../quic/README.zh.md#监听器组)。即使客户端地址发生变化，监听器组
也能根据目标连接 ID 找到负责该连接的工作线程。Linux 上优先尝试 eBPF。设置 `balance_initial = true` 后，
如果 eBPF 不可用，还会尝试经典 BPF。开启此选项且任一程序生效时，PACE 按连接数分配未指定工作线程的新 Initial。
未开启此选项或两个程序均未生效时，沿用原有分配方式。工作线程仍会按需转交数据报，已建立的连接留在原线程。

macOS 和 FreeBSD 以外的 BSD 上，一个 UDP 端口的所有数据报都由一个套接字接收，由它所属的工作线程转交给拥有者；
如下面的测量所示，分散到各工作线程仍然更快。没有 `SO_REUSEPORT` 的系统（Windows）上，监听器组只能共用一个套接字，
其所属工作线程还要替所有工作线程发送，在较大的响应上不如一个工作线程：那里 `automatic` 让 HTTP/3 留在第一个工作线程上。
`serve` 只有一个工作线程和一个 UDP 套接字。

| 主机 | 服务器 | 64 字节响应体 | 4 KiB 响应体 |
|:--|:--|--:|--:|
| Linux，Xeon E5-2683 v4，服务器绑定到自己的 CPU，eBPF 不可用 | 1 个工作线程 | 135,000 | 85,000 |
| | 4 个工作线程，各有套接字 | 485,000 | 264,000 |
| | 4 个工作线程，共用一个套接字（`single_socket`） | 311,000 | 68,000 |
| macOS，12 核 Apple M6，负载均值接近 10 | 1 个工作线程 | 198,000 | 69,000 |
| | 4 个工作线程，各有套接字 | 448,000 | 116,000 |

每秒 HTTP/3 请求数：PACE 的 HTTP/3 压测客户端与服务器在同一台主机上，32 个连接、每个 8 条流，取三次 5 秒运行的中位数。

**自 1.0 起的行为变化**：1.0 中 HTTP/3 只在第一个工作线程上运行。把
`http3_listen_options::workers` 设为 `http3_workers::first` 可保留这一行为：第一个工作线程上的一个 UDP 套接字，所有
HTTP/3 处理器都在该线程上运行。

## 错误

| 情形 | 异常 |
|:--|:--|
| `site` 没有名字、名字无效、名字带端口或名字已属于另一个站点 | `site` 抛出 `std::invalid_argument` |
| `certificate` 的路径为空或身份为空指针 | `certificate` 抛出 `std::invalid_argument` |
| 没有监听器；工作线程数为零；排空超时、接受超时或服务器超时不为正；`max_connections` 为 0；重定向端口为 0；`alt_svc_max_age` 为负 | `run` 或 `serve` 在绑定之前抛出 `std::invalid_argument` |
| TLS 监听器没有任何证书；`tls_listen_options::tls` 设置了身份、`select_identity`、`server_names`、ALPN 或 SNI 策略 | `run` 或 `serve` 在绑定之前抛出 `std::invalid_argument` |
| 证书文件无法读取 | 绑定之前抛出带操作系统错误码的 `std::system_error` |
| 无效的 PEM、不匹配的私钥、HTTP/3 无法使用的证书 | 绑定之前抛出 `std::invalid_argument` |
| 在已经运行 PACE 上下文的线程上调用 `run` | `std::logic_error` |
| 绑定失败或不支持指定的套接字选项 | `run` 或 `serve` 的 task 抛出 `std::system_error` |
| 重新加载失败 | 由 `reload_certificates()` 抛出，或传给 `on_reload`；之前的证书保持不变 |
| 使某个监听器终止的错误 | 其他监听器优雅停止；随后 `run` 或 `serve` 抛出该错误 |

单个请求和连接的错误由各服务器处理，不会离开 `run` 或 `serve`。

## 线程与并发

处理器运行在分配到该连接的工作线程上。跨线程共享的状态必须同步。`stop`、
`reload_certificates` 和各回调可以在任意线程上安全使用；`on_listening` 运行在调用 `run` 的线程上（`serve` 时运行在其
上下文上），`on_reload` 运行在第一个工作线程上。

## 生命周期与所有权

应用拥有它的站点。`run` 和 `serve` 复制路由、监听器和证书来源。`serve` 的 task 不借用应用。
静态路由副本保留原表，动态路由副本会收到后续更新。`stop` 和 `reload_certificates` 能触达由该应用启动的每个服务器。

## 限制与默认值

| 项目 | 默认值 |
|:--|:--|
| `workers` | 1 |
| `drain_timeout` | 30 秒 |
| `accept_timeout` | 5 秒 |
| `max_connections` | 空（不限） |
| 服务器限制与超时 | `http1`、`http2` 和 `http3::server_options` 的默认值 |
| HTTP/3 | 关闭；用 `tls_listen_options::http3` 开启 |
| `alt_svc_max_age` | 开启 HTTP/3 时为 24 小时 |
| HTTP/3 工作线程（`http3_listen_options::workers`） | `automatic`：有 `SO_REUSEPORT` 时为 `run` 的每个工作线程，否则为第一个 |
| HTTPS 重定向 | 关闭 |
| TLS 监听器上的 ALPN | `h2`、`http/1.1`（没有 HTTP/2 时只有 `http/1.1`）；QUIC 上为 `h3` |

## 另请参阅

- [指南：运行多协议服务器](../../guides/multi-protocol-server.zh.md)
- [HTTP/1 应用](../http1/app.zh.md)、[路由](router.zh.md)、[网关服务与监听器](../gateway/README.zh.md)
- [TLS](../tls/README.zh.md)、[信号](../runtime/handles-and-signals.zh.md)
