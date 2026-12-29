#include <pace/crypto/primitives.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "crypto/openssl.hpp"
#include "crypto/update_context.hpp"
#include "crypto/vendor/blake3/blake3.h"

#include <algorithm>
#include <utility>
#include <variant>

#include <openssl/crypto.h>
#include <openssl/hmac.h>
#ifdef OPENSSL_IS_AWSLC
#include "crypto/vendor/blake2/blake2.h"

#include <openssl/blake2.h>
#include <openssl/hkdf.h>
#else
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#endif

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

namespace
{
using openssl::check;
using openssl::data;
using openssl::length;

bool is_sha2(hash algorithm)
{
    return algorithm == hash::sha256 || algorithm == hash::sha384 || algorithm == hash::sha512;
}

std::size_t block_size(hash algorithm)
{
    return algorithm == hash::sha384 || algorithm == hash::sha512 || algorithm == hash::blake2b_256 ? 128 : 64;
}

void require_initialized(bool ready)
{
    if (!ready)
    {
        throw std::logic_error("cryptographic context is already consumed");
    }
}

template <std::size_t output_size>
std::array<std::byte, output_size> fixed(bytes value)
{
    std::array<std::byte, output_size> result{};
    std::copy_n(value.begin(), output_size, result.begin());
    return result;
}

void check_hkdf_sizes(std::size_t size, std::size_t digest_size, std::size_t info_size)
{
    // Use OpenSSL's provider limit for every HKDF expand implementation.
    constexpr auto info_limit = std::size_t{32} * 1024;
    if (info_size > info_limit)
    {
        throw std::length_error("HKDF info exceeds 32 KiB");
    }
    if (size > 255 * digest_size)
    {
        throw std::length_error("HKDF output exceeds 255 digest blocks");
    }
}

template <typename NewMac>
secret_buffer expand_hmac(NewMac new_mac, std::size_t hash_length, bytes info, std::size_t size)
{
    check_hkdf_sizes(size, hash_length, info.size());
    secret_buffer output(size);
    secret_buffer previous;
    for (std::size_t offset = 0; offset < size; offset += hash_length)
    {
        const auto counter = static_cast<std::byte>(offset / hash_length + 1);
        auto mac = new_mac();
        mac.update(previous);
        mac.update(info);
        mac.update(bytes(&counter, 1));
        previous = mac.finish();
        // Retain the full block for the next iteration, even if the output is truncated.
        std::copy_n(
            previous.begin(),
            std::min(previous.size(), size - offset),
            output.begin() + static_cast<std::ptrdiff_t>(offset)
        );
    }
    return output;
}

bool verify_tag(bytes computed, bytes tag, std::size_t tag_size)
{
    return tag_size != 0 && tag_size <= computed.size() && tag.size() == tag_size
           && CRYPTO_memcmp(computed.data(), tag.data(), tag_size) == 0;
}

template <std::size_t output_size>
std::array<std::byte, output_size> blake2s_mac(bytes key, bytes message)
{
    if (key.empty() || key.size() > 32)
    {
        throw std::invalid_argument("BLAKE2s MAC requires a key of 1 to 32 bytes");
    }
    std::array<std::byte, output_size> output{};
#ifdef OPENSSL_IS_AWSLC
    blake2s_state state{};
    const cleanse guard({reinterpret_cast<std::byte*>(&state), sizeof(state)});
    check(blake2s_init_key(&state, output_size, key.data(), key.size()) == 0);
    check(blake2s_update(&state, data(message), message.size()) == 0);
    check(blake2s_final(&state, output.data(), output.size()) == 0);
#else
    const std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)> algorithm(
        EVP_MAC_fetch(nullptr, OSSL_MAC_NAME_BLAKE2SMAC, nullptr),
        EVP_MAC_free
    );
    const std::unique_ptr<EVP_MAC_CTX, decltype(&EVP_MAC_CTX_free)> ctx(
        algorithm ? EVP_MAC_CTX_new(algorithm.get()) : nullptr,
        EVP_MAC_CTX_free
    );
    check(ctx != nullptr);
    std::size_t size = output_size;
    const OSSL_PARAM params[] = {OSSL_PARAM_construct_size_t(OSSL_MAC_PARAM_SIZE, &size), OSSL_PARAM_construct_end()};
    check(EVP_MAC_init(ctx.get(), raw(key.data()), key.size(), params));
    check(EVP_MAC_update(ctx.get(), data(message), message.size()));
    check(EVP_MAC_final(ctx.get(), raw(output.data()), &size, output.size()));
    check(size == output_size);
#endif
    return output;
}
} // namespace

