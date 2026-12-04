#pragma once

#include <pace/crypto/primitives.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
/// TLS NamedGroup code points (RFC 8446 section 4.2.7) that key_exchange supports.
enum class named_group : std::uint16_t
{
    p256 = 23,
    p384 = 24,
    x25519 = 29,
    x25519_mlkem768 = 0x11ec
};

/// The responder's share and the shared secret of key_exchange::accept.
struct exchange_result
{
    std::vector<std::byte> share{};
    secret_buffer secret{};
};

/// A fresh ephemeral TLS 1.3 key share. An invalid peer share throws std::system_error(protocol_error).
class key_exchange
{
public:
    explicit key_exchange(named_group group);
    ~key_exchange();
    key_exchange(key_exchange&&) noexcept;
    key_exchange& operator=(key_exchange&&) noexcept;

    /// The key_exchange bytes of a KeyShareEntry.
    [[nodiscard]] std::vector<std::byte> offer() const;
    /// The shared secret for the peer's KeyShareEntry bytes.
    [[nodiscard]] secret_buffer finish(std::span<const std::byte> peer_share) const;
    /// The responder side in one step: a fresh share and the shared secret for `peer_share`.
    [[nodiscard]] static exchange_result accept(named_group group, std::span<const std::byte> peer_share);

private:
    friend struct provider_access;
    // The classical private key: the X25519 scalar (for x25519_mlkem768, its X25519 component) or the
    // big-endian P-256 or P-384 scalar, padded to the field size. TLS clients expose it through
    // tls::client_hello_builder::ephemeral_private_key.
    [[nodiscard]] secret_buffer private_key() const;

    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// IKEv2 Diffie-Hellman groups (RFC 7296 section 3.3.2).
enum class ike_group : std::uint16_t
{
    modp2048 = 14,
    ecp256 = 19,
    ecp384 = 20
};

/// A fresh ephemeral exchange. MODP uses 256-byte big-endian integers; ECP offers X || Y and derives X.
/// An invalid peer share throws std::system_error(protocol_error).
class ike_key_exchange
{
public:
    explicit ike_key_exchange(ike_group group);
    ~ike_key_exchange();
    ike_key_exchange(ike_key_exchange&&) noexcept;
    ike_key_exchange& operator=(ike_key_exchange&&) noexcept;

    [[nodiscard]] std::vector<std::byte> offer() const;
    [[nodiscard]] secret_buffer finish(std::span<const std::byte> peer_share) const;

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// The X25519 public key of a 32-byte private scalar (RFC 7748).
[[nodiscard]] std::array<std::byte, 32> x25519_public(std::span<const std::byte, 32> private_key);
/// X25519 with a 32-byte peer public key. An invalid key or an all-zero result throws
/// std::system_error(protocol_error).
[[nodiscard]] secret_buffer x25519_shared(
    std::span<const std::byte, 32> private_key,
    std::span<const std::byte> public_key
);
} // namespace pace::crypto
#endif
