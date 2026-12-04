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
void erase(std::span<std::byte> data) noexcept;

template <typename T>
struct secret_allocator
{
    using value_type = T;

    secret_allocator() = default;

    template <typename U>
    secret_allocator(const secret_allocator<U>&) noexcept
    {
    }

    [[nodiscard]] T* allocate(std::size_t count)
    {
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* storage, std::size_t count) noexcept
    {
        erase({reinterpret_cast<std::byte*>(storage), count * sizeof(T)});
        std::allocator<T>{}.deallocate(storage, count);
    }

    bool operator==(const secret_allocator&) const noexcept = default;
};

// Discarded bytes and released allocations are wiped.
class secret_buffer
{
public:
    secret_buffer() = default;
    explicit secret_buffer(std::size_t size);
    ~secret_buffer() = default;
    secret_buffer(const secret_buffer& other);
    secret_buffer(secret_buffer&& other) noexcept;
    secret_buffer& operator=(const secret_buffer& other);
    secret_buffer& operator=(secret_buffer&& other) noexcept;

    std::byte* data() noexcept
    {
        return storage_.data();
    }

    const std::byte* data() const noexcept
    {
        return storage_.data();
    }

    std::size_t size() const noexcept
    {
        return size_;
    }

    bool empty() const noexcept
    {
        return size_ == 0;
    }

    std::byte* begin() noexcept
    {
        return data();
    }

    const std::byte* begin() const noexcept
    {
        return data();
    }

    std::byte* end() noexcept
    {
        return data() + size_;
    }

    const std::byte* end() const noexcept
    {
        return data() + size_;
    }

    void resize(std::size_t size);
    void clear() noexcept;
    void assign(std::span<const std::byte> input);
    bool operator==(const secret_buffer& other) const noexcept;

private:
    // Keep retained bytes alive and zeroed past the logical end.
    std::vector<std::byte, secret_allocator<std::byte>> storage_;
    std::size_t size_ = 0;
};

enum class hash
{
    sha256,
    sha384,
    sha512,
    blake2s_256,
    blake2b_256,
    blake3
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
std::vector<std::byte> digest(hash algorithm, std::span<const std::byte> message);
secret_buffer hmac(hash algorithm, std::span<const std::byte> key, std::span<const std::byte> message);
secret_buffer hkdf_extract(hash algorithm, std::span<const std::byte> salt, std::span<const std::byte> input);
// HKDF expand accepts up to 32 KiB of info, including for SHA-1.
secret_buffer hkdf_expand(
    hash algorithm,
    std::span<const std::byte> secret,
    std::span<const std::byte> info,
    std::size_t size
);
secret_buffer tls12_prf(
    hash algorithm,
    std::span<const std::byte> secret,
    std::string_view label,
    std::span<const std::byte> seed,
    std::size_t size
);
void random_bytes(std::span<std::byte> output);

class hash_context;
class hmac_context;

namespace legacy
{
hash_context new_sha1();
hash_context new_md5();
hmac_context new_hmac_sha1(std::span<const std::byte> key);
} // namespace legacy

// finish() and provider update failure consume a hash or HMAC context.
class hash_context
{
public:
    explicit hash_context(hash algorithm);
    ~hash_context();
    hash_context(hash_context&&) noexcept;
    hash_context& operator=(hash_context&&) noexcept;

    void update(std::span<const std::byte> input);
    std::vector<std::byte> finish();

private:
    enum class legacy_hash
    {
        sha1,
        md5
    };
    explicit hash_context(legacy_hash algorithm);
    friend class hmac_context;

    template <typename Output>
    Output finish_as();
    friend hash_context legacy::new_sha1();
    friend hash_context legacy::new_md5();

    struct implementation;
    std::unique_ptr<implementation> impl_;
};

class hmac_context
{
public:
    hmac_context(hash algorithm, std::span<const std::byte> key);
    ~hmac_context();
    hmac_context(hmac_context&&) noexcept;
    hmac_context& operator=(hmac_context&&) noexcept;

    void update(std::span<const std::byte> input);
    secret_buffer finish();

private:
    friend hmac_context legacy::new_hmac_sha1(std::span<const std::byte> key);
    explicit hmac_context(std::span<const std::byte> sha1_key);

