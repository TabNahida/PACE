<!-- source-hash: ac951ec38b05 -->
# SOCKS5 与出站代理链

[English](README.md) · [参考手册](../README.zh.md) · [客户端与服务端教程](../../tutorial/15-socks5.zh.md)

设置包选项 `proxy = true` 后包含 `<pace/proxy.hpp>`，DNS 会随之启用。使用 HTTPS 代理时加上 `tls = true`，
使用 Kerberos 时加上 `socks5_gssapi = true`。命名模块为 `pace.proxy`。

## 出站连接

`proxy::address{host, port}` 接受 IPv4、无方括号的 IPv6 和 ASCII 主机名。按连接顺序将代理 URL 传给
`proxy::chain`。`socks5://` 在本地解析下一跳，`socks5h://` 将主机名交给代理解析。PACE 用 Happy Eyeballs
连接首个代理。两种 SOCKS URL 的默认端口都是 1080。`http://` 和 `https://` 通过 HTTP/1.1 CONNECT 建立隧道，
默认端口分别是 80 和 443。URL 中可用百分号编码提供用户名和密码，供 SOCKS 或 HTTP Basic 代理认证使用。
每一跳 HTTPS 都验证该代理的主机名。`chain.trust` 指定借用的代理 TLS 信任配置，源站 TLS 有自己的配置。

`co_await chain.connect(target)` 返回只能移动、满足 `pace::byte_stream` 的 `proxy::stream`。
`tcp::connect(host, port, {.proxy = chain})` 返回相同类型。TLS 重载接受目标、预期证书名称和 `{.proxy = chain}`。
嵌套的 `client` 字段可设置上下文、截止时间、取消、TLS 信任和首跳套接字选项。HTTP/1 客户端选项和 HTTP/2、
HTTP/3 的 URL limits 均接受 `.proxy = &chain`。WebSocket 可调用 `websocket::connect(peer, authority, {.proxy = chain})`。
HTTP/3 通过 SOCKS UDP 关联通信，沿途各跳都必须支持 UDP ASSOCIATE。

空链表示直连。只有显式调用 `chain::from_environment(destination, secure)` 才读取环境变量。HTTPS 目标先查
HTTPS_PROXY，再查 ALL_PROXY，其余目标查 ALL_PROXY。NO_PROXY 可包含域名后缀、IP 字面量及可选端口、CIDR 网段
或通配符 `*`，各项用逗号分隔。小写环境变量优先。链、信任配置和反应器必须在使用期间保持有效。

## 命令与认证

`proxy::open(proxy_address, command, target, authentication, limits)` 完成方法协商，返回的 `connection` 包含流和
第一次应答的绑定地址。CONNECT 成功后即可传输数据。BIND 先返回监听地址，再等待
`receive_reply(connection.transport)` 获取已接入的对端。UDP ASSOCIATE 使用声明的客户端 UDP 端点或通配地址。
将控制连接传给 `udp_association::attach`，也可以直接等待 `chain.associate()`。用 `send_to(bytes, target, mtu)`
与 `receive_from()` 收发完整数据报。关联拥有控制连接和本地套接字，任一控制连接关闭时，关联随之结束。
原生 QUIC 的注入式收发策略可以通过 `send_to` 发送，并把收到的数据报交给 `inject`。`local_endpoint()` 返回绑定的端口。

`authentication{method1, method2}` 按构造顺序确定服务端优先级。两端默认使用 `no_auth`。自定义方法声明单字节
静态 `id`，其 const 成员 `authenticate(stream&, side, std::size_t maximum)` 返回 `task<std::string>`，其中包含
认证身份。客户端的 `password_method` 发送 RFC 1929 凭据，服务端等待 `verify(const credentials&)` 的结果。
用户名与密码在 SOCKS 传输层上以明文传输。
可调用 `chain.append(url, authentication{method1, method2})` 为单个 SOCKS 节点指定认证策略。

`gss_method` 接受形如 `socks@proxy.example` 的服务名，使用默认的发起方凭据和服务端的接收方凭据。
Linux、BSD 使用系统 GSS 库，macOS 使用 GSS.framework，Windows 使用 Kerberos SSPI。
可选择仅认证（明文数据扩展）、完整性、机密性或选择性保护。客户端要求对端采用指定级别。
选择性模式通过 `encrypt` 决定每条出站记录是否加密，默认加密。保护范围包括命令、应答、中继字节流和 UDP 包。

## 服务端策略

`serve(listener, options, authentication)` 在监听器的反应器上接受连接，并等待子任务结束。
`authorize` 接收 TCP 来源、认证用户、命令和目标。返回 `access_decision` 可拒绝请求、改写目标或选择出站接口。
`in_subnet` 根据 CIDR 匹配数字地址。UDP 在建立关联时以及每个完整数据报发出前进行授权。若来源为通配地址，
使用 TCP 对端 IP，从第一个有效数据报学习 UDP 端口。BIND 在发送第二次成功应答前检查请求的地址和非零端口。

`bytes_per_second` 对同一用户的所有连接、两个方向共用一个速率预算。`before_write` 可挂起以执行自定义限速。
`report` 接收请求、传输完成后的字节计数和错误。`handoff` 接管非 SOCKS 的 TCP 连接及已读首字节。
可将套接字与前缀交给四参数的 HTTP/1 `serve_connection` 重载。

| 默认限制 | 值 |
|:--|:--|
| 问候 / 认证 / 请求帧 | 257 / 65,539 / 262 字节 |
| 协商 / 认证 / 请求超时 | 5 / 10 / 10 秒 |
| 服务端握手总时限 / BIND 等待 / UDP 空闲 | 30 / 60 / 120 秒 |
| 服务端并发连接 | 256 |
| 重组载荷 / 时限 / 分片数 | 65,535 字节 / 5 秒 / 127 |
| 每个关联、每种地址族的 UDP 目标上限 | 1,024 |

## 线格式与错误

协议函数通过字符串收发线上字节。`frame_size` 返回下一步所需的前缀长度，不消耗输入。
`decode_udp` 借用输入中的载荷，`reassembler::push` 在序列完整时返回拥有载荷的数据报。
遇到序号不连续、目标变更、超时或超出容量时丢弃整个队列。重组超时可调大，下限为五秒。

`make_error_code(reply)` 按线上的顺序将九种应答映射为成功、I/O 错误、权限不足、网络不可达、主机不可达、
连接被拒、超时、不支持的操作及不支持的地址族。`to_reply` 将等价的系统错误映射回应答码，其他错误返回一般失败。
协程操作在失败时抛出异常，可配合 `pace::as_result`。流和借用的缓冲区在操作期间必须有效且不得移动。
TCP 可同时进行一次读和一次写，经过 TLS 隧道时需要串行操作。
