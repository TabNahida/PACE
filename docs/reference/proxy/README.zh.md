<!-- source-hash: 65d8790b9cfd -->
# SOCKS5 与出站代理链

[English](README.md) · [参考手册](../README.zh.md) · [客户端与服务端教程](../../tutorial/15-socks5.zh.md)

设置包选项 `proxy = true` 后包含 `<pace/proxy.hpp>`，DNS 会随之启用。使用 HTTPS 代理时加上 `tls = true`，
使用 Kerberos 时加上 `socks5_gssapi = true`。命名模块为 `pace.proxy`。

## 出站连接

`proxy::address{host, port}` 接受 IPv4、无方括号的 IPv6 和 ASCII 主机名。按连接顺序将代理 URL 传给
`proxy::chain`。`socks5://` 在本地解析下一跳，`socks5h://` 将主机名交给代理解析。PACE 用 Happy Eyeballs
连接首个代理。两种 SOCKS URL 的默认端口都是 1080。`http://` 和 `https://` 代理 URL 的默认端口分别是 80 和 443。URL 中可用百分号编码提供用户名和密码，供 SOCKS 或 HTTP Basic 代理认证使用。
每一跳 HTTPS 都验证该代理的主机名。`chain.trust` 指定借用的代理 TLS 信任配置，源站 TLS 有自己的配置。
CONNECT 接受 HTTP/1.0 和 HTTP/1.1 的状态行。状态码后可以直接结束，也可以带空格和原因短语。
CONNECT 校验状态行与全部头字段，临时应答与最终应答的头部合计不得超过 16 KiB。最终成功应答头部之后的字节都会交给隧道，
包括同一次读取收到的数据。

`co_await chain.connect(target)` 返回只能移动、满足 `pace::byte_stream` 的 `proxy::stream`。
`tcp::connect(host, port, {.proxy = chain})` 返回相同类型。TLS 重载接受目标、预期证书名称和 `{.proxy = chain}`。
嵌套的 `client` 字段可设置上下文、截止时间、取消、TLS 信任和首跳套接字选项。HTTP/1 客户端选项和 HTTP/2、
HTTP/3 的 URL limits 均接受 `.proxy = &chain`。WebSocket 可调用 `websocket::connect(peer, authority, {.proxy = chain})`。
客户端的超时、截止时间和取消令牌同时覆盖建隧道和 Upgrade 握手。
HTTP/3 通过 SOCKS UDP 关联或 CONNECT-UDP 隧道通信。

空链表示直连。调用 `chain::from_environment(destination, secure)` 或启用统一客户端的环境代理选项时，
才读取环境变量。HTTPS 目标先查 HTTPS_PROXY，HTTP 目标先查 HTTP_PROXY，然后都查 ALL_PROXY。NO_PROXY 可包含域名后缀、IP 字面量及可选端口、CIDR 网段
或通配符 `*`，各项用逗号分隔。数字地址按字节匹配，IPv4 映射的 IPv6 地址也可匹配 IPv4 规则。域名后缀按标签边界
匹配，忽略 ASCII 大小写，也接受末尾的根域点号。小写环境变量优先。链、信任配置和反应器必须在使用期间保持有效。

建立隧道时，启用 HTTP/2 的客户端在 HTTPS 代理跳的 ALPN 中提供 `h2` 和 `http/1.1`。代理选中 `h2` 时
使用普通 HTTP/2 CONNECT。通过 HTTP/1 URL 接口访问 `http://` 源站时，最后一跳 HTTP 或 HTTPS 代理接收绝对形式的
请求。代理 URL 含凭据时附带 Basic 代理认证。用于转发的最后一跳 HTTPS 代理只协商 HTTP/1.1，前面的代理跳仍用于建立
通往最后一跳的隧道。

统一 `http::client` 同样支持代理链，HTTP/3 可经 SOCKS UDP 关联或 CONNECT-UDP 发送。设定
`server_options::upstream_proxy_protocol` 可在 SOCKS 服务端的出站 CONNECT 流上发送 PROXY 头部。
监听器接收可信 PROXY 头部时，`access_request::source` 为所报告的客户端地址。
[统一客户端](../http/clients.zh.md) · [PROXY 协议](../net/tcp.zh.md)

## 命令与认证

