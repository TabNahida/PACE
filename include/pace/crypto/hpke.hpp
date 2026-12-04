#pragma once

#include <pace/crypto/provider.hpp>

#include <cstddef>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
// RFC 9180 base mode with DHKEM(X25519, HKDF-SHA256) and HKDF-SHA256.
class hpke
{
public:
    static hpke sender(cipher algorithm, std::span<const std::byte> recipient_public, std::span<const std::byte> info);
    static hpke recipient(
        cipher algorithm,
        std::span<const std::byte, 32> private_key,
        std::span<const std::byte> encapsulated,
        std::span<const std::byte> info
    );
    ~hpke();
    hpke(hpke&&) noexcept;
    hpke& operator=(hpke&&) noexcept;

    std::array<std::byte, 32> encapsulated_key() const;
    std::vector<std::byte> seal(std::span<const std::byte> aad, std::span<const std::byte> plaintext);
    [[nodiscard]] std::vector<std::byte> open(std::span<const std::byte> aad, std::span<const std::byte> ciphertext);
    secret_buffer export_secret(std::span<const std::byte> context, std::size_t length) const;

private:
    struct implementation;
    explicit hpke(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::crypto
#endif
