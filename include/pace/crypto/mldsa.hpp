#pragma once

#include <pace/crypto/primitives.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
/// The per-signature randomness of ML-DSA signing (rnd in FIPS 204 algorithm 2).
enum class mldsa_signing
{
    /// Fresh random bytes from the provider's generator, the variant FIPS 204 recommends.
    hedged,
    /// 32 zero bytes (Go's SignDeterministic): the same key, message and context always give the same signature.
    /// With AWS-LC this requires --mldsa_backend=botan.
    deterministic
};

/// Whether the provider advertises this signing mode with context support.
[[nodiscard]] bool supports_mldsa65_signing(mldsa_signing mode) noexcept;

/// ML-DSA-65 (FIPS 204) with a 32-byte private seed, the key generation seed ξ (Go's crypto/mldsa
/// NewPrivateKey(MLDSA65(), seed)). Returns the 1952-byte encoded public key.
[[nodiscard]] std::vector<std::byte> mldsa65_public(std::span<const std::byte, 32> seed);
/// Pure ML-DSA-65 signing, hedged unless `mode` asks for the deterministic variant. Returns a 3309-byte signature.
/// A context longer than 255 bytes throws std::length_error; a provider that cannot sign in `mode` or with a
/// context throws std::system_error(operation_not_supported).
[[nodiscard]] std::vector<std::byte> mldsa65_sign(
    std::span<const std::byte, 32> seed,
    std::span<const std::byte> message,
    std::span<const std::byte> context = {},
    mldsa_signing mode = mldsa_signing::hedged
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
