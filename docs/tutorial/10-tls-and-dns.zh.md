<!-- source-hash: 01ab4cb633e0 -->
# 10. TLS 与 DNS

[English](10-tls-and-dns.md) · [学习路线](README.zh.md) · [上一章：有序关闭](09-graceful-shutdown.zh.md)

网络地址告诉你连到哪里，TLS 对端名告诉你要校验哪个身份。两者要分开：解析出的 IP 地址并不能代替原来的主机名。

这两个模块都是可选的。开始之前，在 `hello` 项目的 `xmake.lua` 中启用它们，然后重新配置；xmake 第一次会下载 OpenSSL：

```lua
add_requires("pace", {configs = {dns = true, tls = true}})
```

## 从确定性的解析开始

把这个完整程序保存为 `resolve.cpp`，并添加一个带 `add_packages("pace")` 的 `resolve` 目标：

<!-- program: examples/tutorials/10_resolve.cpp -->
```cpp
#include <pace/dns.hpp>
#include <pace/runtime.hpp>

#include <iostream>

int main()
{
    try
    {
        pace::run(
            []() -> pace::task<void>
            {
                const auto result = co_await pace::dns::async_resolve("127.0.0.1");
                for (const auto& address : result.addresses)
                {
                    std::cout << address.text << '\n';
                }
            }
        );
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
```

预期输出 `127.0.0.1`。数字形式的名字无需询问名字服务器即可解析。现在把它换成你的服务的主机名。结果可能同时包含 IPv4 和 IPv6 地址：选一个，再加上服务端口构造 TCP 端点。解析既不会建立连接，也不会替你逐个尝试地址。`dns::async_resolve` 在完成之前拥有自己的解析器，默认五秒后放弃。

配套程序 `xmake run tutorial_dns` 解析 `127.0.0.1`，并输出每个地址及其地址族；`xmake run tutorial_dns example.com` 解析真实的名字，需要可用的外部 DNS。先在 PACE 源码目录中以 `--dns=y --examples=y` 配置。

## 打开 TLS 流之前配置信任

`tls` config 带来 TLS，以及 HTTP/1 客户端和服务器中的 HTTPS。本地练习使用 PACE 源码中公开的测试 CA 和 localhost 证书，例如第 1 章中克隆的那份源码：

<!-- snippet: tutorial-tls-config -->
```cpp
pace::tls::config server_config, client_config;
pace::tls::use_certificate_chain(server_config, "tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
pace::tls::load_verify_file(client_config, "tests/certs/ca.pem");
server_config.alpn = {"pace-demo"};
client_config.alpn = {"pace-demo"};
```

`load_verify_file` 让客户端只信任这个 CA；没有任何信任设置的配置则用系统信任根验证。这些路径相对于 PACE 源码目录。`xmake run` 在构建目录中启动程序，所以请在 `hello` 目录下用 `xmake run -w <PACE 源码目录> <target>` 运行，或者改用绝对路径。部署时请使用你自己的证书链、私钥和信任根。不要为了让示例连通而关闭校验。在构造流之前完成配置，流会复制这份配置。异步调用借用配置时，请确保配置在调用结束之前一直有效。

## 升级 TCP 连接任务

在 TCP 服务器处理单个连接的协程中，把普通流换成 TLS 流：

<!-- snippet: tutorial-tls-accept -->
```cpp
auto connection = co_await pace::tls::accept(std::move(accepted_tcp_stream), server_config);
co_await pace::write(connection, "Hello over verified TLS!\n");
co_await connection.close_gracefully();
```

在客户端，指明握手必须校验的身份：

<!-- snippet: tutorial-tls-connect -->
```cpp
auto connection = co_await pace::tls::connect(endpoint, "localhost", {.tls = &client_config});
auto message = co_await pace::read_exact(connection, 25);
std::cout << pace::as_string_view(message);
co_await connection.close_gracefully();
```

