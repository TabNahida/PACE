<!-- source-hash: 5a09240f328f -->
# 13. QUIC 与 HTTP/3

[English](13-quic-and-http3.md) · [学习路线](README.zh.md) · [上一章：HTTP/2](12-http2.zh.md)

QUIC 在 UDP 之上提供经过认证的可靠流。HTTP/3 再在这些流上加入 HTTP 分帧和 QPACK 头部压缩。请一层一层地构建：原始 UDP 数据报不是 QUIC，QUIC 流上的任意字节也不是 HTTP/3 消息。在 HTTP/1.1 和 HTTP/2 之下由 TCP 与 TLS 共同承担的角色，在这里由 QUIC 承担：

```mermaid
flowchart BT
    tcp["TCP：一条字节流"] --> tls["TLS：认证与加密"]
    tls --> h12["HTTP/1.1 或 HTTP/2"]
    udp["UDP 数据报"] --> quic["QUIC：多条流，<br/>由 TLS 1.3 握手保护"]
    quic --> h3["HTTP/3：每个请求一条流，<br/>另有控制流和 QPACK 流"]
```

这两个模块均可选。`http3 = true` 会同时启用 QUIC，启用 QUIC 时会自动构建 PACE TLS 1.3。

## 从一个 HTTP/3 URL 开始

在 `add_requires` 中启用 `http3 = true` 并重新配置。对于证书能被平台信任根接受的 HTTP/3 服务：

<!-- program: examples/tutorials/13_h3_get.cpp -->
```cpp
#include <pace/http3.hpp>

#include <iostream>

int main()
{
    auto reply = pace::http3::get("https://127.0.0.1:9443/health");
    std::cout << reply.status << " " << reply.body;
}
```

HTTP/3 URL 总是 `https://`。对于使用测试证书的服务器，用 `tls::config` 加载测试 CA，然后调用 `pace::http3::get(trust, url)`。在协程中使用 `co_await pace::http3::async_get(url)`。信任和 URL 选项见 [URL 客户端](../reference/http/clients.zh.md)。本章其余部分构建一个本地服务，并展示其下的 QUIC 流；URL 请求本身并不需要这些设置。

## 配置身份和应用协议

启用 `quic = true`（`http3 = true` 已经包含它），并包含 `<pace/quic.hpp>`。用[第 10 章](10-tls-and-dns.zh.md)的测试证书、私钥和 CA 创建服务端与客户端的 `tls::config`，并在两端设置 ALPN `pace-demo`：

<!-- snippet: tutorial-quic-config -->
```cpp
pace::tls::config server_config, client_config;
server_config.identity =
    pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
client_config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
server_config.alpn = {"pace-demo"};
client_config.alpn = {"pace-demo"};
auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_config);
```

把这些对象放在对端任务之外，让它们存活到 `io.run()` 返回。路径相对于 PACE 源码目录，这些凭据是公开的测试凭据。QUIC 自带 TLS 1.3 握手；不需要用于 TCP 的独立 TLS 模块。

## 打开一个流，并显式结束一个方向

在客户端协程中：

<!-- snippet: tutorial-quic-client -->
```cpp
auto connection = co_await pace::quic::connect(client_config, endpoint, "localhost");
auto stream = co_await connection.open_stream();
co_await pace::write(stream, "hello");
stream.finish_write();
```

在服务端，先等待 `listener.accept()`，再等待 `connection.accept_stream()`。一直读到该流结束，写出回复，再为回复方向调用 `finish_write()`：

<!-- snippet: tutorial-quic-server -->
```cpp
std::array<char, 64> bytes{};
std::string request;
while (auto count = co_await stream.read_some(pace::as_writable_bytes(bytes)))
{
    request.append(bytes.data(), count);
}
co_await stream.write_all(pace::as_bytes("Hello over verified QUIC!\n"));
stream.finish_write();
```

`read_some` 填充一个字节 span，这里是经 `pace::as_writable_bytes` 看作字节的 `char` 数组，并在对端 FIN 时返回 0。`write_all` 借用 `pace::as_bytes` 所指向的字节；字符串字面量的寿命足够长。流结束标记（FIN）只作用于这一个流，而不是连接上的其他流。在流使用期间保持连接存活。`pace::write` 完成并不能证明对端已收到这些字节；关闭发送方之前，请遵循[协议调优](../guides/protocol-tuning.zh.md)中关于送达和 FIN 的规则，下面的配套程序就是这样做的。

