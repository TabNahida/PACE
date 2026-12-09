<!-- source-hash: 1948ba19a008 -->
# 15. 使用和运行 SOCKS5 代理

[English](15-socks5.md) · [学习路线](README.zh.md) · [上一章：静态文件与反向代理](14-gateway.zh.md)

本例在包配置中启用代理和 HTTP/1。

```lua
add_requires("pace", {configs = {proxy = true, http1 = true}})
target("app")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
```

## 启动本地监听器

使用默认的 `no_auth` 策略且未设置授权回调时，`serve` 要求监听器绑定到环回地址。
若需在其他接口上接受连接，请配置授权策略或要求客户端认证。只有明确需要开放中继时，才设置
`allow_open_relay = true`。

服务端监听环回地址，只允许 CONNECT 到本机 8080 端口上的 HTTP 服务。传入认证策略后，
访问控制回调可以读取已认证的用户名。默认构造的 `access_decision` 表示拒绝，因此回调通过 `.allow` 明确给出每次准许。
决定需要 I/O 时，回调也可以是返回 `pace::task<pace::proxy::access_decision>` 的协程。

<!-- program: examples/tutorials/15_socks5_server.cpp -->
```cpp
#include <pace/proxy.hpp>

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 1080});
            pace::proxy::server_options options;
            options.authorize = [](const pace::proxy::access_request& req)
            {
                return pace::proxy::access_decision{
                    .allow = req.cmd == pace::proxy::command::connect
                             && req.target == pace::proxy::address{"127.0.0.1", 8080}
                };
            };
            co_await pace::proxy::serve(listener, std::move(options));
        }
    );
}
```

除非启用更多命令，服务端只处理 CONNECT：BIND 和 UDP ASSOCIATE 会在服务端打开套接字，客户端需要时请把它们列入
`options.allowed_commands`。

接受主机名时，可在 `authorize` 中检查请求的名称，在 `authorize_endpoint` 中检查数字目标。
例如，在第一个回调允许服务域名，在第二个回调允许服务所在的网段。数字地址检查在改写和 DNS 解析后执行。
未提供单独的端点回调时，`authorize` 也会检查每个数字端点。

设置 `options.bytes_per_second` 可对同一用户所有连接的双向流量统一限速。上例的监听器上，所有客户端共用一个速率预算。
TCP 中继会排队等待，积压量受 `options.max_connections` 限制。

## 通过代理访问服务

在环回地址的 8080 端口运行一个 HTTP 服务。在第二个程序中，定义一条名为 `route` 的代理链，并在 HTTP 客户端的选项里
给出它；此后客户端打开的每条连接都经过这条链。
如果在链中添加第二个 URL，客户端会通过第一跳访问第二个代理。

<!-- program: examples/tutorials/15_socks5_client.cpp -->
```cpp
#include <pace/http_client.hpp>
#include <pace/proxy.hpp>

int main()
{
    return pace::run(
        [](pace::io_context& io) -> pace::task<int>
        {
            pace::proxy::chain route({"socks5h://127.0.0.1:1080"});
            pace::http::client client(io, {.proxy = route});
            auto response = co_await client.get("http://127.0.0.1:8080/");
            co_return response.status == 200 ? 0 : 1;
        }
    );
}
```

对于主机名，使用 `socks5h://` 可让代理解析，使用 `socks5://` 则在客户端解析。
上面的服务端只允许数字形式的环回地址。若要在其他协议中使用字节流，可在协程中调用
`co_await pace::tcp::connect(host, port, {.proxy = route})`。BIND、UDP 与 Kerberos 的用法见[代理参考](../reference/proxy/README.zh.md)。

## 声明 UDP 客户端端点

发送 UDP ASSOCIATE 前先绑定 UDP 套接字，再将该套接字移入关联。这个示例连接同一环回地址上的服务端，其 `allowed_commands` 包含 `pace::proxy::command::udp_associate`。

<!-- snippet: tutorial-socks5-udp -->
```cpp
pace::udp::socket socket(pace::this_context(), {"127.0.0.1", 0});
auto local = socket.local_endpoint();
auto control = co_await pace::proxy::open(
    {"127.0.0.1", 1080},
    pace::proxy::command::udp_associate,
    {local.address, local.port}
);
auto association = co_await pace::proxy::udp_association::attach(std::move(control), std::move(socket));
```

如果代理看到的是经转换后的源端口，发送通配请求 `{}`，然后调用 `udp_association::attach(connection)`。
代理在转发首个已授权的数据报后记录该源端口。

在 Windows 上使用 Kerberos 保护 UDP 关联时，请使用 AES 加密类型的 Kerberos 服务票据。
SSPI 验证每个 RFC 4121 封装令牌，PACE 跟踪令牌中的序号，以拒绝重放并允许数据报乱序到达。

下一章：[16. 搭建边缘网关](16-edge-gateway.zh.md)