`proxy::open(proxy_address, command, target, authentication, limits)` 完成方法协商，返回的 `connection` 包含流和
第一次应答的绑定地址。CONNECT 成功后即可传输数据。BIND 先返回监听地址，再等待
`receive_reply(connection.transport)` 获取已接入的对端。UDP ASSOCIATE 使用声明的客户端 UDP 端点或通配地址。
将控制连接传给 `udp_association::attach`，也可以直接等待 `chain.associate()`。用 `send_to(bytes, target, mtu)`
与 `receive_from()` 收发完整数据报。关联拥有控制连接和本地套接字，任一控制连接关闭时，关联随之结束。
原生 QUIC 的注入式收发策略可以通过 `send_to` 发送，并把收到的数据报交给 `inject`。`local_endpoint()` 返回绑定的端口。
若要声明具体的客户端端点，先在控制连接所在的反应器上绑定 UDP 套接字，再将其地址和端口传给 `open`。
调用 `udp_association::attach(connection, socket)` 时移入同一个套接字。
多跳链路的 `send_to` 会算入每跳 SOCKS 头和保护封装的开销，然后在最后一跳分片。每次发送最多 127 个包，
按包数乘以 MTU 预留的线上字节数最多为 1 MiB。MTU 容不下头部或发送超限时抛出 `std::length_error`。

`authentication{method1, method2}` 按构造顺序确定服务端优先级。两端默认使用 `no_auth`。自定义方法声明单字节
静态 `id`，其 const 成员 `authenticate(stream&, side, std::size_t maximum)` 返回 `task<std::string>`，其中包含
认证身份。客户端的 `password_method` 发送 RFC 1929 凭据，服务端等待 `verify(const credentials&)` 的结果。
用户名与密码在 SOCKS 传输层上以明文传输。
可调用 `chain.append(url, authentication{method1, method2})` 为单个 SOCKS 节点指定认证策略。

`gss_method` 接受形如 `socks@proxy.example` 的服务名，使用默认的发起方凭据和服务端的接收方凭据。
Linux、BSD 使用系统 GSS 库，macOS 使用 GSS.framework，Windows 使用 Kerberos SSPI。
可选择仅认证（明文数据扩展）、完整性、机密性或选择性保护。客户端要求对端采用指定级别。
选择性模式以每条出站记录的字节（`std::span<const std::byte>`）调用 `encrypt`，决定是否加密，默认加密。保护范围包括命令、应答、中继字节流和 UDP 包。
TCP 按顺序验证记录。UDP ASSOCIATE 在重放窗口内接受通过认证的跳号和乱序数据报。
POSIX 客户端向系统 GSS 库请求重放保护。Windows 客户端为 UDP 关联使用 SSPI Kerberos 的
`ISC_REQ_CONFIDENTIALITY_ONLY` 上下文选项，由 SSPI 验证每个数据报，再由 PACE 在重放窗口中检查序号。
Windows 上受保护的 UDP 需要 RFC 4121 封装令牌，例如使用 AES 加密类型的 Kerberos 票据。
手动调用 `authentication::negotiate` 时，传入第四个参数 `command::udp_associate` 可选择此模式。
如果对端为 UDP 请求严格顺序检测，而系统库在验证前就拒绝乱序令牌，乱序数据报仍可能被丢弃。

## 服务端策略

`serve(listener, options, authentication)` 在监听器的反应器上接受连接，并等待子任务结束。

`no_auth` 与空的 `authorize` 回调同时使用时，**监听器必须绑定环回地址**。在此配置下监听通配地址或非环回地址，
启动会失败。若需监听其他接口，请提供授权策略、只使用要求认证的方法，或显式设置 `allow_open_relay = true`。

`authorize` 接收 TCP 来源、认证用户、命令和请求中的目标。返回 `access_decision` 可拒绝请求、改写目标或选择出站接口。
改写和解析后，`authorize_endpoint` 检查每个 CONNECT 或 UDP 数字目标，以及 BIND 接受的对端。
若未设置此回调，PACE 会将数字端点传给 `authorize`，只采用其 `allow` 结果。两个阶段都把 IPv4 映射的
IPv6 地址转换成 IPv4。`in_subnet` 根据 CIDR 匹配数字地址。

UDP 在建立关联时以及每个完整数据报发出前进行授权。入口数据报必须符合声明的来源地址与非零端口。
通配地址使用 TCP 对端 IP。端口未指定时，转发首个已授权的完整数据报后才固定来源端口。
BIND 在第二次应答前检查已接受的对端，控制连接关闭时会关闭临时监听器。

`bytes_per_second` 对同一用户的所有连接、两个方向共用一个速率预算。未认证的连接共用一个预算。
TCP 中继会排队等待，每个连接的每个方向最多有一次待写入操作，因此 TCP 积压量受 `max_connections` 限制。
用户队列中已有至少 64 次待写入操作时，服务端会丢弃新的 UDP 数据报。取消等待会退出队列。
`before_write` 可挂起以执行自定义限速。
在 Linux 上，默认情况下，不限速的 TCP 中继在交付已缓冲的输入后，若两端都是明文 TCP 流，则使用 splice。
TLS 或 GSS 保护的流使用复制转发。设置 `relay.splice = false` 可让所有流都使用复制转发。
`report` 接收请求、传输完成后的字节计数和错误。`handoff` 接管非 SOCKS 的 TCP 连接及已读首字节（以 `std::vector<std::byte>` 交出所有权）。
可将套接字与前缀交给四参数的 HTTP/1 `serve_connection` 重载。协商时限从读取首字节前开始计时；请求阶段涵盖读取
命令、准备连接（包括 DNS 查询）和发送应答。BIND 在第一次应答后使用独立的等待时限。读写都受帧大小限制。