    struct implementation;
    std::unique_ptr<implementation> impl_;
};

std::array<std::byte, 16> blake2s_mac_128(std::span<const std::byte> key, std::span<const std::byte> message);
std::array<std::byte, 32> blake2s_mac_256(std::span<const std::byte> key, std::span<const std::byte> message);
// Verify only a tag of the selected native length.
[[nodiscard]] bool verify_blake2s_mac_128(
    std::span<const std::byte> key,
    std::span<const std::byte> message,
    std::span<const std::byte> tag
);
[[nodiscard]] bool verify_blake2s_mac_256(
    std::span<const std::byte> key,
    std::span<const std::byte> message,
    std::span<const std::byte> tag
);
secret_buffer blake3_derive_key(std::string_view context, std::span<const std::byte> material, std::size_t size);

// Pass the protocol's tag size explicitly. An empty tag or a length mismatch fails verification.
[[nodiscard]] bool verify_hmac(
    hash algorithm,
    std::span<const std::byte> key,
    std::span<const std::byte> message,
    std::span<const std::byte> tag,
    std::size_t tag_size
);

namespace legacy
{
std::array<std::byte, 20> sha1(std::span<const std::byte> message);
std::array<std::byte, 16> md5(std::span<const std::byte> message);
std::array<std::byte, 20> hmac_sha1(std::span<const std::byte> key, std::span<const std::byte> message);
[[nodiscard]] bool verify_hmac_sha1(
    std::span<const std::byte> key,
    std::span<const std::byte> message,
    std::span<const std::byte> tag,
    std::size_t tag_size
);
secret_buffer hkdf_extract_sha1(std::span<const std::byte> salt, std::span<const std::byte> input);
secret_buffer hkdf_expand_sha1(std::span<const std::byte> secret, std::span<const std::byte> info, std::size_t size);
secret_buffer pbkdf2_hmac_sha1(
    std::span<const std::byte> password,
    std::span<const std::byte> salt,
    std::uint32_t iterations,
    std::size_t size
);
} // namespace legacy

// One traffic key and direction per context. The caller supplies a fresh 96-bit nonce for every seal.
// Packet contains the payload followed by 16 bytes of tag space. Failed authentication erases the payload.
class aead
{
public:
    aead(cipher algorithm, direction mode, std::span<const std::byte> key);
    ~aead();
    aead(aead&&) noexcept;
    void seal(std::span<const std::byte, 12> nonce, std::span<const std::byte> aad, std::span<std::byte> packet);
    [[nodiscard]] bool open(
        std::span<const std::byte, 12> nonce,
        std::span<const std::byte> aad,
        std::span<std::byte> packet
    );

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// One direction per key. Each call applies the AES permutation to exactly one block.
class aes_block
{
public:
    aes_block(std::span<const std::byte> key, direction mode);
    ~aes_block();
    aes_block(aes_block&&) noexcept;
    aes_block& operator=(aes_block&&) noexcept;

    std::array<std::byte, 16> operator()(std::span<const std::byte, 16> input);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// CBC processes whole blocks in place without padding. Encrypt with a fresh, unpredictable IV.
// Authenticate the IV and ciphertext before decryption.
class aes_cbc
{
public:
    aes_cbc(std::span<const std::byte> key, direction mode);
    ~aes_cbc();
    aes_cbc(aes_cbc&&) noexcept;
    aes_cbc& operator=(aes_cbc&&) noexcept;

    void crypt(std::span<const std::byte, 16> iv, std::span<std::byte> input);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

namespace legacy
{
// Set a fresh, unpredictable IV for each encryption stream. update() continues that stream.
// A provider failure consumes the context and may leave partial output. Size errors are retryable.
class aes_cfb128
{
public:
    aes_cfb128(std::span<const std::byte> key, direction mode, std::span<const std::byte, 16> iv);
    ~aes_cfb128();
    aes_cfb128(aes_cfb128&&) noexcept;
    aes_cfb128& operator=(aes_cfb128&&) noexcept;

    void update(std::span<std::byte> input);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace legacy

// Packet has a trailing 16-byte tag, as with aead. Each seal needs a fresh 24-byte nonce.
// The payload and AAD may each be at most INT_MAX bytes.
class xchacha20_poly1305
{
public:
    xchacha20_poly1305(direction mode, std::span<const std::byte, 32> key);
    ~xchacha20_poly1305();
    xchacha20_poly1305(xchacha20_poly1305&&) noexcept;
    xchacha20_poly1305& operator=(xchacha20_poly1305&&) noexcept;

    void seal(std::span<const std::byte, 24> nonce, std::span<const std::byte> aad, std::span<std::byte> packet);
    [[nodiscard]] bool open(
        std::span<const std::byte, 24> nonce,
        std::span<const std::byte> aad,
        std::span<std::byte> packet
    );

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// RFC 9001 section 5.4 header protection with the key set once; mask() costs one block operation per packet.
class header_protection
{
public:
    header_protection(cipher algorithm, std::span<const std::byte> key);
    ~header_protection();
    header_protection(header_protection&&) noexcept;
    header_protection& operator=(header_protection&&) noexcept;
    // The sample starts four bytes after the start of the packet number.
    std::array<std::byte, 5> mask(std::span<const std::byte, 16> sample);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// One-off form of header_protection::mask.
std::array<std::byte, 5> header_mask(
    cipher algorithm,
    std::span<const std::byte> key,
    std::span<const std::byte, 16> sample
);
} // namespace pace::crypto
#endif
