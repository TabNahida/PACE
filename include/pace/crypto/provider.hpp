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

void erase(std::span<std::uint8_t> data) noexcept;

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
        erase({reinterpret_cast<std::uint8_t*>(storage), count * sizeof(T)});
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

    std::uint8_t* data() noexcept
    {
        return storage_.data();
    }

    const std::uint8_t* data() const noexcept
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

    std::uint8_t* begin() noexcept
    {
        return data();
    }

    const std::uint8_t* begin() const noexcept
    {
        return data();
    }

    std::uint8_t* end() noexcept
    {
        return data() + size_;
    }

    const std::uint8_t* end() const noexcept
    {
        return data() + size_;
    }

    void resize(std::size_t size);
    void clear() noexcept;
    void assign(bytes input);
    bool operator==(const secret_buffer& other) const noexcept;

private:
    // Keep retained bytes alive and zeroed past the logical end.
    std::vector<std::uint8_t, secret_allocator<std::uint8_t>> storage_;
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
buffer digest(hash algorithm, bytes message);
secret_buffer hmac(hash algorithm, bytes key, bytes message);
secret_buffer hkdf_extract(hash algorithm, bytes salt, bytes input);
// HKDF expand accepts up to 32 KiB of info, including for SHA-1.
secret_buffer hkdf_expand(hash algorithm, bytes secret, bytes info, std::size_t size);
secret_buffer tls12_prf(hash algorithm, bytes secret, std::string_view label, bytes seed, std::size_t size);
void random_bytes(std::span<std::uint8_t> output);

class hash_context;
class hmac_context;

namespace legacy
{
hash_context new_sha1();
hash_context new_md5();
hmac_context new_hmac_sha1(bytes key);
} // namespace legacy

// finish() and provider update failure consume a hash or HMAC context.
class hash_context
{
public:
    explicit hash_context(hash algorithm);
    ~hash_context();
    hash_context(hash_context&&) noexcept;
    hash_context& operator=(hash_context&&) noexcept;

    void update(bytes input);
    buffer finish();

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
    hmac_context(hash algorithm, bytes key);
    ~hmac_context();
    hmac_context(hmac_context&&) noexcept;
    hmac_context& operator=(hmac_context&&) noexcept;

    void update(bytes input);
    secret_buffer finish();

private:
    friend hmac_context legacy::new_hmac_sha1(bytes key);
    explicit hmac_context(bytes sha1_key);

    struct implementation;
    std::unique_ptr<implementation> impl_;
};

std::array<std::uint8_t, 16> blake2s_mac_128(bytes key, bytes message);
std::array<std::uint8_t, 32> blake2s_mac_256(bytes key, bytes message);
// Verify only a tag of the selected native length.
[[nodiscard]] bool verify_blake2s_mac_128(bytes key, bytes message, bytes tag);
[[nodiscard]] bool verify_blake2s_mac_256(bytes key, bytes message, bytes tag);
secret_buffer blake3_derive_key(std::string_view context, bytes material, std::size_t size);

// Pass the protocol's tag size explicitly. An empty tag or a length mismatch fails verification.
[[nodiscard]] bool verify_hmac(hash algorithm, bytes key, bytes message, bytes tag, std::size_t tag_size);

namespace legacy
{
std::array<std::uint8_t, 20> sha1(bytes message);
std::array<std::uint8_t, 16> md5(bytes message);
std::array<std::uint8_t, 20> hmac_sha1(bytes key, bytes message);
[[nodiscard]] bool verify_hmac_sha1(bytes key, bytes message, bytes tag, std::size_t tag_size);
secret_buffer hkdf_extract_sha1(bytes salt, bytes input);
secret_buffer hkdf_expand_sha1(bytes secret, bytes info, std::size_t size);
secret_buffer pbkdf2_hmac_sha1(bytes password, bytes salt, std::uint32_t iterations, std::size_t size);
} // namespace legacy

// One traffic key and direction per context. The caller supplies a fresh 96-bit nonce for every seal.
// Packet contains the payload followed by 16 bytes of tag space. Failed authentication erases the payload.
class aead
{
public:
    aead(cipher algorithm, direction mode, bytes key);
    ~aead();
    aead(aead&&) noexcept;
    void seal(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet);
    [[nodiscard]] bool open(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// One direction per key. Each call applies the AES permutation to exactly one block.
class aes_block
{
public:
    aes_block(bytes key, direction mode);
    ~aes_block();
    aes_block(aes_block&&) noexcept;
    aes_block& operator=(aes_block&&) noexcept;

    std::array<std::uint8_t, 16> operator()(std::span<const std::uint8_t, 16> input);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

// CBC processes whole blocks in place without padding. Encrypt with a fresh, unpredictable IV.
// Authenticate the IV and ciphertext before decryption.
class aes_cbc
{
public:
    aes_cbc(bytes key, direction mode);
    ~aes_cbc();
    aes_cbc(aes_cbc&&) noexcept;
    aes_cbc& operator=(aes_cbc&&) noexcept;

    void crypt(std::span<const std::uint8_t, 16> iv, std::span<std::uint8_t> input);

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
    aes_cfb128(bytes key, direction mode, std::span<const std::uint8_t, 16> iv);
    ~aes_cfb128();
    aes_cfb128(aes_cfb128&&) noexcept;
    aes_cfb128& operator=(aes_cfb128&&) noexcept;

    void update(std::span<std::uint8_t> input);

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
    xchacha20_poly1305(direction mode, std::span<const std::uint8_t, 32> key);
    ~xchacha20_poly1305();
    xchacha20_poly1305(xchacha20_poly1305&&) noexcept;
    xchacha20_poly1305& operator=(xchacha20_poly1305&&) noexcept;

    void seal(std::span<const std::uint8_t, 24> nonce, bytes aad, std::span<std::uint8_t> packet);
    [[nodiscard]] bool open(std::span<const std::uint8_t, 24> nonce, bytes aad, std::span<std::uint8_t> packet);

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
