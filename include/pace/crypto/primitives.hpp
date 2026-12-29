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
/// Implementation support for the TLS and QUIC modules; not part of the API.
struct provider_access;

/// The libcrypto implementation selected when building pace_crypto.
[[nodiscard]] std::string_view provider_name() noexcept;

/// Overwrites `data` with zeros in a way the compiler cannot remove.
void erase(std::span<std::byte> data) noexcept;

/// Compares in time that depends only on the lengths, not on the contents. Unequal lengths compare unequal.
[[nodiscard]] bool constant_time_equal(std::span<const std::byte> left, std::span<const std::byte> right) noexcept;

/// An allocator that wipes storage before releasing it, for containers that hold secrets.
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

/// Owned secret bytes. Discarded bytes, released allocations and copies are wiped when they go away.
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

    [[nodiscard]] std::byte* data() noexcept
    {
        return storage_.data();
    }

    [[nodiscard]] const std::byte* data() const noexcept
    {
        return storage_.data();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return size_;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return size_ == 0;
    }

    [[nodiscard]] std::byte* begin() noexcept
    {
        return data();
    }

    [[nodiscard]] const std::byte* begin() const noexcept
    {
        return data();
    }

    [[nodiscard]] std::byte* end() noexcept
    {
        return data() + size_;
    }

    [[nodiscard]] const std::byte* end() const noexcept
    {
        return data() + size_;
    }

    void resize(std::size_t size);
    void clear() noexcept;
    void assign(std::span<const std::byte> input);
    /// Constant-time in the contents, like constant_time_equal; the lengths are not secret.
    [[nodiscard]] bool operator==(const secret_buffer& other) const noexcept;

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

[[nodiscard]] std::size_t hash_size(hash algorithm);
[[nodiscard]] std::size_t key_size(cipher algorithm);
[[nodiscard]] std::vector<std::byte> digest(hash algorithm, std::span<const std::byte> message);
/// One-shot digest written to `output`, which must hold exactly hash_size(algorithm) bytes (else
/// std::invalid_argument). Returns no vector; BLAKE3, and BLAKE2 on AWS-LC, run on the stack.
void digest(hash algorithm, std::span<const std::byte> message, std::span<std::byte> output);
[[nodiscard]] secret_buffer hmac(hash algorithm, std::span<const std::byte> key, std::span<const std::byte> message);
[[nodiscard]] secret_buffer hkdf_extract(
    hash algorithm,
    std::span<const std::byte> salt,
    std::span<const std::byte> input
);
/// HKDF expand accepts up to 32 KiB of info, including for SHA-1.
[[nodiscard]] secret_buffer hkdf_expand(
    hash algorithm,
    std::span<const std::byte> secret,
    std::span<const std::byte> info,
    std::size_t size
);
/// PBKDF2-HMAC with SHA-256, SHA-384 or SHA-512. Password and salt are byte strings.
/// Iterations and output size must be positive. This synchronous call blocks the calling thread.
[[nodiscard]] secret_buffer pbkdf2(
    hash algorithm,
    std::span<const std::byte> password,
    std::span<const std::byte> salt,
    std::uint32_t iterations,
    std::size_t size
);
/// The TLS 1.2 PRF (RFC 5246 section 5) with a SHA-2 hash.
[[nodiscard]] secret_buffer tls12_prf(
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
[[nodiscard]] hash_context sha1_context();
[[nodiscard]] hash_context md5_context();
[[nodiscard]] hmac_context hmac_sha1_context(std::span<const std::byte> key);
} // namespace legacy

/// finish() and a provider failure during update() consume a hash or HMAC context; using it again throws
/// std::logic_error.
class hash_context
{
public:
    explicit hash_context(hash algorithm);
    ~hash_context();
    hash_context(hash_context&&) noexcept;
    hash_context& operator=(hash_context&&) noexcept;

