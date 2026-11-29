#pragma once

#include <pace/crypto/provider.hpp>

#include <cstddef>
#include <string>

namespace pace::tls
{
enum class record_version
{
    tls12,
    tls13
};

enum class content_type : std::uint8_t
{
    change_cipher_spec = 20,
    alert = 21,
    handshake = 22,
    application = 23
};

struct plaintext_record
{
    content_type type;
    crypto::buffer payload;
};

crypto::buffer expand_label(
    crypto::hash algorithm,
    crypto::bytes secret,
    std::string_view label,
    crypto::bytes context,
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
        crypto::bytes key,
        crypto::bytes iv
    );
    static record_protection tls13(crypto::cipher algorithm, crypto::direction direction, crypto::bytes traffic_secret);
    ~record_protection();
    record_protection(record_protection&&) noexcept = default;

    crypto::buffer seal(content_type type, crypto::bytes plaintext, std::size_t padding = 0);
    plaintext_record open(crypto::bytes record);
    /// True once a TLS 1.3 AES-GCM write epoch is halfway to its confidentiality limit: send KeyUpdate.
    [[nodiscard]] bool needs_rekey() const noexcept;

private:
    record_protection(
        record_version version,
        crypto::cipher algorithm,
        crypto::direction direction,
        crypto::bytes key,
        crypto::bytes iv
    );
    void check_epoch(crypto::direction direction) const;
    friend struct record_test_access;
    record_version version_;
    crypto::direction direction_;
    crypto::aead aead_;
    std::array<std::uint8_t, 12> iv_{};
    bool explicit_nonce_;
    bool failed_ = false;
    std::uint64_t sequence_ = 0;
    std::uint64_t limit_ = 0;
};
} // namespace pace::tls
