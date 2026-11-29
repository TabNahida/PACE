#pragma once

#ifdef PACE_HAS_CRYPTO
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pace::crypto
{
using bytes = std::span<const std::uint8_t>;
using buffer = std::vector<std::uint8_t>;

enum class hash
{
    sha256,
    sha384
};
enum class cipher
{
    aes_128_gcm,
    aes_256_gcm,
    chacha20_poly1305
};
enum class direction
{
    encrypt,
    decrypt
};

std::size_t hash_size(hash algorithm);
std::size_t key_size(cipher algorithm);
buffer digest(hash algorithm, bytes message);
buffer hmac(hash algorithm, bytes key, bytes message);
buffer hkdf_extract(hash algorithm, bytes salt, bytes input);
buffer hkdf_expand(hash algorithm, bytes secret, bytes info, std::size_t size);
buffer tls12_prf(hash algorithm, bytes secret, std::string_view label, bytes seed, std::size_t size);
void random_bytes(std::span<std::uint8_t> output);
void erase(std::span<std::uint8_t> data) noexcept;

// One traffic key and direction per context. The caller supplies a fresh 96-bit nonce for every seal.
// Packet contains the payload followed by 16 bytes of tag space. Failed authentication erases the payload.
class aead
{
public:
    aead(cipher algorithm, direction mode, bytes key);
    ~aead();
    aead(aead&&) noexcept;
    void seal(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet);
    bool open(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// RFC 9001 section 5.4 header protection with the key set once; mask() costs one block operation per packet.
class header_protection
{
public:
    header_protection(cipher algorithm, bytes key);
    ~header_protection();
    header_protection(header_protection&&) noexcept;
    header_protection& operator=(header_protection&&) noexcept;
    // The sample starts four bytes after the start of the packet number.
    std::array<std::uint8_t, 5> mask(std::span<const std::uint8_t, 16> sample);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// One-off form of header_protection::mask.
std::array<std::uint8_t, 5> header_mask(cipher algorithm, bytes key, std::span<const std::uint8_t, 16> sample);
} // namespace pace::crypto
#endif
