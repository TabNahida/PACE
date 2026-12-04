#pragma once

#include <pace/crypto/primitives.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
/// Raw Ed25519 (RFC 8032) with a 32-byte private seed.
[[nodiscard]] std::array<std::byte, 32> ed25519_public(std::span<const std::byte, 32> seed);
[[nodiscard]] std::array<std::byte, 64> ed25519_sign(
    std::span<const std::byte, 32> seed,
    std::span<const std::byte> message
);
[[nodiscard]] bool ed25519_verify(
    std::span<const std::byte, 32> public_key,
    std::span<const std::byte> message,
    std::span<const std::byte> signature
);
} // namespace pace::crypto
#endif
