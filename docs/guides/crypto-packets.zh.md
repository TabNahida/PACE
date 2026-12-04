<!-- source-hash: fc0f013b90c1 -->
# 打开经过认证的 CBC 报文

[English](crypto-packets.md) · [指南](README.zh.md)

应用可用 `pace::crypto` 组合 IKE 或 ESP 协商出的 CBC 和完整性算法。对于使用 AES-CBC、
HMAC-SHA-256-128 和 32 位序列号的 ESP，在解密前先验证 SPI、序列号、IV 和密文。
完整性密钥和 AES 密钥应相互独立。发送时，按协商出的协议规则为同一 AES 密钥下的每次加密生成新的、不可预测的 IV。

```cpp
#include <pace/crypto.hpp>

bool open_esp_payload(
    pace::crypto::aes_cbc& decryptor,
    std::span<const std::byte> mac_key,
    std::span<std::byte> packet
)
{
    constexpr std::size_t header_size = 8;
    constexpr std::size_t iv_size = 16;
    constexpr std::size_t tag_size = 16;
    constexpr std::size_t overhead = header_size + iv_size + tag_size;
    if (packet.size() < overhead + iv_size || (packet.size() - overhead) % iv_size != 0)
    {
        return false;
    }

    const auto authenticated = packet.first(packet.size() - tag_size);
    if (!pace::crypto::verify_hmac(
            pace::crypto::hash::sha256, mac_key, authenticated, packet.last(tag_size), tag_size))
    {
        return false;
    }

    const auto iv = authenticated.subspan<header_size, iv_size>();
    decryptor.crypt(iv, authenticated.subspan(header_size + iv_size));
    return true;
}
```

用 `direction::decrypt` 和协商出的 AES 密钥构造解密对象。解密成功后，应用即可验证 ESP 尾部并去除填充。
重放保护、报文布局和 MAC 覆盖范围应按协商出的协议规则处理。使用扩展序列号时，
还需把序列号的高位纳入 MAC 输入。

密钥长度、其他 MAC 算法和上下文生命周期见[密码学参考](../reference/crypto/README.zh.md)。
