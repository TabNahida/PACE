# Opening an authenticated CBC packet

[简体中文](crypto-packets.zh.md) · [Guides](README.md)

Applications using `pace::crypto` can compose IKE or ESP's negotiated CBC and integrity algorithms.
For ESP with AES-CBC, HMAC-SHA-256-128 and 32-bit sequence numbers, authenticate the SPI, sequence
number, IV and ciphertext before decrypting. The integrity key is separate from the AES key.
When sending, generate a fresh, unpredictable IV for each encryption under that AES key, following
the negotiated protocol's IV generation rules.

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

Construct the decryptor with `direction::decrypt` and the negotiated AES key. After successful
decryption, the application can validate the ESP trailer and remove padding. Apply the negotiated
protocol rules for replay protection, packet layout and MAC coverage. Extended Sequence Numbers
also contribute the high sequence bits to the MAC input.

See the [crypto reference](../reference/crypto/README.md) for key lengths, other MACs and context lifetime.
