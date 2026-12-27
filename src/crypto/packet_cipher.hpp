#pragma once
#include <pace/crypto/primitives.hpp>

namespace pace::crypto
{
// The transport retains the plaintext frame for loss recovery. Encrypt directly into the packet's
// final storage, where the last 16 bytes hold its authentication tag.
struct packet_cipher
{
    static void seal(
        aead& key,
        std::span<const std::byte, 12> nonce,
        std::span<const std::byte> aad,
        std::span<const std::byte> plaintext,
        std::span<std::byte> output
    );
    // Seal disjoint, borrowed record fragments into a single contiguous output.
    static void seal_parts(
        aead& key,
        std::span<const std::byte, 12> nonce,
        std::span<const std::byte> aad,
        std::span<const std::span<const std::byte>> parts,
        std::span<std::byte> output
    );
    static void masks(header_protection& key, std::span<std::array<std::byte, 16>> samples);
};
} // namespace pace::crypto