struct hash_context::implementation
{
    std::variant<
        std::monostate,
        openssl::digest_ptr,
        blake3_hasher
#ifdef OPENSSL_IS_AWSLC
        ,
        blake2s_state,
        BLAKE2B_CTX
#endif
        >
        state;
    std::size_t size;

    implementation(const EVP_MD* algorithm, std::size_t output_size)
        : size(output_size)
    {
        init_evp(algorithm);
    }

    explicit implementation(hash algorithm)
        : size(hash_size(algorithm))
    {
        switch (algorithm)
        {
            case hash::blake3:
                blake3_hasher_init(&state.emplace<blake3_hasher>());
                break;
            case hash::blake2s_256:
#ifdef OPENSSL_IS_AWSLC
                check(blake2s_init(&state.emplace<blake2s_state>(), size) == 0);
#else
                init_evp(EVP_blake2s256());
#endif
                break;
            case hash::blake2b_256:
#ifdef OPENSSL_IS_AWSLC
                BLAKE2B256_Init(&state.emplace<BLAKE2B_CTX>());
#else
                init_evp(EVP_blake2b512(), true);
#endif
                break;
            default:
                init_evp(openssl::sha_md(algorithm));
                break;
        }
    }

    ~implementation()
    {
        std::visit(
            []<typename State>(State& value)
            {
                if constexpr (!std::is_same_v<State, openssl::digest_ptr>)
                {
                    erase({reinterpret_cast<std::byte*>(&value), sizeof(value)});
                }
            },
            state
        );
    }

    void init_evp(const EVP_MD* algorithm, bool variable_size = false)
    {
        evp = algorithm;
        variable = variable_size;
        state.emplace<openssl::digest_ptr>(openssl::new_digest());
        start_evp();
    }

    // Initializes the EVP context, again after a digest: it keeps its allocation.
    void start_evp()
    {
        auto& ctx = std::get<openssl::digest_ptr>(state);
#ifndef OPENSSL_IS_AWSLC
        if (variable)
        {
            const OSSL_PARAM params[] = {
                OSSL_PARAM_construct_size_t(OSSL_DIGEST_PARAM_SIZE, &size),
                OSSL_PARAM_construct_end()
            };
            check(EVP_DigestInit_ex2(ctx.get(), evp, params));
            return;
        }
#endif
        check(EVP_DigestInit_ex(ctx.get(), evp, nullptr));
    }

    // Restarts the state for a new message.
    void restart()
    {
        if (std::holds_alternative<openssl::digest_ptr>(state))
        {
            start_evp();
            return;
        }
#ifdef OPENSSL_IS_AWSLC
        if (auto* b2s = std::get_if<blake2s_state>(&state))
        {
            check(blake2s_init(b2s, size) == 0);
            return;
        }
        if (auto* b2b = std::get_if<BLAKE2B_CTX>(&state))
        {
            BLAKE2B256_Init(b2b);
            return;
        }
#endif
        blake3_hasher_init(&std::get<blake3_hasher>(state));
    }

    // Writes the digest to `output`, which holds `size` bytes.
    void finalize(std::byte* output)
    {
        if (auto* ctx = std::get_if<openssl::digest_ptr>(&state))
        {
            unsigned int written{};
            check(EVP_DigestFinal_ex(ctx->get(), raw(output), &written));
            check(written == size);
            return;
        }
#ifdef OPENSSL_IS_AWSLC
        if (auto* b2s = std::get_if<blake2s_state>(&state))
        {
            check(blake2s_final(b2s, output, size) == 0);
            return;
        }
        if (auto* b2b = std::get_if<BLAKE2B_CTX>(&state))
        {
            BLAKE2B256_Final(raw(output), b2b);
            return;
        }
#endif
        blake3_hasher_finalize(&std::get<blake3_hasher>(state), raw(output), size);
    }

    const EVP_MD* evp = nullptr;
    bool variable = false;
};

hash_context::hash_context(hash algorithm)
    : impl_(std::make_unique<implementation>(algorithm))
{
}

hash_context::hash_context(legacy_hash algorithm)
    : impl_(
          algorithm == legacy_hash::sha1 ? std::make_unique<implementation>(EVP_sha1(), 20)
                                         : std::make_unique<implementation>(EVP_md5(), 16)
      )
{
}

