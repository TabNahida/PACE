#include "crypto/modp.hpp"

#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "crypto/openssl.hpp"
#include "crypto/vendor/bearssl/modpow.h"

#include <ranges>

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

namespace
{
constexpr int modulus_bits = 2048;
constexpr int modulus_bytes = modulus_bits / 8;
constexpr int limb_bits = 31;
constexpr int limb_count = (modulus_bits + limb_bits - 1) / limb_bits;
using limbs = std::array<std::uint32_t, 1 + limb_count>;

limbs public_limbs(const BIGNUM* number)
{
    std::array<std::byte, modulus_bytes> encoded{};
    openssl::check(BN_bn2binpad(number, raw(encoded.data()), modulus_bytes) == modulus_bytes);

    limbs result{};
    result.front() = (modulus_bits / limb_bits) * 32 + modulus_bits % limb_bits;
    std::uint64_t accumulator = 0;
    unsigned bits = 0;
    std::size_t word = 1;
    for (const auto byte : std::views::reverse(encoded))
    {
        accumulator |= std::to_integer<std::uint64_t>(byte) << bits;
        bits += 8;
        if (bits >= limb_bits)
        {
            result[word++] = static_cast<std::uint32_t>(accumulator & 0x7fffffff);
            bits -= limb_bits;
            accumulator >>= limb_bits;
        }
    }
    result.back() = static_cast<std::uint32_t>(accumulator);
    return result;
}
} // namespace

secret_buffer modp2048_power(const BIGNUM* base, bytes exponent, const BIGNUM* prime, BN_CTX* context)
{
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> base_mont(BN_new(), BN_free);
    openssl::check(base_mont != nullptr);
    openssl::check(BN_lshift(base_mont.get(), base, limb_count * limb_bits));
    openssl::check(BN_nnmod(base_mont.get(), base_mont.get(), prime, context));
    const auto modulus = public_limbs(prime);
    const auto input = public_limbs(base_mont.get());

    // Only public values enter BIGNUM. The secret result keeps all limbs through export.
    std::array<limbs, 3> scratch{};
    const cleanse guard({reinterpret_cast<std::byte*>(scratch.data()), sizeof(scratch)});
    auto& [result, t1, t2] = scratch;
    // p ends in all ones: -1/p modulo 2^31 is 1.
    pace_vendor_i31_modpow(
        result.data(),
        input.data(),
        raw(exponent.data()),
        exponent.size(),
        modulus.data(),
        1,
        t1.data(),
        t2.data()
    );
    secret_buffer output(modulus_bytes);
    pace_vendor_i31_encode(raw(output.data()), output.size(), result.data());
    return output;
}
} // namespace pace::crypto
