#pragma once

#include <pace/crypto/provider.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
std::array<std::uint8_t, 32> ed25519_public(std::span<const std::uint8_t, 32> seed);
std::array<std::uint8_t, 64> ed25519_sign(std::span<const std::uint8_t, 32> seed, bytes message);
[[nodiscard]] bool ed25519_verify(std::span<const std::uint8_t, 32> public_key, bytes message, bytes proof);
} // namespace pace::crypto
#endif