hash_context::~hash_context() = default;
hash_context::hash_context(hash_context&&) noexcept = default;
hash_context& hash_context::operator=(hash_context&&) noexcept = default;

void hash_context::update(bytes input)
{
    require_initialized(impl_ != nullptr);
    update_context(
        impl_,
        [&](implementation& state)
        {
            if (auto* ctx = std::get_if<openssl::digest_ptr>(&state.state))
            {
                check(EVP_DigestUpdate(ctx->get(), data(input), input.size()));
            }
#ifdef OPENSSL_IS_AWSLC
            else if (auto* b2s = std::get_if<blake2s_state>(&state.state))
            {
                check(blake2s_update(b2s, data(input), input.size()) == 0);
            }
            else if (auto* b2b = std::get_if<BLAKE2B_CTX>(&state.state))
            {
                BLAKE2B256_Update(b2b, data(input), input.size());
            }
#endif
            else
            {
                blake3_hasher_update(&std::get<blake3_hasher>(state.state), data(input), input.size());
            }
        }
    );
}

template <typename Output>
Output hash_context::finish_as()
{
    require_initialized(impl_ != nullptr);
    auto state = std::move(impl_);
    Output output(state->size);
    state->finalize(output.data());
    return output;
}

void hash_context::finish(std::span<std::byte> output)
{
    require_initialized(impl_ != nullptr);
    if (output.size() != impl_->size)
    {
        throw std::invalid_argument("digest output size differs from the hash size");
    }
    update_context(
        impl_,
        [&](implementation& state)
        {
            state.finalize(output.data());
            state.restart();
        }
    );
}

void hash_context::reset()
{
    require_initialized(impl_ != nullptr);
    update_context(impl_, [](implementation& state) { state.restart(); });
}

buffer hash_context::finish()
{
    return finish_as<buffer>();
}

struct hmac_context::implementation
{
    hash_context inner;
    hash_context outer;

    template <typename NewDigest>
    implementation(NewDigest new_digest, std::size_t size, bytes key)
        : inner(new_digest())
        , outer(new_digest())
    {
        std::array<std::byte, 128> storage{};
        const cleanse guard(storage);
        const auto pad = std::span(storage).first(size);
        if (key.size() > size)
        {
            auto context = new_digest();
            context.update(key);
            auto normalized = context.finish();
            const cleanse wipe_key(normalized);
            std::copy(normalized.begin(), normalized.end(), pad.begin());
        }
        else
        {
            std::copy(key.begin(), key.end(), pad.begin());
        }
        for (auto& byte : pad)
        {
            byte ^= std::byte{0x36};
        }
        inner.update(pad);
        for (auto& byte : pad)
        {
            byte ^= std::byte{0x36 ^ 0x5c};
        }
        outer.update(pad);
    }
};

hmac_context::hmac_context(hash algorithm, bytes key)
    : impl_(
          std::make_unique<implementation>([algorithm] { return hash_context(algorithm); }, block_size(algorithm), key)
      )
{
}

hmac_context::hmac_context(bytes sha1_key)
    : impl_(std::make_unique<implementation>(legacy::sha1_context, 64, sha1_key))
{
}

hmac_context::~hmac_context() = default;
hmac_context::hmac_context(hmac_context&&) noexcept = default;
hmac_context& hmac_context::operator=(hmac_context&&) noexcept = default;

void hmac_context::update(bytes input)
{
    require_initialized(impl_ != nullptr);
    update_context(impl_, [&](implementation& state) { state.inner.update(input); });
}

secret_buffer hmac_context::finish()
{
    require_initialized(impl_ != nullptr);
    const auto state = std::move(impl_);
    auto inner = state->inner.finish_as<secret_buffer>();
    state->outer.update(inner);
    return state->outer.finish_as<secret_buffer>();
}

std::size_t hash_size(hash algorithm)
{
    switch (algorithm)
    {
        case hash::sha256:
        case hash::blake2s_256:
        case hash::blake2b_256:
        case hash::blake3:
            return 32;
        case hash::sha384:
            return 48;
        case hash::sha512:
            return 64;
    }
    throw std::invalid_argument("unknown hash");
}

