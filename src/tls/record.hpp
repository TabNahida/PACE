#pragma once

#include <pace/crypto/primitives.hpp>

#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <system_error>

namespace pace::tls
{
enum class record_version
{
    tls12,
    tls13
};

// floor(2^24.5), including Finished and the final alert (RFC 9325 section 4.4).
#ifndef PACE_TLS12_AES_GCM_RECORD_LIMIT
#define PACE_TLS12_AES_GCM_RECORD_LIMIT 23726566
#endif
inline constexpr std::uint64_t tls12_aes_gcm_record_limit = PACE_TLS12_AES_GCM_RECORD_LIMIT;
static_assert(tls12_aes_gcm_record_limit >= 2 && tls12_aes_gcm_record_limit <= 23726566);

class record_key_exhausted : public std::system_error
{
public:
    record_key_exhausted()
        : std::system_error(std::make_error_code(std::errc::value_too_large), "TLS 1.2 AES-GCM key usage limit reached")
    {
    }
};

enum class content_type : std::uint8_t
{
    change_cipher_spec = 20,
    alert = 21,
    handshake = 22,
    application = 23
};

// Private output for gathered TLS records. A no-argument resize starts
// the byte lifetimes without clearing them. Only use it when the provider
// writes the entire region before any bytes are made visible to the socket.
template <class T>
struct record_allocator
{
    using value_type = T;

    record_allocator() = default;

    template <class U>
    record_allocator(const record_allocator<U>&) noexcept
    {
    }

    T* allocate(std::size_t n)
    {
        return std::allocator<T>{}.allocate(n);
    }

    void deallocate(T* storage, std::size_t n) noexcept
    {
        std::allocator<T>{}.deallocate(storage, n);
    }

    void construct(T* address)
    {
        ::new (static_cast<void*>(address)) T;
    }

    bool operator==(const record_allocator&) const noexcept = default;
};

using record_output = std::vector<std::byte, record_allocator<std::byte>>;

// The current contiguous prefix and the remaining gathered buffers. HTTP transports
// lend the segments until the write completes, including across a partial socket send.
struct record_source
{
    std::span<const std::byte> head;
    std::span<const std::string_view> tail{};

    void advance(std::size_t count);
    void copy_to(std::span<std::byte> destination);
};

struct record_view
{
    content_type type;
    std::span<const std::byte> payload;
};

struct plaintext_record
{
    content_type type;
    std::vector<std::byte> payload;
};

crypto::secret_buffer expand_label(
    crypto::hash algorithm,
    std::span<const std::byte> secret,
    std::string_view label,
    std::span<const std::byte> context,
    std::size_t length
);

// A single read or write epoch. TLS 1.2 takes the key and fixed IV from the key block.
// TLS 1.3 derives both from its handshake or application traffic secret.
class record_protection
{
public:
    static record_protection tls12(
        crypto::cipher algorithm,
        crypto::direction direction,
        std::span<const std::byte> key,
        std::span<const std::byte> iv
    );
    static record_protection tls13(
        crypto::cipher algorithm,
        crypto::direction direction,
        std::span<const std::byte> traffic_secret
    );
    ~record_protection();
    record_protection(record_protection&&) noexcept = default;

    std::vector<std::byte> seal(content_type type, std::span<const std::byte> plaintext, std::size_t padding = 0);
    void append_sealed(
        std::vector<std::byte>& output,
        content_type type,
        std::span<const std::byte> plaintext,
        std::size_t padding = 0
    );
    template <class Buffer>
    void append_sealed(
        Buffer& output,
        content_type type,
        record_source& source,
        std::size_t length,
        std::size_t padding
    );
    plaintext_record open(std::span<const std::byte> record);
    record_view open_in_place(std::span<std::byte> record);
    content_type append_opened(std::span<const std::byte> record, std::vector<std::byte>& payload);
    /// Whether `record` authenticates at the current sequence number. Changes nothing, so a server can trial-decrypt
    /// rejected early data with one epoch (RFC 8446 section 4.2.10).
    [[nodiscard]] bool authenticates(std::span<const std::byte> record);
    /// True once a TLS 1.3 AES-GCM write epoch is halfway to its confidentiality limit: send KeyUpdate.
    [[nodiscard]] bool needs_rekey() const noexcept;
    [[nodiscard]] bool can_write_before_close(std::size_t records) const noexcept;

private:
    record_protection(
        record_version version,
        crypto::cipher algorithm,
        crypto::direction direction,
        std::span<const std::byte> key,
        std::span<const std::byte> iv
    );
    void check_epoch(crypto::direction direction) const;
    // Acquire writable payload storage only after validating the record envelope.
    template <class Packet>
    std::optional<std::span<const std::byte>> unseal(std::span<const std::byte> record, Packet writable);
    template <class Packet>
    record_view open_record(std::span<const std::byte> record, Packet writable);
    friend struct record_test_access;
    record_version version_;
    crypto::direction direction_;
    crypto::aead aead_;
    std::array<std::byte, 12> iv_{};
    bool explicit_nonce_;
    bool failed_ = false;
    std::uint64_t sequence_ = 0;
    std::uint64_t limit_ = 0;
};
} // namespace pace::tls