| 默认限制 | 值 |
|:--|:--|
| 问候 / 认证 / 请求帧 | 257 / 65,539 / 262 字节 |
| 协商 / 认证 / 请求超时 | 5 / 10 / 10 秒 |
| 服务端握手总时限 / BIND 等待 / UDP 空闲 | 30 / 60 / 120 秒 |
| 服务端并发连接 | 256 |
| 重组载荷 / 时限 / 分片数 | 65,535 字节 / 5 秒 / 127 |
| 每个关联、每种地址族的 UDP 目标上限 | 1,024 |

### HTTP 和 SOCKS5 共用端口

调用 `http::serve_gateway(listener, routes, gateway_options, socks_options, auth)`，可在 SOCKS5 的同一
端口提供 HTTP/1.1、先验知识 HTTP/2 和 HTTPS。网关先解析必需的 PROXY 头部，再读取应用首字节。SOCKS5 的命令、
访问检查、认证策略和可信客户端信息沿用 `proxy::serve()` 的实现。SOCKS5 连接上限适用于整个监听器。将
SOCKS5 选项和认证策略直接交给 `serve_gateway()`，由它负责协议移交。[网关参考](../gateway/README.zh.md)

## 线格式与错误

协议函数以 `std::span<const std::byte>` 接收线上字节，以 `std::vector<std::byte>` 返回（`encode_udp` 每个分片一个 vector）；凭据仍是文本。`frame_size` 返回下一步所需的前缀长度，不消耗输入。
`decode_udp` 以 span 借用输入中的载荷，`reassembler::push` 在序列完整时返回拥有载荷的数据报。
遇到序号不连续、目标变更、超时或超出容量时丢弃整个队列。重组超时可调大，下限为五秒。

`make_error_code(reply)` 按线上的顺序将九种应答映射为成功、I/O 错误、权限不足、网络不可达、主机不可达、
连接被拒、超时、不支持的操作及不支持的地址族。`to_reply` 将等价的系统错误映射回应答码，其他错误返回一般失败。
协程操作在失败时抛出异常，可配合 `pace::as_result`。流和借用的缓冲区在操作期间必须有效且不得移动。
TCP 可同时进行一次读和一次写，经过 TLS 隧道时需要串行操作。


## CONNECT-UDP

`chain::associate(target)` 可在末跳 HTTPS 代理上建立 CONNECT-UDP 隧道，也可使用单独的
`masque://` 跳点（HTTP/3，默认端口 443）。可通过前置 TCP 跳点连接末跳 HTTPS 代理。
`chain::quic_trust` 可借用 ALPN 为 `h3` 的 `tls::config` 配置 MASQUE 的信任策略。
`chain::quic_transport` 设置外层 MASQUE 连接的传输选项。
对于 SOCKS 链路，`associate(target)` 和 `associate()` 都建立 UDP ASSOCIATE 链路。CONNECT-UDP
关联同样支持 `send_to`、`receive_from` 和 `close`，调用 `send_to` 时须指定原目标。
`max_payload_size()` 返回隧道上限，发送超限时抛出 `std::length_error`。

通过 CONNECT-UDP 隧道发出的 HTTP/3 请求完成后，即使取消中继时尚未完成的胶囊写入导致隧道流重置，
客户端也会返回已收到的响应。

`connect_udp_template` 展开和解析配置的路径和查询串，支持 `{target_host,target_port}` 等用逗号
分隔变量的简单表达式。十进制端口号可以有前导零。

服务端使用 `connect_udp(options)`，处理器副本共享会话上限。调用 `authorize` 前会规范化数字地址，
包括 IPv4 映射的 IPv6 地址。候选数字端点必须通过 `authorize_endpoint`。未设置该回调时，
以 `authorize` 的允许决定为准。端点检查只使用允许决定。空闲超时或 UDP 发生不可恢复的错误时，
会话结束，并释放 HTTP 流。缺失或截断的 Context ID 属于协议错误，未知的非零 Context ID 会被忽略。目标有误时返回 400，策略拒绝时返回 403，认证失败时返回 407，
目标不可用或 DNS 解析失败时返回 502，达到会话上限时返回 503。默认拒绝授权。
`udp_dns_transport(chain)` 可为显式配置服务器地址的 DNS 解析器提供 UDP 上游。
见 [CONNECT-UDP](../../guides/connect-udp.zh.md)。
