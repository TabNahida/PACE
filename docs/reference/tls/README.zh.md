<!-- source-hash: cacbd12696ac -->
# TLS（`pace/tls.hpp`）

[English](README.md) · [参考](../README.zh.md)

启用 `tls = true` 后，可在 TCP 或任意有序[字节流](../net/README.zh.md#byte_stream)上使用 PACE TLS 1.2 和 1.3。
QUIC 和 HTTP/3 也会启用这个模块。`crypto` 配置选择 OpenSSL 3.5+（默认）或 AWS-LC，负责密码学原语和 X.509。
记录层与握手由 PACE 实现，只链接所选提供方的密码学库。可选的命名模块是 `pace.tls` 和 `pace.crypto`。

## 配置

TCP 和 QUIC 的客户端与服务端都使用 `tls::config`。流在构造时复制配置。身份凭据、信任根、票据密钥和
路由目标配置采用共享所有权。请在把配置交给其他线程之前完成设置。不同 reactor 上的回调可以并发执行。

```cpp
pace::tls::config server;
pace::tls::use_certificate_chain(server, "server-chain.pem", "server-key.pem");
server.alpn = {"http/1.1"};

pace::tls::config client;
pace::tls::load_verify_file(client, "private-ca.pem");
client.alpn = {"http/1.1"};
auto connection = co_await pace::tls::connect(endpoint, "api.example.com", {.tls = &client});
```

- **信任根。** 客户端验证证书链和预期的 DNS 名称或 IP 地址。`trust` 为空时使用首次访问时加载的共享系统信任根。
  在 Windows 上，两种密码学提供方均从 Windows ROOT 证书存储区加载这些信任根。
  若只信任应用提供的根证书，将 `trust` 初始化为 `std::make_shared<pace::crypto::trust_store>(false)`。
  `load_verify_file(config, path)` 和 `load_verify_pem(config, pem)` 扩充当前信任库，`trust` 为空时保留系统信任根。
  调用返回后即可释放 PEM 输入。空输入或混有其他内容的 PEM 会抛出 `std::invalid_argument`。
- **验证。** 可设置 `certificate_pin`、`spki_pin` 或 `verify_peer` 之一，替代 CA 验证。
  pin 的值是叶证书 DER 或其 DER SubjectPublicKeyInfo 的 SHA-256 摘要。
  `verify_peer` 接收对端提供的 DER 证书链，叶证书在前。回调返回 false 或抛出异常时拒绝握手。
  提供了 DNS 名称或 IP 地址时，pin 与回调模式也会核对名称。只依赖 pin 或回调时，可传入空的对端名称。
  `insecure_skip_verify = true` 关闭证书和名称验证。
  两种密码学提供方均要求证书签名至少达到 112 位安全强度，RSA、DSA 和 DH 密钥至少为 2048 位，
  EC 密钥至少为 224 位。签名强度要求豁免信任锚的自签名，适用于服务端、客户端和 OCSP 响应签名者的证书链。
- **OCSP。** 设置 `request_ocsp` 后，客户端请求服务端附带 OCSP 响应，并在收到时验证。
  使用 pin 或回调验证时，服务端如附带响应，须在证书链中提供叶证书的签发者。
  响应显示证书已吊销、响应已过期或响应认证失败时，握手失败。OCSP 要求启用对端验证。
- **身份凭据。** `use_certificate_chain(config, chain, key)` 加载叶证书在前的 PEM 证书链及匹配的未加密私钥。
  文件不可读、PEM 块无效或密钥不匹配时抛出 `std::system_error`，错误码为 `std::errc::protocol_error`，
  并保留原有凭据。也可直接设置 `identity`，其中可以包含外部密钥签名回调。
  `select_identity` 接收已认证的 ECH 内层 ClientHello 或普通的 ClientHello。
- **ALPN。** `alpn` 按优先级列出协议。服务端按自己的顺序选择客户端也提供的第一个协议。
  空列表关闭 ALPN。双方都提供列表但没有交集时握手失败。每个标识符可占 1–255 字节，编码后的列表最多 65535 字节。
- **协议。** 默认协商 TLS 1.2 或 1.3，TLS 1.3 优先使用混合组 X25519MLKEM768。设置 `hybrid = false` 可使用经典组。
  `version` 可限制 TCP 的 TLS 版本，QUIC 使用 TLS 1.3。`record_size_limit` 限制入站记录保护后的明文长度。
  设置 `certificate_compression = "zlib"` 或 `"brotli"` 可启用 TLS 1.3 证书压缩。
- **诊断。** `key_log` 接收不带换行符的 NSS 格式密钥日志。日志包含连接密钥，回调抛出的异常会被忽略。

### 客户端证书

客户端设置 `identity` 使用固定证书，或通过 `select_client_identity` 逐次选择。回调接收服务端的 DER CA
可分辨名称、签名方案编号、单独的证书签名方案列表，以及 TLS 1.2 证书类型。视图仅在回调期间有效。
没有选中兼容凭据时，客户端发送空的 Certificate。

服务端设置 `request_client_certificate = true` 时会请求客户端证书，并接受空的 Certificate。
设置 `require_client_certificate = true` 则要求客户端提供证书。用 `trust`、pin 或 `verify_peer`
认证证书链，PACE 同时核验客户端对私钥的持有证明。两种模式都禁用会话恢复票据，并在初始握手中完成客户端认证。
握手后，`stream`、`session` 和 `handshake13` 的 `peer_verified()` 报告客户端是否已认证，
`peer_certificates()` 返回其证书链。

### 服务端名称路由（SNI）

```cpp
pace::tls::config domain;
pace::tls::use_certificate_chain(domain, "a-chain.pem", "a-key.pem");
domain.alpn = {"h2", "http/1.1"};
pace::tls::add_server_name(server, "a.example", domain);
server.unknown_sni = pace::tls::sni_policy::reject;
```

`add_server_name(config, name, target)` 保存目标配置的快照。精确的 ASCII DNS 名称优先于通配后缀。
`*.example.com` 这样的通配名要求前面至少还有一个标签；多个后缀匹配时取最长的一个。
匹配时忽略 ASCII 大小写以及末尾的一个点。无效名称、IP 地址、重复名称、自引用和带有自己 SNI 表的目标
都会抛出 `std::invalid_argument`。`missing_sni` 和 `unknown_sni` 分别处理缺失和未知的名称。
两者默认使用 `use_default`，设为 `reject` 则拒绝握手。匹配的虚拟主机提供自己的凭据、ALPN 和认证策略。
TCP 服务端先选择虚拟主机，再协商该主机允许的 TLS 版本。TLS 1.2 使用所选主机的 OCSP 响应。
共享模式 ECH 监听器按解密后的内层名称路由。选择虚拟主机之前已用到的协议参数（包括记录大小限制）
由监听器配置。

### ClientHello 回调

流服务端的 `on_client_hello` 在本 reactor 上处理线上收到的首个 ClientHello，每条连接只调用一次，
且在发送任何 TLS 数据之前执行。`client_hello` 按线上顺序提供原始握手帧、SNI、ALPN、版本、
密码套件和 key share 的借用视图。回调抛出异常时拒绝握手。

| `client_hello_action` | 行为 |
|:--|:--|
| `proceed()` | 按常规 SNI 策略继续 |
| `select(config)` | 保存并使用所选配置的快照，跳过 SNI 表 |
| `reject()` | 发送致命握手告警 |
| `handoff()` | 暂停握手，供 `handshake_with_handoff<Transport>()` 接管，此时尚未发送 TLS 数据 |

接管结果包含原始传输流和此前读取的全部字节，包括构造参数中传入的前缀。
在另一条流上继续 TLS 握手时，将该字符串作为 `pre_read` 传入。
应用自行借用传输并检查 ClientHello 时，可使用 `inspect_client_hello`。

## stream

`tls::stream(io, config)` 持有一个新的 TCP socket，可等待 `connect(endpoint, peer_name)`。
服务端可用已接受或连接的 TCP 流构造 `tls::stream(std::move(socket), config)`，再等待 `handshake()`。
客户端包装已连接的流时，构造函数传入 `tls::role::client`，并通过 `handshake(peer_name)` 指定要验证的名称。
`connect` 和 `handshake` 都可显式传入不同于验证名称的 SNI。`config.server_name` 可设置默认覆盖值，
空字符串表示不发送 SNI。没有覆盖值时，客户端以对端 DNS 名称作为 SNI，目标是数字 IP 时不发送 SNI。

用 `selected_protocol()` 查询 ALPN，`server_name()` 查询 SNI，`peer_certificates()` 查询对端 DER 证书链。
`peer_verified()` 报告是否按照配置的验证策略认证了对端。`resumed()`、`early_data_accepted()` 和
`ech_accepted()` 报告握手结果。`set_no_delay()` 以及端点和 PROXY protocol 信息查询需要 TCP 传输。

握手后，全双工传输允许同时进行一次 `read_some` 和一次 `write_all`。`shutdown_write()` 发送
`close_notify` 并保留读方向。收到对端的 `close_notify` 后，用非空缓冲区读取会返回零。
传输提前到达 EOF、协议错误及证书验证失败都会抛出 `std::system_error`，错误码为
`std::errc::protocol_error`。传输错误与取消保留原有错误码。`shutdown(timeout)` 和
`close_gracefully(timeout)` 交换 `close_notify` 后关闭，超时也会关闭并返回。
`close()` 取消挂起的操作并立即关闭。所有挂起的操作结束前，请保持流存活且不要移动它。
`write_all` 完成时，本次调用的全部密文都已交给传输层，流不保留出站缓冲。

### 自定义传输层

构造时可传入任意自有的 `byte_stream`。`pre_read` 是已从该传输读取的 TLS 记录字节。
要求串行 I/O 的适配器可声明 `supports_concurrent_io() const noexcept` 并返回 false。
自定义传输可提供 `shutdown(std::chrono::milliseconds)`，在 TLS 关闭后执行清理。
使用全双工传输时，`pace::relay` 转发两个方向的数据及 TLS 半关闭。

### 在记录边界离开 TLS

XTLS Vision 等代理协议先交换 TLS 记录，收到切换命令后在同一连接上直接复制原始字节。
`read_record()` 返回下一条应用数据记录的明文，收到经过验证的 `close_notify` 后返回 `std::nullopt`。
它会顺带处理 KeyUpdate、NewSessionTicket 等握手记录，并且不处理该记录之后的密文，即使这些密文与它在同一次
传输读取中到达。`read_some` 可能解密已读到的全部记录，因此从对端可能切换的位置起改用 `read_record()`，
且不要让两者重叠。`read_some` 已解密的明文尚未读完时，`read_record()` 和 `detach()` 抛出 `std::logic_error`。

`detach<Transport>()` 要求握手已完成且没有其他操作。它不写入任何数据：既不发送 `close_notify`，也不回应对端
请求的 KeyUpdate，因为该响应只需在下一条应用记录之前发送，而已切换的对端会把它当作原始字节读取。然后返回 `detached_transport<Transport>`：其中包含原始传输，以及 `unread`，
即按线上顺序排列、已从传输读取但 TLS 尚未处理的全部字节。再次读取传输前，先使用 `unread`。之后流处于
已移出状态。`Transport` 默认为 `tcp::stream`，必须与构造时传入的类型一致。

```cpp
co_await pace::write(secure, switch_command); // write_all 完成时已交给传输层
std::optional<pace::crypto::buffer> record;
while ((record = co_await secure.read_record()) && !is_switch(*record))
{
    handle(*record);
}
auto [socket, unread] = co_await secure.detach();
```

## 函数

```cpp
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
task<stream> accept(tcp::stream transport, const config& configuration);
task<std::string> async_exchange(tcp::endpoint peer, std::string expected_name, std::string request,
                                 std::size_t reply_size, client_options options = {});
std::string exchange(tcp::endpoint peer, std::string expected_name, std::string request,
                     std::size_t reply_size, client_options options = {});
```

`connect` 在当前运行的上下文上验证 `expected_name`，可用 `{.tls = &configuration}` 传入自定义设置。
`accept` 持有所接受的传输流，并在 task 结束前借用配置。两种 exchange 调用用同一预算覆盖 TCP 建连、
TLS 握手、请求、定长应答及关闭。`max_reply_size` 默认为 1 MiB，阻塞调用的总预算默认为 30 秒。

启用代理模块后，用支持代理的 `connect` 重载传入 `{.proxy = chain}`，再用 `chain.trust` 单独配置
HTTPS 代理跳点的信任根。[代理参考](../proxy/README.zh.md)

## 错误与操作限制

所有操作均在传输流所属的上下文执行。通过 TCP 或明文 SOCKS5 隧道等待密文时，可以取消读取并重试，数据不会丢失。
使用其他传输时，如果被取消的读取可能已消费密文，TLS 会关闭流。取消写操作会关闭流，因为 TLS 记录的一部分可能已经发送。同一方向的操作重叠、使用已移出的流或在握手前读写，均会抛出
`std::logic_error`。握手与完整关闭需要独占访问。`shutdown` 和 `close_gracefully` 默认限时
100 毫秒。可以使用截止时间限制握手。

TLS 协议错误（包括 `shutdown_write` 后继续写入）会使操作失败，可能同时关闭流，并抛出
`std::system_error`，错误码为 `std::errc::protocol_error`。非法 SNI 名称、无效的 ALPN 列表、
CA 验证时未指定对端名称等参数错误会抛出 `std::invalid_argument`。在已关闭的传输上操作会抛出
`std::system_error`，错误码为 `std::errc::bad_file_descriptor`。
[截止时间与取消](../runtime/structured-concurrency.zh.md)

TLS 1.2 AES-GCM 每个发送密钥最多保护 ⌊2^24.5⌋ 条记录，包括最后的 `close_notify`。
达到上限前，流会发送该警报，并以 `std::system_error(std::errc::value_too_large)` 拒绝应用写入。
直接使用 `session` 时，由调用方发送 `take_pending_alert()` 返回的警报。TLS 1.3 则在达到 AES-GCM
密钥用量上限前发送 KeyUpdate。
[RFC 9325 §4.4](https://www.rfc-editor.org/rfc/rfc9325.html#section-4.4)

## 会话恢复、早期数据与 ECH

同一会话恢复域的服务端连接共享一个 `ticket_keys` 实例。客户端通过 `on_ticket` 缓存不可变票据，
再通过 `resume` 传入适用的票据。双方都设置 `max_early_data` 才能使用 0-RTT。字节流上的 TLS
服务端只为 `http/1.1` 通告和接受早期数据。串行读写的流传输禁用早期数据。QUIC 使用自己的应用策略。
服务端检查票据作用域、有效期和单次使用，也可通过 `accept_early_data` 原子地查询共享的防重放缓存。

同一对端名称和验证策略下，票据、证书链和 OCSP 响应均有效期间可复用已认证的证书链。
PACE 每条连接都会重新执行 `verify_peer`。缓存证书验证失败时，客户端会放弃 PSK，继续完整握手。

客户端调用 `try_early_handshake(peer_name, bytes)`，返回是否已发送全部字节且对端接受了早期数据。
服务端通过 `take_early_data()` 单独取出已接受的数据。HTTP/1 客户端重载
`async_fetch(io, endpoint, config, peer_name, request, limits)` 可让 GET、HEAD 和 OPTIONS 使用
0-RTT，直连请求收到 425 后会用 1-RTT 重试一次。HTTP/1 与 HTTP/3 服务端设置 `request.early_data`，
其他 HTTP 方法出现在早期数据中时返回 425。反向代理转发 `Early-Data: 1`。QUIC 应用可用
`connection::connect_early` 发送可安全重放的数据。

客户端通过 `ech_configs` 设置二进制 ECHConfigList。共享模式服务端设置 `decryption_keys`。
分离模式下，`serve_ech_frontend(client, keys, route)` 转发解密后的 ClientHelloInner，由
`route(ech_route)` 选择后端。收到 HelloRetryRequest 后继续使用同一个 ECH 解密上下文。
解密失败时，路由使用外层名称及原始 ClientHello。只有信任前端的后端才能启用 `ech_backend`。
拥有配置的 TCP 重载 `connect(io, config, endpoint, peer_name)` 收到经过认证的 ECH 配置更新后，
会用新连接重试一次。应用自行管理传输时可以处理 `ech_retry`。

`tls::session` 提供与 I/O 分离的记录层。`handshake13` 为 QUIC 等传输提供握手帧和流量密钥。
`session::receive_record(ciphertext)` 每次至多处理一条记录，并在 `session_output::consumed` 中报告用掉的输入；
不足一条完整记录的输入会被缓存，也计为已消耗。`application_record` 表示本次调用是否处理完一条应用数据记录。
`session::detach()` 返回 `detached_session`，其中 `outbound` 是会话仍会发送的记录（例如对方请求的 KeyUpdate
响应，切换到原始字节的调用方通常直接丢弃），`unread` 是已缓存的密文。
之后对该会话的任何操作都会抛出 `std::logic_error`。
协议及对端检查见[互通清单](../../../tests/interop/peers.json)。
[第 10 章](../../tutorial/10-tls-and-dns.zh.md)提供了使用测试证书的完整回环示例。
