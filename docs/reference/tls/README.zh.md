<!-- source-hash: 81860a431023 -->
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

- **信任根。** 客户端验证证书链和预期的 DNS 名称或 IP 地址。`trust` 为空时使用首次访问时加载的共享系统信任根，
  其来源见[平台信任根](#平台信任根)。
  若只信任应用提供的根证书，将 `trust` 初始化为 `std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)`。
  `load_verify_file(config, path)` 和 `load_verify_pem(config, pem)` 扩充当前信任库，`trust` 为空时保留系统信任根。
  调用返回后即可释放 PEM 输入。空输入或混有其他内容的 PEM 会抛出 `std::invalid_argument`。
- **验证。** 可设置 `certificate_pin`、`spki_pin` 或 `verify_peer` 之一，替代 CA 验证。
  pin 的值是叶证书 DER 或其 DER SubjectPublicKeyInfo 的 SHA-256 摘要；
  `crypto::spki_sha256(certificate)` 计算 `spki_pin` 的值。
  `verify_peer` 接收对端提供的 DER 证书链，叶证书在前。回调返回 false 或抛出异常时拒绝握手。
  提供了 DNS 名称或 IP 地址时，pin 与回调模式也会核对名称。只依赖 pin 或回调时，可传入空的对端名称。
  `insecure_skip_verify = true` 关闭证书和名称验证。
  两种密码学提供方均要求证书签名至少达到 112 位安全强度，RSA、DSA 和 DH 密钥至少为 2048 位，
  EC 密钥至少为 224 位。签名强度要求豁免信任锚的自签名，适用于服务端、客户端和 OCSP 响应签名者的证书链。
- **OCSP。** 设置 `request_ocsp` 后，客户端请求服务端附带 OCSP 响应，并在收到时验证。
  使用 pin 或回调验证时，服务端如附带响应，须在证书链中提供叶证书的签发者。
  响应显示证书已吊销、响应已过期或响应认证失败时，握手失败。OCSP 要求启用对端验证。
- **身份凭据。** `use_certificate_chain(config, chain, key)` 加载叶证书在前的 PEM 证书链及匹配的未加密私钥。
  文件不可读时抛出带有操作系统错误码的 `std::system_error`；PEM 块无效或密钥不匹配时抛出
  `std::invalid_argument`。加载失败时保留原有凭据。也可直接设置 `identity`，其中可以包含外部密钥签名回调。
  `select_identity` 接收已认证的 ECH 内层 ClientHello 或普通的 ClientHello。
- **ALPN。** `alpn` 按优先级列出协议。服务端按自己的顺序选择客户端也提供的第一个协议。
  空列表关闭 ALPN。双方都提供列表但没有交集时握手失败。每个标识符可占 1–255 字节，编码后的列表最多 65535 字节。
- **协议。** 默认协商 TLS 1.2 或 1.3，TLS 1.3 优先使用混合组 X25519MLKEM768。设置 `hybrid = false` 可使用经典组。
  `version` 可限制 TCP 的 TLS 版本，QUIC 使用 TLS 1.3。`record_size_limit` 限制入站记录保护后的明文长度。
  `certificate_compression` 包配置以逗号分隔列出要构建的 TLS 1.3 证书压缩编解码器，例如 `"brotli,zlib"` 或
  `"zlib,brotli,zstd"`。客户端提供其中全部编解码器并能解压任意一种；服务端使用列表中客户端也提供的第一个编解码器
  压缩证书。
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
添加的根（例如 `load_verify_file` 加载的根）验证证书链。这些根都无法锚定证书链时，PACE 将证书链交给
`SecTrustEvaluateWithError`，使用针对对端名称的 SSL 策略，并禁止联网获取，因此握手不会等待吊销信息或中间证书的下载。
在平台返回的路径上，PACE 随后像对待自身信任根一样检查对端名称、密钥与签名强度以及附带的 OCSP 响应。
`trust_store(trust_roots::none)` 从不咨询平台。

在 **Android** 上，PACE 读取 `/apex/com.android.conscrypt/cacerts`（Android 14 及以后）或
`/system/etc/security/cacerts`，并去掉 `/data/misc/user/<user>/cacerts-removed` 中的证书（用户在设置中停用的系统 CA），
其中 `<user>` 是进程所属的 Android 用户。与 Android 对目标 API 级别 24 及以上应用的默认行为一致，用户安装的 CA 不受信任。
`SSL_CERT_FILE` 和 `SSL_CERT_DIR` 会覆盖这一查找。PACE 不读取应用的网络安全配置（Network Security Configuration）；
需要信任用户 CA 的应用可用 `load_verify_file` 或 `with_roots` 自行加入。

找不到任何平台信任根时，首次使用系统信任库会抛出带 `std::errc::no_such_file_or_directory` 的 `std::system_error`。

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
密码套件和 key share 的借用视图。二进制字段（`raw_message`、`session_id` 以及每个 key share 的 `key_exchange`）为
`std::span<const std::byte>`；SNI 和 ALPN 名称为 `std::string_view`。`parse_client_hello(message)` 解析以
`std::span<const std::byte>` 给出的完整握手帧。回调抛出异常时拒绝握手。

| `client_hello_action` | 行为 |
|:--|:--|
| `proceed()` | 按常规 SNI 策略继续 |
| `select(config)` | 保存并使用所选配置的快照，跳过 SNI 表 |
| `reject()` | 发送致命握手告警 |
| `handoff()` | 暂停握手，供 `handshake_with_handoff<Transport>()` 接管，此时尚未发送 TLS 数据 |

接管结果包含原始传输流和一个 `std::vector<std::byte>`，其中是此前读取的全部字节，包括构造参数中传入的前缀。
在另一条流上继续 TLS 握手时，将这些字节作为 `pre_read` 传入。
应用自行借用传输并检查 ClientHello 时，可使用 `inspect_client_hello`。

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
- key share 的组不在 supported_groups 中或 PACE 未实现，或者模板提供了 `hybrid = false` 或
  `key_exchange_group` 所禁用的组；
- 没有 PACE 支持的 TLS 1.3 密码套件、签名方案或组，或者模板未包含 `tls13_cipher`；
- supported_versions 未包含 TLS 1.3，或者 `version` 允许 TLS 1.2 时未包含 TLS 1.2；允许 TLS 1.2 时模板还必须
  能够协商它（extended_master_secret、renegotiation_info，以及 PACE 支持的 TLS 1.2 套件和组）；
- 配置使用了 SNI、ALPN、`record_size_limit`、`request_ocsp` 或 `ech_configs`，而模板没有对应位置；记录大小限制
  不一致；或者模板的 `alpn` 条目列出了协议而 `config.alpn` 为空；
- compress_certificate 提供了构建无法解压的编解码器，或者 psk_key_exchange_modes 提供了 psk_ke（0）却没有
  psk_dhe_ke（1）；
- pre_shared_key 不在最后，或者模板列出了 cookie、QUIC 传输参数或 ECH outer extensions；
- 配置用于 QUIC 或 `version = tls12`。QUIC 的 ClientHello 遵循 RFC 9001，不带会话 ID。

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
compress_certificate 时为 `unexpected_message`），无法解压时以 `bad_certificate` 失败。

使用 ECH 时，内层 ClientHello 与 BoringSSL 一样只提供 TLS 1.3：去掉 TLS 1.2 密码套件和版本，以及
extended_master_secret、renegotiation_info、ec_point_formats 和 session_ticket。外层 ClientHello 按同一模板
生成，带公开名称和真实 ECH 载荷，因此与 PACE 自己的外层 ClientHello 不同，它像 Chrome 一样携带 ALPN 列表。

### 定稿 ClientHello

无论是否使用模板，`finalize_client_hello` 都会在 TCP 客户端每个 ClientHello 的 key share 生成之后、消息进入
transcript 并发送之前运行。HelloRetryRequest 之后会带着新的 key share 再次运行。用于 QUIC 或设置了
`version = tls12` 的配置在创建客户端时抛出 `std::invalid_argument`。`client_hello_builder` 在调用期间有效：

```cpp
std::span<const std::byte, 32> random() const noexcept;
std::span<const std::byte> session_id() const noexcept;
std::span<std::byte, 32> mutable_random();         // not after a HelloRetryRequest
std::span<std::byte> mutable_session_id();         // not after a HelloRetryRequest
void resize_session_id(std::size_t size);          // at most 32 bytes; new bytes are zero; not after a retry
bool hello_retry() const noexcept;
std::vector<crypto::named_group> key_share_groups() const;
std::vector<std::byte> key_share(crypto::named_group group) const;
crypto::secret_buffer ephemeral_private_key(crypto::named_group group) const;
std::vector<std::byte> serialized_without_session_id() const;
```

对 random 和会话 ID 的修改会进入 transcript 和发出的消息。RFC 8446 要求 HelloRetryRequest 之后的第二个
ClientHello 重复第一个 ClientHello 的 random 和会话 ID，因此 `hello_retry()` 为 true 时，`mutable_random`、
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
    if (hello.hello_retry()) {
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

构造时可传入任意自有的 `byte_stream`。`pre_read`（`std::span<const std::byte>`，构造时复制）是已从该传输读取的 TLS 记录字节。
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
std::optional<std::vector<std::byte>> record;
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
task<std::vector<std::byte>> async_exchange(tcp::endpoint peer, std::string expected_name,
                                            std::span<const std::byte> request, std::size_t reply_size,
                                            client_options options = {});
[[nodiscard]] std::vector<std::byte> exchange(tcp::endpoint peer, std::string expected_name,
                                              std::span<const std::byte> request, std::size_t reply_size,
                                              blocking_options wait = {}, client_options options = {});
```

`connect` 在当前运行的上下文上验证 `expected_name`，可用 `{.tls = &configuration}` 传入自定义设置。
`accept` 持有所接受的传输流，并在 task 结束前借用配置。两种 exchange 调用用同一预算覆盖 TCP 建连、
TLS 握手、请求、定长应答及关闭：协程形式使用它所在的操作边界（`pace::with_deadline`），阻塞形式使用 `wait`，
默认总预算为 30 秒。`max_reply_size` 默认为 1 MiB。在启用 PROXY 协议的监听器上，TCP 传输的头部读取之前，
`stream.remote_endpoint()` 会抛出 `std::logic_error`，与 [`tcp::stream::remote_endpoint()`](../net/tcp.zh.md#proxy-协议)
相同。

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
