#include <pace/crypto/mldsa.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "crypto/openssl.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <system_error>

#include <openssl/err.h>
#include <openssl/evp.h>
#ifndef OPENSSL_IS_AWSLC
#include <openssl/core_names.h>
#endif

#ifdef OPENSSL_IS_AWSLC
// AWS-LC's EVP interface signs ML-DSA only with fresh randomness. Its ML-DSA module exports the FIPS 204
// internal signing function, declared in crypto/fipsmodule/ml_dsa/ml_dsa.h (not installed); deterministic signing
// is ML-DSA.Sign_internal with rnd = 0^32 and the pure-mode prefix 0 || |ctx| || ctx (FIPS 204 algorithm 2).
// The declaration below matches lines 133-137 of that header in AWS-LC 5.12.0 (API version 37).
#if AWSLC_API_VERSION != 37
#error "New AWS-LC API version: recheck ml_dsa_65_sign_internal against crypto/fipsmodule/ml_dsa/ml_dsa.h"
#endif
extern "C"
{
    OPENSSL_EXPORT int ml_dsa_65_sign_internal(
        const uint8_t* private_key,
        uint8_t* sig,
        size_t* sig_len,
        const uint8_t* message,
        size_t message_len,
        const uint8_t* pre,
        size_t pre_len,
        const uint8_t* rnd
    );
}
#endif

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

namespace
{
using key_ptr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

constexpr std::size_t public_key_size = 1952;
constexpr std::size_t signature_size = 3309;
constexpr std::size_t max_context_size = 255;
#ifdef OPENSSL_IS_AWSLC
constexpr std::size_t private_key_size = 4032;
#endif

key_ptr owned(EVP_PKEY* key)
{
    key_ptr result(key, EVP_PKEY_free);
    openssl::check(result != nullptr);
    return result;
}

key_ptr seed_key(std::span<const std::byte, 32> seed)
{
#ifdef OPENSSL_IS_AWSLC
    return owned(EVP_PKEY_pqdsa_new_raw_private_key(NID_MLDSA65, raw(seed.data()), seed.size()));
#else
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        EVP_PKEY_CTX_new_from_name(nullptr, "ML-DSA-65", nullptr),
        EVP_PKEY_CTX_free
    );
    openssl::check(ctx != nullptr);
    openssl::check(EVP_PKEY_fromdata_init(ctx.get()));
    // The provider copies the seed; the parameter only borrows it.
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(
            OSSL_PKEY_PARAM_ML_DSA_SEED,
            const_cast<std::byte*>(seed.data()),
            seed.size()
        ),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY* key = nullptr;
    openssl::check(EVP_PKEY_fromdata(ctx.get(), &key, EVP_PKEY_KEYPAIR, params));
    return owned(key);
#endif
}

#ifndef OPENSSL_IS_AWSLC
// Providers ignore parameters they do not know. Refuse one that cannot take these rather than sign with fresh
// randomness or sign and verify without the context.
void require_settable(EVP_PKEY_CTX* ctx, std::initializer_list<const char*> names)
{
    const OSSL_PARAM* settable = EVP_PKEY_CTX_settable_params(ctx);
    for (const char* name : names)
    {
        if (settable == nullptr || OSSL_PARAM_locate_const(settable, name) == nullptr)
        {
            ERR_clear_error();
            throw std::system_error(
                std::make_error_code(std::errc::operation_not_supported),
                std::string("the ML-DSA-65 provider does not support the parameter ") + name
            );
        }
    }
}
#endif
} // namespace

std::vector<std::byte> mldsa65_public(std::span<const std::byte, 32> seed)
{
    const auto key = seed_key(seed);
    buffer output(public_key_size);
    auto size = output.size();
    openssl::check(EVP_PKEY_get_raw_public_key(key.get(), raw(output.data()), &size));
    openssl::check(size == public_key_size);
    return output;
}