buffer digest(hash algorithm, bytes message)
{
    if (is_sha2(algorithm))
    {
        buffer result(hash_size(algorithm));
        unsigned int size{};
        check(
            EVP_Digest(data(message), message.size(), raw(result.data()), &size, openssl::sha_md(algorithm), nullptr)
        );
        return result;
    }
    hash_context context(algorithm);
    context.update(message);
    return context.finish();
}

void digest(hash algorithm, bytes message, std::span<std::byte> output)
{
    if (output.size() != hash_size(algorithm))
    {
        throw std::invalid_argument("digest output size differs from the hash size");
    }
    if (is_sha2(algorithm))
    {
        unsigned int size{};
        check(
            EVP_Digest(data(message), message.size(), raw(output.data()), &size, openssl::sha_md(algorithm), nullptr)
        );
        return;
    }
    switch (algorithm)
    {
        case hash::blake3:
        {
            blake3_hasher state{};
            const cleanse guard({reinterpret_cast<std::byte*>(&state), sizeof(state)});
            blake3_hasher_init(&state);
            blake3_hasher_update(&state, data(message), message.size());
            blake3_hasher_finalize(&state, raw(output.data()), output.size());
            return;
        }
#ifdef OPENSSL_IS_AWSLC
        case hash::blake2s_256:
        {
            blake2s_state state{};
            const cleanse guard({reinterpret_cast<std::byte*>(&state), sizeof(state)});
            check(blake2s_init(&state, output.size()) == 0);
            check(blake2s_update(&state, data(message), message.size()) == 0);
            check(blake2s_final(&state, output.data(), output.size()) == 0);
            return;
        }
        case hash::blake2b_256:
        {
            BLAKE2B_CTX state{};
            const cleanse guard({reinterpret_cast<std::byte*>(&state), sizeof(state)});
            BLAKE2B256_Init(&state);
            BLAKE2B256_Update(&state, data(message), message.size());
            BLAKE2B256_Final(raw(output.data()), &state);
            return;
        }
#endif
        default:
        {
            hash_context context(algorithm);
            context.update(message);
            context.finish(output);
            return;
        }
    }
}

secret_buffer hmac(hash algorithm, bytes key, bytes message)
{
    if (is_sha2(algorithm))
    {
        secret_buffer result(hash_size(algorithm));
        unsigned int size{};
        check(
            HMAC(
                openssl::sha_md(algorithm),
                data(key),
                length(key.size()),
                data(message),
                message.size(),
                raw(result.data()),
                &size
            )
            != nullptr
        );
        return result;
    }
    hmac_context context(algorithm, key);
    context.update(message);
    return context.finish();
}

secret_buffer hkdf_extract(hash algorithm, bytes salt, bytes input)
{
    return hmac(algorithm, salt, input);
}

secret_buffer hkdf_expand(hash algorithm, bytes secret, bytes info, std::size_t size)
{
    const auto hash_length = hash_size(algorithm);
    if (!is_sha2(algorithm))
    {
        return expand_hmac([&] { return hmac_context(algorithm, secret); }, hash_length, info, size);
    }

    check_hkdf_sizes(size, hash_length, info.size());
    secret_buffer result(size);
    if (size == 0)
    {
        return result;
    }
#ifdef OPENSSL_IS_AWSLC
    check(HKDF_expand(
        raw(result.data()),
        size,
        openssl::sha_md(algorithm),
        data(secret),
        secret.size(),
        data(info),
        info.size()
    ));
#else
    // Set all parameters in one provider call, using the thread's library context and property query.
    const std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)> hkdf(EVP_KDF_fetch(nullptr, "HKDF", nullptr), EVP_KDF_free);
    const std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> ctx(
        hkdf ? EVP_KDF_CTX_new(hkdf.get()) : nullptr,
        EVP_KDF_CTX_free
    );
    check(ctx != nullptr);
    int mode = EVP_KDF_HKDF_MODE_EXPAND_ONLY;
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_int(OSSL_KDF_PARAM_MODE, &mode),
        OSSL_PARAM_construct_utf8_string(
            OSSL_KDF_PARAM_DIGEST,
            const_cast<char*>(EVP_MD_get0_name(openssl::sha_md(algorithm))),
            0
        ),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<unsigned char*>(data(secret)), secret.size()),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<unsigned char*>(data(info)), info.size()),
        OSSL_PARAM_construct_end()
    };
    check(EVP_KDF_derive(ctx.get(), raw(result.data()), size, params));
#endif
    return result;
}

std::array<std::byte, 16> blake2s_mac_128(bytes key, bytes message)
{
    return blake2s_mac<16>(key, message);
}