配套程序 [`tutorial_quic.cpp`](../../examples/tutorial_quic.cpp) 会等到服务器的回复被确认、两端都结束后才停止，并在五秒后判定失败。以 `--quic=y --examples=y` 配置 PACE 源码目录，运行 `xmake run tutorial_quic`，预期输出 `Hello over verified QUIC!`。在你自己的副本中试试两个流，确认第一个流上的 FIN 不会关闭第二个流。

## 共用 UDP 端口

应用可以让 QUIC 与明文数据报服务共用一个已绑定的端口。用 `io::injected::share(port)` 配置监听器，
在同一个接收循环中分流。以下代码回显内容恰好为 `plain echo` 的明文消息，并将其他完整的数据报交给 QUIC。
服务端使用上文的 TLS 配置。可另起一个并发任务，通过 `listener.accept()` 接受并处理 QUIC 连接。

<!-- snippet: tutorial-quic-shared-port -->
```cpp
#include <pace/quic/custom_policies.hpp>
#include <pace/runtime.hpp>

#include <algorithm>
#include <array>
#include <span>

struct shared_udp : pace::quic::default_policies
{
    using packet_io = pace::quic::io::injected;
};

pace::task<void> serve_shared(pace::io_context& io, const pace::tls::config& server_config)
{
    auto port = pace::udp::bind(io, {"127.0.0.1", 9094});
    pace::quic::basic_listener<shared_udp> listener(io, server_config, pace::quic::io::injected::share(port));

    std::array<std::byte, 65536> bytes{};
    for (;;)
    {
        auto packet = co_await port.receive_from(bytes);
        if (packet.truncated)
        {
            continue;
        }
        auto payload = std::span(bytes).first(packet.size);
        if (std::ranges::equal(payload, pace::as_bytes("plain echo")))
        {
            co_await port.send_to(payload, packet.sender);
        }
        else
        {
            listener.inject(payload, packet.sender);
        }
    }
}
```

