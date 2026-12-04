<!-- source-hash: 207d68ca37d8 -->
# 密码学

[English](README.md) · [参考](../README.zh.md)

`<pace/crypto.hpp>` 在 `pace::crypto` 中提供同步密码学原语。在 `pace` 包中设置 `tls = true` 即可使用此模块。
QUIC 和 HTTP/3 也会启用它。`crypto = "openssl"` 和 `crypto = "aws-lc"` 提供相同的 API。使用具名模块时，
写作 `import pace.crypto;`。

## 类型和所有权

与 PACE 其他部分一样，二进制数据使用 `std::byte`。输入为 `std::span<const std::byte>`（定长的密钥、nonce 和种子为
`std::span<const std::byte, N>`），结果为 `std::vector<std::byte>` 或 `std::array<std::byte, N>`，用于存放报文、
摘要等普通字节数据。标签、口令等文本请通过 `<pace/net/buffer.hpp>` 的 `pace::as_bytes("text")` 传入。
`secret_buffer` 持有 HMAC、HKDF、PBKDF2、BLAKE3 密钥派生、TLS PRF、HPKE 导出以及 TLS、IKE 和 X25519 密钥交换的共享密钥。
它存放 `std::byte`，提供 `data()`、`size()`、`empty()` 和迭代访问。可直接将它传给 `std::span<const std::byte>` 参数，
也可用 `std::span(secret)` 获取可修改缓冲区的可写视图。

`resize(size)`、`clear()`、`assign(bytes)` 和复制赋值会擦除保留空间中不再使用的字节。
缓冲区增长时，新增字节初始化为零。销毁和重新分配时，整块存储会在释放前擦除。
使用 `erase` 可以原地擦除字节并保持长度不变，也适用于存放在普通存储中的密钥。
构造函数在调用时读取或复制密钥。`random_bytes` 将密码学安全的随机字节写入可写 span。

每个并发操作使用独立的上下文。可移动的上下文通过移动操作转移所有权。
`hash_context` 和 `hmac_context` 可多次调用 `update(bytes)`，也可以传入空输入。
`finish()` 返回结果并消耗上下文。提供方的更新操作失败后，上下文也会失效。

## 哈希和密钥派生

| 操作 | API |
|:--|:--|
| 摘要长度和单次摘要 | `hash_size(hash)`、`digest(hash, message)` |
| 增量摘要 | `hash_context(hash)` |
| HMAC | `hmac(hash, key, message)`、`hmac_context(hash, key)` |
| 常量时间 HMAC 验证 | `verify_hmac(hash, key, message, tag, expected_tag_size)` |
| RFC 5869 派生 | `hkdf_extract(hash, salt, input)`、`hkdf_expand(hash, secret, info, size)` |
| BLAKE2s 原生带密钥模式 | `blake2s_mac_128(key, message)`、`blake2s_mac_256(key, message)` |
| 常量时间 BLAKE2s 验证 | `verify_blake2s_mac_128(key, message, tag)`、`verify_blake2s_mac_256(key, message, tag)` |
| BLAKE3 密钥派生 | `blake3_derive_key(context, material, size)` |

`hash` 可选 SHA-256、SHA-384、SHA-512、BLAKE2s-256、BLAKE2b-256 或输出 32 字节摘要的 BLAKE3。
每种算法均支持增量哈希、HMAC 和 HKDF。WireGuard 的 HKDF 使用 `hash::blake2s_256`。
BLAKE2s 原生带密钥模式接受 1 至 32 字节的密钥，并将 16 或 32 字节的摘要长度作为哈希参数。
PACE 的 HMAC-BLAKE3 使用 64 字节的压缩块和 32 字节的摘要。若协议规定使用 BLAKE3 的原生派生模式，
请调用 `blake3_derive_key`。`context` 是协议专用字符串，`size` 指定输出字节数。

HKDF 的 salt 或 info 可以为空，输出最多 255 个摘要块。对两个提供方，`hkdf_expand` 和
`legacy::hkdf_expand_sha1` 接受的 info 均不超过 32 KiB（32768 字节）。超限时抛出 `std::length_error`。
OpenSSL 的 SHA-2 扩展操作由其 HKDF 提供方执行。

带密钥 BLAKE2s 的两个验证函数分别要求标签恰好为 16 或 32 字节。
验证 HMAC 时，用协议规定的长度作为预期标签长度。
验证会拒绝空标签，并将长度符合要求的完整标签与对应长度的 HMAC 前缀进行比较。

