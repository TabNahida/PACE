<!-- source-hash: 8bbbf8e191e3 -->
# CONNECT-IP

[English](connect-ip.md) · [代理参考](README.zh.md) · [TUN 设备](../../guides/tun-devices.zh.md)

## 概述

CONNECT-IP（[RFC 9484](https://www.rfc-editor.org/rfc/rfc9484)）通过 HTTP 代理 IP 包：客户端用扩展 CONNECT
（`:protocol` 为 `connect-ip`，HTTP/2 和 HTTP/3）或 HTTP/1.1 Upgrade（`Upgrade: connect-ip`）向代理请求一条 IP 隧道，之后
双方在 Context ID 为 0 的 HTTP Datagram 中交换完整的 IP 包：HTTP/3 上承载在 QUIC DATAGRAM 帧中，HTTP/2 和 HTTP/1.1 上承载在
DATAGRAM 胶囊中。请求流上的胶囊用于分配地址（`ADDRESS_ASSIGN`）、请求地址（`ADDRESS_REQUEST`）以及通告各端可达的路由
（`ROUTE_ADVERTISEMENT`）。

| 头文件 | 内容 |
|:--|:--|
| `<pace/proxy/ip.hpp>` | `ip_tunnel`、`ip_prefix`、`ip_route`、`ip_assignment`、`ip_address_request`、`ip_scope`、`ip_send_result` |
| `<pace/proxy/connect_ip.hpp>` | 代理端：`connect_ip`、`connect_ip_options`、`connect_ip_template`、`default_connect_ip_template`、`ip_access_request` |
| `<pace/proxy/chain.hpp>` | 客户端：`chain::connect_ip`、`chain::connect_ip_path` |

两者都属于代理模块（`proxy = true`）；HTTP/3 需要 `http3 = true`，HTTP/2 需要 `http2 = true` 和 `tls = true`。PACE 不创建网络
接口：由应用在 `ip_tunnel` 与 TUN 设备、用户态网络栈或其他东西之间搬运数据包（见 [TUN 设备](../../guides/tun-devices.zh.md)）。

## 隧道

两端使用同一个类型 `ip_tunnel`。

| 成员 | 含义 |
|:--|:--|
| `send(packet)` | 发送一个 IPv4 或 IPv6 包；返回 `ip_send_result` |
| `receive()` | 对端发来的下一个有效包，隧道结束时为空 |
| `wait_for_configuration()` | 等待对端下一次发送 `ADDRESS_ASSIGN`、`ADDRESS_REQUEST` 或 `ROUTE_ADVERTISEMENT` |
| `assign(addresses)` | `ADDRESS_ASSIGN`：对端的地址，替换之前的分配 |
| `request_addresses(requests)` | `ADDRESS_REQUEST`：不超过 2^62 - 1 的非零 ID，每个 ID 在一条隧道中只用一次 |
| `advertise(routes)` | `ROUTE_ADVERTISEMENT`：按第 4.7.3 节的要求排序；范围重叠时抛出异常 |
| `local_addresses()`、`peer_addresses()` | 对端分配给本端的地址；本端分配给对端的地址 |
| `routes()`、`advertised_routes()` | 对端通告的路由；本端通告的路由 |
| `take_address_requests()` | 自上次调用以来对端的地址请求；用 `assign()` 回答 |
| `scope()`、`user()` | 请求的 `{target}` 与 `{ipproto}`；在代理端为认证得到的身份 |
| `max_packet_size()`、`dropped_incoming()`、`rejected_incoming()` | 当前包大小上限；因已有 16 个在等待而丢弃的包数；被检查拒绝的包数 |
| `is_open()`、`context()`、`close()` | 状态；context；中止式结束 |

`ip_send_result` 为 `sent`（已交给传输层）、`dropped`（QUIC 发送队列已满）、`rejected`（格式错误，或超出分配、路由和范围）或
`too_big`（超过 `max_packet_size()`；路由器应以 ICMP Packet Too Big 回复其发送者）。`ip_prefix::parse("192.0.2.0/24")` 读取一个
前缀（长度之外的地址位必须为零）；`ip_route::from_prefix(prefix, protocol)` 生成前缀覆盖的范围。

### 数据包检查

RFC 9484 把检查交给本地策略（第 7.2 节和第 11 节）。客户端信任其代理的分配和路由。代理只用自己分配的地址和自己通告的
路由检查客户端的数据包：客户端自己发来的 `ROUTE_ADVERTISEMENT` 和 `ADDRESS_ASSIGN` 会由 `routes()` 和 `local_addresses()`
报告，但只有在 `connect_ip_options::approve_client_routes` 或 `approve_client_addresses` 批准后才参与检查（站点到站点的
客户端）。否则客户端可以给自己分配 `0.0.0.0/0`，从任意地址发往任意目的地。

| 方向 | 源地址 | 目的地址 | 协议 |
|:--|:--|:--|:--|
| 代理，来自客户端 | 在代理分配给客户端的地址中，或在已批准的客户端路由中 | 在代理通告的路由中，或在已批准的、客户端分配给代理的地址中 | 路由指定协议时须匹配；须符合范围的 `{ipproto}`；目的地址须在 `{target}` 内 |
| 代理，发往客户端（`send`） | 在代理通告的路由中，或在已批准的、客户端分配给代理的地址中 | 在代理分配给客户端的地址中，或在已批准的客户端路由中 | 同上；源地址须在 `{target}` 内 |
| 客户端，来自代理 | 在客户端分配给代理的地址中，或在代理通告的路由中 | 在代理分配给客户端的地址中，或在客户端通告的路由中 | 路由指定协议时须匹配 |
| 客户端，发往代理（`send`） | 在代理分配给客户端的地址中，或在客户端通告的路由中 | 在客户端分配给代理的地址中，或在代理通告的路由中 | 同上 |

Request ID 非零、却不对应本端任何请求的 `ADDRESS_ASSIGN` 条目会被忽略（第 4.7.1 节规定，未经请求的分配其 ID 为零）。

ICMP 无论协议如何都被允许。格式错误的包（IPv4 头校验和错误、长度字段与数据报不符、IPv6 扩展头截断）被丢弃。来自对端且未通过
检查的包被丢弃并计数，对端会收到一个从本端地址发出的 ICMP Destination Unreachable（第 7.2.1 节）：源地址不允许（ICMPv6 代码 5，
ICMPv4 代码 13）、无路由（代码 0）或超出范围（ICMPv6 代码 1，ICMPv4 代码 13）。每秒最多发送十个 ICMP 错误，并且不回复 ICMP 错误、
非首个分片以及组播或未指定的源地址。其他 Context ID 的数据报被忽略（没有注册其他上下文）。跳数限制和 TTL 由作为路由器的应用
处理。

格式错误的胶囊会结束隧道：条目截断、版本不是 4 或 6、前缀比地址长或设置了主机位、没有条目或 ID 为 0 或重复使用的
`ADDRESS_REQUEST`、顺序错误或重叠的路由，或超过 256 个条目。在 HTTP/3 上请求流以 `H3_MESSAGE_ERROR` 重置。此后
`receive()` 和 `wait_for_configuration()` 抛出 `http::protocol_error`，发现胶囊的那次调用和之后的每次调用都如此，即使连接在
调用之前已读到该胶囊，尚未收取的包被丢弃；`send()`、`assign()`、`request_addresses()` 和 `advertise()` 与隧道其他方式结束时
一样抛出 `std::system_error(connection_aborted)`。在 HTTP/3 代理端，流重置还会取消处理器，此时其调用抛出 `operation_canceled`；
用 `pace::shield` 包裹调用可看到原因。代理在 2xx 响应之后立即结束的隧道（格式错误的胶囊、重置或流结束）在各 HTTP 版本上
仍由 `chain::connect_ip` 返回，其调用会报告隧道如何结束。

### MTU

在 QUIC DATAGRAM 帧上，隧道必须能承载 1280 字节的包，即 IPv6 最小链路 MTU（第 7.2 节）。客户端隧道会在
`chain::handshake.request_timeout` 之内等待路径 MTU 探测为其留出空间，路径无法承载时以 `std::system_error(message_size)` 失败。
QUIC 连接无法承载时，代理关闭隧道。在 HTTP/2 和 HTTP/1.1 上，胶囊可以承载任意大小的包。

## 代理端

`connect_ip(options)` 返回用于 HTTP/1.1、HTTP/2 和 HTTP/3 的流式处理器；把它挂载在模板的字面前缀上（默认模板为
`/.well-known/masque/ip`）。每个请求依次经过以下检查：

| 检查 | 失败时 |
|:--|:--|
| HTTP/1.1 上为带 `Upgrade: connect-ip` 的 `GET`，否则为 `:protocol` 为 `connect-ip` 的 `CONNECT`；没有内容；路径与 `uri` 匹配且 `{target}`、`{ipproto}` 有效 | 400 |
| 设置了 `authenticate` 时，它返回一个身份 | 407，带 `Proxy-Authenticate` |
| `authorize(ip_access_request{peer, user, scope})`；`authorize` 为空时允许已认证的调用者，没有 `authenticate` 时拒绝一切 | 403 |
| 该处理器及其所有副本中的隧道少于 `max_sessions` | 503 |
| DNS 名称形式的目标在 `setup_timeout` 内解析成功 | 502，带 `Proxy-Status: PACE; error=dns_error` |

随后它回答 200（HTTP/1.1 上为 101）并运行 `handle(tunnel)`。`handle` 返回、客户端结束请求流，或两个方向上 `idle_timeout`
内都没有数据包时，隧道结束。

| `connect_ip_options` 字段 | 默认值 | 含义 |
|:--|:--|:--|
| `uri` | `connect_ip_template{}` | URI 模板 |
| `handle` | 必需 | `task<void>(ip_tunnel&)` |
| `idle_timeout` | 120 秒 | 隧道空闲上限 |
| `setup_timeout` | 30 秒 | 名称形式目标的 DNS 解析 |
| `max_sessions` | 256 | 并发隧道数 |
| `authorize` | 空 | `policy_callback<bool(const ip_access_request&)>` |
| `authenticate` | 空 | `policy_callback<std::optional<std::string>(const http::request&)>` |
| `approve_client_routes` | 空（从不） | `bool(const std::vector<ip_route>&)`：客户端的路由是否参与数据包检查 |
| `approve_client_addresses` | 空（从不） | `bool(const std::vector<ip_assignment>&)`：客户端分配给代理的地址是否参与检查 |

下面的处理器给客户端一个地址，把一个前缀路由到代理，并在隧道与应用拥有的 TUN 设备（这里是一个带 `read()` 和 `write()` 的类型）
之间搬运数据包。地址和路由列表先放进局部变量：在协程 lambda 里，如果在 `co_await` 表达式内用花括号构造列表，MSVC
会报 C4737。

<!-- snippet: connect-ip-tun -->
```cpp
proxy::connect_ip_options options;
// Deny by default: only callers with the expected credentials get a tunnel.
options.authenticate = [](const http::request& request) -> std::optional<std::string>
{
    if (request.header("Proxy-Authorization") != "Basic dnBuOnNlY3JldA==")
    {
        return std::nullopt;
    }
    return "vpn-user";
};
options.handle = [&tun](proxy::ip_tunnel& tunnel) -> task<void>
{
    // Give the client one address and route a prefix through this proxy.
    std::vector<proxy::ip_assignment> addresses{{0, *proxy::ip_prefix::parse("192.0.2.2")}};
    std::vector<proxy::ip_route> advertised{
        proxy::ip_route::from_prefix(*proxy::ip_prefix::parse("198.51.100.0/24"))
    };
    co_await tunnel.assign(std::move(addresses));
    co_await tunnel.advertise(std::move(advertised));
    // Move packets between the tunnel and the TUN device until either side ends.
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    while (auto packet = co_await tunnel.receive())
                    {
                        co_await tun.write(*packet);
                    }
                    group.cancel();
                }
            );
            for (;;)
            {
                const auto packet = co_await tun.read();
                (void)co_await tunnel.send(packet);
            }
        }
    );
};
```

代理本身不创建接口，也不自行向网络发送任何东西：数据包发往何处、分配哪些地址、通告哪些前缀，都由 `handle` 决定。

## 客户端

`chain::connect_ip(scope, options)` 通过链的最后一个 `https://` 跳点（按 ALPN 选择 HTTP/2 或 HTTP/1.1，前面可以有 TCP 跳点）
或单个 `masque://` 跳点（HTTP/3）打开隧道，与 CONNECT-UDP 的 `chain::associate(target)` 相同。代理 URL 中的 userinfo 发送 Basic
`Proxy-Authorization`；`chain::quic_trust` 和 `chain::quic_transport` 配置 MASQUE 连接，`chain::connect_ip_path` 配置模板。

```cpp
pace::proxy::chain route({"masque://vpn:secret@vpn.example:443"});
auto tunnel = co_await route.connect_ip({.target = "198.51.100.0/24", .protocol = 17});
while (tunnel.local_addresses().empty() || tunnel.routes().empty())
{
    co_await tunnel.wait_for_configuration();
}
// Configure the TUN device with tunnel.local_addresses() and tunnel.routes(), then move packets as the proxy does.
```

状态码不是 2xx 时，抛出消息中包含该状态码的 `std::system_error(reply::denied)`。

## URI 模板

`connect_ip_template` 处理模板的路径和查询部分，变量为 `{target}` 和 `{ipproto}`，两者都可省略；`default_connect_ip_template`
为 `/.well-known/masque/ip/{target}/{ipproto}/`。`{target}` 为 `*`、DNS 名称或 IP 地址或前缀，其中 `:` 和 `/` 需要百分号编码
（`2001%3Adb8%3A%3A%2F32`）；拒绝 IPv6 zone 标识。`{ipproto}` 为 `*` 或 0 到 255。`expand(scope)` 生成路径，`parse(path)` 返回
范围或空。模板包含两个变量时，二者之间需要一个展开值中绝不会出现的分隔符（例如 `/`）。没有变量的模板（`/vpn`）只接受范围
`*`/`*`，connect-ip-go 等客户端发送的正是这种。

## 互通

`tests/interop/connect_ip_peers.py` 在 PACE 与 [connect-ip-go](https://github.com/quic-go/connect-ip-go) v0.8.0 之间双向运行
一条 HTTP/3 隧道：地址分配、路由通告和一个被反射回来的数据包。connect-ip-go 只支持没有变量的模板，并且会把转发进隧道的包的
TTL 减一。
