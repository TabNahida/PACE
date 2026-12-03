#include <pace/crypto/ed25519.hpp>
#include "crypto/openssl.hpp"

namespace pace::crypto
{
namespace
{
using key_ptr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

key_ptr seed_key(std::span<const std::uint8_t, 32> seed)
{
    key_ptr key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()), EVP_PKEY_free);
    openssl::check(key != nullptr);
    return key;
}
} // namespace

std::array<std::uint8_t, 32> ed25519_public(std::span<const std::uint8_t, 32> seed)
{
    auto key = seed_key(seed);
    std::array<std::uint8_t, 32> output{};
    auto size = output.size();
    openssl::check(EVP_PKEY_get_raw_public_key(key.get(), output.data(), &size));
    openssl::check(size == output.size());
    return output;
}

std::array<std::uint8_t, 64> ed25519_sign(std::span<const std::uint8_t, 32> seed, bytes message)
{
    auto key = seed_key(seed);
    auto ctx = openssl::new_digest();
    openssl::check(EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key.get()));
    std::array<std::uint8_t, 64> output{};
    auto size = output.size();
    openssl::check(EVP_DigestSign(ctx.get(), output.data(), &size, openssl::data(message), message.size()));
    openssl::check(size == output.size());
    return output;
}

bool ed25519_verify(std::span<const std::uint8_t, 32> public_key, bytes message, bytes proof)
{
    if (proof.size() != 64)
    {
        return false;
    }
    const key_ptr key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, public_key.data(), public_key.size()),
        EVP_PKEY_free
    );
    openssl::check(key != nullptr);
    auto ctx = openssl::new_digest();
    openssl::check(EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()));
    return EVP_DigestVerify(ctx.get(), proof.data(), proof.size(), openssl::data(message), message.size()) == 1;
}
} // namespace pace::crypto