## 报文和分组密码

| 类型 | 密钥和数据 |
|:--|:--|
| `aead(cipher, direction, key)` | AES-128-GCM、AES-256-GCM 或 ChaCha20-Poly1305。12 字节 nonce 和 16 字节标签 |
| `xchacha20_poly1305(direction, key)` | 32 字节密钥、24 字节 nonce 和 16 字节标签 |
| `aes_block(key, direction)` | AES-128/192/256 ECB 置换，通过 `operator()(block)` 每次处理一个 16 字节分组 |
| `aes_cbc(key, direction)` | AES-128/192/256 CBC，通过 `crypt(iv, data)` 使用 16 字节 IV 原地处理完整分组 |

两种 AEAD 类型都提供 `seal(nonce, aad, packet)` 和 `open(nonce, aad, packet)`。在报文末尾预留
16 字节存放标签。用同一把密钥加密时，每次使用新的 nonce。报文短于标签时无法打开。对于含标签的报文，
认证失败会擦除整个报文。XChaCha20 的载荷（不含标签）和 AAD 大小各不得超过 `INT_MAX` 字节。
超过限制时会在调用提供方前抛出 `std::length_error`，报文保持原样。

AES-CBC 不处理填充和认证。用独立的 MAC 密钥验证协议规定的字节（包括 IV 和密文），验证通过后再解密并检查填充。
同一密钥下每次 CBC 加密都应使用按协议生成的新 IV，且该 IV 必须不可预测。
每次调用 `crypt` 都以传入的 IV 初始化链。参见[打开经过认证的 CBC 报文](../../guides/crypto-packets.zh.md)。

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
TLS 的 `key_exchange` API 使用自己的 `group` 枚举和编码。它不公开私钥；TLS 客户端的 ClientHello 回调通过
`tls::client_hello_builder::ephemeral_private_key` 读取临时私钥（见 [TLS 参考](../tls/README.zh.md#定稿-clienthello)）。

`ed25519_public(seed)` 从 32 字节的 Ed25519 种子生成 32 字节公钥。
`ed25519_sign(seed, message)` 返回 64 字节的独立签名。
`ed25519_verify(public_key, message, proof)` 要求使用规范编码的 32 字节素数阶公钥，并拒绝单位元。
这些操作采用 RFC 8032 规定的纯 Ed25519。

## 旧协议互操作

协议要求以下算法时，使用 `pace::crypto::legacy`。

| API | 操作 |
|:--|:--|
| `sha1(message)`、`md5(message)` | 20 字节 SHA-1 和 16 字节 MD5 摘要 |
| `new_sha1()`、`new_md5()`、`new_hmac_sha1(key)` | 增量 SHA-1、MD5 和 HMAC-SHA1 |
| `hmac_sha1(key, message)`、`verify_hmac_sha1(key, message, tag, expected_tag_size)` | 20 字节 HMAC-SHA1 和常量时间验证 |
| `hkdf_extract_sha1(salt, input)`、`hkdf_expand_sha1(secret, info, size)` | 基于 HMAC-SHA1 的 HKDF |
| `pbkdf2_hmac_sha1(password, salt, iterations, size)` | PBKDF2，迭代次数为正数，密码为字节串 |
| `aes_cfb128(key, direction, iv)` | AES-128/256 CFB128，接受 16 字节 IV，通过 `update(data)` 原地处理数据 |

同一密钥下，每个 CFB128 加密流都应使用按协议生成的新 IV，且该 IV 必须不可预测。
CFB128 流在多次调用之间保留反馈状态。每次更新可在分组内的任意字节处结束。
如果更新的数据超过 `INT_MAX` 字节，会在处理前抛出 `std::length_error`，此时上下文仍可用，输入保持原样。
提供方更新失败后，上下文失效。丢弃传给该次更新的数据，并创建新的上下文。

## 错误

无效参数抛出 `std::invalid_argument`。超出实现或算法限制的输入抛出 `std::length_error`。
无效的对端密钥交换值和提供方操作失败抛出 `std::runtime_error`。再次使用失效的 CFB128、哈希或 HMAC 上下文会抛出 `std::logic_error`。
MAC、签名和 AEAD 验证结果均标记为 `[[nodiscard]]`。返回布尔值的验证函数在标签或签名无效时返回 `false`。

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
