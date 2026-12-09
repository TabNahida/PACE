#pragma once

#include <pace/crypto/primitives.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
/// ML-DSA-65 (FIPS 204) with a 32-byte private seed, the key generation seed ξ (Go's crypto/mldsa
/// NewPrivateKey(MLDSA65(), seed)). Returns the 1952-byte encoded public key.
[[nodiscard]] std::vector<std::byte> mldsa65_public(std::span<const std::byte, 32> seed);
/// Deterministic pure ML-DSA-65 signing (rnd = 0³², Go's SignDeterministic). Returns a 3309-byte signature.
/// A context longer than 255 bytes throws std::length_error.
[[nodiscard]] std::vector<std::byte> mldsa65_sign(
    std::span<const std::byte, 32> seed,
    std::span<const std::byte> message,
    std::span<const std::byte> context = {}
);
/// False for a malformed public key or signature, a context longer than 255 bytes, or a signature that does not
/// verify.
[[nodiscard]] bool mldsa65_verify(
    std::span<const std::byte> public_key,
    std::span<const std::byte> message,
    std::span<const std::byte> signature,
    std::span<const std::byte> context = {}
);
} // namespace pace::crypto
#endif
