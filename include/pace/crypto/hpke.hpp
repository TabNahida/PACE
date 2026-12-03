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
    static hpke sender(cipher algorithm, bytes recipient_public, bytes info);
    static hpke recipient(
        cipher algorithm,
        std::span<const std::uint8_t, 32> private_key,
        bytes encapsulated,
        bytes info
    );
    ~hpke();
    hpke(hpke&&) noexcept;
    hpke& operator=(hpke&&) noexcept;

    std::array<std::uint8_t, 32> encapsulated_key() const;
    buffer seal(bytes aad, bytes plaintext);
    [[nodiscard]] buffer open(bytes aad, bytes ciphertext);
    secret_buffer export_secret(bytes context, std::size_t length) const;

private:
    struct implementation;
    explicit hpke(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::crypto
#endif