应用和 QUIC 轮流使用套接字发送。监听器和所有未完成的发送操作结束前，保持套接字存活。
[注入式数据报 I/O](../reference/quic/README.zh.md#与应用共用-udp-套接字)

## 让 HTTP/3 接管协议流

启用 `http3 = true`，并把两端的 ALPN 列表都改为 `h3`。[第 3 章](03-http-server.zh.md)的请求、响应和路由器类型依然适用：

<!-- snippet: tutorial-http3-serve -->
```cpp
pace::http::router app;
app.get("/health", [](pace::http::request) { return pace::http::response{.body = "ok"}; });
io.spawn(pace::http3::serve(listener, app));
```

包含 `<pace/http3.hpp>` 和 `<pace/http.hpp>`。在客户端，用 `h3` 配置打开一个经过校验的 QUIC 连接，然后请求一个响应：

<!-- snippet: tutorial-http3-client -->
```cpp
auto connection = co_await pace::quic::connect(client_config, endpoint, "localhost");
const auto reply = co_await pace::http3::async_get(std::move(connection), "localhost", "/health");
std::cout << reply.status << " " << reply.body << '\n';
```

`async_get` 会接管这个连接：不要在它上面打开你自己的流。HTTP/3 使用它自己的控制流和 QPACK 流。`async_get` 返回一个缓冲好的响应；要在一个连接上发多个请求，使用 `async_exchange`。[协议调优](../guides/protocol-tuning.zh.md)介绍批量请求、并发和生命周期。这个调用运行在你已有的上下文上，不会启动后台线程。

## 验证分层后的版本

在 PACE 源码目录中：

```sh
xmake f -m release --http3=y --examples=y -y
xmake -y tutorial_quic tutorial_http3
xmake run tutorial_quic
xmake run tutorial_http3
```

配套程序 [`tutorial_http3.cpp`](../../examples/tutorial_http3.cpp) 先用 `http3::async_get` 发送一个 GET，再用 `http3::async_exchange` 把 `/one` 和 `/two` 作为一批发送，输出 `Hello over HTTP/3, /one!` 和 `Hello over HTTP/3, /two!`。在你的副本中，改掉一端的 ALPN，确认连接失败：能访问 UDP 端口并不等于建立了经过认证的 HTTP/3 会话。使用 0-RTT 时，请在两端配置会话票据和早期数据。限制和所有权规则见 [QUIC](../reference/quic/README.zh.md) 和 [HTTP/3](../reference/http3/README.zh.md) 参考。

如需双向 TLS，设置 `server.client_auth = pace::tls::client_authentication::require`，并将签发客户端证书的 CA 加入 `server.trust`。
调用 `crypto::credentials::from_pem_files` 加载客户端证书链和私钥，再赋给 `client.identity`。客户端仍使用自己的
信任配置验证服务端。[客户端证书](../reference/tls/README.zh.md#客户端证书)

## 编写一个完整的单请求服务

按照[第 5 章](05-tcp.zh.md)的方式建立 `h3_server` 和 `h3_client` 目标，两者都使用 `add_packages("pace")`。测试证书路径相对于 PACE 源码目录，所以要像[第 10 章](10-tls-and-dns.zh.md)那样，在 `hello` 目录下用 `xmake run -w <PACE 源码目录>` 启动这两个程序。先写服务器：

<!-- program: examples/tutorials/13_h3_server.cpp -->
```cpp
#include <pace/http.hpp>
#include <pace/http3.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<void> serve()
{
    pace::tls::config security;
    security.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    security.alpn = {"h3"};
    auto listener = pace::quic::listen({"127.0.0.1", 9094}, security);
    pace::http::router routes;
    routes.get("/health", [] { return pace::http::text("ok\n"); });
    co_await pace::http3::serve_connection(co_await listener.accept(), routes);
}

int main()
{
    try
    {
        pace::run(serve);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

监听器在正在运行的上下文上绑定，并在整个连接期间保持存活。按默认的 `http3::server_options`，
连接在 60 秒内没有打开的请求时会以 GOAWAY 关闭，5 分钟内没有完整到达的请求会被重置。然后是客户端；虽然地址是数字形式，它仍以 `localhost` 作为证书身份：

<!-- program: examples/tutorials/13_h3_client.cpp -->
```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<pace::http::response> get_health()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    trust.alpn = {"h3"};
    auto connection = co_await pace::quic::connect(trust, {"127.0.0.1", 9094}, "localhost");
    co_return co_await pace::http3::async_get(std::move(connection), "localhost:9094", "/health");
}

int main()
{
    try
    {
        auto reply = pace::run(get_health);
        std::cout << reply.status << " " << reply.body;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

先运行 `xmake run -w <PACE 源码目录> h3_server`，再在另一个终端运行 `xmake run -w <PACE 源码目录> h3_client`。预期输出 `200 ok`。客户端立即退出；服务器在发现连接结束后退出。`async_get` 要等 CONNECTION_CLOSE 写入套接字后才返回，所以即使客户端的 context 随即停止，关闭包也会发出。已退出的客户端无法再次发送它，如果数据包在网络上丢失，服务器会等到 QUIC 空闲超时（30 秒）才退出。下一次请求之前要重新启动服务器。要在循环中接受连接，把 `serve_connection(co_await listener.accept(), routes)` 换成 `serve(listener, routes)`。测试证书仅用于这个本地练习。

在 QUIC 配套程序中，客户端读到回复的 FIN 之后仍保持存活，直到服务器看到它的确认：它会一直等待连接事件，直到两端都结束。收到 FIN 并不意味着远端发送方已经完成。

## 在一条连接上复用请求流

需要同时上传和读取响应，或在请求之间保留连接时，用已验证的 QUIC 连接构造 `http3::connection`。
用任务组并发运行多个 `request()`，或传入 `http::request_stream` 来设置上传与接收回调。
服务端提前拒绝上传并要求客户端停止发送时，PACE 会取消上传回调，响应仍可读取直到 FIN。
完成所有请求后等待 `close_gracefully()`。参见 [流式连接参考](../reference/http3/README.zh.md#connection-与-request_stream)。

下一章：[14. 静态文件与反向代理](14-gateway.zh.md)