std::array<std::byte, 32> blake2s_mac_256(bytes key, bytes message)
{
    return blake2s_mac<32>(key, message);
}

secret_buffer blake3_derive_key(std::string_view context, bytes material, std::size_t size)
{
    secret_buffer result(size);
    blake3_hasher hasher{};
    const cleanse guard({reinterpret_cast<std::byte*>(&hasher), sizeof(hasher)});
    blake3_hasher_init_derive_key_raw(&hasher, context.data(), context.size());
    blake3_hasher_update(&hasher, data(material), material.size());
    blake3_hasher_finalize(&hasher, raw(result.data()), result.size());
    return result;
}

bool verify_blake2s_mac_128(bytes key, bytes message, bytes tag)
{
    return tag.size() == 16 && verify_tag(blake2s_mac_128(key, message), tag, 16);
}

bool verify_blake2s_mac_256(bytes key, bytes message, bytes tag)
{
    return tag.size() == 32 && verify_tag(blake2s_mac_256(key, message), tag, 32);
}

bool verify_hmac(hash algorithm, bytes key, bytes message, bytes tag, std::size_t tag_size)
{
    return verify_tag(hmac(algorithm, key, message), tag, tag_size);
}

hash_context legacy::sha1_context()
{
    return hash_context(hash_context::legacy_hash::sha1);
}

hash_context legacy::md5_context()
{
    return hash_context(hash_context::legacy_hash::md5);
}

hmac_context legacy::hmac_sha1_context(bytes key)
{
    return hmac_context(key);
}

std::array<std::byte, 20> legacy::sha1(bytes message)
{
    auto context = sha1_context();
    context.update(message);
    auto output = context.finish();
    const cleanse guard(output);
    return fixed<20>(output);
}

std::array<std::byte, 16> legacy::md5(bytes message)
{
    auto context = md5_context();
    context.update(message);
    auto output = context.finish();
    const cleanse guard(output);
    return fixed<16>(output);
}

std::array<std::byte, 20> legacy::hmac_sha1(bytes key, bytes message)
{
    auto context = hmac_sha1_context(key);
    context.update(message);
    return fixed<20>(context.finish());
}

bool legacy::verify_hmac_sha1(bytes key, bytes message, bytes tag, std::size_t tag_size)
{
    auto context = hmac_sha1_context(key);
    context.update(message);
    return verify_tag(context.finish(), tag, tag_size);
}

secret_buffer legacy::hkdf_extract_sha1(bytes salt, bytes input)
{
    auto context = hmac_sha1_context(salt);
    context.update(input);
    return context.finish();
}

secret_buffer legacy::hkdf_expand_sha1(bytes secret, bytes info, std::size_t size)
{
    return expand_hmac([&] { return hmac_sha1_context(secret); }, 20, info, size);
}

secret_buffer pbkdf2(hash algorithm, bytes password, bytes salt, std::uint32_t iterations, std::size_t size)
{
    if (!iterations || iterations > INT_MAX || !size)
    {
        throw std::invalid_argument("PBKDF2 iteration count or output size out of range");
    }
    const auto* md = openssl::sha_md(algorithm);
    const auto output_size = length(size);
    const auto password_size = length(password.size());
    const auto salt_size = length(salt.size());
    secret_buffer output(size);
    check(PKCS5_PBKDF2_HMAC(
        reinterpret_cast<const char*>(data(password)),
        password_size,
        data(salt),
        salt_size,
        static_cast<int>(iterations),
        md,
        output_size,
        raw(output.data())
    ));
    return output;
}

secret_buffer legacy::pbkdf2_hmac_sha1(bytes password, bytes salt, std::uint32_t iterations, std::size_t size)
{
    if (iterations == 0 || iterations > INT_MAX)
    {
        throw std::invalid_argument("PBKDF2 iteration count out of range");
    }
    const auto output_size = length(size);
    const auto password_size = length(password.size());
    const auto salt_size = length(salt.size());
    secret_buffer output(size);
    if (!output.empty()
        && PKCS5_PBKDF2_HMAC_SHA1(
               reinterpret_cast<const char*>(data(password)),
               password_size,
               data(salt),
               salt_size,
               static_cast<int>(iterations),
               output_size,
               raw(output.data())
           ) != 1)
    {
        throw std::runtime_error("PBKDF2 failed");
    }
    return output;
}
} // namespace pace::crypto
