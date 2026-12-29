<!-- source-hash: 2571eb2fd4c9 -->
# 运行多协议服务器

[English](multi-protocol-server.md) · [指南](README.zh.md) · [参考](../reference/http/app.zh.md)

本指南用 [`http::app`](../reference/http/app.zh.md) 一步步搭建一个服务器：一个端口上的多个站点，每个站点各有证书的 TLS 上的
HTTP/1.1 与 HTTP/2，HTTP/3，从 http 到 https 的重定向，工作线程，优雅停止以及证书的重新加载。包含 `<pace/gateway.hpp>` 并
使用 `add_packages("pace")`；TLS 需要 `tls = true`，HTTP/3 需要 `http3 = true`。完整程序见
[`examples/multi_site_server.cpp`](../../examples/multi_site_server.cpp)。

## 一个站点，两种协议

只在应用本身上设置路由时，这些路由组成默认站点。明文监听器在同一端口上提供 HTTP/1.1，构建了 HTTP/2 时还提供先验知识
方式的 HTTP/2：

```cpp
#include <pace/gateway.hpp>

int main()
{
    pace::http::app app;
    app.get("/", [](pace::http::request request) { return pace::http::text("hello over " + request.version + "\n"); });
    app.listen({"127.0.0.1", 8080});
    app.run(); // Ctrl+C stops it gracefully
}
```

```console
$ curl http://127.0.0.1:8080/
hello over HTTP/1.1
$ curl --http2-prior-knowledge http://127.0.0.1:8080/
hello over HTTP/2
```

`run` 在优雅停止之后返回：收到 `SIGINT` 或 `SIGTERM` 时，它关闭监听器，让正在处理的请求在最多 30 秒内完成
（`run_options::drain_timeout`），然后关闭其余连接。

## 多个站点

`site(names)` 添加一个虚拟主机。请求按 `Host` 字段（HTTP/2 和 HTTP/3 中为 `:authority`）路由；没有站点声明的主机都由
应用本身上的路由回答：

```cpp
app.site({"example.com", "www.example.com"}).get("/", [] { return pace::http::text("example\n"); });
app.site({"*.example.org"}).mount("/", "/srv/org");             // static files
app.site({"api.example.com"}).proxy("/", "http://127.0.0.1:9000"); // reverse proxy
```

名字匹配时忽略大小写和端口；通配符匹配一个或多个标签。站点具有与 [`http1::app`](../reference/http1/app.zh.md) 相同的 `get`、
`post`、`route`、`mount` 和 `proxy` 成员。

## 每个站点各有证书的 TLS

给每个站点设置证书，给应用设置一个默认证书，然后添加 TLS 监听器。TLS 按握手中的 SNI 名字选择证书，ALPN 选择 HTTP/2 或
HTTP/1.1：

```cpp
app.certificate("/etc/pace/default.pem", "/etc/pace/default-key.pem");
app.site({"example.com"}).certificate("/etc/pace/example.pem", "/etc/pace/example-key.pem").get("/", handler);
app.listen_tls({"0.0.0.0", 443});
```

默认证书还用于不带 SNI 的握手以及没有站点声明的名字；没有它时这些握手会失败。客户端在连接上请求的主机不在该连接证书的
覆盖范围内时，应用回答 `421 Misdirected Request`，客户端会打开新连接。所有站点共用的设置（协议版本、会话票据、客户端
证书）放在 `tls_listen_options::tls` 中：

```cpp
pace::tls::config shared;
shared.version = pace::tls::protocol_version::tls13;
app.listen_tls({"0.0.0.0", 443}, {.tls = shared});
```

## HTTP/3

在 TLS 监听器上设置 `http3`，就会在相同端口号的 UDP 端口上通过 QUIC 提供 HTTP/3。此后它的 HTTP/1 与 HTTP/2 响应带上
`Alt-Svc: h3=":443"; ma=86400`，告诉客户端那里有 HTTP/3：

```cpp
app.listen_tls({"0.0.0.0", 443}, {.http3 = pace::http::http3_listen_options{}});
```

每张证书都必须适用于 TLS 1.3（ECDSA、RSA 或 Ed25519 密钥）。设置 `alt_svc_max_age` 可以修改通告，设为 `std::nullopt`
则不再通告。

## 把 http 重定向到 https

设置了 `https_redirect` 的明文监听器对每个请求都回答 `308 Permanent Redirect`，指向 https 上相同的主机和路径：

```cpp
app.listen({"0.0.0.0", 80}, {.https_redirect = pace::http::https_redirect_options{}});
```

HTTPS 不在 443 端口时设置 `.port`。

## 工作线程

设置 `run_options::workers` 让服务器在多个线程上运行。

```cpp
app.run({.workers = 4});
```

并发处理器共享的状态必须同步。Windows 上，第一个工作线程接受 TCP 连接，并在首次 I/O 前分配连接。
POSIX 上，各工作线程在同一端口上监听。HTTP/3 由
[`http3_listen_options::workers`](../reference/http/app.zh.md#工作线程与-http3) 单独控制。

## 重新加载证书

替换证书文件并发送 `SIGHUP`，即可更新证书：

```console
$ cp new.pem /etc/pace/example.pem && cp new-key.pem /etc/pace/example-key.pem
$ kill -HUP "$(pidof my-server)"
```

每个工作线程上新的 TCP 与 QUIC 握手都使用新证书；已建立的连接保留原来的证书。某个文件缺失或无效时，所有站点都保留之前的
证书，`run_options::on_reload` 收到这个错误：

```cpp
app.run({.on_reload = [](std::exception_ptr error)
         {
             if (error)
             {
                 try { std::rethrow_exception(error); }
                 catch (const std::exception& failure) { std::cerr << "reload failed: " << failure.what() << '\n'; }
             }
         }});
```

在 systemd 下，`ExecReload=/bin/kill -HUP $MAINPID` 让 `systemctl reload` 完成这一步。Windows 没有 `SIGHUP`，请调用
`app.reload_certificates()`，它会把错误抛出。

## 在代码中停止与嵌入

`stop()` 发起与 `SIGTERM` 相同的优雅停止，可以在任意线程上调用：Windows 服务的停止处理器、管理端点或测试。要在你自己的
上下文中运行服务器而不安装信号处理器，就 `co_await serve()`：

```cpp
co_await pace::with_task_group(
    [&](pace::task_group& group) -> pace::task<void>
    {
        auto server = group.spawn(app.serve({.drain_timeout = std::chrono::seconds(5)}));
        co_await wait_for_shutdown_request();
        app.stop();
        co_await std::move(server); // returns once the connections have drained
    }
);
```

改为取消 `serve` 的 task 则会立即关闭所有连接。

## 另请参阅

- [多协议服务器参考](../reference/http/app.zh.md)
- [HTTP 服务器教程](../tutorial/03-http-server.zh.md)、[网关教程](../tutorial/14-gateway.zh.md)
- [HTTP 配置与常用做法](http-recipes.zh.md)、[协议调优](protocol-tuning.zh.md)
