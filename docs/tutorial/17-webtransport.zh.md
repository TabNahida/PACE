<!-- source-hash: b7b986b57122 -->
# 17. WebTransport

[English](17-webtransport.md) · [学习路线](README.zh.md) · [上一章：边缘网关](16-edge-gateway.zh.md)

WebTransport 让客户端和服务端在 HTTP/3 上共享一个会话：双方都可以像在 QUIC 连接上一样打开流，并发送不可靠的数据报。浏览器在
WebSocket 单一有序流不够用的地方使用它；原生程序则可以通过任何 HTTP/3 服务器和普通的 `https://` URL 使用同样的模型。本章提供
一个会话，回显一条流和一个数据报，然后有序地关闭会话。

只要构建了 HTTP/3，WebTransport 就默认开启：像[第 13 章](13-quic-and-http3.zh.md)那样启用 `http3 = true`。程序使用
`tests/certs` 中的测试证书和 CA，以及固定端口 9095。

## 提供会话

WebTransport 会话以 HTTP/3 连接上的扩展 CONNECT 请求开始。服务端需要两样东西：`http3::server_options::webtransport`，使连接的
SETTINGS 提供 WebTransport；以及一个 `CONNECT` 路由，其处理器来自 `webtransport::accept_handler`。该处理器检查请求，并以接受的
会话运行你的协程：

<!-- program: examples/tutorials/17_wt_server.cpp -->
```cpp
#include <pace/http3.hpp>
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

#include <array>
#include <iostream>

// Echo the client's first stream and first datagram, then wait for the client to close the session.
pace::task<void> echo(pace::webtransport::session& session)
{
    auto stream = co_await session.accept_stream();
    std::array<std::byte, 1024> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        co_await stream.write_all(std::span(buffer).first(count));
    }
    stream.finish_write();
    if (const auto datagram = co_await session.receive_datagram())
    {
        (void)co_await session.send_datagram(*datagram);
    }
    const auto how = co_await session.closed();
    std::cout << "session closed with code " << how.code << ": " << how.message << '\n';
}

pace::task<void> serve()
{
    pace::tls::config security;
    security.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    security.alpn = {"h3"};
    auto listener = pace::quic::listen({"127.0.0.1", 9095}, security);
    pace::http::router routes;
    routes.add("CONNECT", "/echo", pace::webtransport::accept_handler(echo));
    pace::http3::server_options options;
    options.webtransport = true;
    co_await pace::http3::serve_connection(co_await listener.accept(), routes, options);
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

`accept_stream()` 按到达顺序返回客户端打开的流；`webtransport::stream` 的读写方式与 `quic::stream` 相同，`finish_write()`
结束本端这一侧。数据报可能像 UDP 包一样丢失；PACE 为接收到的数据报保留 16 个，在你读取之前丢弃后来的。会话处理器返回时，若会话
仍然打开，服务端会关闭它。

浏览器会发送 `Origin` 字段。默认情况下服务端只接受它自己的源（`https://` 加请求的 authority）；`server_options::check_origin`
和 `server_options::authorize` 可以另作决定。真实的服务还应在 `authorize` 中检查令牌或凭据，每个代理和 API 路由都应如此。

## 连接与关闭

客户端连接到一个 `https://` URL，打开一条流，发送一个数据报，然后以代码和消息关闭会话：

<!-- program: examples/tutorials/17_wt_client.cpp -->
```cpp
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

#include <array>
#include <iostream>
#include <string>

pace::task<void> talk()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    auto session = co_await pace::webtransport::connect("https://127.0.0.1:9095/echo", {.tls = &trust});

    auto stream = co_await session.open_stream();
    co_await stream.write_all(pace::as_bytes("Hello over WebTransport"));
    stream.finish_write();
    std::string reply;
    std::array<std::byte, 1024> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        reply += pace::as_string_view(std::span(buffer).first(count));
    }
    std::cout << reply << '\n';

    (void)co_await session.send_datagram(pace::as_bytes("ping"));
    if (const auto datagram = co_await session.receive_datagram())
    {
        std::cout << "datagram: " << pace::as_string_view(*datagram) << '\n';
    }
    co_await session.close(0, "bye");
    (void)co_await session.closed();
}

int main()
{
    try
    {
        pace::run(talk);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

先启动服务端，再在另一个终端运行客户端。客户端输出

```text
Hello over WebTransport
datagram: ping
```

服务端输出 `session closed with code 0: bye`。`close()` 把代码和消息发给对端，并重置会话中仍然打开的所有流；`closed()` 等待会话
（在客户端还包括其连接）结束。单向流的用法相同，使用 `open_stream(pace::quic::stream_type::unidirectional)`；
`stream::reset(code)` 以 32 位应用代码放弃一条流，对端可以从 `peer_reset()` 读到该代码。

[WebTransport 参考](../reference/webtransport/README.zh.md)列出了服务端所做的检查、各项上限，以及尚未实现的部分（基于 HTTP/2 的
WebTransport，以及一条连接上的多个会话）。承载完整 IP 包的隧道请改用 [CONNECT-IP](../reference/proxy/connect-ip.zh.md)。

下一章 · [18. 选择资源档位](18-resource-profiles.zh.md)
