<!-- source-hash: ad5e4f4cf352 -->
# TLS（`pace/tls.hpp`）

[English](README.md) · [参考](../README.zh.md)

启用 `tls = true` 后，可在 TCP 或任意有序[字节流](../net/README.zh.md#byte_stream)上使用 PACE TLS 1.2 和 1.3。
QUIC 和 HTTP/3 也会启用这个模块。`crypto` 配置选择 OpenSSL 3.5+（默认）或 AWS-LC，负责密码学原语和 X.509。
记录层与握手由 PACE 实现，只链接所选提供方的密码学库。可选的命名模块是 `pace.tls` 和 `pace.crypto`。

| 头文件 | 内容 |
|:--|:--|
| `<pace/tls.hpp>` | 下列全部内容 |
| `<pace/tls/alert.hpp>` | `alert`、`alert_error` |
| `<pace/tls/handshake.hpp>` | `config`、`protocol_version`、`cipher_preference`、`client_authentication`、`sni_policy`、`negotiated_parameters`、`cipher_suite_name`、`use_certificate_chain`、`load_verify_file`、`load_verify_pem`、`add_server_name`、`handshake13`、`encryption_level`、`handshake_message` |
| `<pace/tls/stream.hpp>` | `stream`、`accept`、`connect`、`client_hello_handoff`、`detached_transport`、`inspect_client_hello` |
| `<pace/tls/session.hpp>` | `session`、`detached_session` |
| `<pace/tls/client_hello.hpp>` | `client_hello`、`client_hello_key_share`、`parse_client_hello` |
| `<pace/tls/fingerprint.hpp>` | `client_hello_template`、`client_hello_extension`、`extension_type`、`fingerprints` |
| `<pace/tls/server_hello.hpp>` | `server_hello_builder`、`flight_message`、`flight_record` |
| `<pace/tls/ticket.hpp>` | `session_ticket`、`ticket_keys` |
| `<pace/tls/ech.hpp>` | `ech_key`、`ech_config_list`、`ech_frontend`、`ech_retry_error` |
| `<pace/tls/ech_split.hpp>` | `serve_ech_frontend`、`ech_route` |

## 配置

TCP 和 QUIC 的客户端与服务端都使用 `tls::config`。流、session 和握手对象按值接收配置，传入右值即可移入。身份凭据、
信任根、票据密钥和路由目标配置采用共享所有权。请在把配置交给其他线程之前完成设置。不同 reactor 上的回调可以并发执行。

```cpp
pace::tls::config server;
pace::tls::use_certificate_chain(server, "server-chain.pem", "server-key.pem");
server.alpn = {"http/1.1"};

pace::tls::config client;
pace::tls::load_verify_file(client, "private-ca.pem");
client.alpn = {"http/1.1"};
auto connection = co_await pace::tls::connect(endpoint, "api.example.com", {.tls = &client});
```

- **信任根。** 客户端验证证书链和预期的 DNS 名称或 IP 地址。`trust` 为空时使用首次访问时加载的共享系统信任根，
  其来源见[平台信任根](#平台信任根)。
  若只信任应用提供的根证书，将 `trust` 初始化为 `std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)`。
  `load_verify_file(config, path)`（路径为 `std::filesystem::path`）和 `load_verify_pem(config, pem)` 扩充当前信任库。
  `trust` 为空时，结果只包含加载的证书，不包含系统信任根，与 OpenSSL 的 `SSL_CTX_load_verify_locations` 一致。
  要在系统信任根之外再信任私有 CA，需要明确写出：
  `config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(path)`，或者在加载之前把
  `trust` 设为 `system_default()`。调用返回后即可释放 PEM 输入。文件不可读时抛出带有操作系统错误码的
  `std::system_error`；空路径以及空的、无效的或混有其他内容的 PEM 会抛出 `std::invalid_argument`。
- **验证。** `certificate_pin`、`spki_pin`、`verify_peer` 和 `insecure_skip_verify` 至多设置一项；都不设置时按
  `trust` 验证 CA 证书链。设置了两项时，创建流、session 或握手对象会抛出 `std::invalid_argument`。
  pin 的值是叶证书 DER 或其 DER SubjectPublicKeyInfo 的 SHA-256 摘要；
  `crypto::spki_sha256(certificate)` 计算 `spki_pin` 的值。
  `verify_peer` 接收对端提供的 DER 证书链，叶证书在前。回调返回 false 或抛出异常时拒绝握手。
  提供了 DNS 名称或 IP 地址时，pin 与回调模式也会核对名称；两种模式还要求叶证书处于有效期内，
  `verify_validity_period = false` 只跳过有效期检查（见[接受 REALITY 式服务端](#接受-reality-式服务端)）。
  名称只与证书的使用者备用名称匹配，从不使用使用者的通用名称（CN）；通配符只代表最左侧的一个完整标签。
  以点开头的对端名称在创建客户端时抛出 `std::invalid_argument`，与验证策略无关。只依赖 pin 或回调时，
  传入空的对端名称并设置 `allow_empty_peer_name = true`；未设置时，空的对端名称与 CA 验证时一样抛出
  `std::invalid_argument`。
  `insecure_skip_verify = true` 关闭证书和名称验证，也接受空的对端名称。
  [QUIC 的 `connect()`](../quic/README.zh.md#connection_base) 对空名称遵循同样的规则。
  两种密码学提供方均要求证书签名至少达到 112 位安全强度，RSA、DSA 和 DH 密钥至少为 2048 位，
  EC 密钥至少为 224 位。签名强度要求豁免信任锚的自签名，适用于服务端、客户端和 OCSP 响应签名者的证书链。
- **OCSP。** 设置 `request_ocsp` 后，客户端请求服务端附带 OCSP 响应，并在收到时验证。
  使用 pin 或回调验证时，服务端如附带响应，须在证书链中提供叶证书的签发者。
  响应显示证书已吊销、响应已过期或响应认证失败时，握手失败。OCSP 要求启用对端验证。检查与浏览器一样是软失败：
  服务端不附带响应时仍接受握手（包括确认了 `status_request` 却省略 CertificateStatus 的 TLS 1.2 服务端，
  RFC 6066 §8），也不强制证书的 TLS Feature（must-staple）扩展，因此持有已吊销证书及其私钥的
  攻击者只需省略响应，`request_ocsp` 无法阻止。
- **身份凭据。** `use_certificate_chain(config, chain, key)` 加载叶证书在前的 PEM 证书链及匹配的未加密私钥，
  两者均以 `std::filesystem::path` 给出。文件不可读时抛出带有操作系统错误码的 `std::system_error`；路径为空、
  PEM 块无效或密钥不匹配时抛出 `std::invalid_argument`。加载失败时保留原有凭据。也可直接设置 `identity`，其中可以包含外部密钥签名回调。
  `select_identity` 接收已认证的 ECH 内层 ClientHello 或普通的 ClientHello。
- **ALPN。** `alpn` 按优先级列出协议。服务端按自己的顺序选择客户端也提供的第一个协议。
  空列表关闭 ALPN。双方都提供列表但没有交集时握手失败。每个标识符可占 1–255 字节，编码后的列表最多 65535 字节。
- **协议。** 默认协商 TLS 1.2 或 1.3，TLS 1.3 优先使用混合组 X25519MLKEM768。`groups` 按优先级列出密钥交换组；
  为空时依次为 `x25519_mlkem768`、`x25519`、`p256` 和 `p384`。客户端为列出的 X25519 组发送 key share；两个
  X25519 组都未列出时，只为第一个组发送。TLS 1.2 使用列表中它支持的组（`x25519`、`p256`、`p384`）。只用经典组时，
  设置 `groups = {named_group::x25519, named_group::p256, named_group::p384}`。`tls13_ciphers` 按优先级列出 TLS 1.3
  密码套件；为空时依次为 `aes_128_gcm`、`aes_256_gcm` 和 `chacha20_poly1305`。任一列表含重复或不支持的值时，
  创建流、session 或握手对象会抛出 `std::invalid_argument`。
  `version` 可限制 TCP 的 TLS 版本，QUIC 使用 TLS 1.3。允许 TLS 1.2 的客户端还会在 signature_algorithms 中提供
  `rsa_pkcs1_sha256` 和 `rsa_pkcs1_sha384`，RFC 8446 允许为 TLS 1.2 服务端这样做；TLS 1.2 ServerKeyExchange 使用
  ClientHello 未提供的签名方案时以 `illegal_parameter` 失败，TLS 1.3 CertificateVerify 始终不接受 PKCS #1。
  `record_size_limit` 限制入站记录保护后的明文长度。TLS 1.3 服务端会把连续的加密握手消息合并到一条记录中，
  前提是总长度不超过对端的限制，除非 `finalize_server_hello` 另行安排了记录布局。
  `certificate_compression` 包配置以逗号分隔列出要构建的 TLS 1.3 证书压缩编解码器，例如 `"brotli,zlib"` 或
  `"zlib,brotli,zstd"`。客户端提供其中全部编解码器并能解压任意一种；服务端使用列表中客户端也提供的第一个编解码器
  压缩证书。
- **密码套件顺序。** 服务端默认使用 `cipher_order = pace::tls::cipher_preference::server`。设置
  `server.cipher_order = pace::tls::cipher_preference::client` 后，按每次 ClientHello 中的顺序选择首个可用套件。
  该设置适用于 TLS 1.2、TLS 1.3 和 QUIC，以选中的虚拟主机配置为准。TLS 1.3 仍受服务端 `tls13_ciphers` 限制。
  凭证、组、签名方案与票据兼容性检查保持不变。客户端忽略该设置。
- **诊断。** `key_log` 接收不带换行符的 NSS 格式密钥日志。日志包含连接密钥，回调抛出的异常会被忽略。

### 平台信任根

`trust` 为空时使用的 `crypto::trust_store::system_default()` 从平台获取信任根：

| 平台 | 信任根 |
|:--|:--|
| Linux、FreeBSD | 设置了 `SSL_CERT_FILE` 和 `SSL_CERT_DIR` 时使用它们；否则使用找到的第一个发行版证书包（如 `/etc/ssl/certs/ca-certificates.crt`），再依次尝试 `/etc/ssl/certs` 或 `/etc/pki/tls/certs` 目录 |
| macOS | 系统信任锚，并应用管理员和用户的信任设置：其中受信任的根会加入，不受信任的信任锚会移除 |
| Windows | Windows ROOT 证书存储区 |
| iOS | 不加载信任根，改由平台评估证书链，见下文 |
| Android | 系统 CA 存储中去掉用户停用的证书，再加上用户安装的 CA 证书 |

在 **iOS**（以及 tvOS、visionOS 和 Mac Catalyst）上，Security 框架的公开 API 无法列出系统信任锚。PACE 先用信任库中
添加的根（例如 `with_roots_from_pem_file` 加载的根）验证证书链。这些根都无法锚定证书链时，PACE 将证书链交给
`SecTrustEvaluateWithError`，使用针对对端名称的 SSL 策略，并禁止联网获取，因此握手不会等待吊销信息或中间证书的下载。
在平台返回的路径上，PACE 随后像对待自身信任根一样检查对端名称、密钥与签名强度以及附带的 OCSP 响应。
`trust_store(trust_roots::none)` 从不咨询平台。

在 **Android** 上，PACE 读取 `/apex/com.android.conscrypt/cacerts`（Android 14 及以后）或
`/system/etc/security/cacerts`，并去掉 `/data/misc/user/<user>/cacerts-removed` 中的证书（用户在设置中停用的系统 CA），
其中 `<user>` 是进程所属的 Android 用户。与 Android 对目标 API 级别 24 及以上应用的默认行为一致，用户安装的 CA 不受信任。
`SSL_CERT_FILE` 和 `SSL_CERT_DIR` 会覆盖这一查找。PACE 不读取应用的网络安全配置（Network Security Configuration）；
需要信任用户 CA 的应用可用 `with_roots` 或 `with_roots_from_pem_file` 把它们加入系统信任库。

找不到任何平台信任根时，首次使用系统信任库会抛出带 `std::errc::no_such_file_or_directory` 的 `std::system_error`。

### 客户端证书

客户端设置 `identity` 使用固定证书，或通过 `select_client_identity` 逐次选择。回调接收服务端的 DER CA
可分辨名称、签名方案编号、单独的证书签名方案列表，以及 TLS 1.2 证书类型。视图仅在回调期间有效。
没有选中兼容凭据时，客户端发送空的 Certificate。

服务端可选用 `config::client_authorities`，按顺序在 CertificateRequest 中发送 CA 的 DER 编码可分辨名称。
它适用于 TLS 1.2、TLS 1.3、QUIC 的首次握手，以及 TLS 1.3 握手后的 `request_client_certificate()`。
默认列表为空，TLS 1.2 发送空列表，TLS 1.3 省略 `certificate_authorities` 扩展。
请只列出愿意公开的颁发者。列表只供客户端选证书，验证策略仍由服务端独立设置。PACE 不会从信任库自动填充它。

`ca_pem` 可以包含多张证书。[证书信息](../crypto/README.zh.md) 中的 `subject_der` 可直接加入列表。
客户端在 `select_client_identity` 中可用候选证书的 `issuer_der` 与 `request.authorities` 比较。

```cpp
const auto authorities = pace::crypto::certificates_from_pem(ca_pem);
for (const auto& ca : authorities)
{
    server.client_authorities.push_back(pace::crypto::inspect_certificate(ca).subject_der);
}
```

创建服务端时，PACE 会检查默认配置和各 SNI 虚拟主机的配置。无效 DER 名称或过长的列表会抛出
`std::invalid_argument`。每个名称另占两个长度字节，列表总长最多 65,535 字节。
TLS 1.3 和自动协商配置还必须为同一扩展列表里的签名算法与长度字段留出空间。

服务端通过 `client_auth`（类型为 `tls::client_authentication`）选择：

| `client_auth` | 行为 |
|:--|:--|
| `none`（默认） | 从不请求证书 |
| `request` | 请求证书，并接受发送空 Certificate 的客户端 |
| `require` | 请求证书，客户端未提供证书时握手失败 |

用 `trust`、pin 或 `verify_peer` 认证证书链。服务端从不回退到系统信任根，否则任何公共 CA 签发的证书都能通过：
设置了 `request` 或 `require`，却没有设置 `trust`、`certificate_pin`、`spki_pin`、`verify_peer` 和
`insecure_skip_verify` 中的任何一项时，创建流、session、握手对象或 QUIC 监听器握手会抛出
`std::invalid_argument`，监听器的配置和每个虚拟主机的配置都会检查。`trust` 应只包含签发客户端证书的 CA：
对 `trust` 为空的配置调用 `load_verify_file(server, "client-ca.pem")` 即可，`trust_store(trust_roots::none)` 加 `add_root` 也可以。
PACE 同时核验客户端对私钥的持有证明。`request` 和 `require`
都禁用会话恢复票据，并在初始握手中完成客户端认证。
握手后，`stream`、`session` 和 `handshake13` 的 `peer_verified()` 报告客户端是否已认证，
`peer_certificates()` 返回其证书链。

### 握手后客户端认证

TLS 1.3 服务端可以在握手之后再请求客户端证书（RFC 8446 §4.6.2），例如只在请求到达受保护路径时才请求。
双方都要设置 `config::post_handshake_auth = true`：

- **客户端。** ClientHello 带上 `post_handshake_auth` 扩展。之后到达的 CertificateRequest 在客户端读取时应答，
  证书与握手中一样来自 `select_client_identity` 或 `identity`；两者都给不出兼容证书时发送空 Certificate。
  没有提供该扩展的客户端收到这种请求时以 `unexpected_message` 失败。使用 ClientHello 模板时，模板需要一个空的
  `extension_type::post_handshake_auth` 位置，否则创建客户端会抛出 `std::invalid_argument`。未设置该开关而模板列出了
  这个位置时，与 1.0 一样原样发送，客户端对每个请求都以空 Certificate 应答。
- **服务端。** 服务端按其验证策略（`trust`、pin、`verify_peer` 或 `insecure_skip_verify`）验证客户端证书，
  这项策略必须像 `client_auth` 一样设置，否则创建服务端会抛出 `std::invalid_argument`。与 `client_auth` 不同，
  这个开关不会在握手中请求证书，也不禁用会话恢复票据。恢复的连接一开始没有客户端证书。

```cpp
pace::tls::config server;
pace::tls::use_certificate_chain(server, "server-chain.pem", "server-key.pem");
pace::tls::load_verify_file(server, "client-ca.pem");
server.post_handshake_auth = true;

pace::tls::stream secure(std::move(socket), server);
co_await secure.handshake();
// ... 读取一个需要客户端证书的请求 ...
const bool authenticated = secure.post_handshake_auth_available() && co_await secure.request_client_certificate();
```

| 成员 | 作用 |
|:--|:--|
| `stream::post_handshake_auth_available()`、`session::post_handshake_auth_available()` | 仅服务端：TLS 1.3 握手完成、客户端提供了该扩展、设置了 `post_handshake_auth`、协议不是 `h2`、没有未完成的请求且双方都未发送 `close_notify` 时为 true |
| `stream::request_client_certificate(policy = client_authentication::request)` | 发送 CertificateRequest 并等待应答。客户端发来的证书被验证策略接受时返回 true，拒绝时返回 false。使用 `insecure_skip_verify` 时接受任何证书，`peer_verified()` 仍为 false |
| `session::request_client_certificate(policy = client_authentication::request)` | 返回要发送的 CertificateRequest 记录；之后持续调用 `receive`，直到 `client_certificate_pending()` 为 false |
| `session::client_certificate_pending()` | 请求是否仍在等待客户端的 Finished |

之后 `peer_certificates()` 和 `peer_verified()` 描述最近一次应答：后来被拒绝的请求会清除之前的证书。
证书未通过验证时连接以 `bad_certificate` 失败；使用 `client_authentication::require` 时，不带证书的应答也会
以 `certificate_required` 失败。两者都在发出告警后抛出 `std::system_error(std::errc::protocol_error)`。
`client_authentication::none` 抛出 `std::invalid_argument`，在不可用时调用会抛出 `std::logic_error`。

`stream::request_client_certificate` 占用读方向，因此不能同时有其他读操作；写操作可以重叠。客户端在应答之前
发送的应用记录（最多 1 MiB）之后仍可读取：`read_some` 返回其字节，`read_record()` 逐条返回这些记录。在读完之前
`detach()` 抛出 `std::logic_error`，与其他已解密的明文一样。超过 1 MiB 时调用以 `protocol_error` 失败。失败和取消都会关闭流。
客户端可以无限期地拖延应答，请用截止时间或取消来限制等待。

握手后认证只适用于基于 TCP 的 TLS 1.3。QUIC 忽略该开关（RFC 9001 §4.4 禁止这一交换），TLS 1.2 没有这种消息。
HTTP/2 也禁止它（RFC 8740）：服务端不会在 `h2` 连接上提供它，协商了 `h2` 的客户端收到握手后的
CertificateRequest 时以 `unexpected_message` 失败。PACE 的 HTTP 服务端自行持有流，不提供这一交换；请在应用
自己驱动的 `tls::stream` 或 `tls::session` 上使用。

### 服务端名称路由（SNI）

```cpp
pace::tls::config domain;
pace::tls::use_certificate_chain(domain, "a-chain.pem", "a-key.pem");
domain.alpn = {"h2", "http/1.1"};
pace::tls::add_server_name(server, "a.example", domain);
server.unknown_sni = pace::tls::sni_policy::reject;
```

`add_server_name(config, name, target)` 保存目标配置的快照。`server_names` 只能通过它填充：它会规范化键（小写，
通配名以 `*.` 开头），服务端遇到含其他键的表会抛出 `std::invalid_argument`。精确的 ASCII DNS 名称优先于通配后缀。
`*.example.com` 这样的通配名要求前面至少还有一个标签；多个后缀匹配时取最长的一个。
匹配时忽略 ASCII 大小写以及末尾的一个点。无效名称、IP 地址、重复名称、自引用和带有自己 SNI 表的目标
都会抛出 `std::invalid_argument`。`missing_sni` 和 `unknown_sni` 分别处理缺失和未知的名称。
两者默认使用 `use_default`，设为 `reject` 则拒绝握手。匹配的虚拟主机提供自己的凭据、ALPN 和认证策略。
TCP 服务端先选择虚拟主机，再协商该主机允许的 TLS 版本。TLS 1.2 使用所选主机的 OCSP 响应。
共享模式 ECH 监听器按解密后的内层名称路由。选择虚拟主机之前已用到的协议参数（包括记录大小限制）
由监听器配置。

### ClientHello 回调

`tls::config::on_client_hello` 仅适用于 TCP。QUIC 服务端会忽略这个回调，也不会报错。

TCP 服务端的 `on_client_hello` 在本 reactor 上处理线上收到的首个 ClientHello，每条连接只调用一次，
且在发送任何 TLS 数据之前执行。`client_hello` 按线上顺序提供原始握手帧、SNI、ALPN、版本、
密码套件和 key share 的借用视图。二进制字段（`raw_message`、`session_id` 以及每个 key share 的 `key_exchange`）为
`std::span<const std::byte>`；SNI 和 ALPN 名称为 `std::string_view`。`parse_client_hello(message)` 解析以
`std::span<const std::byte>` 给出的完整握手帧（含四字节头部），返回的视图借用 `message`。这些字节来自对端，
因此格式错误的 ClientHello 会抛出 `std::system_error(std::errc::protocol_error)`。回调抛出异常时拒绝握手。

| `client_hello_action` | 行为 |
|:--|:--|
| `proceed()` | 按常规 SNI 策略继续 |
| `select(config)` | 保存并使用所选配置的快照，跳过 SNI 表 |
| `reject()` | 发送致命握手告警 |
| `handoff()` | 暂停握手，供 `handshake_with_handoff<Transport>()` 接管，此时尚未发送 TLS 数据 |

接管结果包含原始传输流和一个 `std::vector<std::byte>`，其中是此前读取的全部字节，包括构造参数中传入的前缀。
在另一条流上继续 TLS 握手时，将这些字节作为 `pre_read` 传入。

应用自行借用传输并检查 ClientHello 时，可使用 `inspect_client_hello`：

```cpp
template <class Transport>
task<inspected_hello> inspect_client_hello(Transport& transport, std::span<const std::byte> pre_read = {});

struct inspected_hello
{
    std::vector<std::byte> records; // every byte read, in wire order: the ClientHello records and anything after them
    std::vector<std::byte> message; // the ClientHello handshake message with its four-byte header
    [[nodiscard]] client_hello hello() const; // parse_client_hello(message)
};
```

它从借用的传输（其 `read_some` 返回 `task<std::size_t>`）读取首个 ClientHello，并在写入任何 TLS 数据之前停止。
`pre_read` 是已从该传输读取的字节，在返回 task 之前复制。可将传输和 `records` 交给选中的后端，或在本端把
`records` 作为 `pre_read` 传给 TLS 流重放。使用 `hello()` 返回的视图期间，请保持 `inspected_hello` 存活且不要
移动它。记录或 ClientHello 格式错误，或者 ClientHello 完整之前流已结束，会抛出
`std::system_error(std::errc::protocol_error)`。

### 浏览器 ClientHello 指纹

TCP 客户端可以发送主流浏览器的 ClientHello，而不是 PACE 自己的格式，使握手在线上看起来与该浏览器一致。
将 `fingerprint` 设为 `tls::fingerprints`（`<pace/tls/fingerprint.hpp>`）中的模板：

```cpp
pace::tls::config client;
client.fingerprint = pace::tls::fingerprints::chrome_155();
client.alpn = {"h2", "http/1.1"}; // what the browser offers; list the protocols the application speaks
auto connection = co_await pace::tls::connect(endpoint, "www.example.com", {.tls = &client});
```

| 预设 | JA4 | 说明 |
|:--|:--|:--|
| `chrome_155()` | `t13d1517h2_8daaf6152771_cb7bf5808d99` | ML-DSA 与 GREASE 签名方案、ALPS 0x44cd、trust anchor ID |
| `chrome_133()` | `t13d1516h2_8daaf6152771_d8a2da3f94cd` | ALPS 0x44cd |
| `chrome_131()` | `t13d1516h2_8daaf6152771_02713d6af862` | ALPS 0x4469 |
| `firefox_148()` | `t13d1715h2_5b57614c22b0_a54fffd0eb61` | 见下文 |
| `safari_26_3()` | `t13d2013h2_a09f3c656075_7f0f34a4126d` | |
| `safari_16_0()` | `t13d2014h2_a09f3c656075_14788d8d241b` | 没有混合组，supported_versions 含 TLS 1.0 和 1.1 |
| `ios_14()` | `t13d2613h2_2802a3db6c62_845d286b0d67` | 2020 年的版本；当前 iOS 更接近 `safari_26_3()` |
| `edge_106()` | `t13d1516h2_8daaf6152771_e5627efa2ab1` | 当前 Edge 基于 Chromium，发送与 Chrome 相同的 ClientHello |

Chrome 预设与 Chrome 一样在每条连接上重排扩展，并发送 X25519MLKEM768 和 X25519 key share 以及 GREASE ECH
扩展。`firefox_148()` 不发送 GREASE，以混合 share 的 X25519 部分作为 X25519 share，另外还发送 P-256 share。
它沿用数据来源，既不发送 session_ticket 也不发送 psk_key_exchange_modes（Firefox 120 两者都发送），因此即使设置了
`resume`，使用它的客户端也不会提供 TLS 1.3 PSK 或 TLS 1.2 票据。`chrome()`、`edge()`、`firefox()` 和 `safari()` 返回各浏览器最新的预设（`edge()` 返回
`chrome_155()`），可能在 PACE 版本之间变化；要固定指纹，请使用带版本号的名称。预设数据取自
[uTLS](https://github.com/refraction-networking/utls)（BSD-3-Clause）提交 360383f8，上表的 JA4 是 PACE
实际发送的值。

客户端必须能解压它提供的每一种证书压缩算法。Chrome 预设和 `edge_106()` 提供 Brotli，Safari 预设提供 zlib，
`firefox_148()` 提供 zlib、Brotli 和 zstd，`ios_14()` 不提供。模板提供了构建中缺少的编解码器时，创建客户端会抛出
`std::invalid_argument`，并指明 `certificate_compression` 包配置。要使用所有预设，请以全部三种编解码器构建：

```lua
add_requires("pace", {configs = {tls = true, certificate_compression = "zlib,brotli,zstd"}})
```

每条连接使用新的随机值。GREASE 遵循 BoringSSL：密码套件、组（supported_groups 与 key_share 共用）、签名方案
和版本各用一个值，两个 GREASE 扩展的值互不相同。会话 ID 为 32 个随机字节。模板列出 padding 扩展时，
它把 256 到 511 字节（含四字节头部）的 ClientHello 填充到 512 字节。HelloRetryRequest 之后保持 random、
会话 ID、GREASE 值和扩展顺序，去掉 GREASE key share 和填充，并在 key_share 之后加入 cookie。

模板按线上顺序列出密码套件和扩展。列表中需要 GREASE 值的位置写 `tls::grease`。扩展携带的内容由 `type` 决定：

| `type` | 内容 |
|:--|:--|
| `server_name`、`extended_master_secret`、`renegotiation_info`、`ec_point_formats`、`status_request`、`signed_certificate_timestamp`、`session_ticket`、`padding`、`encrypted_client_hello`、`early_data`、`pre_shared_key` | 由 PACE 写入；各字段留空 |
| `post_handshake_auth` | `data`，原样发送；设置了 `config.post_handshake_auth` 时必须为空，未设置时客户端拒绝每个请求 |
| `supported_groups`、`signature_algorithms`、`signature_algorithms_cert`、`delegated_credentials`、`supported_versions`、`psk_key_exchange_modes`、`compress_certificate` | 按线上顺序填写 `values` |
| `key_share` | `values`：带 key share 的组；`grease` 加入一字节的 GREASE share |
| `record_size_limit` | `record_size_limit`：限制值；为 0 时使用 `config.record_size_limit` |
| `alpn` | `protocols`：浏览器的列表，仅供参考；PACE 发送 `config.alpn` |
| `application_settings`、`application_settings_old` | `protocols`：ALPS 协议，只发送同时出现在 ALPN 中的协议；`data`：客户端的设置 |
| `grease` | `data`：扩展内容。最多两个 |
| 其他任意代码点 | `data`，原样发送 |

PACE 根据对端名称写入 SNI，写入 key share 和 ECH 扩展（设置了 `ech_configs` 时为真实 ECH，否则按模板的 AEAD
ID 和载荷长度生成 GREASE ECH），在恢复会话时于模板位置或末尾写入 `pre_shared_key` 和 `early_data`。
`shuffle_extensions` 重排除 GREASE、padding 和 pre_shared_key 之外的所有扩展；`share_hybrid_x25519` 选择
Firefox 的 key share 方式。

ALPN 扩展按顺序携带 `config.alpn`。预设对应的浏览器提供 `h2, http/1.1`；模板的 `alpn` 条目列出协议时，
`config.alpn` 不能为空，以免应用无意中提供自己不支持的协议。`config.record_size_limit` 为 0 时使用模板的记录大小
限制，否则两者必须一致。创建客户端 session 或 `handshake13` 时会对照配置检查模板，以下情况抛出
`std::invalid_argument`：

- 缺少 supported_groups、signature_algorithms、supported_versions 或 key_share，某个扩展重复出现，或 GREASE
  扩展超过两个；
- key share 的组不在 supported_groups 中或 PACE 未实现，或者模板提供了 PACE 已实现、但非空的 `groups` 未列出的组；
- 没有 PACE 支持的 TLS 1.3 密码套件、签名方案或组，或者模板没有提供非空 `tls13_ciphers` 中的任何一个；
- supported_versions 未包含 TLS 1.3，或者 `version` 允许 TLS 1.2 时未包含 TLS 1.2；允许 TLS 1.2 时模板还必须
  能够协商它（extended_master_secret、renegotiation_info，以及 PACE 支持的 TLS 1.2 套件和组）；
- 配置使用了 SNI、ALPN、`record_size_limit`、`request_ocsp` 或 `ech_configs`，而模板没有对应位置；记录大小限制
  不一致；或者模板的 `alpn` 条目列出了协议而 `config.alpn` 为空；
- compress_certificate 提供了构建无法解压的编解码器，或者 psk_key_exchange_modes 提供了 psk_ke（0）却没有
  psk_dhe_ke（1）；
- pre_shared_key 不在最后，或者模板列出了 cookie、QUIC 传输参数或 ECH outer extensions；
- 客户端是 QUIC 客户端（带传输参数的 `handshake13::client`），或配置设置了 `version = tls12`。QUIC 的 ClientHello
  遵循 RFC 9001，不带会话 ID。

模板可以像浏览器一样提供 PACE 无法协商的密码套件、组、签名方案和版本。服务端选中其中之一时（ServerHello 中的
密码套件、HelloRetryRequest 中的组、签名方案），握手以 `handshake_failure` 失败；选中客户端未提供的值，或在 TLS 1.3
ServerHello 中选择 TLS 1.2 密码套件时，以 `illegal_parameter` 失败。服务端对 PACE 不使用的扩展的应答，在 TLS
允许的范围内被忽略：未设置 `request_ocsp` 时的 OCSP 装订、证书时间戳，以及未设置 `on_ticket` 时的 TLS 1.2
会话票据。在 EncryptedExtensions 和每个 CertificateEntry 中，客户端也忽略对它发送了但不解释的其他扩展（如
`trust_anchors`）的应答；客户端未发送的扩展以 `unsupported_extension` 失败。服务端协商 ALPS 时，客户端与
Chrome 一样在自己的 EncryptedExtensions 中以该条目的 `data` 作答；服务端的设置不对外提供。

提供 delegated_credentials 的客户端按 RFC 9345 验证服务端的委托凭据：叶证书必须带 DelegationUsage 扩展和
digitalSignature 密钥用途；叶证书密钥对凭据的签名必须能以 signature_algorithms 中的方案验证；凭据不能已过期，
且必须在 7 天内过期（从证书的 notBefore 起算）；其 `dc_cert_verify_algorithm` 必须是客户端提供过的方案。
CertificateVerify 随后必须使用该方案，并用凭据中的公钥验证。无效的凭据以 `illegal_parameter` 失败，客户端未请求的
凭据以 `unexpected_message` 失败。PACE 服务端不签发委托凭据。

服务端的 CompressedCertificate 必须使用客户端提供过的算法（否则为 `illegal_parameter`；客户端未发送
compress_certificate 时为 `unexpected_message`），无法解压时以 `bad_certificate` 失败。解压内存受声明长度约束：
Brotli 流声明的窗口或 Huffman 表所需内存超过该长度约两倍再加 3 MiB 时，同样以 `bad_certificate` 失败。

使用 ECH 时，内层 ClientHello 与 BoringSSL 一样只提供 TLS 1.3：去掉 TLS 1.2 密码套件和版本，以及
extended_master_secret、renegotiation_info、ec_point_formats 和 session_ticket。外层 ClientHello 按同一模板
生成，带公开名称和真实 ECH 载荷，因此与 PACE 自己的外层 ClientHello 不同，它像 Chrome 一样携带 ALPN 列表。

### 定稿 ClientHello

无论是否使用模板，`finalize_client_hello` 都会在 TCP 客户端每个 ClientHello 的 key share 生成之后、消息进入
transcript 并发送之前运行。HelloRetryRequest 之后会带着新的 key share 再次运行。QUIC 客户端或设置了
`version = tls12` 的配置在创建客户端时抛出 `std::invalid_argument`。`client_hello_builder` 在调用期间有效：

```cpp
[[nodiscard]] std::span<const std::byte, 32> random() const noexcept;
[[nodiscard]] std::span<const std::byte> session_id() const noexcept;
[[nodiscard]] std::span<std::byte, 32> mutable_random();    // not after a HelloRetryRequest
[[nodiscard]] std::span<std::byte> mutable_session_id();    // not after a HelloRetryRequest
void resize_session_id(std::size_t size);                   // at most 32 bytes; new bytes are zero; not after a retry
[[nodiscard]] bool hello_retried() const noexcept;
[[nodiscard]] std::vector<crypto::named_group> key_share_groups() const;
[[nodiscard]] std::vector<std::byte> key_share(crypto::named_group named_group) const;
[[nodiscard]] crypto::secret_buffer ephemeral_private_key(crypto::named_group named_group) const;
[[nodiscard]] std::vector<std::byte> serialized_without_session_id() const;
```

对 random 和会话 ID 的修改会进入 transcript 和发出的消息。`resize_session_id` 的长度超过 32 字节时抛出
`std::invalid_argument`。RFC 8446 要求 HelloRetryRequest 之后的第二个 ClientHello 重复第一个 ClientHello 的
random 和会话 ID，因此 `hello_retried()` 为 true 时，`mutable_random`、
`mutable_session_id` 和 `resize_session_id` 抛出 `std::logic_error`；回调以其他方式改动它们时，握手以
`internal_error` 失败。`ephemeral_private_key` 返回所提供 share 的 X25519 私钥（X25519MLKEM768 返回其 X25519
部分），或大端序的 P-256、P-384 标量，存放在释放时清零的缓冲区中。对于本次 ClientHello 中没有 share 的组，
`key_share` 和 `ephemeral_private_key` 抛出 `std::invalid_argument`；HelloRetryRequest 之后只有所请求的组有 share。
`serialized_without_session_id` 返回将要发送的完整握手消息（含四字节头部），其中会话 ID 字节置零。PSK binder
在回调之后才计算，因此其中为零。回调抛出异常时握手失败。

使用 ECH 时，回调收到的是内层 ClientHello。它的会话 ID 也是外层 ClientHello 的会话 ID（RFC 9849），服务端的
`select_identity` 收到的也是这个内层 ClientHello。外层 ClientHello 无法用这种方式认证，因为它的 ECH 载荷已经
认证了会话 ID。

REALITY 式客户端把一个令牌藏在会话 ID 中：用自己的 X25519 share 和服务端静态密钥派生的密钥加密，并以
ClientHello 作为关联数据：

```cpp
client.fingerprint = pace::tls::fingerprints::chrome();
client.alpn = {"h2", "http/1.1"};
client.finalize_client_hello = [server_public](pace::tls::client_hello_builder& hello) {
    using namespace pace::crypto;
    if (hello.hello_retried()) {
        return; // the token stays bound to the first ClientHello, whose session ID is repeated
    }
    const auto info = pace::as_bytes("REALITY");
    auto own = hello.ephemeral_private_key(named_group::x25519);
    auto shared = x25519_shared(std::span<const std::byte, 32>(own.data(), 32), server_public);
    auto key = hkdf_expand(hash::sha256, hkdf_extract(hash::sha256, hello.random().first(20), shared), info, 32);
    hello.resize_session_id(32);
    auto aad = hello.serialized_without_session_id();
    std::vector<std::byte> packet = token_bytes(); // 16 bytes, followed by room for the tag
    packet.resize(32);
    aead(cipher::aes_256_gcm, direction::encrypt, key).seal(hello.random().last<12>(), aad, packet);
    std::ranges::copy(packet, hello.mutable_session_id().begin());
};
```

服务端的 `select_identity` 收到原始 ClientHello：用 `parse_client_hello` 找到 X25519 key share，以静态私钥派生
相同的密钥，将会话 ID 置零后打开令牌；返回空指针即拒绝握手。HelloRetryRequest 之后，第二个 ClientHello 重复
会话 ID 但携带新的 key share，因此服务端必须对照第一个 ClientHello 检查令牌。`select_identity` 看到的是服务端
所应答的 ClientHello，重试之后即第二个，所以检查令牌的 PACE 服务端应当接受客户端第一个 ClientHello 已带 share
的组，例如 X25519。第一个 ClientHello 没有 X25519 share 的模板可以使用其 X25519MLKEM768 share 的 X25519 部分，
即 `ephemeral_private_key(named_group::x25519_mlkem768)` 的返回值。

### 定稿 ServerHello

> **警告：这些钩子有意违反 RFC 8446。** 它们的用途是让服务端在线路上看起来像另一台服务器，正如 REALITY（XTLS）
> 服务端所做的那样：它用借来的站点的 ServerHello 应答已认证的客户端，用客户端未提供的签名方案签署
> CertificateVerify，并把记录填充到该站点的大小。普通客户端可能拒绝这样的握手，用错会削弱或破坏互通性。
> 未设置 `finalize_server_hello` 的配置，或什么都不改的钩子，发出的字节和执行的检查与没有钩子时完全相同。

`finalize_server_hello` 在 TCP 服务端每个 TLS 1.3 ServerHello 上运行：ClientHello 处理完毕、凭据已选定
（包括 `select_identity`）之后，ServerHello 进入 transcript 并发送之前。HelloRetryRequest 不会调用它；重试之后，
它为应答第二个 ClientHello 的 ServerHello 运行。TLS 1.2 握手从不调用它：设置 `version = protocol_version::tls13`
即可拒绝 TLS 1.2 客户端。运行的是应答本次握手的配置中的钩子，因此虚拟主机或 `on_client_hello` 选择的配置可以为
每条连接设置自己的钩子。设置了该钩子的 QUIC 服务端在创建时抛出 `std::invalid_argument`。钩子抛出异常时握手以
`internal_error` 失败。`server_hello_builder`（`<pace/tls/server_hello.hpp>`）在调用期间有效；抛出
`std::invalid_argument` 的成员函数不改变它，因此钩子可以捕获错误后继续：

```cpp
struct flight_message
{
    std::uint8_t type = 0;  // 8 EncryptedExtensions, 13 CertificateRequest, 11 Certificate,
                            // 25 CompressedCertificate, 15 CertificateVerify, 20 Finished
    std::size_t size = 0;   // with the 4-byte header; for CertificateVerify the largest it can be
};

struct flight_record
{
    std::size_t messages = 1;  // consecutive flight messages in this record, at least one
    std::size_t wire_size = 0; // the record's size on the wire, header included; 0 sends it unpadded
};

class server_hello_builder
{
public:
    static constexpr std::size_t record_overhead = 22; // header, inner content type and AEAD tag
    [[nodiscard]] std::span<const std::byte> message() const noexcept;
    [[nodiscard]] bool hello_retried() const noexcept;
    [[nodiscard]] bool resumed() const noexcept;
    [[nodiscard]] std::size_t max_record_size() const noexcept;
    [[nodiscard]] std::vector<flight_message> flight() const;
    void use_template(std::span<const std::byte> server_hello);
    void force_signature_scheme(crypto::signature_scheme scheme);
    void set_flight_layout(std::vector<flight_record> layout);
    void add_padding_records(std::vector<std::size_t> after_finished, std::vector<std::size_t> after_client_finished);
};
```

- **ServerHello。** `message()` 是将要发送的 ServerHello 握手消息，含四字节头部。`use_template(server_hello)`
  用一个完整的 ServerHello 消息替换它，通常是借来的站点对同一个 ClientHello 的应答。PACE 保留模板的 random、
  legacy_session_id、密码套件和扩展顺序，把自己的 key share 写进模板的 key_share 扩展，并把结果放入 transcript。
  模板必须选择 TLS 1.3（legacy_version 为 0x0303，supported_versions 为 0x0304）和空压缩方法，回显客户端的
  legacy_session_id，选择本服务端 `tls13_ciphers` 允许且客户端提供的密码套件，以及本服务端 `groups` 允许且客户端
  发送了 key share 的组，其 key_exchange 长度须与本服务端该组的 share 相同（X25519 为 32 字节，X25519MLKEM768 为
  1120，P-256 为 65，P-384 为 97）。扩展只能是 supported_versions、key_share，以及恰在 `resumed()` 时选择第 0 个
  身份的 pre_shared_key；其他扩展、重复扩展、HelloRetryRequest 的 random 或格式错误的消息都抛出
  `std::invalid_argument`。模板选择的组或密码套件与 PACE 的选择不同时，PACE 应答客户端该组的 share，并使用该
  密码套件及其哈希。HelloRetryRequest 之后，组和密码套件必须保持重试时的选择；使用 PSK 时，密码套件必须保持接受
  PSK 时的那个。服务端接受了 ECH 时，random 的最后八个字节仍承载 ECH 接受确认（RFC 9849），在钩子返回后写入。
  模板的 random 会原样发送，因此应使用站点对本次 ClientHello 的应答，切勿使用固定模板，否则每条连接都会重复同一个
  服务端 random。
- **CertificateVerify 签名方案。** `force_signature_scheme(scheme)` 即使客户端的 signature_algorithms 中没有
  `scheme`，也用它签署 CertificateVerify。该方案必须是 TLS 1.3 CertificateVerify 使用的方案（Ed25519、ECDSA P-256
  或 P-384、RSA-PSS）且凭据支持，否则抛出 `std::invalid_argument`。设置了钩子时，只有钩子没有强制方案，才会拒绝
  没有提供凭据所支持方案的客户端；此时的拒绝发生在密钥交换和钩子之后，因此 key share 同样无效的客户端会以
  `illegal_parameter` 而非 `handshake_failure` 失败。完全不发送 signature_algorithms 的客户端按 RFC 8446 的要求在
  钩子之前就被拒绝。会话恢复的握手不发送 CertificateVerify，此时调用不起作用。
- **记录布局。** `flight()` 按顺序列出加密的首个 flight：EncryptedExtensions；完整握手时接着是可能的
  CertificateRequest、Certificate（或 CompressedCertificate）和 CertificateVerify；最后是 Finished。除
  CertificateVerify 给出其签名可能的最大长度外，其余大小都是精确值：ECDSA 签名长度会相差几个字节，由填充吸收。
  Finished 的长度取决于当前密码套件的哈希，因此在 `use_template` 之后再读取 `flight()`。
  `set_flight_layout(records)` 用这些记录发送 flight：每条记录携带接下来 `messages` 条完整消息，并用 TLS 1.3
  记录填充补到线路上的 `wire_size` 字节；`wire_size` 为 0 时不填充。携带总长 `n` 的消息的记录至少需要
  `n + record_overhead` 字节；`max_record_size()` 是客户端接受的最大记录，即其 record_size_limit 加 21（没有时为
  16406）。没有消息的记录、与 flight 不符的消息数、超过 `max_record_size()` 的大小或放不下的消息都抛出
  `std::invalid_argument`；因此超过一条记录的证书链无法安排布局。钩子返回时会再次检查布局，在布局之后设置的模板或
  签名方案若使布局放不下，握手失败。空布局恢复 PACE 自己的合并方式。
- **填充记录。** `add_padding_records(after_finished, after_client_finished)` 发送填充到给定线路大小的空
  application_data 记录，每个大小在 `record_overhead` 到 `max_record_size()` 之间：第一个列表紧跟在携带服务端
  Finished 的记录之后，使用服务端的应用密钥；第二个列表在处理完客户端的 Finished 之后、任何 NewSessionTicket
  之后发送。客户端看到的是空的应用数据记录，PACE 和其他实现都会跳过它们（PACE 最多接受连续 32 条）。再次调用会
  替换两个列表。

握手的其余部分不变。会话票据、0-RTT、客户端证书（CertificateRequest 属于 flight）、握手后认证、KeyUpdate 和
告警的行为与没有钩子时相同。借来的站点从不接受本服务端的 PSK，因此来自站点的模板会使恢复握手失败：REALITY 式
服务端不设置 `tickets`。保留票据并让模板选择密码套件的服务端会为模板的套件签发票据；只有当 PACE 自己的优先顺序为
下一个 ClientHello 选出相同的套件时，才会接受这样的票据。

REALITY 式服务端在 `on_client_hello` 中认证客户端（例如用 [finalize_client_hello](#定稿-clienthello) 密封在
会话 ID 中的令牌），把 ClientHello 转发给借来的站点，然后选择一个用站点的 ServerHello 和记录大小应答的配置：

```cpp
server.on_client_hello = [&](const pace::tls::client_hello& hello) {
    if (!authenticated(hello)) {
        return pace::tls::client_hello_action::handoff(); // relay the connection to the site
    }
    auto site = ask_site(hello.raw_message); // the site's ServerHello and the sizes of its encrypted records
    pace::tls::config selected;
    selected.identity = reality_identity;     // Ed25519, notBefore = notAfter = 0001-01-01
    selected.finalize_server_hello = [site](pace::tls::server_hello_builder& builder) {
        builder.use_template(site.server_hello);
        builder.force_signature_scheme(pace::crypto::signature_scheme::ed25519);
        if (site.records.size() == 1) {
            builder.set_flight_layout({{builder.flight().size(), site.records[0]}}); // the site coalesced its flight
        } else {
            std::vector<pace::tls::flight_record> layout;
            for (auto size : site.records) {
                layout.push_back({1, size});
            }
            builder.set_flight_layout(std::move(layout));
        }
        builder.add_padding_records(site.ticket_records, {});
    };
    return pace::tls::client_hello_action::select(selected);
};
```

### 接受 REALITY 式服务端

两个客户端选项可以在不使用 `insecure_skip_verify` 的情况下接受这类服务端发送的内容：

- `unoffered_signature_schemes` 列出 ClientHello 未提供、但仍接受服务端使用的 TLS 1.3 CertificateVerify 签名方案，
  例如缺少 Ed25519 的浏览器模板遇到 REALITY 服务端时设为 `{crypto::signature_scheme::ed25519}`。Go 的 crypto/tls
  和 uTLS 无条件接受这样的方案；PACE 需要显式启用。签名仍用证书的密钥验证，委托凭据仍决定其方案。TLS 1.3
  CertificateVerify 不能使用的方案（PKCS #1）在创建客户端时抛出 `std::invalid_argument`，与 `version` 无关。TLS 1.2
  忽略该列表。
- `verify_validity_period = false` 让 pin 或 `verify_peer` 接受不在有效期内的证书，例如 notBefore 和 notAfter
  都是 0001-01-01 的 REALITY 证书。只跳过这一项检查：名称、密钥和签名强度、pin 或回调、OCSP 响应（设置
  `request_ocsp` 时包括响应签发者的有效期）以及 CertificateVerify 签名照常检查；会话恢复此时也不受证书有效期限制（以这种方式验证的票据不会被检查有效期的配置
  复用）。CA 证书链验证始终检查有效期，因此在没有 pin、`verify_peer` 或 `insecure_skip_verify` 时设为 `false`，
  创建客户端或验证客户端证书的服务端时抛出 `std::invalid_argument`。服务端用 pin 或 `verify_peer` 验证客户端
  证书时，该选项同样适用。

```cpp
pace::tls::config client;
client.fingerprint = pace::tls::fingerprints::chrome();
client.alpn = {"h2", "http/1.1"};
client.server_name = "www.example.com";        // the borrowed site's name
client.allow_empty_peer_name = true;
client.verify_peer = verify_reality_certificate; // checks the certificate against the shared key
client.verify_validity_period = false;
client.unoffered_signature_schemes = {pace::crypto::signature_scheme::ed25519};
```

## stream

`tls::stream(io, config)` 持有一个新的 TCP socket，可等待 `connect(endpoint, peer_name)`。
服务端可用已接受或连接的 TCP 流构造 `tls::stream(std::move(socket), config)`，再等待 `handshake()`。
客户端包装已连接的流时，构造函数传入 `tls::role::client`，并通过 `handshake(peer_name)` 指定要验证的名称。
每个构造函数都按值接收配置，传入右值即可移入。要发送不同于验证名称的 SNI，设置 `config.server_name`；
空字符串表示不发送 SNI。未设置时，客户端以对端 DNS 名称作为 SNI，目标是数字 IP 时不发送 SNI。

用 `selected_protocol()` 查询 ALPN，`server_name()` 查询 SNI，`peer_certificates()` 查询对端 DER 证书链。
[QUIC 连接](../quic/README.zh.md#connection_base) 也提供 `server_name()`。接受 ECH 后返回内层名称。
`peer_verified()` 报告是否按照配置的验证策略认证了对端。`resumed()`、`early_data_accepted()` 和
`ech_accepted()` 报告握手结果。`set_no_delay()` 以及端点和 PROXY protocol 信息查询需要 TCP 传输。

握手后，全双工传输允许同时进行一次 `read_some` 和一次 `write_all`。`shutdown_write()` 发送
`close_notify` 并保留读方向。收到对端的 `close_notify` 后，用非空缓冲区读取会返回零。
传输提前到达 EOF、协议错误及证书验证失败都会抛出 `std::system_error`，错误码为
`std::errc::protocol_error`。传输错误与取消保留原有错误码。`close_gracefully(linger)` 交换 `close_notify`
后关闭，逗留时间到期也会关闭并返回；为零时发送 `close_notify`
而不等待，为负数时抛出 `std::invalid_argument`。
`close()` 取消挂起的操作并立即关闭。所有挂起的操作结束前，请保持流存活且不要移动它。
`write_all` 完成时，本次调用的全部密文都已交给传输层。在 TCP 上传输大量 TLS 1.3 数据时，流会将记录分批写入，
每批大小有上限。每条记录均遵守协商的大小限制，并有独立的认证标签。接收缓冲区填满后，下一次大块 TCP 读取可在就绪时一次接收最多四条最大长度的记录。
读取挂起时，流最多保留一条记录大小的传输缓冲区。写操作结束后，密文缓冲区可由工作线程复用。
一次读操作恰好收到一条完整的 TLS 1.3 记录时，流可以直接在接收缓冲区中解密。HTTP/1.1 服务端可以就地解析
完整的请求头，HTTP/2 也可以直接处理已认证的数据。

### 协商参数

从 1.5.0 起，`stream`、`session` 和 `handshake13` 提供
`std::optional<tls::negotiated_parameters> negotiated() const noexcept`。
握手成功前及对象移出后返回空值。正常交换 `close_notify` 或调用 `stream::close()` 后仍可查询。
返回值独立持有所有字段。[QUIC 连接](../quic/README.zh.md) 也通过 `quic::connection_base::negotiated()` 提供相同的结果。

| 字段 | 含义 |
|:--|:--|
| `version` | 实际协商的 `protocol_version::tls12` 或 `protocol_version::tls13`，自动选择版本时也返回具体版本。 |
| `cipher_suite` | 类型为 `std::uint16_t` 的 IANA 密码套件编号。例如 `tls::cipher_suite_name(0xc02b)` 返回 `"TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256"`。未知编号返回空的 `std::string_view`。 |
| `group` | 最终选中的 `crypto::named_group`，包括 HelloRetryRequest 之后的选择。TLS 1.2 恢复时跳过密钥交换，字段为空。TLS 1.3 恢复时仍返回协商组。 |
| `peer_signature` | 对端在初始握手中使用的签名方案 `crypto::signature_scheme`。恢复连接时为空。客户端未发送证书时，服务端看到的该字段也为空。握手后的客户端认证不会更改此值。 |

通过 `peer_verified()` 确认配置的验证策略是否已认证对端。

### 自定义传输层

构造时可传入任意自有的 `byte_stream`。`pre_read`（`std::span<const std::byte>`，构造时复制）是已从该传输读取的 TLS 记录字节。
要求串行 I/O 的适配器可声明 `supports_concurrent_io() const noexcept` 并返回 false。
自定义传输可提供 `close_gracefully(std::chrono::milliseconds)`，在 TLS 关闭后执行清理，参数为剩余的逗留时间。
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
std::optional<std::vector<std::byte>> record;
while ((record = co_await secure.read_record()) && !is_switch(*record))
{
    handle(*record);
}
auto [socket, unread] = co_await secure.detach();
```

### 逐个方向离开 TLS

XTLS Vision 分别切换两个方向：读方向在对端位于某条记录末尾的 "direct" 命令之后改读原始字节，而写方向可能还要
再发送一条加密记录，之后才改写原始字节。服务端通常先切换读方向。基于 TCP 或自定义传输的 TLS 1.3 流用以下四个
调用完成切换：

```cpp
task<std::vector<std::byte>> leave_read();
task<std::size_t> read_raw(std::span<std::byte> buffer);
task<void> leave_write();
task<void> write_raw(std::span<const std::byte> data);
```

`leave_read()` 要求握手已完成、没有其他读操作，且没有尚未读取的已解密明文。与 `detach()` 一样，从对端可能切换
的位置起用 `read_record()` 读取。它不写入任何数据，并按线上顺序返回已从传输读取但 TLS 尚未处理的全部字节，即
对端原始字节的开头部分。先使用这些字节，再调用 `read_raw()`；后者像传输自己的 `read_some` 一样读取传输，流结束
时返回 0。与 TLS 读一样（见[错误与操作限制](#错误与操作限制)），在 TCP 或普通 SOCKS5 隧道上，等待输入时被取消的
`read_raw()` 可以重试而不丢失数据；其他失败会关闭流。

`leave_write()` 要求握手已完成、没有其他写操作，且尚未发送 `close_notify`。它不写入任何数据，之后
`write_raw()` 把每个字节直接写入传输，排在读操作已排队的记录之后。此后流不再发送任何 TLS 记录：
`shutdown_write()` 改为半关闭传输（TCP FIN），不再发送 `close_notify`；之后 `write_raw()` 抛出
`std::system_error(std::errc::broken_pipe)`。

尚未离开的方向照常工作，即使另一方向已在传输原始字节。在 TCP 或其他支持并发 I/O 的传输上，一次读和一次写仍可
重叠，任一方向的切换也可以在另一方向有操作进行时发生；在串行 I/O 的传输上，切换与其他操作一样，在另一方向忙碌时
抛出 `std::logic_error`。对端请求的 KeyUpdate 照常在下一条加密记录之前回应。写方向离开后不再回应：该回应只需在下一条
应用记录之前发送，因此之后到达的请求型 KeyUpdate 照常处理但不回应，`leave_write()` 时尚未发送的回应被丢弃。
`leave_write()` 之后到达的握手后 CertificateRequest 无法回应，读操作以 `std::errc::protocol_error` 失败，且不
发送告警。`leave_read()` 之后，对端的 KeyUpdate、NewSessionTicket 或 `close_notify` 都会成为原始字节：调用方的
协议必须在对端切换的位置切换。`request_client_certificate()` 要求两个方向都仍在 TLS 中。

`leave_read()` 之后的 TLS 读和 `leave_write()` 之后的 TLS 写抛出 `std::logic_error`；切换前的原始 I/O、重复
切换，以及该方向有操作进行时切换，同样如此。TLS 1.2 抛出
`std::system_error(std::errc::operation_not_supported)`，流仍可使用；QUIC 流不适用。`close()` 同样不发送
`close_notify`。任一方向切换后，`close_gracefully(linger)` 仅在写方向仍在加密时发送 `close_notify`，不等待对端
的 `close_notify`，并在逗留时间内优雅关闭传输：TCP 传输按 `tcp::stream::close_gracefully` 的方式（FIN，然后
丢弃输入直到 EOF），自定义传输通过它自己的 `close_gracefully`。若 `shutdown_write()` 已发送 FIN，则在任何传输上
都以同样方式丢弃输入直到 EOF，以免带着未读输入关闭时重置连接、丢失仍在排队发往对端的字节。任一方向切换后 `detach()` 仍然可用；
`leave_read()` 之后，其 `unread` 为空。

```cpp
// 服务端：客户端的 "direct" 命令结束了切换其上行方向的那条记录。
std::optional<std::vector<std::byte>> record;
while ((record = co_await secure.read_record()) && !ends_with_direct(*record))
{
    forward(*record);
}
auto raw = co_await secure.leave_read();   // 客户端的第一批原始字节
// ……稍后，下行方向的最后一条加密记录，然后是原始字节。
co_await secure.write_all(direct_block);
co_await secure.leave_write();
co_await secure.write_raw(payload);
```

PACE 不提供导出记录层状态（密码套件、流量密钥和序列号）的替代方案：在流之外继续记录层会把密钥交到调用方手中，
并重复实现 KeyUpdate、填充和告警处理；而上述两个切换调用让密钥始终留在 PACE 内部。

## 函数

```cpp
task<stream> connect(io_context& io, config configuration, tcp::endpoint endpoint, std::string peer_name);
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
task<stream> accept(tcp::stream transport, config configuration);
task<std::vector<std::byte>> async_exchange(tcp::endpoint peer, std::string expected_name,
                                            std::span<const std::byte> request, std::size_t reply_size,
                                            client_options options = {});
[[nodiscard]] std::vector<std::byte> exchange(tcp::endpoint peer, std::string expected_name,
                                              std::span<const std::byte> request, std::size_t reply_size,
                                              blocking_options wait = {}, client_options options = {});
```

第一个 `connect` 持有自己的配置。第二个在当前运行的上下文上验证 `expected_name`，可用
`{.tls = &configuration}` 传入自定义设置，该配置必须在 task 结束前保持有效；为空时使用系统信任根。服务端拒绝 ECH
并认证了重试配置时，两个重载都会用这些配置在新连接上重试一次，不使用会话恢复和早期数据。`accept` 持有所接受的
传输流及其配置，因此 task 可以保存或派生执行。`async_exchange` 在返回前复制 `request`。两种 exchange 调用用同一
预算覆盖 TCP 建连、TLS 握手、请求、定长应答及关闭：协程形式使用它所在的操作边界（`pace::with_deadline`），阻塞形式使用 `wait`，
默认总预算为 30 秒。`max_reply_size` 默认为 1 MiB。在启用 PROXY 协议的监听器上，TCP 传输的头部读取之前，
`stream.remote_endpoint()` 会抛出 `std::logic_error`，与 [`tcp::stream::remote_endpoint()`](../net/tcp.zh.md#proxy-协议)
相同。

启用代理模块后，用支持代理的 `connect` 重载传入 `{.proxy = chain}`，再用 `chain.trust` 单独配置
HTTPS 代理跳点的信任根。[代理参考](../proxy/README.zh.md)

## 错误与操作限制

`tls::session` 和 `tls::stream` 在处理握手或后续记录时遇到失败告警，会抛出 `tls::alert_error`。
它继承 `std::system_error`，错误码仍是 `std::errc::protocol_error`。如果要读取详细信息，请先捕获这个子类。
`description()` 返回 [TLS 告警值](https://www.iana.org/assignments/tls-parameters/tls-parameters.xhtml#tls-parameters-6)
`tls::alert`，未知值也保留原始字节，可用 `static_cast<std::uint8_t>(error.description())` 读取。
`from_peer()` 为真表示对端发来了该告警。握手完成前它可能尚未经过认证，只能用作诊断提示。
本地证书校验失败对应 `alert::bad_certificate`，`from_peer()` 为假。TLS 1.3 服务端拒绝未提供证书的客户端时，
客户端可能在握手后的第一次读取才收到 `alert::certificate_required`。

直接使用 `session` 时，失败后调用一次 `take_pending_alert()`，按顺序发送返回的非空记录。
对端的失败告警不会触发回送。正常的 `close_notify` 仍结束读取。缺少告警的传输层 EOF 属于截断错误，
不会抛出 `alert_error`。`ech_retry_error` 仍单独报告通过认证的 ECH 重试配置。

所有操作均在传输流所属的上下文执行。通过 TCP 或明文 SOCKS5 隧道等待密文时，可以取消读取并重试，数据不会丢失。
使用其他传输时，如果被取消的读取可能已消费密文，TLS 会关闭流。取消写操作会关闭流，因为 TLS 记录的一部分可能已经发送。同一方向的操作重叠、使用已移出的流或在握手前读写，均会抛出
`std::logic_error`。握手与完整关闭需要独占访问。`close_gracefully` 默认限时 100 毫秒。
可以使用截止时间限制握手。

TLS 协议错误（包括 `shutdown_write` 后继续写入）会使操作失败，可能同时关闭流，并抛出
`std::system_error`，错误码为 `std::errc::protocol_error`。交给 `parse_client_hello`、`inspect_client_hello` 或
`serve_ech_frontend` 的 ClientHello 格式错误时也是如此，因为这些字节来自对端。ECH 被拒绝且服务端提供了经过认证的
重试配置时，抛出错误码相同的 `std::system_error` 子类 `tls::ech_retry_error`（见 [ECH](#ech)）。非法 SNI 名称、无效的 ALPN 列表、
CA 验证时未指定对端名称等参数错误会抛出 `std::invalid_argument`。在已关闭的传输上操作会抛出
`std::system_error`，错误码为 `std::errc::bad_file_descriptor`。
[截止时间与取消](../runtime/structured-concurrency.zh.md)

TLS 1.2 AES-GCM 每个发送密钥最多保护 ⌊2^24.5⌋ 条记录，包括最后的 `close_notify`。
达到上限前，流会发送该警报，并以 `std::system_error(std::errc::value_too_large)` 拒绝应用写入。
直接使用 `session` 时，由调用方发送 `take_pending_alert()` 返回的警报。TLS 1.3 则在达到 AES-GCM
密钥用量上限前发送 KeyUpdate。
[RFC 9325 §4.4](https://www.rfc-editor.org/rfc/rfc9325.html#section-4.4)

与 BoringSSL 和 OpenSSL 一样，对端连续发送超过 32 条空记录或兼容性 ChangeCipherSpec 记录，或在两次应用数据之间
发送超过 32 个 KeyUpdate 时（本端请求更新后，对端的应答重新开始计数），握手或连接以 `unexpected_message` 失败。

## 会话恢复、早期数据与 ECH

同一会话恢复域的服务端连接共享一个 `ticket_keys` 实例。客户端通过 `on_ticket` 缓存票据，再通过 `resume`
传入适用的票据。双方都设置 `max_early_data` 才能使用 0-RTT。字节流上的 TLS 服务端只为 `http/1.1` 通告和
接受早期数据。串行读写的流传输禁用早期数据。QUIC 使用自己的应用策略。服务端检查票据作用域、有效期和单次使用，
也可通过 `accept_early_data` 原子地查询密钥环之外的防重放存储。单次使用由 ±10 秒的票据年龄检查和最近使用票据的记录共同
保证（RFC 8446 §8.2–8.3）：票据只记录到其 ClientHello 的重放无法通过年龄检查为止，最长 20 秒，此后客户端可以再次
用同一票据发送早期数据。记录最多容纳 65,536 个票据；记录已满时服务端拒绝早期数据，代价只是失去 0-RTT。

密钥环接受早期数据之后才调用 `accept_early_data`，参数是票据的 SHA-256（32 字节，仅在调用期间有效）和一个
`std::chrono::system_clock::time_point`：该重放窗口在挂钟时间上的终点，最多 20 秒之后，而不是票据的过期时间。
回调应原子地把摘要记录到该时刻并返回 true；摘要已有记录或无法记录时返回 false，握手继续但不接受早期数据。
回调抛出异常时握手失败。

```cpp
server.accept_early_data = [&store](std::span<const std::byte> ticket_digest,
                                    std::chrono::system_clock::time_point replay_until) {
    return store.insert_if_absent(ticket_digest, replay_until); // one atomic operation
};
```

同一对端名称和验证策略下，票据、证书链和 OCSP 响应均有效期间可复用已认证的证书链。
PACE 每条连接都会重新执行 `verify_peer`。缓存证书验证失败时，客户端会放弃 PSK，继续完整握手。
设置 `verify_validity_period = false` 时，证书链的有效期不限制会话恢复。

客户端调用流的 `handshake_with_early_data(peer_name, bytes)`，在票据允许时把整个缓冲区作为 0-RTT 发送，并返回是否
已发送全部字节且服务端接受了早期数据；返回 false 时，在握手后再发送该缓冲区。task 完成前缓冲区一直被借用。
服务端通过 `take_early_data()` 单独取出已接受的数据。HTTP/1 客户端调用
`http1::async_fetch(io, config, endpoint, peer_name, request)` 在 `config.max_early_data` 非零时可让 GET、HEAD 和
OPTIONS 使用 0-RTT，直连请求收到 425 后会用 1-RTT 重试一次。HTTP/1 与 HTTP/3 服务端设置 `request.early_data`，
其他 HTTP 方法出现在早期数据中时返回 425。反向代理转发 `Early-Data: 1`。QUIC 应用可用
`connection::connect_early` 发送可安全重放的数据。

### 会话票据

客户端通过 `on_ticket` 以 `std::shared_ptr<const session_ticket>` 收到每张票据，再通过 `resume` 重新提供。
票据内容不透明，只有 PACE 的握手会读取。各个副本相互独立，每个副本在销毁时都会清除其中的密钥。已移出的票据只能
销毁或被赋值，其访问器此时返回空值。可以用这些访问器为连接挑选票据：

| `session_ticket` 成员 | 返回值 |
|:--|:--|
| `peer_name()` | 收到票据时服务端通过认证所用的名称 |
| `alpn()` | 收到票据的连接所协商的 ALPN 协议，没有时为空的 `std::string_view` |
| `lifetime()` | 服务端授予的有效期（`std::chrono::seconds`），从收到票据时起算 |
| `max_early_data()` | 服务端对这张票据接受的最大早期数据量；不接受时为 0 |

服务端用通过 `config::tickets` 设置的 `ticket_keys` 密钥环加密和解密票据。它不可复制，可在多个线程中使用。
每代密钥分别复用 AES-GCM 加密和解密上下文来处理票据。
`ticket_keys(ttl)` 设置票据有效期，默认一小时；`ttl` 必须为正且不超过七天，否则构造函数抛出
`std::invalid_argument`。`rotate()` 启用新密钥，用上一个密钥加密的票据在下次轮换之前仍可解密。`lifetime()` 返回构造时
给出的 `ttl`。有效期从一串恢复所源自的完整握手起算：在恢复的连接上签发的票据只获得剩余的有效期，
并以整秒公布该剩余值；剩余不足一秒时不再签发票据（TLS 1.2 服务端则不再承诺票据），因此反复恢复不会推迟
下一次完整握手（RFC 8446 第 4.6.1 节）。当前密钥用满一个票据有效期后，密钥环自动启用新密钥，因此加上上一个
密钥，每张票据在整个有效期内都能解密；
一个密钥加密 2^36 张票据后也会被替换，这使 AES-GCM 保持在其机密性界限之内，而只有连续七天每秒签发超过 110,000 张
票据的密钥环才会达到这个数量。密钥环还会记住每张已被接受早期数据的票据，直到其 ClientHello 的重放无法再通过票据年龄
检查为止（最长 20 秒），在此之前拒绝该票据的早期数据：同一个 ClientHello 的早期数据在一个密钥环中只被接受一次，
同一票据只有在该窗口之后的新 ClientHello 中才能再次携带早期数据。

```cpp
server.tickets = std::make_shared<pace::tls::ticket_keys>(std::chrono::hours(12));

client.on_ticket = [&cache](std::shared_ptr<const pace::tls::session_ticket> ticket) {
    cache.store(std::string(ticket->peer_name()), std::move(ticket)); // may run on any reactor
};
client.resume = cache.find("api.example.com");
```

### ECH

客户端通过 `ech_configs` 设置二进制 ECHConfigList。共享模式服务端设置 `decryption_keys`。服务端拒绝 ECH 并发送
以其公开名称认证的重试配置时，客户端握手抛出 `tls::ech_retry_error`。它派生自 `std::system_error`，错误码为
`std::errc::protocol_error`，`retry_configs()` 返回服务端的 ECHConfigList。两个 `tls::connect` 重载都会捕获它，
以 `retry_configs()` 作为 `ech_configs` 在新连接上重试一次，不使用会话恢复和早期数据。自行管理传输的应用也照此处理：
用新配置重试一次。

分离模式下，`serve_ech_frontend(client, keys, route, options, hello_timeout)` 解密 `client` 上的 ClientHello，把 ClientHelloInner
转发给由 `route` 选择的后端，然后按 `options` 原样转发两个方向的数据，并返回 `relay_result`。前端从不终结 TLS。
`Route` 必须能以 `const ech_route&` 调用；它只调用一次，返回 task 或其他可等待对象，产出一个已连接的字节流。
解密成功时 `ech_route::server_name` 是内层名称，否则是外层名称；`ech_route::ech_accepted` 表示后端是否收到
ClientHelloInner。解密失败时，后端看到原始 ClientHello；后端在此以公开名称提供服务，客户端就能收到重试配置。
收到 HelloRetryRequest 后继续使用同一个 ECH 解密上下文。作为防范慢速客户端的服务端策略，ClientHello 交换
（包括 route 调用）受 `hello_timeout` 限制，类型为 `std::chrono::milliseconds`，默认 5 秒；超时时抛出
`std::system_error(std::errc::timed_out)`，非正值抛出 `std::invalid_argument`。外层边界的截止时间和取消同样生效。ClientHello 或后端应答格式错误时抛出
`std::system_error(std::errc::protocol_error)`。两个流都属于当前运行的上下文。只有信任前端的后端才能启用
`ech_backend`，且只用于来自该前端的连接。

### 服务端 ECH 密钥

```cpp
std::array<std::byte, 32> private_key = load_x25519_private_key();
auto key = std::make_shared<const pace::tls::ech_key>(1, "public.example", 0, private_key);
pace::tls::ech_keys keys{key};
server.decryption_keys = keys;                         // shared mode
auto published = pace::tls::ech_config_list(keys);     // the ech parameter of the HTTPS DNS record
```

| 名称 | 用途 |
|:--|:--|
| `ech_key(id, public_name, maximum_name_length, private_key)` | 新建 X25519 ECHConfig：配置 ID 为 `id`，外层 SNI 为 `public_name`（面向客户端的服务端能够认证的 DNS 名称），`maximum_name_length` 是 RFC 9849 的填充提示（0 表示由客户端决定）。它提供 HKDF-SHA256 与 AES-128-GCM、ChaCha20-Poly1305 的组合。公开名称或私钥无效时抛出 `std::invalid_argument` |
| `ech_key(encoded, private_key)` | 按分发时的原样导入预先配置的 ECHConfig，并校验其 X25519 公钥。公钥与 `private_key` 不匹配时抛出 `std::invalid_argument` |
| `ech_key::encoded()` | 序列化的 ECHConfig，在密钥存活期间有效 |
| `ech_keys` | `std::vector<std::shared_ptr<const ech_key>>`，服务端或前端用于解密的密钥。重试配置通告的是第一个密钥的配置 |
| `ech_config_list(keys)` | 按顺序由 `keys` 组成的 ECHConfigList，即发布到 DNS 的形式 |
| `ech_frontend(keys)` | 单条连接上分离模式 ECH 的面向客户端一半，供自行转发的前端使用。HelloRetryRequest 交换完成之前请保留它，因为第二个 ClientHello 要用同一个 HPKE 上下文解密 |
| `ech_frontend::open(client_hello)` | 完整的 ClientHelloInner 握手消息；ClientHello 没有提供任何密钥能解密的 ECH 时为 `std::nullopt`。ECH 扩展格式错误时抛出 `std::system_error(std::errc::protocol_error)` |

`ech_key` 既不可复制也不可移动，请通过 `ech_keys` 共享。

## 与 I/O 分离的 session 和握手

`tls::session` 提供与 I/O 分离的记录层。`handshake13` 为 QUIC 等传输提供握手帧和流量密钥。两者都按值接收配置。
它们的工厂函数：

```cpp
class session
{
public:
    [[nodiscard]] static session client(config configuration, std::string peer_name);
    [[nodiscard]] static session server(config configuration);
    // ...
};

class handshake13
{
public:
    using transport_parameters_callback = std::function<std::vector<std::byte>(std::span<const std::byte>)>;

    // TLS 1.3 over TCP.
    [[nodiscard]] static handshake13 client(config configuration, std::string peer_name);
    [[nodiscard]] static handshake13 server(config configuration);
    // QUIC.
    [[nodiscard]] static handshake13 client(config configuration, std::string peer_name,
                                            std::vector<std::byte> quic_parameters);
    [[nodiscard]] static handshake13 server(config configuration, std::vector<std::byte> quic_parameters,
                                            transport_parameters_callback negotiate = {},
                                            std::function<std::vector<std::byte>()> issued_ticket_parameters = {});
    // ...
};
```

QUIC 客户端把 `quic_parameters`（对 TLS 不透明，可以为空）作为 quic_transport_parameters 扩展发送。在 QUIC 服务端上，
`quic_parameters` 确定其票据的作用域；未设置 `negotiate` 时直接发送，设置了 `negotiate` 时，由它接收客户端的参数并
返回服务端的参数。兼容的 QUIC 版本切换可能在选定 PSK 之后改变新签发票据的作用域；设置了 `issued_ticket_parameters`
时由它返回该作用域。`received_quic_parameters()` 和 `peer_quic_parameters()` 报告对端的参数，在 Finished 之前
应视为暂定值。

`session` 和 `handshake13` 的每个输出都标有 `[[nodiscard]]`。返回的每个记录缓冲区都要按顺序发送：丢掉任何一个都会
使连接失去同步。`selected_protocol()` 返回协商的 ALPN 协议，没有时为空视图，与 `stream` 相同。`hello_retried()`
报告握手是否经历了 HelloRetryRequest。`session::write_early` 超出 `early_write_capacity()` 时抛出
`std::invalid_argument`。访问器返回的视图在对象下次修改、移动或销毁之前有效。已移出的 `session` 或 `handshake13`
只能销毁或被赋值；已移出 session 的 const 访问器报告“未连接”和空值。

`session::receive_record(ciphertext)` 每次至多处理一条记录，并在 `session_output::consumed` 中报告用掉的输入；
不足一条完整记录的输入会被缓存，也计为已消耗。`application_record` 表示本次调用是否处理完一条应用数据记录。
`session::detach()` 返回 `detached_session`，其中 `outbound` 是会话仍会发送的记录（例如对方请求的 KeyUpdate
响应，切换到原始字节的调用方通常直接丢弃），`unread` 是已缓存的密文。
之后对该会话的任何操作都会抛出 `std::logic_error`。
服务端 session 用 `post_handshake_auth_available()`、`request_client_certificate(policy)` 和
`client_certificate_pending()` 进行[握手后客户端认证](#握手后客户端认证)。
协议及对端检查见[互通清单](../../../tests/interop/peers.json)。
[第 10 章](../../tutorial/10-tls-and-dns.zh.md)提供了使用测试证书的完整回环示例。