    void update(std::span<const std::byte> input);
    [[nodiscard]] std::vector<std::byte> finish();
    /// Writes the digest of the input so far to `output`, which must hold exactly the digest size (else
    /// std::invalid_argument), and restarts the context for a new message. Unlike finish(), it does not consume the
    /// context, so one context hashes message after message without allocating a result or a new state.
    void finish(std::span<std::byte> output);
    /// Discards the input so far and restarts the context for a new message. A consumed context throws
    /// std::logic_error, as for every other call.
    void reset();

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
    friend hash_context legacy::sha1_context();
    friend hash_context legacy::md5_context();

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
    [[nodiscard]] secret_buffer finish();

private:
    friend hmac_context legacy::hmac_sha1_context(std::span<const std::byte> key);
    explicit hmac_context(std::span<const std::byte> sha1_key);

    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// MAC tags meant for the wire are arrays; keyed outputs used as secrets (HMAC, HKDF, PRF) are secret_buffer.
[[nodiscard]] std::array<std::byte, 16> blake2s_mac_128(
    std::span<const std::byte> key,
    std::span<const std::byte> message
);
[[nodiscard]] std::array<std::byte, 32> blake2s_mac_256(
    std::span<const std::byte> key,
    std::span<const std::byte> message
);
/// Verify only a tag of the selected native length.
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
[[nodiscard]] secret_buffer blake3_derive_key(
    std::string_view context,
    std::span<const std::byte> material,
    std::size_t size
);

/// Pass the protocol's tag size explicitly. An empty tag or a length mismatch fails verification.
[[nodiscard]] bool verify_hmac(
    hash algorithm,
    std::span<const std::byte> key,
    std::span<const std::byte> message,
    std::span<const std::byte> tag,
    std::size_t tag_size
);

namespace legacy
{
[[nodiscard]] std::array<std::byte, 20> sha1(std::span<const std::byte> message);
[[nodiscard]] std::array<std::byte, 16> md5(std::span<const std::byte> message);
[[nodiscard]] std::array<std::byte, 20> hmac_sha1(std::span<const std::byte> key, std::span<const std::byte> message);
[[nodiscard]] bool verify_hmac_sha1(
    std::span<const std::byte> key,
    std::span<const std::byte> message,
    std::span<const std::byte> tag,
    std::size_t tag_size
);
[[nodiscard]] secret_buffer hkdf_extract_sha1(std::span<const std::byte> salt, std::span<const std::byte> input);
[[nodiscard]] secret_buffer hkdf_expand_sha1(
    std::span<const std::byte> secret,
    std::span<const std::byte> info,
    std::size_t size
);
[[nodiscard]] secret_buffer pbkdf2_hmac_sha1(
    std::span<const std::byte> password,
    std::span<const std::byte> salt,
    std::uint32_t iterations,
    std::size_t size
);
} // namespace legacy

/// One traffic key and direction per context. The caller supplies a fresh 96-bit nonce for every seal.
/// Packet contains the payload followed by tag_size bytes of tag space. Failed authentication erases the payload.
/// seal() on a decrypting context, open() on an encrypting one, and any call on a moved-from context throw
/// std::logic_error.
class aead
{
public:
    static constexpr std::size_t nonce_size = 12;
    static constexpr std::size_t tag_size = 16;

    aead(cipher algorithm, direction mode, std::span<const std::byte> key);
    ~aead();
    aead(aead&&) noexcept;
    aead& operator=(aead&&) noexcept;
    void seal(
        std::span<const std::byte, nonce_size> nonce,
        std::span<const std::byte> aad,
        std::span<std::byte> packet
    );
    [[nodiscard]] bool open(
        std::span<const std::byte, nonce_size> nonce,
        std::span<const std::byte> aad,
        std::span<std::byte> packet
    );

private:
    friend struct packet_cipher;
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// One direction per key. Each call applies the AES permutation to exactly one block.
class aes_block
{
public:
    aes_block(direction mode, std::span<const std::byte> key);
    ~aes_block();
    aes_block(aes_block&&) noexcept;
    aes_block& operator=(aes_block&&) noexcept;

    [[nodiscard]] std::array<std::byte, 16> operator()(std::span<const std::byte, 16> input);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// CBC processes whole blocks in place without padding. Encrypt with a fresh, unpredictable IV.
/// Authenticate the IV and ciphertext before decryption.
class aes_cbc
{
public:
    aes_cbc(direction mode, std::span<const std::byte> key);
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
/// Set a fresh, unpredictable IV for each encryption stream. update() continues that stream.
/// A provider failure consumes the context and may leave partial output. Size errors are retryable.
class aes_cfb128
{
public:
    aes_cfb128(direction mode, std::span<const std::byte> key, std::span<const std::byte, 16> iv);
    ~aes_cfb128();
    aes_cfb128(aes_cfb128&&) noexcept;
    aes_cfb128& operator=(aes_cfb128&&) noexcept;

    void update(std::span<std::byte> input);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace legacy

/// Packet has a trailing tag_size-byte tag, as with aead. Each seal needs a fresh 24-byte nonce.
/// The payload and AAD may each be at most INT_MAX bytes.
class xchacha20_poly1305
{
public:
    static constexpr std::size_t nonce_size = 24;
    static constexpr std::size_t tag_size = 16;

    xchacha20_poly1305(direction mode, std::span<const std::byte, 32> key);
    ~xchacha20_poly1305();
    xchacha20_poly1305(xchacha20_poly1305&&) noexcept;
    xchacha20_poly1305& operator=(xchacha20_poly1305&&) noexcept;

    void seal(
        std::span<const std::byte, nonce_size> nonce,
        std::span<const std::byte> aad,
        std::span<std::byte> packet
    );
    [[nodiscard]] bool open(
        std::span<const std::byte, nonce_size> nonce,
        std::span<const std::byte> aad,
        std::span<std::byte> packet
    );

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// RFC 9001 section 5.4 header protection with the key set once; mask() costs one block operation per packet.
class header_protection
{
public:
    header_protection(cipher algorithm, std::span<const std::byte> key);
    ~header_protection();
    header_protection(header_protection&&) noexcept;
    header_protection& operator=(header_protection&&) noexcept;
    /// The sample starts four bytes after the start of the packet number.
    [[nodiscard]] std::array<std::byte, 5> mask(std::span<const std::byte, 16> sample);

private:
    friend struct packet_cipher;
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// One-off form of header_protection::mask.
[[nodiscard]] std::array<std::byte, 5> header_mask(
    cipher algorithm,
    std::span<const std::byte> key,
    std::span<const std::byte, 16> sample
);
} // namespace pace::crypto
#endif
