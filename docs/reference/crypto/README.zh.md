<!-- source-hash: 34f0ae656665 -->
# 密码学

[English](README.md) · [参考](../README.zh.md)

`<pace/crypto.hpp>` 在 `pace::crypto` 中提供同步密码学原语。在 `pace` 包中设置 `tls = true` 即可使用此模块。
QUIC、HTTP/3 和源码构建的实验选项 `--webrtc=y` 也会启用它。`crypto = "openssl"`（OpenSSL 3.5）、`crypto = "openssl4"`（OpenSSL 4.0）和
`crypto = "aws-lc"` 提供相同的 API。使用具名模块时，
写作 `import pace.crypto;`。

| 头文件 | 内容 |
|:--|:--|
| `<pace/crypto.hpp>` | 下列全部内容 |
| `<pace/crypto/primitives.hpp>` | `secret_buffer`、`erase`、`constant_time_equal`、`random_bytes`、哈希、MAC、KDF、AEAD、AES 模式、QUIC 头部保护、`legacy` |
| `<pace/crypto/key_exchange.hpp>` | `key_exchange`、`named_group`、`exchange_result`、`ike_key_exchange`、`ike_group`、`x25519_public`、`x25519_shared` |
| `<pace/crypto/hpke.hpp>` | `hpke` |
| `<pace/crypto/certificates.hpp>` | `credentials`、`trust_store`、`trust_roots`、`certificate_chain`、`certificates_from_pem`、`matches_identity`、`spki_sha256`、`verify_signature`、`signature_scheme` |
| `<pace/crypto/ed25519.hpp>` | `ed25519_public`、`ed25519_sign`、`ed25519_verify` |
| `<pace/crypto/mldsa.hpp>` | `mldsa65_public`、`mldsa65_sign`、`mldsa65_verify`、`mldsa_signing`、`supports_mldsa65_signing` |

头文件中同样声明的 `crypto::provider_access` 是 TLS 和 QUIC 模块的实现支持，不属于 API。

## 提供方

`crypto` 包 config（源码构建中为 `--crypto=`）选择默认密码学原语、X.509 操作以及 PACE TLS 握手背后的库。构建第一次
需要时，xmake 会获取固定的版本。