两个调用都只在握手成功后返回。`pace::read_exact` 和 `pace::write` 在 TLS 流上的用法与 TCP 相同；这里的问候语恰好 25 字节。端点可以是 `127.0.0.1`，而证书按 `localhost` 校验。对于真实主机，把你解析时用的主机名保留为对端名。TLS 用经过认证的关闭通知结束一个流：裸的 TCP 流结束并不代表 TLS 消息成功结束。

如需允许持有证书的客户端认证，设置 `server_config.client_auth = pace::tls::client_authentication::request`，
并把签发客户端证书的 CA 放入 `server_config.trust`；请求证书却没有配置验证方式的服务端会抛出 `std::invalid_argument`。
客户端可设置 `client_config.identity`，也可调用 `use_certificate_chain(client_config, chain, key)`。
接受 TLS 流后，先检查 `connection.peer_verified()`，再开放需要客户端身份的操作。
[客户端证书](../reference/tls/README.zh.md#客户端证书)

## 运行两端，再试一次失败

在 PACE 源码目录中：

```sh
xmake f -m release --tls=y --dns=y --examples=y -y
xmake -y tutorial_tls tutorial_dns
xmake run tutorial_tls
xmake run tutorial_dns
```

配套程序 [`tutorial_tls.cpp`](../../examples/tutorial_tls.cpp) 把两个配置和监听器都放在任务之外，检查协商出的 ALPN 协议，读取完整的问候语，确认其后紧跟对端的关闭通知，并等两端都完成关闭后才停止。它输出 `Hello over verified TLS!`。在你自己的副本中，把期望的对端名改成一个无关的主机，确认握手失败。不要为了掩盖这个失败而关闭校验。

对于证书受公开信任、又不需要自定义 ALPN 的服务，客户端无需任何配置：`co_await pace::tls::connect(endpoint, hostname)` 使用系统信任根校验。把原始的 DNS 主机名作为要校验的名字。在没有运行上下文的地方做单次查询，可以用阻塞形式 `auto result = pace::dns::resolve("127.0.0.1");`。

对于 HTTP，像[第 2 章](02-http-client.zh.md)那样，把加载了你的 CA 的配置交给客户端：`pace::http::client client(io, {.tls = trust});`；不要设置 `pace-demo` 这个 ALPN，它只是这两个对端之间的约定。HTTPS 服务器见 [HTTP 实用配方](../guides/http-recipes.zh.md)。[DNS 参考](../reference/dns/README.zh.md)和 [TLS 参考](../reference/tls/README.zh.md)描述超时、信任、SNI 和所有权；[协议调优](../guides/protocol-tuning.zh.md)介绍如何复用配置和选择 ALPN。

## 通过 TLS 发送 DNS 查询

在 `add_requires` 中启用 `{dns = true, tls = true}`；包随后会包含加密 DNS 传输。在运行于 `io_context` 的任务中构造并复用一个解析器。用 DNS 运营方提供的地址和名称替换示例值。

<!-- snippet: tutorial-dns-over-tls -->
```cpp
pace::dns::resolver resolver(
    pace::this_context(),
    {.servers = {"192.0.2.53"}, .upstream = pace::dns::dns_over_tls("resolver.example")}
);
auto result = co_await resolver.resolve("service.example.", pace::dns::family::ipv4);
```

解析器连接数字地址的 853 端口，并用原生 TLS 验证证书是否对应 `resolver.example`。
使用私有 CA 时，将设置了 `trust` 字段的 `pace::tls::config` 作为第二个参数传入。
后续查询可使用同一个解析器复用 TLS 连接。示例采用严格模式。显式启用机会模式的用法见
[DNS over TLS 参考](../reference/dns/README.zh.md#dns-over-tls)。

使用 DNS over HTTPS 时，启用 `http2 = true, tls = true`，将上游替换为
`pace::dns::dns_over_https("https://resolver.example/dns-query{?dns}")`。如果运营方提供了数字引导地址，
可继续将它填在 `servers` 中。若留空，首次查询会在后台解析 HTTPS 主机名，并受调用方的截止时间约束。
启用 `http3 = true` 后可尝试两种加密传输。[DNS over HTTPS 参考](../reference/dns/README.zh.md#dns-over-https)

下一章：[11. WebSocket](11-websocket.zh.md)
