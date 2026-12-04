#pragma once

#include <pace/crypto/primitives.hpp>

#include <cstddef>
#include <optional>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
/// RFC 9180 HPKE in base mode with DHKEM(X25519, HKDF-SHA256), HKDF-SHA256 and the AES-128-GCM or
/// ChaCha20-Poly1305 AEAD; other suites and modes are not supported. A sender seals and a recipient opens, each
/// message with the next sequence number. Calls on a moved-from context throw std::logic_error.
class hpke
{
public:
    /// Encapsulates to the 32-byte X25519 `recipient_public` key. An invalid key, including one of another size,
    /// throws std::system_error(protocol_error).
    [[nodiscard]] static hpke sender(
        cipher algorithm,
        std::span<const std::byte> recipient_public,
        std::span<const std::byte> info
    );
    /// Decapsulates the 32-byte `encapsulated` key with the recipient's private key. An invalid key, including one
    /// of another size, throws std::system_error(protocol_error).
    [[nodiscard]] static hpke recipient(
        cipher algorithm,
        std::span<const std::byte, 32> private_key,
        std::span<const std::byte> encapsulated,
        std::span<const std::byte> info
    );
    ~hpke();
    hpke(hpke&&) noexcept;
    hpke& operator=(hpke&&) noexcept;

    /// The sender's encapsulated key, to send with the first message.
    [[nodiscard]] std::array<std::byte, 32> encapsulated_key() const;
    /// Seals the next message: the ciphertext followed by a 16-byte tag.
    [[nodiscard]] std::vector<std::byte> seal(std::span<const std::byte> aad, std::span<const std::byte> plaintext);
    /// Opens the next message, or returns nothing when authentication fails; a failure does not consume a
    /// sequence number.
    [[nodiscard]] std::optional<std::vector<std::byte>> open(
        std::span<const std::byte> aad,
        std::span<const std::byte> ciphertext
    );
    /// The RFC 9180 secret export of `length` bytes for `context`.
    [[nodiscard]] secret_buffer export_secret(std::span<const std::byte> context, std::size_t length) const;

private:
    struct implementation;
    explicit hpke(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::crypto
#endif