| `crypto` | 库 | 适用场景 |
|:--|:--|:--|
| `"openssl"`（默认） | OpenSSL 3.5.7，长期支持版本 | 没有特别理由选择其他库时 |
| `"openssl4"` | OpenSSL 4.0.3 | 应用已经链接 OpenSSL 4，PACE 必须使用同一份 libcrypto。CI 只在 Linux 和 macOS 上测试它；在 Windows ARM64 上构建会拒绝它 |
| `"aws-lc"` | AWS-LC 5.12.0 | 在意握手的 CPU 开销时：在[横向对比](../../performance/comparisons.zh.md)中，每条连接（含使用 X25519 和 ECDSA 证书的完整 TLS 1.3 握手）在 AWS-LC 上耗费服务器 298 µs CPU，在 OpenSSL 上为 417 µs。此时 BLAKE2s 来自[内置](#内置第三方代码)的参考实现 |

## 类型和所有权

与 PACE 其他部分一样，二进制数据使用 `std::byte`。输入为 `std::span<const std::byte>`（定长的密钥、nonce 和种子为
`std::span<const std::byte, N>`），结果为 `std::vector<std::byte>` 或 `std::array<std::byte, N>`，用于存放报文、
摘要等普通字节数据。标签、口令等文本请通过 `<pace/net/buffer.hpp>` 的 `pace::as_bytes("text")` 传入。
`secret_buffer` 持有 HMAC、HKDF、PBKDF2、BLAKE3 密钥派生、TLS PRF、HPKE 导出以及 TLS、IKE 和 X25519 密钥交换的共享密钥。
它存放 `std::byte`，提供 `data()`、`size()`、`empty()` 和迭代访问。可直接将它传给 `std::span<const std::byte>` 参数，
也可用 `std::span(secret)` 获取可修改缓冲区的可写视图。

`resize(size)`、`clear()`、`assign(bytes)` 和复制赋值会擦除保留空间中不再使用的字节。
缓冲区增长时，新增字节初始化为零。销毁和重新分配时，整块存储会在释放前擦除。`secret_buffer` 可以复制，每个副本
在销毁时同样会被擦除。`secret_buffer` 的 `==` 所需时间只取决于两者的长度而与内容无关，因此把计算出的 MAC 或密钥与
收到的值比较时，不会泄露两者在哪里不同。`secret_allocator<T>` 是实现这种擦除的分配器；自己的容器需要存放秘密时
可以使用它（`std::vector<std::byte, secret_allocator<std::byte>>`）。

| 函数 | 作用 |
|:--|:--|
| `void erase(std::span<std::byte> data) noexcept` | 用编译器不会删除的方式把 `data` 写零，长度不变。也适用于普通存储中的密钥 |
| `bool constant_time_equal(std::span<const std::byte> left, std::span<const std::byte> right) noexcept` | 比较内容，所需时间只取决于长度；长度不同即不相等。比较任何秘密（例如收到的标签）时使用它 |
| `void random_bytes(std::span<std::byte> output)` | 用提供方的密码学安全随机数填满 `output`；提供方失败时抛出 `std::runtime_error` |

构造函数在调用期间读取或复制密钥；调用返回后，PACE 对象不再借用任何密钥或消息。

每个并发操作使用独立的上下文；同一个对象不能同时在两个线程中使用，不同对象之间互不影响。所有上下文类型
（`hash_context`、`hmac_context`、`aead`、`xchacha20_poly1305`、`aes_block`、`aes_cbc`、`legacy::aes_cfb128`、
`header_protection`、`key_exchange`、`ike_key_exchange`、`hpke`）都只能移动。被移走的上下文只能销毁或被赋值；
其他调用会抛出 `std::logic_error`。`hash_context` 和 `hmac_context` 可多次调用 `update(bytes)`，也可以传入空输入。
`finish()` 返回结果并消耗上下文。提供方的更新操作失败后，上下文也会失效。`hash_context::finish(output)` 则把摘要写入
`output`（其长度必须恰好等于摘要长度，否则抛出 `std::invalid_argument`），并为下一条消息重新开始上下文；`reset()` 丢弃
此前的输入。这样一个上下文可以逐条哈希消息，例如包变换对每个数据报计算的哈希，而无需分配结果或新的状态。
`digest(hash, message, output)` 是对应的单次形式；它在栈上计算 BLAKE2（使用 AWS-LC 时）和 BLAKE3。

用作密钥的输出（HMAC、HKDF、TLS 1.2 PRF、PBKDF2、BLAKE3 密钥派生、HPKE 导出以及密钥交换得到的共享密钥）是
`secret_buffer`。在线路上传输的 MAC 标签（`blake2s_mac_128`、`blake2s_mac_256`、`legacy::hmac_sha1`）和摘要是普通的
数组或 vector。凡是唯一作用就是返回值的函数都标记为 `[[nodiscard]]`，因此忽略验证结果或忘记调用 `finish()` 会产生警告。

## 哈希和密钥派生

| 操作 | API |
|:--|:--|
| 摘要长度和单次摘要 | `hash_size(hash)`（SHA-256 及其他 256 位哈希为 32，SHA-384 为 48，SHA-512 为 64）、`digest(hash, message)`、写入调用者存储的 `digest(hash, message, output)` |
| 增量摘要 | `hash_context(hash)`；`finish()`，或用 `finish(output)` 和 `reset()` 重复使用上下文 |
| HMAC | `hmac(hash, key, message)`、`hmac_context(hash, key)` |
| 常量时间 HMAC 验证 | `verify_hmac(hash, key, message, tag, expected_tag_size)` |
| RFC 5869 派生 | `hkdf_extract(hash, salt, input)`、`hkdf_expand(hash, secret, info, size)` |
| 使用 SHA-2 的 PBKDF2-HMAC | `pbkdf2(hash, password, salt, iterations, size)` |
| BLAKE2s 原生带密钥模式 | `blake2s_mac_128(key, message)`、`blake2s_mac_256(key, message)` |
| 常量时间 BLAKE2s 验证 | `verify_blake2s_mac_128(key, message, tag)`、`verify_blake2s_mac_256(key, message, tag)` |
| BLAKE3 密钥派生 | `blake3_derive_key(context, material, size)` |
| TLS 1.2 PRF（RFC 5246 第 5 节） | `tls12_prf(hash, secret, label, seed, size)` |

`hash` 可选 SHA-256、SHA-384、SHA-512、BLAKE2s-256、BLAKE2b-256 或输出 32 字节摘要的 BLAKE3。
每种算法均支持增量哈希、HMAC 和 HKDF。WireGuard 的 HKDF 使用 `hash::blake2s_256`。
BLAKE2s 原生带密钥模式接受 1 至 32 字节的密钥，并将 16 或 32 字节的摘要长度作为哈希参数。
PACE 的 HMAC-BLAKE3 使用 64 字节的压缩块和 32 字节的摘要。若协议规定使用 BLAKE3 的原生派生模式，
请调用 `blake3_derive_key`。`context` 是协议专用字符串，`size` 指定输出字节数。

HKDF 的 salt 或 info 可以为空，输出最多 255 个摘要块。对两个提供方，`hkdf_expand` 和
`legacy::hkdf_expand_sha1` 接受的 info 均不超过 32 KiB（32768 字节）。超限时抛出 `std::length_error`。
OpenSSL 的 SHA-2 扩展操作由其 HKDF 提供方执行。

从 1.5.0 起，`pbkdf2` 返回含 `size` 个字节的 `secret_buffer`。密码和盐均按字节传入，可以包含零字节。
支持 SHA-256、SHA-384 和 SHA-512。使用其他哈希、迭代次数超出 1 至 `INT_MAX` 或输出长度为零时抛出
`std::invalid_argument`。密码、盐或输出长度超过 `INT_MAX` 时抛出 `std::length_error`。旧版 SHA-1 接口行为保持不变。

此函数同步阻塞调用线程，应放在 I/O 线程之外运行。[SCRAM-SHA-256](https://www.rfc-editor.org/rfc/rfc7677.html#section-3)
等协议使用双方约定的迭代次数。用 PBKDF2-HMAC-SHA-256 存储密码时，
[OWASP 建议至少迭代 600,000 次](https://cheatsheetseries.owasp.org/cheatsheets/Password_Storage_Cheat_Sheet.html#pbkdf2)。

`tls12_prf` 接受 SHA-2 系列的 `hash`（其他哈希抛出 `std::invalid_argument`）和文本 `label`，以 `secret_buffer`
返回 `size` 字节（`size` 为 0 时为空）。OpenSSL 后端在一次派生调用中将标签和种子直接传给提供方的 TLS1-PRF 实现。

带密钥 BLAKE2s 的两个验证函数分别要求标签恰好为 16 或 32 字节。
验证 HMAC 时，用协议规定的长度作为预期标签长度。
验证会拒绝空标签，并将长度符合要求的完整标签与对应长度的 HMAC 前缀进行比较。

## 报文和分组密码

| 类型 | 密钥和数据 |
|:--|:--|
| `aead(cipher, direction, key)` | AES-128-GCM、AES-256-GCM 或 ChaCha20-Poly1305，密钥长 `key_size(cipher)` 字节（16、32 或 32）。`aead::nonce_size`（12）和 `aead::tag_size`（16） |
| `xchacha20_poly1305(direction, key)` | 32 字节密钥，`nonce_size`（24）和 `tag_size`（16） |
| `aes_block(direction, key)` | AES-128/192/256 ECB 置换，通过 `operator()(block)` 每次处理一个 16 字节分组 |
| `aes_cbc(direction, key)` | AES-128/192/256 CBC，通过 `crypt(iv, data)` 使用 16 字节 IV 原地处理完整分组 |

两种 AEAD 类型都提供 `seal(nonce, aad, packet)` 和 `[[nodiscard]] bool open(nonce, aad, packet)`。一个上下文只有一个方向：
在解密上下文上调用 `seal`、在加密上下文上调用 `open` 会抛出 `std::logic_error`。认证失败表现为 `open` 返回 `false`，
从不抛出异常。密钥长度错误时抛出 `std::invalid_argument`。在报文末尾预留 16 字节存放标签。用同一把密钥加密时，每次使用新的 nonce。报文短于标签时无法打开。对于含标签的报文，
认证失败会擦除整个报文。XChaCha20 的载荷（不含标签）和 AAD 大小各不得超过 `INT_MAX` 字节。
超过限制时会在调用提供方前抛出 `std::length_error`，报文保持原样。

AES-CBC 不处理填充和认证。用独立的 MAC 密钥验证协议规定的字节（包括 IV 和密文），验证通过后再解密并检查填充。
同一密钥下每次 CBC 加密都应使用按协议生成的新 IV，且该 IV 必须不可预测。
每次调用 `crypt` 都以传入的 IV 初始化链。参见[打开经过认证的 CBC 报文](../../guides/crypto-packets.zh.md)。

构造函数先接受方向，再接受密钥材料，与 `aead` 和 `xchacha20_poly1305` 一致。

### QUIC 头部保护

```cpp
class header_protection
{
public:
    header_protection(cipher algorithm, std::span<const std::byte> key);
    std::array<std::byte, 5> mask(std::span<const std::byte, 16> sample);
};
std::array<std::byte, 5> header_mask(cipher algorithm, std::span<const std::byte> key,
                                     std::span<const std::byte, 16> sample);
```

RFC 9001 第 5.4 节的头部保护：AES-GCM 系列使用 AES-ECB，ChaCha20-Poly1305 使用 ChaCha20，密钥长度为
`key_size(algorithm)` 字节（否则抛出 `std::invalid_argument`）。`mask(sample)` 对从包号之后四个字节开始的 16 字节样本
返回五个掩码字节；密钥只设置一次，因此每次调用只需一次分组运算。`header_mask` 是一次性形式。

## TLS 密钥交换和 X25519

```cpp
enum class named_group : std::uint16_t { p256 = 23, p384 = 24, x25519 = 29, x25519_mlkem768 = 0x11ec };
struct exchange_result { std::vector<std::byte> share; secret_buffer secret; };

class key_exchange
{
public:
    explicit key_exchange(named_group group);
    std::vector<std::byte> offer() const;
    secret_buffer finish(std::span<const std::byte> peer_share) const;
    static exchange_result accept(named_group group, std::span<const std::byte> peer_share);
};

std::array<std::byte, 32> x25519_public(std::span<const std::byte, 32> private_key);
secret_buffer x25519_shared(std::span<const std::byte, 32> private_key, std::span<const std::byte> public_key);
```

`named_group` 是 TLS NamedGroup 码点（RFC 8446 第 4.2.7 节）。`key_exchange(group)` 生成新的临时密钥；`offer()` 以 TLS
编码返回 KeyShareEntry 的 `key_exchange` 字节（32 字节 X25519 密钥、未压缩的 P-256 或 P-384 点，`x25519_mlkem768` 则为
1184 字节 ML-KEM-768 密钥后接 X25519 密钥）。`finish(peer_share)` 返回与对端条目的共享密钥。`accept(group, peer_share)`
一步完成响应方：`exchange_result::share` 是要发回的条目，`secret` 是共享密钥。对于 `x25519_mlkem768`，发起方的 offer 是
ML-KEM-768 封装密钥，响应方的 share 是 1088 字节密文，两者都后接 X25519 密钥。每次握手使用新的交换对象。

`x25519_public` 返回 32 字节私有标量对应的 RFC 7748 公钥，`x25519_shared` 返回与对端 32 字节公钥的 32 字节共享密钥。

无效的对端 share 或公钥（长度错误、不在曲线上，或使 X25519 结果全为零）会像其他对端输入一样抛出 `std::system_error`，
其错误码等于 `std::errc::protocol_error`。

## HPKE

```cpp
class hpke
{
public:
    static hpke sender(cipher algorithm, std::span<const std::byte> recipient_public, std::span<const std::byte> info);
    static hpke recipient(cipher algorithm, std::span<const std::byte, 32> private_key,
                          std::span<const std::byte> encapsulated, std::span<const std::byte> info);
    std::array<std::byte, 32> encapsulated_key() const;
    std::vector<std::byte> seal(std::span<const std::byte> aad, std::span<const std::byte> plaintext);
    std::optional<std::vector<std::byte>> open(std::span<const std::byte> aad, std::span<const std::byte> ciphertext);
    secret_buffer export_secret(std::span<const std::byte> context, std::size_t length) const;
};
```

只支持 RFC 9180 HPKE 的 base 模式，套件为 DHKEM(X25519, HKDF-SHA256)、HKDF-SHA256 以及 `cipher::aes_128_gcm` 或
`cipher::chacha20_poly1305`（`aes_256_gcm` 抛出 `std::invalid_argument`）。`sender` 向 32 字节 X25519 公钥封装；
随第一条消息发送 `encapsulated_key()`。`recipient` 用对应的私钥解封装。密钥无效（包括长度错误）时抛出
`std::system_error(protocol_error)`。

消息使用连续的序号。`seal` 返回密文后接 16 字节标签。`open` 返回明文，认证失败时返回空；失败的 `open` 不消耗序号，
因此下一条消息仍可打开。发送 2^96 - 1 条消息后，上下文抛出 `std::overflow_error`。`export_secret` 为 `context`
派生 `length` 字节（最多 255 × 32）。TLS 模块的 ECH 使用此类型。

```cpp
using namespace pace::crypto;
auto sender = hpke::sender(cipher::aes_128_gcm, recipient_public, pace::as_bytes("app info"));
const auto enc = sender.encapsulated_key();
const auto sealed = sender.seal({}, pace::as_bytes("hello"));

auto receiver = hpke::recipient(cipher::aes_128_gcm, recipient_private, enc, pace::as_bytes("app info"));
if (const auto plaintext = receiver.open({}, sealed))
{
    // *plaintext 中是 "hello"
}
```

## 证书和签名

```cpp
using certificate_chain = std::vector<std::vector<std::byte>>; // DER, leaf first
certificate_chain certificates_from_pem(std::string_view pem);
certificate_info inspect_certificate(std::span<const std::byte> certificate);
bool matches_identity(std::span<const std::byte> certificate, std::string_view name);
std::array<std::byte, 32> spki_sha256(std::span<const std::byte> certificate);
bool verify_signature(std::span<const std::byte> certificate, signature_scheme scheme,
                      std::span<const std::byte> message, std::span<const std::byte> signature);
```

从 1.5.0 起，`inspect_certificate` 读取一张 DER 证书并返回独立持有数据的 `certificate_info`。
读取元数据不会验证证书签名、证书链、名称或有效期。使用证书身份前，应检查
[TLS 连接](../tls/README.zh.md)的 `peer_verified()` 或使用 `trust_store` 验证证书链。

| 字段 | 内容 |
|:--|:--|
| `serial_number` | 按大端顺序排列的无符号字节，去除 DER 符号填充。 |
| `subject`、`issuer` | 经过转义的展示文本。授权时应比较已验证的备用名称或相应的 `subject_der`、`issuer_der` 字节。 |
| `dns_names`、`email_addresses`、`uris` | 各类使用者备用名称，按证书中出现的顺序排列。拒绝含 NUL、控制字符或非 ASCII 字节的值。 |
| `ip_addresses` | 每个地址含 4 或 16 个网络字节序的字节，无需网络模块。 |
| `not_before`、`not_after` | 使用 `std::chrono::sys_seconds` 表示的 UTC 时间，可表示公元 1 年的日期。 |
| `is_ca`、`extended_key_usages` | 基本约束中的 CA 标志和点分十进制扩展密钥用途 OID。缺少相关扩展时分别返回 false 或空向量。 |

输入格式错误、读取的扩展重复或格式错误时抛出 `std::invalid_argument`。

`certificates_from_pem` 仅接受由 CERTIFICATE 块组成的文本，并将其解析为 DER 证书。含有其他内容、某个块无法解析或没有证书时抛出
`std::invalid_argument`。`matches_identity` 判断 DER 证书是否对 `name` 有效：DNS 名称与使用者备用名称匹配，通配符只能
覆盖最左侧的整个标签（`*.example.com` 可以，`w*.example.com` 不行）；IPv4 或 IPv6 字面量与 IP 地址匹配。
两种密码学提供方都从不使用使用者的通用名称（CN）；`name` 为空、以点开头或含有 NUL 时不匹配任何证书。`spki_sha256`
返回证书 DER SubjectPublicKeyInfo 的 SHA-256，即 `tls::config::spki_pin` 需要的值。`verify_signature` 用证书公钥验证签名，
签名错误或密钥与方案不符时返回 `false`。`certificate` 参数必须是一张 DER 证书：为空或无法解析时抛出
`std::invalid_argument`；`verify_signature` 遇到公钥无法解码的证书时也抛出它。

`signature_scheme` 是 PACE 可以签名和验证的 TLS SignatureScheme 码点：`rsa_pkcs1_sha256`、`rsa_pkcs1_sha384`、
`ecdsa_p256_sha256`、`ecdsa_p384_sha384`、`rsa_pss_rsae_sha256`、`rsa_pss_rsae_sha384`、`ed25519`、`rsa_pss_pss_sha256`
和 `rsa_pss_pss_sha384`。

### 凭据

```cpp
class credentials
{
public:
    credentials(certificate_chain chain, std::span<const std::byte> private_key);
    credentials(certificate_chain chain, std::span<const std::byte> private_key, std::string password);
    using signing_callback = std::function<std::vector<std::byte>(signature_scheme, std::span<const std::byte>)>;
    credentials(certificate_chain chain, signing_callback sign);
    static std::shared_ptr<const credentials> self_signed_p256();
    static std::shared_ptr<const credentials> from_pem_files(const std::filesystem::path& chain,
                                                             const std::filesystem::path& key);
    const certificate_chain& chain() const noexcept;
    bool supports(signature_scheme scheme) const;
    std::vector<std::byte> sign(signature_scheme scheme, std::span<const std::byte> message) const;
};
```

`self_signed_p256()` 为每次调用生成新的 P-256 密钥和一天有效的自签名叶证书。适用于通过已认证信令交换证书指纹的 WebRTC 会话。

证书链（叶证书在前）以及证明持有叶证书密钥的手段。私钥可以是未加密的 PEM 或 DER；第二个构造函数接受加密的 PEM 私钥
（例如使用 PBES2 的 PKCS#8）及其口令，加载后擦除自己持有的口令副本（调用方的字符串由调用方自行擦除）。证书链为空、
输入无法解析或私钥与叶证书不匹配时抛出 `std::invalid_argument`。

第三个构造函数把签名委托给外部密钥，例如 HSM 或远程服务。回调收到选定的方案和待签名的消息，返回签名或抛出异常。
它在需要签名的握手所属的上下文中同步运行，因此不能阻塞；签名无法用叶证书验证时，握手会抛出 `std::runtime_error`。
证书链或回调为空、或证书无法解析时抛出 `std::invalid_argument`。

`from_pem_files` 加载 PEM 证书链和未加密的 PEM 私钥。文件无法读取时抛出带有操作系统错误码（`no_such_file_or_directory`、
`permission_denied` 等）的 `std::system_error`；PEM 无效、私钥文件为空或私钥不匹配时，与 `certificates_from_pem` 一样抛出
`std::invalid_argument`。`supports(scheme)` 报告私钥能否用 `scheme` 签名；`sign` 用它对 `message` 签名（请先调用
`supports`：不支持的方案会抛出 `std::invalid_argument`）。

`credentials` 不可复制也不可移动。TLS 配置以 `std::shared_ptr<const credentials>` 持有它，它的 `const` 成员可以在多个
线程中同时使用。

### 信任库

```cpp
enum class trust_roots { system, none };

class trust_store
{
public:
    static std::shared_ptr<const trust_store> system_default();
    explicit trust_store(trust_roots initial = trust_roots::system);
    void add_root(std::span<const std::byte> certificate);
    std::shared_ptr<const trust_store> with_roots(const certificate_chain& additional) const;
    std::shared_ptr<const trust_store> with_roots_from_pem_file(const std::filesystem::path& path) const;
    void verify_server(const certificate_chain& chain, std::string_view peer_name,
                       std::span<const std::byte> stapled_ocsp = {}) const;
};
```

用于验证服务端的信任锚。`system_default()` 返回共享的只读平台信任根库，在首次成功使用时加载
（[TLS：平台信任根](../tls/README.zh.md#平台信任根)）。`trust_store(trust_roots::none)` 从空库开始，从不咨询平台；
`trust_roots::system` 从平台信任根开始。`add_root` 添加一张 DER 根证书（无法解析时抛出 `std::invalid_argument`），
且只能在信任库被共享之前调用：配置或连接正在使用的信任库不能再改变。要扩充共享的信任库，`with_roots` 和 `with_roots_from_pem_file` 返回包含额外信任锚的独立信任库。
文件形式的错误报告方式与 `credentials::from_pem_files` 相同。

`verify_server` 验证服务端提供的证书链（叶证书在前）对 `peer_name`（DNS 名称或 IP 字面量）是否有效，并可验证装订的
OCSP 响应。证书链不受信任或无效、名称不匹配或 OCSP 响应无效时，抛出 `std::system_error(protocol_error)`，原因写在消息中。
名称的匹配方式与 `matches_identity` 相同；`peer_name` 为空、以点开头或含有 NUL 时抛出 `std::invalid_argument`。
TLS 模块在握手中调用它。

`trust_store` 不可复制也不可移动；以 `std::shared_ptr<const trust_store>` 共享它。它的 `const` 成员可以在多个线程中同时使用。

## IKE 和 Ed25519

`ike_key_exchange(ike_group)` 生成临时私钥。将 `offer()` 的返回值作为密钥交换载荷的公开值发出，
再把对端的公开值传给 `finish(peer_share)` 获得共享密钥。

| `ike_group` | 公开值 | 共享密钥 |
|:--|:--|:--|
| `modp2048` (14) | 256 字节大端整数 | 256 字节大端整数 |
| `ecp256` (19) | 依次为 32 字节 X 和 32 字节 Y | 32 字节 X |
| `ecp384` (20) | 依次为 48 字节 X 和 48 字节 Y | 48 字节 X |

所有值保留前导零。MODP 按固定宽度计算并编码共享密钥。私有指数在释放时擦除。应用启用 OpenSSL 安全堆时，
私有指数存放在安全堆中。ECP 按 RFC 5903 直接传输坐标。每次握手使用新的交换对象。
TLS 的 `key_exchange` API 使用自己的 `named_group` 枚举和编码。它不公开私钥；TLS 客户端的 ClientHello 回调通过
`tls::client_hello_builder::ephemeral_private_key` 读取临时私钥（见 [TLS 参考](../tls/README.zh.md#定稿-clienthello)）。

`ed25519_public(seed)` 从 32 字节的 Ed25519 种子生成 32 字节公钥。
`ed25519_sign(seed, message)` 返回 64 字节的独立签名。
`ed25519_verify(public_key, message, signature)` 要求使用规范编码的 32 字节素数阶公钥，并拒绝单位元。
这些操作采用 RFC 8032 规定的纯 Ed25519。

## ML-DSA-65

ML-DSA-65 是 FIPS 204 规定的后量子签名，例如 REALITY 可选的 `mldsa65Seed` 服务端证明就使用它。私钥就是 32 字节的
密钥生成种子（ξ），与 Go `crypto/mldsa` 的 `NewPrivateKey(mldsa.MLDSA65(), seed)` 接受的种子相同。

| API | 结果 |
|:--|:--|
| `std::vector<std::byte> mldsa65_public(std::span<const std::byte, 32> seed)` | 1952 字节的编码公钥 |
| `std::vector<std::byte> mldsa65_sign(seed, message, context = {}, mldsa_signing mode = mldsa_signing::hedged)` | 3309 字节的签名 |
| `bool mldsa65_verify(public_key, message, signature, context = {})` | `signature` 对 `message` 和 `context` 是否有效 |

`mldsa65_sign` 以纯（非预哈希）模式直接对 `message` 签名。`mode` 选择每次签名的随机数：

| `mldsa_signing` | 随机数 | 提供方 |
|:--|:--|:--|
| `hedged`（默认） | 提供方随机数生成器给出的 32 个新随机字节，与密钥混合 | OpenSSL 3.5、OpenSSL 4、AWS-LC |
| `deterministic` | 32 个零字节 | OpenSSL 3.5、OpenSSL 4、可选 Botan 3.14.0 |

FIPS 204 推荐对冲（hedged）变体：每个签名都不同，即使对同一消息签名也是如此；签名方在签名时被诱发故障，也不会重复
同一计算，攻击者无法拿它与之前的签名比较来推出密钥。确定性变体对相同的种子、消息和上下文给出相同的签名，与 Go 的
`SignDeterministic(message, &mldsa.Options{Context: ...})` 返回的签名逐字节相同；只在协议或测试需要这种可复现的签名时
使用它。两种变体的验证方式相同，验证方无法区分。

上下文字符串用于区分同一密钥的不同用途，验证时必须再次传入；它最多 255 字节，更长的上下文会使 `mldsa65_sign` 抛出
`std::length_error`。`mode` 不是上述任一枚举值时抛出 `std::invalid_argument`。公钥不是 1952 字节、签名不是 3309 字节、
上下文超过 255 字节或签名验证失败时，`mldsa65_verify` 返回 `false`。提供方失败时抛出 `std::runtime_error`。

每次调用 `mldsa65_sign` 都会从种子重新推导密钥，每次签名都额外付出一次密钥生成的开销；API 不保留密钥对象。

三个提供方都只使用各自的公开接口，推导出相同的密钥，并且都能验证其他提供方的签名。OpenSSL 通过
`OSSL_PKEY_PARAM_ML_DSA_SEED` 导入种子，传入上下文字符串，`deterministic` 时还传入 `OSSL_SIGNATURE_PARAM_DETERMINISTIC`；
如果实现 ML-DSA-65 的提供方不接受 PACE 传入的某个参数，签名（以及带上下文的验证）会抛出
`std::system_error(operation_not_supported)`，而不会悄悄地使用随机数签名或忽略上下文。AWS-LC 的公开接口只能用新生成的
随机数对 ML-DSA 签名。在默认 `--mldsa_backend=native` 下，AWS-LC 收到 `deterministic` 请求会抛出 `std::system_error(operation_not_supported)`。

### 可选的确定性签名实现

`provider_name()` 返回主密码学提供方。启用需要确定性签名的功能前，可用
`supports_mldsa65_signing(mldsa_signing::deterministic)` 查询当前实现声明的能力。具体签名操作仍可能失败。
保留 AWS-LC 处理 TLS、公钥推导、随机化签名和验签时，可从源码构建以下组合。

```sh
xmake f -m release --tls=y --crypto=aws-lc --mldsa_backend=botan --tests=y -y
xmake build pace_crypto_tests
xmake run pace_crypto_tests
```

只有显式请求确定性签名时才使用 [Botan 3.14.0](https://botan.randombit.net/handbook/api_ref/pubkey.html)。
它的公开签名选项支持二进制上下文。适配器导入同一份 32 字节种子，失败时不会切换签名模式。默认构建不依赖 Botan。

## 旧协议互操作

协议要求以下算法时，使用 `pace::crypto::legacy`。

| API | 操作 |
|:--|:--|
| `sha1(message)`、`md5(message)` | 20 字节 SHA-1 和 16 字节 MD5 摘要 |
| `sha1_context()`、`md5_context()`、`hmac_sha1_context(key)` | 增量 SHA-1、MD5 和 HMAC-SHA1 |
| `hmac_sha1(key, message)`、`verify_hmac_sha1(key, message, tag, expected_tag_size)` | 20 字节 HMAC-SHA1 和常量时间验证 |
| `hkdf_extract_sha1(salt, input)`、`hkdf_expand_sha1(secret, info, size)` | 基于 HMAC-SHA1 的 HKDF |
| `pbkdf2_hmac_sha1(password, salt, iterations, size)` | PBKDF2，迭代次数为正数，密码为字节串 |
| `aes_cfb128(direction, key, iv)` | AES-128/256 CFB128，接受 16 字节 IV，通过 `update(data)` 原地处理数据 |

同一密钥下，每个 CFB128 加密流都应使用按协议生成的新 IV，且该 IV 必须不可预测。
CFB128 流在多次调用之间保留反馈状态。每次更新可在分组内的任意字节处结束。
如果更新的数据超过 `INT_MAX` 字节，会在处理前抛出 `std::length_error`，此时上下文仍可用，输入保持原样。
提供方更新失败后，上下文失效。丢弃传给该次更新的数据，并创建新的上下文。

## 错误

本模块遵循[错误规则](../errors.zh.md)：

- 无效参数（例如长度错误的密钥或格式错误的 PEM）抛出 `std::invalid_argument`。超出实现或算法限制的输入抛出
  `std::length_error`。
- 来自对端的无效输入（密钥交换 share、HPKE 封装密钥、对端提供的证书链或 OCSP 响应）抛出 `std::system_error`，其错误码
  等于 `std::errc::protocol_error`。
- 验证结果以返回值表示：标签、签名或密文无效时，MAC、签名和 AEAD 验证返回 `false`，`hpke::open` 返回空的 optional。
- 文件无法读取时抛出带有操作系统错误码的 `std::system_error`。提供方失败时抛出 `std::runtime_error`。
- 使用被移走或已消耗的上下文，或违背上下文方向调用 `seal`/`open`，抛出 `std::logic_error`。HPKE 序号耗尽时抛出
  `std::overflow_error`。

## 内置第三方代码

AWS-LC 构建使用版本为 `ed1974ea83433eba7b2d95c5dcd9ac33cb847913` 的 BLAKE2s C 参考实现，
许可证为 CC0-1.0。OpenSSL 直接提供 BLAKE2s 及其带密钥模式。两个提供方都直接提供 BLAKE2b-256。
[BLAKE2s 源码](https://github.com/BLAKE2/BLAKE2/tree/ed1974ea83433eba7b2d95c5dcd9ac33cb847913/ref)

两个构建都使用 1.8.2 版可移植 BLAKE3 C 实现，许可证为 CC0-1.0。内置代码附有许可证。
PACE 为链接符号加上前缀，并擦除 BLAKE3 派生的临时上下文、密钥和压缩缓冲区，以及内置 BLAKE2s 带密钥模式的压缩缓冲区。
[BLAKE3 源码](https://github.com/BLAKE3-team/BLAKE3/tree/1.8.2/c)

两个构建的 MODP 第 14 组均使用 BearSSL 0.6 的固定宽度 i31 蒙哥马利模幂和编码例程，采用 MIT 许可证。
密码学模块随包将 BearSSL、BLAKE2 和 BLAKE3 的许可证安装至 `share/licenses/pace/`。
[BearSSL i31 设计](https://www.bearssl.org/bigint.html)
