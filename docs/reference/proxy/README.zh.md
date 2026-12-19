<!-- source-hash: e0e45a67c23f -->
# SOCKS5 与出站代理链

[English](README.md) · [参考手册](../README.zh.md) · [客户端与服务端教程](../../tutorial/15-socks5.zh.md)

设置包选项 `proxy = true` 后包含 `<pace/proxy.hpp>`，DNS 会随之启用。使用 HTTPS 代理时加上 `tls = true`，
使用 Kerberos 时加上 `socks5_gssapi = true`。命名模块为 `pace.proxy`。

| 头文件 | 内容 |
|:--|:--|
| `<pace/proxy.hpp>` | 下列全部内容 |
| `<pace/proxy/chain.hpp>` | `chain`、`connect_options`，以及经代理的 `tcp::connect` 和 `tls::connect` 重载 |
| `<pace/proxy/client.hpp>` | `connection`、`open`、`http_connect`、`udp_association`、`udp_path`（[基于调用方的传输层](#基于调用方的传输层)） |
| `<pace/proxy/stream.hpp>` | `stream` |
| `<pace/proxy/server.hpp>` | `serve`、`server_options`、`access_request`、`access_phase`、`access_decision`、`server_authenticator`；[入站组件](#socks5-入站) `accept_request`、`server_request`、`send_reply`、`server_udp_association`、`udp_relay_options`、`client_datagram` |
| `<pace/proxy/auth.hpp>` | `no_auth`、`password_method`、`authentication_policy`、`handshake_options` |
| `<pace/proxy/gss.hpp>` | `gss_method`、`gss_protection`，需要 `socks5_gssapi = true` |
| `<pace/proxy/policy_callback.hpp>` | `policy_callback` |
| `<pace/proxy/protocol.hpp>` | `address`、`command`、`reply`、`credentials`（RFC 1929 用户名和密码）、`datagram`（完整的 UDP 载荷及其地址）、`in_subnet` 和[线路编解码](#线格式与错误) |
| `<pace/proxy/connect_udp.hpp>` | [CONNECT-UDP](#connect-udp)：`connect_udp`、`connect_udp_options`、`connect_udp_template`、`udp_dns_transport` |
| `<pace/proxy/connect_ip.hpp>`、`<pace/proxy/ip.hpp>` | [CONNECT-IP](connect-ip.zh.md)：`connect_ip`、`connect_ip_options`、`ip_tunnel` 和地址类型；客户端为 `chain::connect_ip` |

## 出站连接

`proxy::address{host, port}` 接受 IPv4、无方括号的 IPv6 和 ASCII 主机名。按连接顺序将代理 URL 传给
`proxy::chain`。`socks5://` 在本地解析下一跳，`socks5h://` 将主机名交给代理解析。PACE 用 Happy Eyeballs
连接首个代理。两种 SOCKS URL 的默认端口都是 1080。`http://` 和 `https://` 代理 URL 的默认端口分别是 80 和 443。URL 中可用百分号编码提供用户名和密码，供 SOCKS 或 HTTP Basic 代理认证使用。
每一跳 HTTPS 都验证该代理的主机名。`chain.trust` 指定借用的代理 TLS 信任配置，源站 TLS 有自己的配置。
CONNECT 接受 HTTP/1.0 和 HTTP/1.1 的状态行。状态码后可以直接结束，也可以带空格和原因短语。
CONNECT 校验状态行与全部头字段，临时应答与最终应答的头部合计不得超过 16 KiB。最终成功应答头部之后的字节都会交给隧道，
包括同一次读取收到的数据。

`co_await chain.connect(target, client_options)` 返回只能移动、满足 `pace::byte_stream` 的 `proxy::stream`。
`client_options::transport` 作用于首跳套接字；设置 `client_options::context` 时，它必须是正在运行的上下文。
`tcp::connect(host, port, {.proxy = chain})` 返回相同类型。TLS 重载接受目标、预期证书名称和 `{.proxy = chain}`，
并用 `client.tls` 验证源站。`proxy::connect_options` 以 `std::reference_wrapper<const chain>` 持有链：它只能绑定具名的链，
因此 `{.proxy = proxy::chain{urls}}` 无法编译；它没有默认值，因此 `tcp::connect(endpoint, {})` 仍选择直连重载。链必须比操作长寿。
嵌套的 `client` 字段可设置上下文、TLS 信任和首跳套接字选项；截止时间和取消来自外层操作。`http1::client_options`、
`http2::client_options` 和 `http3::client_options` 均接受 `.proxy = &chain`。WebSocket 可调用 `websocket::connect(peer, authority, {.proxy = chain})`，
外层截止时间同时覆盖建隧道和 Upgrade 握手。

`proxy::stream` 提供 `remote_endpoint()`（首跳：隧道的代理，或已接受连接的客户端）、`local_endpoint()`、
`selected_protocol()`（最外层 TLS 的 ALPN）和 `supports_concurrent_io()`（明文 TCP 隧道为 true）。
`start_tls(peer, trust)` 在隧道内执行经过验证的 TLS 客户端握手，`trust` 为空时使用系统信任。`close_gracefully(linger)`
与 `tcp::stream` 一样先半关闭再排空。公开构造函数 `stream(tcp::stream, pre_read)` 包装已连接或已接受的套接字，
并先回放 `pre_read`；`stream(any_stream, pre_read)` 包装其他任意传输层（[基于调用方的传输层](#基于调用方的传输层)）。被移出的流只能析构、被赋值，或调用 `is_open()`、`close()` 和 `context()`。
HTTP/3 通过 SOCKS UDP 关联或 CONNECT-UDP 隧道通信。

空链表示直连。调用 `chain::from_environment(destination, scheme)`（`scheme` 默认为 `"http"`，TLS 源站传入 `"https"`）
或启用统一客户端的环境代理选项时，才读取环境变量。某个协议先查 `<scheme>_proxy`，再查 `<SCHEME>_PROXY`，然后都回退到
`all_proxy`/`ALL_PROXY`。设置了 `REQUEST_METHOD` 时忽略大写的 `HTTP_PROXY`：在 CGI 下它来自请求的 `Proxy` 头（httpoxy，
CVE-2016-5385），curl 和 Go 也这样处理。Windows 的环境变量名不区分大小写，因此在 Windows 上也忽略小写的 `http_proxy`。无效的协议名抛出 `std::invalid_argument`。NO_PROXY 可包含域名后缀、IP 字面量及可选端口、CIDR 网段
或通配符 `*`，各项用逗号分隔。数字地址按字节匹配，IPv4 映射的 IPv6 地址也可匹配 IPv4 规则。域名后缀按标签边界
匹配，忽略 ASCII 大小写，也接受末尾的根域点号。小写环境变量优先。链、信任配置和反应器必须在使用期间保持有效。

`chain(urls)` 和 `append(url)` 遇到缺少或不支持的协议、路径、查询串或片段、没有密码的用户信息，或超过 255 字节的凭据时，
抛出 `std::invalid_argument`。`append(url, policy)` 为 SOCKS 跳点接受任意认证策略，URL 不是 SOCKS 或含用户信息时抛出
`std::invalid_argument`。`chain::handshake` 保存每个 SOCKS 跳点的 `handshake_options`，其 `request_timeout` 也限制
HTTP CONNECT 交换。

建立隧道时，启用 HTTP/2 的客户端在 HTTPS 代理跳的 ALPN 中提供 `h2` 和 `http/1.1`。代理选中 `h2` 时
使用普通 HTTP/2 CONNECT。通过 HTTP/1 URL 接口访问 `http://` 源站时，最后一跳 HTTP 或 HTTPS 代理接收绝对形式的
请求。代理 URL 含凭据时附带 Basic 代理认证。用于转发的最后一跳 HTTPS 代理只协商 HTTP/1.1，前面的代理跳仍用于建立
通往最后一跳的隧道。

统一 `http::client` 同样支持代理链，HTTP/3 可经 SOCKS UDP 关联或 CONNECT-UDP 发送。设定
`server_options::upstream_proxy_protocol` 可在 SOCKS 服务端的出站 CONNECT 流上发送 PROXY 头部。
监听器接收可信 PROXY 头部时，`access_request::source` 为所报告的客户端地址。
[统一客户端](../http/clients.zh.md) · [PROXY 协议](../net/tcp.zh.md)

## 命令与认证

`proxy::open(proxy_address, command, target, authentication, handshake_options)` 完成方法协商，返回的 `connection` 包含流和
第一次应答的绑定地址。CONNECT 成功后即可传输数据。BIND 先返回监听地址，再等待
`receive_reply(connection.transport)` 获取已接入的对端。UDP ASSOCIATE 使用声明的客户端 UDP 端点或通配地址。
将控制连接传给 `udp_association::attach`，也可以直接等待 `chain.associate()`。用 `send_to(bytes, target, mtu)`
与 `receive_from()` 收发完整数据报。关联拥有控制连接和本地套接字，任一控制连接关闭时，关联随之结束。
QUIC 的注入式收发策略可以通过 `send_to` 发送，并把收到的数据报交给 `inject`。`local_endpoint()` 返回绑定的端口。
若要声明具体的客户端端点，先在控制连接所在的反应器上绑定 UDP 套接字，再将其地址和端口传给 `open`。
调用 `udp_association::attach(connection, socket)` 时移入同一个套接字。
多跳链路的 `send_to` 会算入每跳 SOCKS 头和保护封装的开销，然后在最后一跳分片。每次发送最多 127 个包，
按包数乘以 MTU 预留的线上字节数最多为 1 MiB。MTU 超过 65,535 或容不下头部时抛出 `std::invalid_argument`；
发送超出任一上限时抛出带 `std::errc::message_size` 的 `std::system_error`。`uses_quic_datagrams()` 表示 CONNECT-UDP
关联是否以 QUIC DATAGRAM 帧发送 HTTP/3 数据报。被移出的关联只能析构、被赋值或关闭。

`authentication{method1, method2}` 按构造顺序确定服务端优先级。两端默认使用 `no_auth`。自定义方法须满足
`authentication_method` 概念：单字节静态 `id`（0–254，同一策略内不重复），以及返回 `task<std::string>`（认证身份）的 const 成员
`authenticate(stream&, role, std::size_t maximum)`；`role::client` 或 `role::server` 表示在哪一端运行。子协商依赖命令的方法
（如 `gss_method` 处理 UDP）还提供 `authenticate(stream&, role, std::size_t, command)`，满足 `command_aware_method`，
`negotiate` 会传入命令。完整的策略满足 `authentication_policy`：返回身份的 const `negotiate(stream&, role, handshake_options, command)`
和常量 `requires_authentication`。`authentication<Methods...>` 在没有任何方法是 `no_auth`（id 0）时将其设为 true，
因此 id 非零的自定义方法视为会认证对端。`serve`、`serve_gateway`、`open` 和 `chain::append` 用 `static_assert` 检查策略，
`authentication` 也这样检查它的方法，并指出缺少的成员（[最小实现](../customization-points.zh.md#socks5-认证)）。
客户端的 `password_method` 发送 RFC 1929 凭据 `login`。服务端接受 `verify(const password_request&)` 返回 true 的对端；
请求包含 `login` 和客户端的 `source` 端点。`verify` 为空时拒绝所有人，它可以是普通函数，也可以是返回 `task<bool>` 的协程。
用户名与密码在 SOCKS 传输层上以明文传输。
可调用 `chain.append(url, authentication{method1, method2})` 为单个 SOCKS 节点指定认证策略。

`gss_method` 接受形如 `socks@proxy.example` 的服务名，使用默认的发起方凭据和服务端的接收方凭据。
Linux、BSD 使用系统 GSS 库，macOS 使用 GSS.framework，Windows 使用 Kerberos SSPI。
可通过 `gss_protection` 选择仅认证（明文数据扩展）、完整性、机密性或选择性保护。客户端要求对端采用指定级别。
选择性模式以每条出站记录的字节（`std::span<const std::byte>`）调用 `encrypt`，决定是否加密，默认加密。保护范围包括命令、应答、中继字节流和 UDP 包。
TCP 按顺序验证记录。UDP ASSOCIATE 在重放窗口内接受通过认证的跳号和乱序数据报。
POSIX 客户端向系统 GSS 库请求重放保护。Windows 客户端为 UDP 关联使用 SSPI Kerberos 的
`ISC_REQ_CONFIDENTIALITY_ONLY` 上下文选项，由 SSPI 验证每个数据报，再由 PACE 在重放窗口中检查序号。
Windows 上受保护的 UDP 需要 RFC 4121 封装令牌，例如使用 AES 加密类型的 Kerberos 票据。
手动调用 `authentication::negotiate` 时，传入第四个参数 `command::udp_associate` 可选择此模式。
如果对端为 UDP 请求严格顺序检测，而系统库在验证前就拒绝乱序令牌，乱序数据报仍可能被丢弃。

## 基于调用方的传输层

`open()`、`chain` 和 `udp_association::attach(connection)` 自己拨号。如果通往代理的路径是应用已经持有的传输层（另一个代理的
隧道、TLS 流、用户态 TCP 协议栈的流；对数据报而言，是另一个关联，或绑定到出口网卡的套接字），同样的握手可以在其上运行：

```cpp
// <pace/proxy/client.hpp>
namespace pace::proxy
{
template <class Auth = authentication<no_auth>>
task<connection> open(any_stream transport, command cmd, address target, Auth auth = Auth(no_auth{}),
                      handshake_options options = {});
task<stream> http_connect(any_stream transport, address target, std::optional<credentials> login = {},
                          handshake_options options = {});
task<stream> http_connect(any_stream transport, address target, std::optional<credentials> login,
                          handshake_options options, http::header_map fields);

struct udp_relay_route
{
    address relay;
    std::vector<address> trusted_senders{};
    bool path_verifies_name = false;
};

class udp_association
{
public:
    static task<udp_association> attach(connection control, any_datagram_transport<address> path);
    static task<udp_association> attach(connection control, any_datagram_transport<address> path, udp_relay_route route);
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    [[nodiscard]] io_context& context() const noexcept;
    // ... and the members above
};

class udp_path
{
public:
    explicit udp_path(udp::socket socket);
    task<std::size_t> send_to(std::span<const std::byte> bytes, address peer);
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    [[nodiscard]] udp::endpoint local_endpoint() const;
    [[nodiscard]] udp::socket& socket() noexcept;
};
}

// <pace/proxy/stream.hpp>
class stream
{
public:
    // A constrained template: only an any_stream argument selects it.
    explicit stream(any_stream transport, std::span<const std::byte> pre_read = {});
};
```

**SOCKS5。** `open(transport, cmd, target, auth, options)` 以 [`any_stream`](../net/transports.zh.md#any_stream) 接收到
SOCKS5 服务器的连接，因此移入其中的任何流都可以：`tcp::stream`、另一条隧道的 `proxy::stream`（SOCKS over SOCKS）、
`tls::stream`。它运行的正是 `open(proxy, ...)` 的握手，代码也相同：在 `negotiation_timeout` 和 `authentication_timeout`
内完成策略的方法协商与认证（`no_auth`、`password_method`、`gss_method` 或自定义策略），再在 `request_timeout` 内完成命令，
帧大小受 `options` 限制。失败应答抛出带该应答错误码的 `std::system_error`（例如与 `reply::connection_refused` 比较相等），
密码被拒绝时为 `reply::denied`。返回的 `connection` 把传输层放在 `proxy::stream` 中持有：CONNECT 之后用于传输数据，BIND
之后等待 `receive_reply`，UDP ASSOCIATE 之后交给 `udp_association::attach`。任何失败都会销毁并因此关闭该传输层。
除非调用方的传输层经过加密（TLS，或本身加密的隧道），`password_method` 的凭据以明文传输。

**HTTP CONNECT。** `http_connect(transport, target, login, options)` 发送与链的 `http://` 节点相同的 HTTP/1.1 CONNECT，
设置了 `login` 时带 `Proxy-Authorization: Basic`，并返回隧道。交换过程与链中完全相同：接受 HTTP/1.0 和 HTTP/1.1 状态行，
跳过信息性响应，在 16 KiB 内校验每个响应头，代理在最终响应头之后发送的字节会先于其他数据被读出。到 HTTPS 代理的 TLS
由调用方负责：传入 `tls::stream` 即可；在未加密的传输层上，Basic 凭据是明文。若其 ALPN 选中 `h2`，改为发送 HTTP/2
CONNECT（需要 `http2` 模块；没有该模块时，或传输层的 `supports_concurrent_io()` 为 false 时（HTTP/2 需要边写边读），抛出
`std::errc::operation_not_supported`）。`options.request_timeout` 限定整个交换（`std::errc::timed_out`）。2xx 以外的最终状态
（包括 407）抛出 `std::system_error(reply::denied)`，消息为 `proxy returned <status>`，HTTP/1.1 与 HTTP/2 相同；格式错误的
响应头抛出 `std::system_error(std::errc::protocol_error)`，过大的响应头抛出 `message_size`。

可用第五个参数 `http::header_map` 添加仅发给当前代理的字段。两种 HTTP 版本都在发送前校验字段名和值。伪头、Host、Proxy-Authorization、连接控制和分帧字段、TE、Trailer、Expect 均由库保留，冲突时抛出 `std::invalid_argument`。HTTP/2 保留 `never_index` 和 HPACK 敏感字段处理。捕获派生自 `std::system_error` 的 `connect_refused`，用 `status()` 读取最终拒绝状态。其 `code()` 仍为 `reply::denied`，超时和协议错误沿用各自的错误码。

```cpp
pace::http::header_map fields{{"X-Test", "yes", true}};
auto tunnel = co_await pace::proxy::http_connect(std::move(transport), target, login, {}, std::move(fields));
```

**基于任意传输层的 `proxy::stream`。** 上面两个函数构造的就是 `stream(any_stream, pre_read)`；也可以自己构造一个，手动
运行策略的 `negotiate()` 或 `receive_reply`。它只接受 `any_stream`（先把流移入其中），这样 `proxy::stream` 仍是
`any_stream` 能够持有的 `byte_stream`。被包装的是 `tcp::stream` 时，`remote_endpoint()` 和 `local_endpoint()` 取自它，
其他传输层则为空，因为隧道的远端不是套接字对端。`supports_concurrent_io()` 取自被包装的流，所以在顺序传输层上的
隧道里，HTTP/1 客户端会先发完请求体再读响应，`start_tls` 建立的 TLS 层也保持同样的结果。读、写、`close_gracefully`、`selected_protocol()` 和 Linux splice
都转给被包装的流；`start_tls` 或其上的 `tls::stream` 保留被包装 TCP 流或代理流的可中断读：等待输入时被取消的 TLS 读
不会破坏隧道。

**基于调用方数据报路径的 UDP。** `udp_association::attach(control, path)` 接受 UDP ASSOCIATE 的 `connection`（来自任一
`open`）和一个 [`any_datagram_transport<address>`](../net/transports.zh.md#any_datagram_transport)，即任何在控制连接所在
context 上提供 `send_to(bytes, address)`、`receive_from(buffer)`、`close()` 和 `context()` 的类型（否则抛出
`std::invalid_argument`）。`attach` 不做任何解析：在这里查询会让本机绕开路径所走的路由，而且只有远端才知道的名字会解析
失败。因此当中继的 BND.ADDR 是主机名而路径不是 `udp_path` 时，`attach` 抛出 `std::invalid_argument`；请按应用自己的策略
解析该名字（例如经由同一个出站），并把 `control.bound.host` 设为其地址。地址很重要，因为应答以它为来源到达：外层关联报告的
是其服务器写入的数值来源地址。`udp_path` 本来就从本机发送，所以它直接拿到名字并自行解析。通配 BND.ADDR（`0.0.0.0`、`::` 或空）表示服务器自己的
地址；控制流是到服务器的 TCP 连接时，用其远端地址替换；经过隧道时该地址未知，`attach` 抛出 `std::invalid_argument`，
此时请先把 `control.bound.host` 设为服务器地址。其余行为与上文的关联相同：`send_to` 按 `mtu` 分片（自身会添加头部的路径，
例如另一个关联，需要给这些头部留出空间的 `mtu`），`receive_from` 重组分片，发送方不是中继的数据包被丢弃（按地址比较，
IP 字面量按数值比较），关闭控制连接任一端都会结束关联。关联拥有路径，并在自身结束时关闭它。`local_endpoint()` 取自
`udp_path` 或内层关联，其他路径则为空。

域名中继可显式调用 `attach(control, path, route)`。应用提供与 BND.ADDR 相同的名称和端口。通配地址允许传入配置的代理主机名，端口仍需一致。数据报通过自定义路径发往该逻辑地址。选择一种验证方式，提供完整可信的数值回复端点列表，或仅在路径自行验证对端并返回逻辑名称和端口时设置 `path_verifies_name = true`。先检查外层来源，再解帧和重组。此重载拒绝本地 `udp_path`，不查询本机 DNS，也不会回退到直连。

```cpp
pace::proxy::udp_relay_route route{{"relay.example", 5300}, {{"192.0.2.42", 5300}}};
auto association = co_await pace::proxy::udp_association::attach(
    std::move(control), std::move(path), std::move(route));
```

`udp_path` 是基于 `udp::socket` 的路径，例如绑定到出口网卡的套接字。`send_to` 对数值地址直接发送，对主机名在首次使用时
用 `dns::async_resolve` 和系统的解析器配置解析（查询不会经由该套接字的网卡发出），优先取与套接字当前地址族相同的地址，否则取第一个（双栈 IPv6 套接字可以发往 IPv4 地址，地址族自动选择的未绑定
套接字会切换到 IPv6），并记住最近解析的 16 个名字；`receive_from`
把来自这些已解析端点的数据报报告为来自该名字，使关联的发送方检查能匹配以主机名给出的中继，其他数据报则报告数值地址。
`socket()` 用于设置套接字选项。

**嵌套关联。** `receive_from(buffer)` 和 `context()` 使 `udp_association` 成为
`datagram_transport<udp_association, address>`：`receive_from` 把载荷复制到 `buffer`，把来源报告为发送方，放不下时设置
`truncated`。因此一个关联可以承载另一个关联，用这些部件搭出经过 SOCKS 链的 UDP：

<!-- snippet: nested-udp-association -->
```cpp
// An association with the outer proxy.
auto outer_control = co_await open(outer_proxy, command::udp_associate, {});
auto outer_udp = co_await udp_association::attach(std::move(outer_control));
// The inner proxy's control connection runs through a CONNECT tunnel of the outer proxy...
auto hop = co_await open(outer_proxy, command::connect, inner_proxy);
auto inner_control = co_await open(std::move(hop.transport), command::udp_associate, {});
// ...and its datagrams through the outer association, which the nested one now owns.
auto nested = co_await udp_association::attach(std::move(inner_control), std::move(outer_udp));
```

关闭嵌套关联会关闭外层关联，外层控制连接也随之关闭。内层关联不知道外层的头部：它的 `max_payload_size()` 仍是 65,507，
因此要给 `send_to` 传入为外层 SOCKS 头部（IPv4 中继 10 字节，IPv6 为 22 字节）和外层路径留出空间的 `mtu`。否则外层关联会把
大数据报分片（只有需要超过 127 个分片时才拒绝），而许多 SOCKS 服务器会丢弃分片。`chain::associate()` 一次调用即可建立同样的
路由，并在 MTU 中计入每个节点的头部。

**`attach(connection)` 和 `attach(connection, socket)` 在控制流之外发送。** 它们绑定或接管一个本地 UDP 套接字，直接发往
中继，即使控制连接本身经过隧道（以 `open(any_stream, ...)` 打开）；只有 `attach(connection, path)` 会为数据报选路。
控制流的远端端点未知时，通配 BND.ADDR 在这里同样抛出 `std::invalid_argument`。

## 服务端策略

`serve(listener, options, authentication)` 在监听器的反应器上接受连接，并等待子任务结束。无效的选项（没有允许的命令、
连接上限为零、超时或速率不为正、帧大小低于协议最小值）在开始服务时抛出 `std::invalid_argument`。

**服务端默认只处理 CONNECT。** BIND 会在服务端打开监听套接字，UDP ASSOCIATE 会打开 UDP 中继，需要时请在
`allowed_commands` 中启用，例如 `{.allowed_commands = {proxy::command::connect, proxy::command::udp_associate}}`。
其他命令在调用 `authorize` 之前即以 `reply::command_unsupported` 应答。

`no_auth` 与空的 `authorize` 回调同时使用时，**监听器必须绑定环回地址**。该检查由策略类型的 `requires_authentication`
推导，而非调用方设置的标志。在此配置下监听通配地址或非环回地址，启动会失败。若需监听其他接口，请提供授权策略、
只使用要求认证的方法，或显式设置 `allow_open_relay = true`。因此服务端启动后，空的 `authorize` 允许所有到达它的请求。

`authorize` 接收 TCP 来源、认证用户、命令和请求中的目标。返回 `access_decision` 可准许请求（`allow = true`）、改写目标或选择出站接口；
默认构造的决定表示拒绝。改写和解析后，`authorize_endpoint` 检查每个 CONNECT 或 UDP 数字目标，以及 BIND 接受的对端。
若未设置此回调，PACE 会将数字端点传给 `authorize`，只采用其 `allow` 结果。两个阶段都把 IPv4 映射的
IPv6 地址转换成 IPv4。这两个回调与 CONNECT-UDP 的回调一样都是 `policy_callback`：可赋值普通函数，也可赋值返回
`task<access_decision>` 或 `task<bool>` 的协程，策略因此可以查询数据库而不阻塞反应器。`in_subnet(host, cidr)` 根据 CIDR
匹配数字地址，主机名返回 false，格式错误的网段抛出 `std::invalid_argument`。PACE 本身不过滤环回、链路本地或元数据地址，
请在 `authorize_endpoint` 中处理。

UDP 在建立关联时以及每个完整数据报发出前进行授权，`access_request::phase` 用来区分这两种情况。建立关联时它是
`access_phase::request`，`target` 是客户端声明的来源端点（通常为 `0.0.0.0:0`），不是目的地。对数据报它是
`access_phase::datagram`，`target` 是该数据报的目的地；随后的端点检查带有相同的阶段。因此目的地白名单应作用于数据报阶段，
并放行关联的建立：

```cpp
options.authorize = [](const pace::proxy::access_request& req)
{
    const bool setup = req.cmd == pace::proxy::command::udp_associate
                       && req.phase == pace::proxy::access_phase::request;
    return pace::proxy::access_decision{.allow = setup || pace::proxy::in_subnet(req.target.host, "192.0.2.0/24")};
};
```

CONNECT 和 BIND 只决定一次，阶段为 `access_phase::request`。入口数据报必须符合声明的来源地址与非零端口。
通配地址使用 TCP 对端 IP。端口未指定时，转发首个已授权的完整数据报后才固定来源端口。
BIND 在第二次应答前检查每个已接受的对端：来自其他地址或端口的连接，或被端点检查拒绝的连接会被关闭，服务端继续等待预期的对端，
直到 `bind_timeout`。控制连接关闭时会关闭临时监听器。

`bytes_per_second`（可选速率，为空表示不限）对同一用户的所有连接、两个方向共用一个速率预算。未认证的连接共用一个预算。
TCP 中继会排队等待，每个连接的每个方向最多有一次待写入操作，因此 TCP 积压量受 `max_connections` 限制。
用户队列中已有至少 64 次待写入操作时，服务端会丢弃新的 UDP 数据报。取消等待会退出队列。
`before_write` 接收 `access_request`、方向（`a_to_b` 为客户端到目标）和字节数，可挂起以执行自定义限速。
已建立的 TCP 中继在两个方向都没有流量 5 分钟后结束（`relay.idle_timeout`，设为空的 optional 可关闭）。
在 Linux 上，默认情况下，不限速的 TCP 中继在交付已缓冲的输入后，若两端都是明文 TCP 流，则使用 splice。
TLS 或 GSS 保护的流使用复制转发。设置 `relay.splice = false` 可让所有流都使用复制转发。
`report` 接收请求、传输完成后的字节计数和错误。`handoff` 接管非 SOCKS 的 TCP 连接及已读首字节（以 `std::vector<std::byte>` 交出所有权）。
可将套接字与前缀交给四参数的 HTTP/1 `serve_connection` 重载；混合 SOCKS 与 HTTP 代理端口则交给 [`http1::serve_proxy`](../http1/forward-proxy.zh.md)。协商时限从读取首字节前开始计时；请求阶段涵盖读取
命令、准备连接（包括 DNS 查询）和发送应答。BIND 在第一次应答后使用独立的等待时限。读写都受帧大小限制。

| 默认限制 | 值 |
|:--|:--|
| 问候 / 认证 / 请求帧 | 257 / 65,539 / 262 字节 |
| 协商 / 认证 / 请求超时 | 5 / 10 / 10 秒 |
| 服务端握手总时限 / BIND 等待 / UDP 空闲 / TCP 中继空闲 | 30 / 60 / 120 / 300 秒 |
| 服务端并发连接 | 256 |
| 重组载荷 / 时限 / 分片数 | 65,535 字节 / 5 秒 / 127 |
| 每个关联、每种地址族的 UDP 目标上限 | 1,024 |

### HTTP 和 SOCKS5 共用端口

调用 `gateway::serve_gateway(listener, routes, gateway_options, socks_options, auth)`（`auth` 为 `authentication_policy`），可在 SOCKS5 的同一
端口提供 HTTP/1.1、先验知识 HTTP/2 和 HTTPS。网关先解析必需的 PROXY 头部，再读取应用首字节。SOCKS5 的命令、
访问检查、认证策略和可信客户端信息沿用 `proxy::serve()` 的实现。SOCKS5 连接上限适用于整个监听器。将
SOCKS5 选项和认证策略直接交给 `serve_gateway()`，由它负责协议移交。[网关参考](../gateway/README.zh.md)

## 可选 SOCKS4/4a 入站

混合端口识别版本 4 后，可以显式调用 `accept_socks4(client, pre_read, options)`。支持 TCP 和 `any_stream`，只接受 CONNECT，保留预读载荷。返回的 `socks4_request` 拥有控制流、目的地和未验证的 `userid`。域名交由应用选路。默认各字段最多 255 字节，整个握手限时 10 秒。需要认证时设置 `socks4_options::require_authentication`，握手回复 91 并抛出拒绝错误。默认 SOCKS5 监听器不自动降级。授权后调用 `send_socks4_reply`，允许时发送 90，拒绝时发送 91。可选第三个参数为绑定的 IPv4 地址和端口。

```cpp
auto request = co_await pace::proxy::accept_socks4(std::move(client), pre_read, options);
bool grant = co_await authorize_and_connect(request.target);
co_await pace::proxy::send_socks4_reply(request.control, grant);
```

## SOCKS5 入站

`serve()` 是完整的服务端：授权之后它自己连接、绑定或打开 UDP 套接字并转发。会话交给应用自身路由器（直连、另一个代理、
隧道、拦截规则）的入站只需要握手，然后是这些组件：

```cpp
// <pace/proxy/server.hpp>
namespace pace::proxy
{
struct server_request
{
    stream control;          // 客户端连接；对 CONNECT 回复成功后承载隧道数据
    command cmd;
    address target;          // 客户端发送的原样：主机名或 IP 字面量，以及端口
    std::string user;        // 认证得到的身份，或为空
    tcp::endpoint source;    // 套接字对端，或受信任 PROXY 头部报告的客户端
};

template <class Auth = authentication<no_auth>>
task<server_request> accept_request(tcp::stream client, std::span<const std::byte> pre_read = {},
                                    Auth auth = Auth(no_auth{}), handshake_options options = {});
template <class Auth = authentication<no_auth>>
task<server_request> accept_request(any_stream client, std::span<const std::byte> pre_read = {},
                                    Auth auth = Auth(no_auth{}), handshake_options options = {});
task<void> send_reply(stream& control, reply status, address bound = {});

struct udp_relay_options
{
    std::optional<udp::endpoint> local{};             // 为空：控制连接的本地地址，端口 0
    bool reassemble = true;                           // false 丢弃所有分片
    std::chrono::milliseconds setup_timeout{10000};   // 声明主机名的解析和回复
};

struct client_datagram
{
    address target;          // 客户端指定的原样目的地
    std::vector<std::byte> data;
    udp::endpoint source;    // 数据报来自的客户端端点
};

class server_udp_association
{
public:
    static task<server_udp_association> open(server_request& request, udp_relay_options options = {});
    task<client_datagram> receive();
    bool accept_client(const udp::endpoint& source);
    [[nodiscard]] std::optional<udp::endpoint> client_endpoint() const;
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    task<std::size_t> send_to(std::span<const std::byte> bytes, address peer);
    [[nodiscard]] udp::endpoint local_endpoint() const;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    void close() noexcept;
};
}
```

**握手。** `accept_request(client, pre_read, auth, options)` 是 `open()` 的服务端对应：在 `negotiation_timeout` 和
`authentication_timeout` 内协商策略的方法并认证，再在 `request_timeout` 内读取命令，每个帧都受其上限约束，然后返回请求。
不连接也不绑定任何东西。没有提供可接受方法的客户端收到 0xFF，被拒绝的密码收到状态 1，两者都抛出
`std::system_error(reply::denied)`。认证之后，格式错误的请求、未知命令、未知地址类型或超时会以对应的回复码
（`failure`、`command_unsupported`、`address_unsupported`、`ttl_expired`）应答并以该码抛出；取消不作应答。`target`
是客户端发送的原样目的地，主机名仍是主机名；`cmd` 可以是三种命令中的任何一种，只处理部分命令的入站用
`send_reply(control, reply::command_unsupported)` 应答其余命令。`source` 是套接字对端（IPv4 映射的 IPv6 地址写成 IPv4
形式），或受信任 PROXY 头部报告的客户端：监听器要求 PROXY 头部时先读取它。`pre_read` 会在流自身的输入之前重放，因此
为区分 SOCKS5 和 HTTP 而窥探了版本字节的共用端口可以带着它移交连接；握手开始时复制它。`any_stream` 重载在入站持有的
传输层（隧道、TLS 流）上运行同样的握手；此时除非该流包含 `tcp::stream`，否则 `source` 为空。无效选项（与 `serve()`
相同）抛出 `std::invalid_argument`。

**回复。** `send_reply(control, status, bound)` 写出一个回复。先嗅探客户端首批字节再选择出站的入站立即回复
`reply::success`；先连接的入站则按结果回复，用 `to_reply()` 映射出站的错误（`connection_refused`、`host_unreachable`、
超时为 `ttl_expired`、`operation_not_permitted` 为 `denied`，其余为 `failure`）。失败回复不会关闭连接，之后请自行关闭。
BIND 以同样方式为接受的对端发送第二个回复。回复之前客户端只会等待，因此推迟回复的入站要自己限制出站的建立时间（例如用
`with_deadline`），超时后回复 `ttl_expired`。

<!-- snippet: socks5-inbound -->
```cpp
auto request = co_await proxy::accept_request(std::move(socket));
if (request.cmd != proxy::command::connect)
{
    co_await proxy::send_reply(request.control, proxy::reply::command_unsupported);
    co_return;
}
// The router picks an outbound from request.target, request.user and request.source; here a direct one.
auto outbound = co_await as_result(tcp::connect(request.target.host, request.target.port));
if (!outbound)
{
    // connection_refused, host_unreachable, ttl_expired (a timeout) ...
    co_await proxy::send_reply(request.control, proxy::to_reply(outbound.error()));
    co_return;
}
const auto local = outbound.value().local_endpoint();
const proxy::address bound{local.address, local.port};
co_await proxy::send_reply(request.control, proxy::reply::success, bound);
co_await relay(request.control, outbound.value());
```

**UDP ASSOCIATE。** `server_udp_association::open(request, options)` 绑定中继套接字（除非 `options.local` 另行指定，
否则绑定在控制连接的本地地址上），发送带有其地址的成功回复，并接管 `request.control`。`request.cmd` 必须是
`command::udp_associate`（否则抛出 `std::invalid_argument`）。客户端声明的地址若是主机名则在此解析；通配地址表示
`request.source`，在非 TCP 传输层上由调用方事先设置（并设置 `options.local`）；缺少它们时 `open` 抛出
`std::invalid_argument` 且不发送任何内容，请求仍可另行应答。此后、回复之前的失败会以其回复码应答并抛出，控制连接仍留在
`request` 中。

`receive()` 以 `client_datagram` 返回客户端发送的每个完整数据报：`target` 是客户端指定的原样目的地，`source` 是来源端点。
只接收来自客户端的数据报：来自声明地址（或 `source`）以外地址的、来自非零声明端口以外端口的数据报，以及被截断或格式
错误的包都会丢弃。分片会被重组（5 秒内最多 127 个），设置 `reassemble = false` 时则丢弃；控制连接上协商的 GSS-API
保护会被解除。

**客户端端点。** 请求声明了 IP 字面量和端口时，该端点从一开始就是客户端的端点（RFC 1928）：`client_endpoint()` 返回它，
`send_to` 在任何数据报到达之前就能发往它（IPv6 链路本地地址取 `request.source` 的作用域）。这样，经过认证的客户端也
决定了应用主动发送的数据报的去向，这正是 RFC 1928 的本意；主动推送 UDP 的应用需要考虑这一点。通配地址或端口 0（大多数客户端都这样发送）则不确定端点：客户端地址后面的任何人
（同一 NAT 后的另一台主机）都可能先发送。因此 `receive()` 不确定端点；应用对其策略放行的第一个数据报调用
`accept_client(datagram.source)`，就像 `serve()` 在转发一个数据报后所做的那样，此后来自其他端点的数据报都会丢弃。对过滤规则
不接受的端点，或已确定另一个端点时，`accept_client` 返回 false 且不做改变。端点未知时 `send_to` 抛出
`std::errc::not_connected`。

`send_to(bytes, peer)` 以来自 `peer` 的身份向客户端发送数据报，加上保护，放不进一个包时分片；可以同时有任意多个发送
未完成，它们按开始的顺序发出。`receive_from(buffer)` 把数据报复制到 `buffer`，把其目的地报告为发送方，并且由于自身没有
策略，会 `accept_client` 数据报的来源端点，因此第一个数据报确定客户端端点。连同 `send_to`、`close()` 和 `context()`，关联是一个
`datagram_transport<server_udp_association, address>`，其对端就是各个目的地，可直接放入
`any_datagram_transport<address>`，或交给通往出站数据报路径的通用转发。

控制连接的任一端关闭时关联结束：挂起的和之后的 `receive()` 抛出 `std::errc::operation_canceled`，`is_open()` 为 false，
无论控制流因何结束（应用的流可能抛出任何异常）。`close()` 或销毁关联会关闭中继套接字和控制连接。被取消的 `receive()` 不影响关联继续使用。空闲超时、目的地策略和速率
限制由应用负责，正如 `serve()` 自己负责它们；`serve()` 本身就建立在这些组件之上。

## 线格式与错误

`handshake_options` 设置上表中的帧大小（`max_greeting_bytes`、`max_auth_bytes`、`max_request_bytes`）和各阶段超时
（`negotiation_timeout`、`authentication_timeout`、`request_timeout`）。

SOCKS5 编解码位于 `proxy::socks5::wire`，供工具和自定义中继使用，客户端和服务端内部也使用它。函数以
`std::span<const std::byte>` 接收线上字节，以 `std::vector<std::byte>` 返回（`encode_udp` 每个分片一个 vector）；凭据仍是文本。
`frame_size(phase, bytes)` 返回下一步所需的前缀长度，不消耗输入。`greeting`、`select_method`、
`encode_credentials`/`decode_credentials`、`encode_request`/`decode_request`（返回 `request_frame`）和
`encode_reply`/`decode_reply`（返回 `reply_frame`）覆盖 TCP 报文；空主机编码为 `0.0.0.0`。`decode_udp` 返回以 span
借用输入载荷的 `udp_fragment`。`encode_udp(target, data, mtu)` 在 MTU 超过 65,535 或小于头部时抛出 `std::invalid_argument`，
数据需要超过 127 个分片时抛出 `std::system_error`（`message_size`）。`reassembler(limit, timeout)` 接受不超过 65,535 字节的上限
和五秒到 24 小时的超时（否则抛出 `std::invalid_argument`）；`push` 在序列完整时返回拥有载荷的数据报。
遇到序号不连续、目标变更、超时或超出容量时丢弃整个队列。对端输入格式错误时抛出带 `protocol_error` 或对应应答码的
`std::system_error`，调用方传入的无效值抛出 `std::invalid_argument`。

`make_error_code(reply)` 按线上的顺序将九种应答映射为成功、I/O 错误、权限不足、网络不可达、主机不可达、
连接被拒、超时、不支持的操作及不支持的地址族。`reply` 是错误码枚举，因此 `std::error_code error = proxy::reply::denied;` 可以编译。`to_reply` 将等价的系统错误映射回应答码，其他错误返回一般失败。
协程操作在失败时抛出异常，可配合 `pace::as_result`。流和借用的缓冲区在操作期间必须有效且不得移动。
TCP 可同时进行一次读和一次写，经过 TLS 隧道时需要串行操作。


## CONNECT-UDP

`chain::associate(target)` 可在末跳 HTTPS 代理上建立 CONNECT-UDP 隧道，也可使用单独的
`masque://` 跳点（HTTP/3，默认端口 443）。可通过前置 TCP 跳点连接末跳 HTTPS 代理。
`chain::quic_trust` 可借用 ALPN 为 `h3` 的 `tls::config` 配置 MASQUE 的信任策略。
`chain::quic_transport` 设置外层 MASQUE 连接的传输选项。
对于 SOCKS 链路，`associate(target)` 和 `associate()` 都建立 UDP ASSOCIATE 链路。CONNECT-UDP
关联同样支持 `send_to`、`receive_from` 和 `close`，调用 `send_to` 时须指定原目标。
`max_payload_size()` 返回隧道上限，发送超限时抛出带 `std::errc::message_size` 的 `std::system_error`。

通过 CONNECT-UDP 隧道发出的 HTTP/3 请求完成后，即使取消中继时尚未完成的胶囊写入导致隧道流重置，
客户端也会返回已收到的响应。

`connect_udp_template` 展开和解析配置的路径和查询串，支持 `{target_host,target_port}` 等用逗号
分隔变量的简单表达式。十进制端口号可以有前导零。默认模板为 `default_connect_udp_template`
（`/.well-known/masque/udp/{target_host}/{target_port}/`）；`expand(target)` 生成路径，`parse(path)` 返回目标或空值。
两个变量之间必须有展开后的主机名和端口都不会包含的字符，例如 `/`、`,` 或 `&`，使每个路径只有一种拆分方式。模板无效时抛出 `std::invalid_argument`，使用链的 `connect_udp_path` 时也是如此。

服务端使用 `connect_udp(options)`，处理器副本共享会话上限。调用 `authorize` 前会规范化数字地址，
包括 IPv4 映射的 IPv6 地址。候选数字端点必须通过 `authorize_endpoint`。未设置该回调时，
以 `authorize` 的允许决定为准。端点检查只使用允许决定。空闲超时或 UDP 发生不可恢复的错误时，
会话结束，并释放 HTTP 流。客户端的流或连接结束时，已从它收到的数据报仍会在 100 毫秒的逗留时间内发往目标。缺失或截断的 Context ID 属于协议错误，未知的非零 Context ID 会被忽略。目标有误时返回 400，策略拒绝时返回 403，认证失败时返回 407，
目标不可用或 DNS 解析失败时返回 502，达到会话上限时返回 503。`authenticate`、`authorize` 和 `authorize_endpoint`
可以是普通函数或协程。`authorize` 为空时只允许已认证的调用方（设置了 `authenticate` 回调），否则全部拒绝，这与 SOCKS
未认证服务端须提供策略的规则一致；由于处理器不知道自己的监听器，这里没有环回例外。
`udp_dns_transport(chain)` 可为显式配置服务器地址的 DNS 解析器提供 UDP 上游。
见 [CONNECT-UDP](../../guides/connect-udp.zh.md)。IP 包以同样的方式通过 [CONNECT-IP](connect-ip.zh.md)：
`chain::connect_ip(scope)` 和 `connect_ip(options)` 处理器。
