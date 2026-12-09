<!-- source-hash: 6a14af7a70a5 -->
# 安全模型

[English](security.md) · [设计说明](README.zh.md)

PACE 负责收发 TLS、QUIC、HTTP/1.1、HTTP/2、HTTP/3、WebSocket、DNS 和代理连接，它解析的字节大多来自应用无法控制的一方。
本页说明 PACE 保护什么、假定面对怎样的攻击者、默认采取哪些措施，以及哪些事情留给应用。报告漏洞请遵循
[SECURITY.md](https://github.com/TabNahida/PACE/blob/main/SECURITY.zh.md)。

## 资产

- **应用数据的机密性与完整性**：经由 TLS、QUIC、DoT、DoH、DoQ、带 GSS-API 保护的 SOCKS5 以及 MASQUE 隧道传输的数据。
- **密钥**：证书私钥、会话票据密钥、ECH 密钥、QUIC 无状态重置与地址令牌密钥、TLS 流量密钥。PACE 在用完自己派生的秘密后会将其擦除
  （`crypto::secret_buffer`）。
- **对端身份**：客户端连接的确实是 URL 中指名的服务器；服务器在要求客户端证书时能得到经过认证的客户端身份。
- **可用性**：基于 PACE 构建的服务器、代理和网关的内存、文件描述符、CPU 时间，以及每个连接、每个进程的处理函数并发数。
- **路由决定**：请求最终到达哪个虚拟主机、上游或代理目标。

## 信任边界

| 输入 | 是否可信 | 处理方式 |
|:--|:--|:--|
| 来自网络对端的字节，包括握手前后的全部内容 | 否 | 以明确的大小、数量和时间限制解析；格式错误的输入是协议错误（`std::system_error`），结束所在的流或连接 |
| 从网络收到的 DNS 应答、Alt-Svc 字段、HTTPS 记录和 ECH 配置 | 否 | 与其他对端字节一样校验；只有服务器认证过的 ECH 重试配置才会被采用 |
| PROXY 协议头 | 仅限 `trusted_sources` | 来自所配置网段之外的对端在 accept 时即被丢弃；可信对端必须发送协议头 |
| 请求中的 `Forwarded` 和 `X-Forwarded-*` 字段 | 仅限反向代理的 `trusted_proxies` | 反向代理会移除它们，或替换为自己看到的客户端信息；只有来自 `trusted_proxies` 中对端的字段才会被追加 |
| 本地配置：选项结构体、证书与密钥文件、`/etc/resolv.conf`、`/etc/hosts`、代理环境变量 | 是，但解析时保持防御 | 非法值在创建对象时抛出 `std::invalid_argument`；文件常被共享或自动生成，因此与对端输入同样谨慎地解析 |
| 应用回调与处理函数（`authorize`、`verify_peer`、`select_identity`、路由） | 是 | PACE 以校验过的输入调用它们；它们作出的决定就是应用的策略 |
| 密码学提供者（OpenSSL 3.5、OpenSSL 4 或 AWS-LC）、操作系统和工具链 | 是 | PACE 依赖它们提供密码学原语、证书路径构建、随机数和套接字语义 |

## 攻击者

| 攻击者 | 能力 | PACE 依靠什么 |
|:--|:--|:--|
| 恶意客户端 | 向服务器发送任意字节，打开大量连接和流，拖延、重置、用控制帧洪泛 | 解析限制、每连接资源上限、超时与滥用计数器（见下文） |
| 恶意服务器或上游 | 以任意字节、超大或无尽的响应体、信息性响应、重定向回应客户端、代理或网关 | 客户端一侧同样的解析限制、应答大小限制，以及对 TLS 对端的证书校验 |
| 路径上的攻击者 | 在两端之间读取、丢弃、修改和注入数据包 | 只使用 AEAD 套件的 TLS 1.3 与 TLS 1.2、默认开启的证书与主机名校验、TLS 1.3 降级哨兵、QUIC 数据包保护 |
| 路径外的攻击者 | 伪造源地址、猜测 DNS 事务 ID、用伪造地址发送 QUIC Initial | QUIC 反放大与地址令牌、随机 DNS ID 与源端口、可选的 0x20 大小写随机化、加密 DNS |
| 恶意代理节点或本地网络解析器 | 看到或篡改它转发或应答的流量 | 穿过代理的端到端 TLS；严格模式下 DoT、DoH、DoQ 会认证解析器 |

## PACE 防御什么

### 解析

每个读取对端字节的解析器都在分配内存之前限定可接受的输入，对协议不允许的内容直接拒绝而不去猜测。例如：

- HTTP/1 对含糊的报文定界（Content-Length 与 Transfer-Encoding 同时出现、重复或冲突的 Content-Length、单个 `chunked` 以外的
  传输编码）回应 400 并关闭连接，因此 PACE 与中间设备不会以不同方式切分同一个请求。缺失、重复或格式错误的 Host 回应 400。
  过时的行折叠以及字段值中的控制字符（包括单独的 CR）都会被拒绝。
- HTTP/2 和 HTTP/3 校验伪首部、字段名和字段值，并以与 HTTP/1 Host 相同的语法校验 `:authority`；HPACK 与 QPACK 限制动态表、
  解码后大小和被阻塞的流。
- WebSocket 要求客户端帧加掩码、禁止服务器帧加掩码，校验文本的 UTF-8 和关闭码，并拒绝未协商的保留位与扩展。
- TLS 拒绝压缩、重新协商、意外的握手后消息以及不带 Extended Master Secret 的 TLS 1.2。在对端的 hello 到达之前，
  其他握手消息一出现类型即被拒绝，ClientHello 或 ServerHello 上限为 128 KiB。服务端只为它所请求的客户端 Certificate
  （握手中或握手后）缓冲超过该上限的消息，最多 2 MiB；客户端发来的其他消息上限均为 128 KiB。客户端为服务端的其他
  握手消息各接受最多 2 MiB。QUIC 中的 TLS 在 Handshake 级别适用同样的上限。
- QUIC 丢弃小于 1200 字节的数据报中的客户端 Initial，执行 RFC 9000 的连接 ID 与帧规则，限制 CRYPTO 与乱序 STREAM 数据的
  重组，并检查 Retry 完整性标签。
- DNS 拒绝超过 65535 字节的消息、压缩指针环以及格式错误的 SVCB 和 HTTPS 参数。

这些解析器都有对应的模糊测试目标（见[下文](#pace-如何测试)）。

### 资源上限及其默认值

默认值都是有限的；限制取零表示"不允许"，而不是不限。下表是 1.0 头文件中的默认值；如何调整见
[协议调优指南](../guides/protocol-tuning.zh.md)。

| 范围 | 默认上限 |
|:--|:--|
| HTTP/1 服务器 | 头部 16 KiB、100 个字段；请求体 1 MiB（更大的 Content-Length 在读取前即被拒绝）；trailer 8 KiB、32 个字段；chunk 大小行 1 KiB；65536 个 chunk；每连接 1000 个请求；`header_timeout` 60 秒（同时是 keep-alive 的空闲上限）；`request_timeout` 5 分钟；`send_timeout` 为 60 秒没有写出进展，不会截断长时间的流式响应 |
| HTTP/2 | 解码后头部 16 KiB、100 个字段；压缩字段块 64 KiB，最多 16 个 HEADERS 与 CONTINUATION 帧；HPACK 表 4096 字节；请求体 1 MiB，每连接缓冲 8 MiB；100 个并发流和处理函数；每 1 秒窗口内最多 100 次重置、32 个 SETTINGS、32 个 PING、100 个空帧；SETTINGS 须在 10 秒内确认；排队输出 256 KiB；空闲 60 秒；请求 5 分钟 |
| HTTP/3 | 头部 16 KiB、100 个字段；请求体 1 MiB，每连接缓冲 32 MiB；32 个并发流和处理函数；QPACK 表 4096 字节、16 个被阻塞流、256 KiB 被阻塞字节；每秒 100 次重置；控制流 64 KiB；空闲 60 秒；请求 5 分钟 |
| HTTP 客户端 | 最多 8 个信息性响应；头部与请求体限制与服务器相同；连接池中的连接空闲 30 秒后关闭 |
| WebSocket | 升级请求头 16 KiB；帧 64 KiB；消息 1 MiB；每条消息 1024 个分片；每次 `receive()` 1024 个控制帧 |
| QUIC | 握手 10 秒；空闲 30 秒（取双方较短者）；双向流与单向流各 64 个；流窗口 256 KiB、连接窗口 4 MiB（自动调整至最多四倍）；4 个活跃连接 ID；每个监听器最多 256 个进行中的握手和 256 个等待 `accept()` 的已完成连接，来自未验证地址的握手达到 64 个后发送 Retry；CRYPTO 数据在 Initial 与 1-RTT 级别 128 KiB、Handshake 级别 2 MiB（服务端未请求客户端证书时为 128 KiB）；每连接 8192 个乱序 STREAM 分片；每条路径 32 个未确认的连接 ID 退役；128 个待发送数据报 |
| TLS | ClientHello、ServerHello 以及客户端的其他握手消息 128 KiB（服务端请求的客户端 Certificate 除外）；其他握手消息与 transcript 2 MiB；记录明文 16 KiB；连续最多 32 个空记录、兼容性 ChangeCipherSpec 记录或 KeyUpdate；Brotli 压缩证书的解码内存不超过声明大小向上取整到 2 的幂后的两倍再加 3 MiB；单次使用记录最多保存 65536 张早期数据票据，每张最多保存 20 秒 |
| SOCKS5 服务器 | 256 个连接；握手 30 秒；问候 257 字节、认证 65539 字节、请求 262 字节；转发空闲 5 分钟；BIND 60 秒；UDP 空闲 120 秒 |
| CONNECT-UDP（MASQUE）服务器 | 256 个会话（超出回应 503）；建立 30 秒；空闲 120 秒 |
| CONNECT-IP 服务器 | 256 条隧道（超出回应 503）；DNS 建立 30 秒；空闲 120 秒；等待接收的包 16 个；每个胶囊 256 个条目；每秒 10 个 ICMP 错误 |
| WebTransport | 每个处理器 256 个会话（超出回应 429）；每条 HTTP/3 连接一个会话；对端打开、等待 `accept_stream()` 的流 64 条，以及每条连接上属于尚未见到的会话的流 16 条（超出以 `WT_BUFFERED_STREAM_REJECTED` 重置）；等待接收的数据报 16 个；关闭消息 1024 字节 |
| DNS 解析器 | 整次查询 5 秒；除非平台另有设置否则尝试 2 次；EDNS 缓冲 1232 字节；TTL 上限 1 小时；缓存 512 条 |
| PROXY 协议 | 未配置时关闭；协议头须在 1 秒内、4096 字节以内 |
| 网关 | 静态文件最大 8 MiB；反向代理每个上游、每个工作线程 64 个连接和 32 条隧道，响应最大 8 MiB，交换与空闲超时 30 秒，流空闲 60 秒，隧道空闲 5 分钟 |
| 阻塞调用 | 除非 `blocking_options` 另有设置，预算为 30 秒 |

取决于应用的限制（永远流式输出的处理函数、应用保持打开的隧道、QUIC 监听器接受的连接总数）由应用自行约束，可使用 `admit`、
操作截止时间与取消。

### 传输安全默认值

- **默认校验。** 未设置 `tls::config::trust`、证书固定或 `verify_peer` 回调的客户端会依据平台根证书校验服务器，并检查其名称或
  IP 地址。`insecure_skip_verify` 必须显式设置；即使使用证书或 SPKI 固定或 `verify_peer` 回调，客户端仍会检查名称和叶证书的
  有效期，此时空的对端名称需要设置 `allow_empty_peer_name`。
- **证书策略。** RSA 与 DSA 密钥至少 2048 位，EC 密钥至少 224 位，签名至少具有 112 位安全强度，因此 SHA-1 签名不予接受；信任锚
  不受此限。不匹配部分通配符。请求客户端证书的服务端必须配置验证方式，默认从不使用系统信任根；TLS 1.3 握手后客户端认证
  （`post_handshake_auth`，需双方都开启）同样如此。它只用于 TCP，不用于 HTTP/2 连接（RFC 8740）和 QUIC（RFC 9001）；
  每次请求使用新的上下文，录下的应答无法重放；客户端不会应答它未同意的请求，并像限制 KeyUpdate 一样限制两条应用
  记录之间的请求数。
- **版本与算法。** `protocol_version::automatic` 协商 TLS 1.3 或 1.2；QUIC 只使用 TLS 1.3。TLS 1.3 提供 AES-128-GCM、
  AES-256-GCM 和 ChaCha20-Poly1305，以及 X25519MLKEM768、X25519、P-256、P-384 密钥交换组。TLS 1.2 仅限 ECDHE 加 AEAD
  套件，并要求 Extended Master Secret；不支持重新协商和压缩。支持 TLS 1.3 的服务器会发送 RFC 8446 降级哨兵。
- **吊销。** PACE 不会主动获取 CRL 或 OCSP 响应。设置 `request_ocsp` 时，装订的响应必须有效且状态为 good；没有装订响应则照常接受
  （软失败）。
- **ECH。** 没有 ECH 配置的客户端会发送 GREASE ECH 扩展。服务器以经过认证的重试配置拒绝 ECH 时，`tls::connect` 会用这些配置
  重试一次，且不使用会话恢复或早期数据。
- **加密 DNS。** DoT、DoH 和 DoQ 默认采用严格隐私模式，会认证解析器。

### 重放与 0-RTT

早期数据默认关闭：双方都必须设置 `tls::config::max_early_data`。之后服务器对同一票据环中的每张票据至多接受一次早期数据（环满时拒绝
早期数据）；`accept_early_data` 可以在多个工作线程之间增加共享检查。HTTP/1 与 HTTP/3 服务器对早期到达的请求或带
`Early-Data: 1` 的请求，除非方法是 GET、HEAD 或 OPTIONS，一律回应 425 Too Early，并用 `request::early_data` 标记交给处理函数的
请求。HTTP/2 服务器从不接受早期数据。除非设置 `allow_early_data`，DoQ 不发送早期数据。处理函数仍须把早期到达的 GET 请求视为
可被重放。

### 放大与地址验证

在验证客户端地址之前，QUIC 服务器发送的字节数至多是收到字节数的三倍；迁移后的新路径同样适用这一额度。`require_retry` 让监听器在
保留状态之前先要求一次 Retry 往返。地址令牌经过加密封装，绑定客户端地址（Retry 令牌还绑定连接 ID），有效期 30 秒。

### 代理与网关

- **不会意外成为开放中继。** 既无认证又无 `authorize` 回调的 SOCKS5 服务器，除非监听回环地址或设置了 `allow_open_relay`，否则
  拒绝启动。默认只启用 CONNECT；BIND 和 UDP ASSOCIATE 需要显式开启。PACE 本身不过滤私有或回环目标地址，请在 `authorize` 中决定
  （见[服务端策略](../reference/proxy/README.zh.md#服务端策略)）。
- **CONNECT-UDP** 在未设置 `authenticate` 回调时拒绝所有请求。
- **CONNECT-IP** 在 `authenticate` 和 `authorize` 都未设置时拒绝所有请求。隧道在两个方向上用双方分配的地址、通告的路由，以及代理端
  请求的 `{target}` 和 `{ipproto}` 范围检查每个数据包，因此客户端无法伪造源地址，也无法到达代理没有路由的目的地（BCP 38，RFC 9484
  第 7.2 和 11 节）。代理端只认代理自己的分配和路由；客户端的 `ADDRESS_ASSIGN` 和 `ROUTE_ADVERTISEMENT` 只有在应用批准时
  （`approve_client_addresses`、`approve_client_routes`）才会放宽检查。被拒绝的包会被丢弃，并以限速的 ICMP 回复。代理不创建接口，也不自行转发任何东西：数据包去向由应用的 `handle`
  决定。
- **WebTransport** 服务端先检查 `Origin`（默认必须是 `https://` 加请求自身的 authority，使其他站点的浏览器页面无法打开会话），再调用
  可选的 `authorize` 回调。WebTransport 路由接受通过这些检查的任何客户端；在把它开放给浏览器应用之外的客户端之前，请加上
  `authorize`（或在会话处理器中检查令牌）。没有 WebTransport 流量控制时一条连接只承载一个会话，因此一个客户端无法在一条连接上打开
  许多会话。
- **httpoxy。** 设置了 `REQUEST_METHOD` 时，`proxy::chain::from_environment` 忽略大写的 `HTTP_PROXY`，因此 CGI 请求无法通过其
  `Proxy` 首部指定代理（CVE-2016-5385）。Windows 的环境变量名不区分大小写，因此在 Windows 上也忽略 `http_proxy`。
- **虚拟主机。** Host 或 `:authority` 与 TLS 服务器名称不一致的请求回应 421；在 TLS 上未匹配任何站点的请求同样回应 421。
- **静态文件**从不跟随符号链接或重解析点，对点号路径段、编码的分隔符、非 UTF-8 的名称和点文件回应 400，不会提供目录之外的任何内容。
  在 Windows 上，点文件规则同样覆盖 8.3 短文件名。未启用本地缓存时，每个请求都会从磁盘读取整个文件并复制到响应中，
  上限为 `max_file_bytes`（8 MiB）；缓存命中时仍要复制一次。请把这一上限与连接数上限一起考虑。
- **反向代理**从请求中删除逐跳字段、`Forwarded` 和 `X-Forwarded-*`，默认依据系统根证书校验上游 TLS。设置
  `forwarded` 后，它添加自己的 `Forwarded` 或 `X-Forwarded-*` 字段，内容取自连接（套接字对端，或可信 PROXY 头部给出的
  客户端）、下游方案和 `Host`；入站的同类字段只有来自 `trusted_proxies` 中的对端时才会保留，并且只会追加本跳后转发，
  绝不原样传递。因此代理之后的应用可以把 `X-Forwarded-For` 的最后一个地址、或 `Forwarded` 的最后一个 `for=`，当作本代理
  看到的地址。带 `_` 的写法（`X_Forwarded_For`）同样会被移除。其他客户端地址字段（`X-Real-IP`、`True-Client-IP` 等）
  会被原样转发，不能信任。在 PROXY LOCAL 或 UNKNOWN 连接上，客户端地址就是负载均衡器自己的地址，因此把负载均衡器列入
  `trusted_proxies` 会让这类连接上客户端发来的字段被信任。它转发路径时不做规范化，
  并以 400 拒绝含有 `.` 或 `..` 路径段（包括写成 `%2e`）、编码的斜杠、反斜杠或 NUL、未编码的反斜杠、`%u` 转义或非 UTF-8 转义的路径，因此在会做规范化的上游上，
  请求无法离开它的挂载前缀。

### 常量时间比较

MAC、令牌和其他秘密值使用 `crypto::constant_time_equal`（提供者的 `CRYPTO_memcmp`）比较。应用回调中的比较，例如 SOCKS5 密码
检查，由应用负责。

## 不在范围内

- 除上述常量时间比较之外的**旁路攻击**：缓存与功耗分析、Spectre 类攻击，以及 PACE 从 OpenSSL 或 AWS-LC 继承的密码学原语的
  时序特性。
- **流量型拒绝服务**：以合法流量耗尽带宽、CPU 或连接表。PACE 限定每个连接和每个流的开销，但不对网络限速。
- **被关闭的防护**：`insecure_skip_verify`、`allow_open_relay`、接受一切的 `verify_peer` 回调、调成无上限的限制，或为非幂等
  处理函数开启早期数据。
- **应用逻辑**：回调与处理函数中的授权决定、处理函数如何使用请求数据，以及所提供的内容。
- **已被攻陷的主机**：能读取进程内存、密钥文件或信任库的攻击者。
- 装订 OCSP 之外的**吊销时效**，以及证书透明度的强制检查。
- **依赖中的漏洞**（密码学提供者、压缩库、操作系统）应向上游报告；PACE 在构建中固定它们的版本。

## 安全配置

- 保持证书校验开启。要信任私有 CA，请用 `trust_store::with_roots_from_pem_file` 添加或使用证书固定，而不是关闭校验。
- 为每个 SOCKS5、CONNECT-UDP 或 CONNECT-IP 服务器配置认证或 `authorize` 回调，并在其中决定私有、回环和链路本地目标地址。
- 只在负载均衡器之后开启 PROXY 协议，并把 `trusted_sources` 限定为它。
- 反向代理的 `trusted_proxies` 只填写你自己运行的代理的地址；在它之后，转发字段只可信到你自己的代理所添加的最后一个
  地址为止。
- 只为幂等路由开启 0-RTT，在工作线程之间共享 `accept_early_data` 检查，并保留 425 规则。
- 对可能收到伪造流量的 QUIC 监听器使用 `require_retry`，并在应用中限制接受的连接数。
- 定期轮换 `tls::ticket_keys`（`rotate()`）并保持较短的有效期；为同一名称服务的工作线程共享一个票据环。
- 保留 `request_timeout`、`header_timeout`、`send_timeout` 以及 HTTP/2 和 HTTP/3 的滥用限制；为 `http::app` 的监听器设置与主机内存和描述符数量相称的 `max_connections`。
- 本地网络不可信时，优先使用严格模式的加密 DNS。
- 发布版本使用固定版本的密码学提供者构建，并及时更新。

## PACE 如何测试

- **模糊测试。** 读取对端字节或配置文本的解析器由 `tests/fuzz/` 中的 libFuzzer 目标覆盖：
  HTTP/1 服务器与客户端、HTTP 字段与 URL 解析器、Alt-Svc、capsule、HPACK 与 HTTP/2 帧、HTTP/2 服务器与客户端、QPACK 与
  HTTP/3 帧、基于 QUIC 的 HTTP/3 服务器、双方的 WebSocket 握手与帧、静态文件服务、PROXY 协议、SOCKS5 消息与 GSS-API 令牌、代理
  URL 与模板、DNS 消息、加密 DNS 分帧、`resolv.conf` 与 hosts 文件、TLS 记录、ClientHello、握手的两种角色、证书与
  CertificateRequest、压缩证书、OCSP 装订、ECH 配置、密钥交换份额与密钥文件，以及 QUIC 数据包、帧和传输参数。每个目标在每次推送和
  拉取请求时运行 60 秒，每晚在 ASan 与 UBSan 下运行 30 分钟；种子语料在 Linux、macOS 和 Windows 上回放。见
  [CI](../contributing/ci.zh.md#代码风格静态分析与模糊测试)。尚无专门目标覆盖的有：反向代理的头部处理、DoH URI
  模板与新鲜度规则、基于流的 SOCKS5 服务器状态机、HTTP/3 客户端角色、ECH ClientHello 重建、QUIC 传输层帧分发、
  `ticket_keys::open`、HTTP/1 `request_upgrade`、基于 HTTP/2 与 HTTP/3 的 WebSocket，以及 `parse_socket_address`。
- **Sanitizer。** CI 在 AddressSanitizer、UndefinedBehaviorSanitizer 和 LeakSanitizer 下运行测试套件。
- **互通。** CI 中以 curl、`openssl s_client`、严格模式的 h2spec、h2load 和 nghttpx 对 PACE 进行测试；QUIC interop runner 针对
  其他独立实现的用例按需运行。
- **TLS 一致性。** CI 用 BoringSSL 的 BoGo runner 测试 PACE TLS 的两种角色：正向握手，以及负面用例族（降级与版本协商、
  意外与畸形消息、尾随数据、客户端认证、无效签名与密钥份额、拒绝重协商、ECH 解码与外层扩展、PSK binder、会话恢复与
  0-RTT）。runner 会检查 PACE 发出的告警。需要 PACE 有意不实现的功能（TLS 1.0 与 1.1、RSA 密钥交换、会话 ID 恢复、
  重协商）的用例，以及 RFC 8446 允许 PACE 与 BoringSSL 作出不同应答的用例，连同原因列在
  `tests/interop/bogo_config.json` 中。tlsfuzzer 对 PACE 服务端运行 TLS 1.3 一致性、记录模糊和无效消息脚本，以及
  TLS 1.3 握手后认证。见 [CI](../contributing/ci.zh.md#tls-一致性)。
- **静态分析。** clang-tidy 检查每个源文件；任何警告都会使构建失败。
- **安全审查。** 1.0 之前，TLS 状态机和 QUIC 传输层接受了独立审查，总结见下文。针对上述攻击类别（请求走私、HTTP/2 rapid
  reset 与 CONTINUATION 洪泛、QUIC 放大、TLS 降级、开放中继）的防御都有回归测试；修复模糊测试发现的问题时，会把对应输入加入
  种子语料。

## 独立审查（1.0）

1.0.0 之前，TLS 状态机和 QUIC 传输层各自接受了一次独立的只读源码审查。除两项外，所有发现都已在 1.0 中修复并附带回归测试：
OCSP 软失败现在作为策略写入文档，另有一项 QUIC 发现经确认并非缺陷。[变更日志](https://github.com/TabNahida/PACE/blob/main/CHANGELOG.md)
列出了每一处改动。

| 审查 | 范围 | 发现 | 结果 |
|:--|:--|:--|:--|
| TLS 状态机 | 记录层、握手分帧、TLS 1.3 与 1.2 的客户端和服务端状态机、ECH、PSK 与 0-RTT、证书校验策略与压缩、QUIC-TLS 边界 | 14 项：5 项低危、9 项提示；没有可利用的认证、密钥调度或内存安全缺陷 | 修复 13 项；OCSP 软失败作为策略写入文档 |
| QUIC 传输层 | 数据包与帧解析、连接建立与接受队列、连接 ID、地址验证、迁移与多路径、流与 CRYPTO 重组、密钥更新、qlog | 11 项：3 项高危、2 项中危、3 项低危、3 项提示 | 修复 10 项；一项低危发现并非缺陷，并有测试固定了它所怀疑的上限 |

高危与中危的 QUIC 发现都是未认证或已连接的对端可以触发的拒绝服务问题：

- **高危：** 来自未验证地址的 Initial 可以填满接受队列，把新客户端拒之门外。现在握手在监听器中进行，只有完成握手的连接
  才会入队，繁忙的监听器会发送 Retry 或以 CONNECTION_REFUSED 拒绝。
- **高危：** 一连串 RETIRE_CONNECTION_ID 帧会让端点无上限地签发新的连接 ID。现在退役一个从未发送过的 ID 属于
  PROTOCOL_VIOLATION。
- **高危：** 每个过期的 NEW_CONNECTION_ID 帧都会再排入一个 RETIRE_CONNECTION_ID。现在每次退役只发送一次，一条路径上
  未确认的退役超过 32 个时关闭连接。
- **中危：** 在已验证的路径上，每个 PATH_CHALLENGE 都会引出一个不受拥塞控制约束的填充响应。现在只应答数据包中的最后一个
  挑战，并受拥塞控制约束。
- **中危：** 乱序 STREAM 分片只按流限制数量，流量控制只按其最高偏移量计费，因此单字节帧可以用大约 7 MB 的流量占用大约
  84 MB 堆内存。现在该上限按连接计算。

低危与提示级发现包括：资源上限（ClientHello 大小、地址验证前的 CRYPTO 重组、Brotli 解压内存、连续的空记录与 KeyUpdate、
0-RTT 重放记录、伪造数据包导致的 qlog 增长），每次握手或每条记录重复的工作（ECH 解密、证书压缩、被拒绝的 0-RTT），
对 RFC 8446、RFC 9000 和 RFC 9001 的符合性（告警、PSK 模式、错误码、过小的 Initial、AEAD 上限），TLS 1.2 客户端接受了
自己未提供的 ServerKeyExchange 签名方案，HelloRetryRequest 之后的 ECH 重试失败，以及校验策略：pin 与 `verify_peer`
模式会跳过叶证书有效期，OCSP 为软失败。
