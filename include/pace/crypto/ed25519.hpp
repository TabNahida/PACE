#pragma once

#include <pace/crypto/provider.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
std::array<std::byte, 32> ed25519_public(std::span<const std::byte, 32> seed);
std::array<std::byte, 64> ed25519_sign(std::span<const std::byte, 32> seed, std::span<const std::byte> message);
[[nodiscard]] bool ed25519_verify(
    std::span<const std::byte, 32> public_key,
    std::span<const std::byte> message,
    std::span<const std::byte> proof
);
} // namespace pace::crypto
#endif