std::vector<std::byte> mldsa65_sign(std::span<const std::byte, 32> seed, bytes message, bytes context)
{
    if (context.size() > max_context_size)
    {
        throw std::length_error("ML-DSA context longer than 255 bytes");
    }
    buffer output(signature_size);
    std::size_t size = 0;
#ifdef OPENSSL_IS_AWSLC
    // The raw private key of an AWS-LC ML-DSA key is the expanded FIPS 204 encoding.
    std::array<std::byte, private_key_size> private_key{};
    const cleanse wipe(private_key);
    {
        const auto key = seed_key(seed);
        auto private_size = private_key.size();
        openssl::check(EVP_PKEY_get_raw_private_key(key.get(), raw(private_key.data()), &private_size));
        openssl::check(private_size == private_key_size);
    }
    std::array<std::byte, 2 + max_context_size> prefix{};
    prefix[1] = static_cast<std::byte>(context.size());
    std::ranges::copy(context, prefix.begin() + 2);
    static constexpr std::array<std::uint8_t, 32> deterministic{};
    openssl::check(ml_dsa_65_sign_internal(
        raw(private_key.data()),
        raw(output.data()),
        &size,
        openssl::data(message),
        message.size(),
        raw(prefix.data()),
        2 + context.size(),
        deterministic.data()
    ));
#else
    const auto key = seed_key(seed);
    auto ctx = openssl::new_digest();
    int deterministic = 1;
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_int(OSSL_SIGNATURE_PARAM_DETERMINISTIC, &deterministic),
        OSSL_PARAM_construct_octet_string(
            OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<unsigned char*>(openssl::data(context)),
            context.size()
        ),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY_CTX* key_ctx = nullptr;
    openssl::check(EVP_DigestSignInit_ex(ctx.get(), &key_ctx, nullptr, nullptr, nullptr, key.get(), params));
    require_settable(key_ctx, {OSSL_SIGNATURE_PARAM_DETERMINISTIC, OSSL_SIGNATURE_PARAM_CONTEXT_STRING});
    size = output.size();
    openssl::check(EVP_DigestSign(ctx.get(), raw(output.data()), &size, openssl::data(message), message.size()));
#endif
    openssl::check(size == signature_size);
    return output;
}

bool mldsa65_verify(bytes public_key, bytes message, bytes signature, bytes context)
{
    if (public_key.size() != public_key_size || signature.size() != signature_size || context.size() > max_context_size)
    {
        return false;
    }
    auto ctx = openssl::new_digest();
#ifdef OPENSSL_IS_AWSLC
    const auto key = owned(EVP_PKEY_pqdsa_new_raw_public_key(NID_MLDSA65, raw(public_key.data()), public_key.size()));
    EVP_PKEY_CTX* key_ctx = nullptr;
    openssl::check(EVP_DigestVerifyInit(ctx.get(), &key_ctx, nullptr, nullptr, key.get()));
    if (!context.empty())
    {
        openssl::check(EVP_PKEY_CTX_set1_signature_context_string(key_ctx, raw(context.data()), context.size()));
    }
#else
    const auto key =
        owned(EVP_PKEY_new_raw_public_key_ex(nullptr, "ML-DSA-65", nullptr, raw(public_key.data()), public_key.size()));
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(
            OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<unsigned char*>(openssl::data(context)),
            context.size()
        ),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY_CTX* key_ctx = nullptr;
    openssl::check(EVP_DigestVerifyInit_ex(ctx.get(), &key_ctx, nullptr, nullptr, nullptr, key.get(), params));
    if (!context.empty())
    {
        require_settable(key_ctx, {OSSL_SIGNATURE_PARAM_CONTEXT_STRING});
    }
#endif
    const bool valid =
        EVP_DigestVerify(ctx.get(), raw(signature.data()), signature.size(), openssl::data(message), message.size())
        == 1;
    if (!valid)
    {
        ERR_clear_error();
    }
    return valid;
}
} // namespace pace::crypto
