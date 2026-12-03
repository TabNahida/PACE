<!-- source-hash: 6ffc41837f18 -->
# 密码学

[English](README.md) · [参考](../README.zh.md)

`<pace/crypto.hpp>` 在 `pace::crypto` 中提供同步密码学原语。在 `pace` 包中设置 `tls = true` 即可使用此模块。
QUIC 和 HTTP/3 也会启用它。`crypto = "openssl"` 和 `crypto = "aws-lc"` 提供相同的 API。使用具名模块时，
写作 `import pace.crypto;`。

## 类型和所有权

`bytes` 是只读的 `std::uint8_t` span，`buffer` 是拥有数据的字节向量。构造函数在调用时读取或复制密钥，
所以构造完成后，调用方即可擦除自己的副本。函数返回的 `buffer` 或数组归调用方所有。密钥和共享密钥用完后，
调用方可用 `erase` 擦除。`random_bytes` 将密码学安全的随机字节写入可写 span。

每个并发操作使用独立的上下文。可移动的上下文通过移动操作转移所有权，移出后可以重新赋值。
`hash_context` 和 `hmac_context` 可多次调用 `update(bytes)`，也可以传入空输入。
`finish()` 返回结果并消耗当前上下文。

## 哈希和密钥派生

| 操作 | API |
|:--|:--|
| 摘要长度和单次摘要 | `hash_size(hash)`、`digest(hash, message)` |
| 增量摘要 | `hash_context(hash)` |
| HMAC | `hmac(hash, key, message)`、`hmac_context(hash, key)` |
| 常量时间 HMAC 验证 | `verify_hmac(hash, key, message, tag, expected_tag_size)` |
| RFC 5869 派生 | `hkdf_extract(hash, salt, input)`、`hkdf_expand(hash, secret, info, size)` |
| BLAKE2s 原生带密钥模式 | `blake2s_mac_128(key, message)`、`blake2s_mac_256(key, message)` |
| BLAKE3 密钥派生 | `blake3_derive_key(context, material, size)` |

`hash` 可选 SHA-256、SHA-384、SHA-512、BLAKE2s-256、BLAKE2b-256 或输出 32 字节摘要的 BLAKE3。
每种算法均支持增量哈希、HMAC 和 HKDF。WireGuard 的 HKDF 使用 `hash::blake2s_256`。
BLAKE2s 原生带密钥模式接受 1 至 32 字节的密钥，并将 16 或 32 字节的摘要长度作为哈希参数。
PACE 的 HMAC-BLAKE3 使用 64 字节的压缩块和 32 字节的摘要。若协议规定使用 BLAKE3 的原生派生模式，
请调用 `blake3_derive_key`。`context` 是协议专用字符串，`size` 指定输出字节数。

HKDF 的 salt 或 info 可以为空，输出最多 255 个摘要块。验证 HMAC 时，用协议规定的长度作为预期标签长度。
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
认证失败会擦除整个报文。

AES-CBC 不处理填充和认证。用独立的 MAC 密钥验证协议规定的字节（包括 IV 和密文），验证通过后再解密并检查填充。
每次调用 `crypt` 都以该次传入的 IV 初始化链。参见[打开经过认证的 CBC 报文](../../guides/crypto-packets.zh.md)。

## IKE 和 Ed25519

`ike_key_exchange(ike_group)` 生成临时私钥。将 `offer()` 的返回值作为密钥交换载荷的公开值发出，
再把对端的公开值传给 `finish(peer_share)` 获得共享密钥。

| `ike_group` | 公开值 | 共享密钥 |
|:--|:--|:--|
| `modp2048` (14) | 256 字节大端整数 | 256 字节大端整数 |
| `ecp256` (19) | 依次为 32 字节 X 和 32 字节 Y | 32 字节 X |
| `ecp384` (20) | 依次为 48 字节 X 和 48 字节 Y | 48 字节 X |

所有值保留前导零。ECP 按 RFC 5903 直接传输坐标。每次握手使用新的交换对象。TLS 的
`key_exchange` API 使用自己的 `group` 枚举和编码。

`ed25519_public(seed)` 从 32 字节的 Ed25519 种子生成 32 字节公钥。
`ed25519_sign(seed, message)` 返回 64 字节的独立签名。
`ed25519_verify(public_key, message, proof)` 接受 32 字节裸公钥。这些操作采用 RFC 8032
规定的纯 Ed25519。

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

CFB128 流在多次调用之间保留反馈状态。每次更新可在分组内的任意字节处结束。

## 错误

无效参数抛出 `std::invalid_argument`。超出实现或算法限制的输入抛出 `std::length_error`。
无效的对端密钥交换值和提供方操作失败抛出 `std::runtime_error`。再次使用已结束的哈希或 MAC 上下文
会抛出 `std::logic_error`。标签或签名验证失败时返回 `false`。

## 内置第三方代码

AWS-LC 构建使用版本为 `ed1974ea83433eba7b2d95c5dcd9ac33cb847913` 的 BLAKE2s C 参考实现，
许可证为 CC0-1.0。OpenSSL 直接提供 BLAKE2s 及其带密钥模式。两个提供方都直接提供 BLAKE2b-256。
[BLAKE2s 源码](https://github.com/BLAKE2/BLAKE2/tree/ed1974ea83433eba7b2d95c5dcd9ac33cb847913/ref)

两个构建都使用 1.8.2 版可移植 BLAKE3 C 实现，许可证为 CC0-1.0。内置代码附有许可证。
PACE 为链接符号加上前缀，并擦除 BLAKE3 派生过程中的临时上下文和密钥。
[BLAKE3 源码](https://github.com/BLAKE3-team/BLAKE3/tree/1.8.2/c)
