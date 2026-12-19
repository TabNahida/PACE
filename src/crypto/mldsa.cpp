#include <pace/crypto/mldsa.hpp>
#include "crypto/bytes.hpp"
#include "crypto/openssl.hpp"

#include <initializer_list>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef PACE_MLDSA_BOTAN
#include <botan/ml_dsa.h>
#include <botan/pubkey.h>
#include <botan/system_rng.h>
#endif
#include <openssl/err.h>
#include <openssl/evp.h>
#ifndef OPENSSL_IS_AWSLC
#include <openssl/core_names.h>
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

[[maybe_unused, noreturn]] void unsupported(const std::string& what)
{
    ERR_clear_error();
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), what);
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
            unsupported(std::string("the ML-DSA-65 provider does not support the parameter ") + name);
        }
    }
}
#endif
} // namespace

bool supports_mldsa65_signing(mldsa_signing mode) noexcept
{
#ifdef PACE_MLDSA_BOTAN
    if (mode == mldsa_signing::deterministic)
    {
        return true;
    }
#endif
#ifdef OPENSSL_IS_AWSLC
    return mode == mldsa_signing::hedged;
#else
    if (mode != mldsa_signing::hedged && mode != mldsa_signing::deterministic)
    {
        return false;
    }
    const bool marked = ERR_set_mark() == 1;
    const std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)> algorithm(
        EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr),
        EVP_SIGNATURE_free
    );
    const auto* params = algorithm ? EVP_SIGNATURE_settable_ctx_params(algorithm.get()) : nullptr;
    if (marked)
    {
        ERR_pop_to_mark();
    }
    else
    {
        ERR_clear_error();
    }
    return params && OSSL_PARAM_locate_const(params, OSSL_SIGNATURE_PARAM_CONTEXT_STRING)
           && (mode == mldsa_signing::hedged || OSSL_PARAM_locate_const(params, OSSL_SIGNATURE_PARAM_DETERMINISTIC));
#endif
}

std::vector<std::byte> mldsa65_public(std::span<const std::byte, 32> seed)
{
    const auto key = seed_key(seed);
    buffer output(public_key_size);
    auto size = output.size();
    openssl::check(EVP_PKEY_get_raw_public_key(key.get(), raw(output.data()), &size));
    openssl::check(size == public_key_size);
    return output;
}

std::vector<std::byte> mldsa65_sign(
    std::span<const std::byte, 32> seed,
    bytes message,
    bytes context,
    mldsa_signing mode
)
{
    if (context.size() > max_context_size)
    {
        throw std::length_error("ML-DSA context longer than 255 bytes");
    }
    if (mode != mldsa_signing::hedged && mode != mldsa_signing::deterministic)
    {
        throw std::invalid_argument("unknown ML-DSA signing mode");
    }
#ifdef PACE_MLDSA_BOTAN
    if (mode == mldsa_signing::deterministic)
    {
        try
        {
            auto& rng = Botan::system_rng();
            const Botan::ML_DSA_PrivateKey key({raw(seed.data()), seed.size()}, Botan::ML_DSA_Mode::ML_DSA_6x5);
            const auto options = Botan::PK_Signature_Options()
                                     .with_context(std::span(raw(context.data()), context.size()))
                                     .with_deterministic_signature();
            Botan::PK_Signer signer(key, rng, options);
            const auto signature = signer.sign_message(std::span(raw(message.data()), message.size()), rng);
            if (signature.size() != signature_size)
            {
                throw std::runtime_error("invalid Botan ML-DSA-65 signature size");
            }
            return detail::copy(std::as_bytes(std::span(signature)));
        }
        catch (const Botan::Exception& error)
        {
            throw std::runtime_error(error.what());
        }
    }
#elif defined(OPENSSL_IS_AWSLC)
    // AWS-LC's public interface signs ML-DSA only with fresh randomness.
    if (mode == mldsa_signing::deterministic)
    {
        unsupported("AWS-LC does not support deterministic ML-DSA-65 signing");
    }
#endif
    const auto key = seed_key(seed);
    auto ctx = openssl::new_digest();
    EVP_PKEY_CTX* key_ctx = nullptr;
#ifdef OPENSSL_IS_AWSLC
    openssl::check(EVP_DigestSignInit(ctx.get(), &key_ctx, nullptr, nullptr, key.get()));
    if (!context.empty())
    {
        openssl::check(EVP_PKEY_CTX_set1_signature_context_string(key_ctx, raw(context.data()), context.size()));
    }
#else
    int deterministic = 1;
    const OSSL_PARAM context_param = OSSL_PARAM_construct_octet_string(
        OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
        const_cast<unsigned char*>(openssl::data(context)),
        context.size()
    );
    // Hedged is the provider's default; only the deterministic variant needs a parameter.
    const OSSL_PARAM hedged_params[] = {context_param, OSSL_PARAM_construct_end()};
    const OSSL_PARAM deterministic_params[] = {
        OSSL_PARAM_construct_int(OSSL_SIGNATURE_PARAM_DETERMINISTIC, &deterministic),
        context_param,
        OSSL_PARAM_construct_end()
    };
    const bool fixed = mode == mldsa_signing::deterministic;
    openssl::check(EVP_DigestSignInit_ex(
        ctx.get(),
        &key_ctx,
        nullptr,
        nullptr,
        nullptr,
        key.get(),
        fixed ? deterministic_params : hedged_params
    ));
    if (fixed)
    {
        require_settable(key_ctx, {OSSL_SIGNATURE_PARAM_DETERMINISTIC, OSSL_SIGNATURE_PARAM_CONTEXT_STRING});
    }
    else
    {
        require_settable(key_ctx, {OSSL_SIGNATURE_PARAM_CONTEXT_STRING});
    }
#endif
    buffer output(signature_size);
    auto size = output.size();
    openssl::check(EVP_DigestSign(ctx.get(), raw(output.data()), &size, openssl::data(message), message.size()));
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
