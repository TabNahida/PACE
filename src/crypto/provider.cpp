#include <pace/crypto/provider.hpp>
#include "crypto/aes_block.hpp"

#include <algorithm>
#include <climits>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#ifdef OPENSSL_IS_AWSLC
#include <openssl/chacha.h>
#include <openssl/hkdf.h>
#else
#include <openssl/core_names.h>
#include <openssl/params.h>
#endif

namespace pace::crypto
{
namespace
{
void check(int result)
{
    if (result != 1)
    {
        throw std::runtime_error("cryptographic provider operation failed");
    }
}

int length(std::size_t size)
{
    if (size > INT_MAX)
    {
        throw std::length_error("cryptographic provider input too large");
    }
    return static_cast<int>(size);
}

const EVP_MD* md(hash algorithm)
{
    switch (algorithm)
    {
        case hash::sha256:
            return EVP_sha256();
        case hash::sha384:
            return EVP_sha384();
    }
    throw std::invalid_argument("unknown hash");
}

const EVP_CIPHER* primitive(cipher algorithm)
{
    switch (algorithm)
    {
        case cipher::aes_128_gcm:
            return EVP_aes_128_gcm();
        case cipher::aes_256_gcm:
            return EVP_aes_256_gcm();
        case cipher::chacha20_poly1305:
            return EVP_chacha20_poly1305();
    }
    throw std::invalid_argument("unknown cipher");
}

using cipher_ptr = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

cipher_ptr new_cipher()
{
    cipher_ptr ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!ctx)
    {
        throw std::bad_alloc();
    }
    return ctx;
}

#ifndef OPENSSL_IS_AWSLC
using kdf_ptr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;

kdf_ptr new_kdf(int id)
{
    kdf_ptr ctx(EVP_PKEY_CTX_new_id(id, nullptr), EVP_PKEY_CTX_free);
    if (!ctx)
    {
        throw std::runtime_error("cryptographic provider KDF unavailable");
    }
    check(EVP_PKEY_derive_init(ctx.get()));
    return ctx;
}
#endif

// Some provider APIs use a null key pointer to request reuse of the previous key.
const std::uint8_t* data(bytes input)
{
    static constexpr std::uint8_t empty{};
    return input.empty() ? &empty : input.data();
}
} // namespace

detail::aes_block::aes_block(const block& key, direction mode)
    : context_(new_cipher())
{
    check(
        EVP_CipherInit_ex(context_.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr, mode == direction::encrypt)
    );
    check(EVP_CIPHER_CTX_set_padding(context_.get(), 0));
}

detail::block detail::aes_block::operator()(const block& input)
{
    block output;
    int size{};
    check(EVP_CipherUpdate(context_.get(), output.data(), &size, input.data(), static_cast<int>(input.size())));
    if (size != static_cast<int>(output.size()))
    {
        throw std::runtime_error("incomplete AES block");
    }
    return output;
}

std::size_t hash_size(hash algorithm)
{
    return static_cast<std::size_t>(EVP_MD_size(md(algorithm)));
}

std::size_t key_size(cipher algorithm)
{
    return static_cast<std::size_t>(EVP_CIPHER_key_length(primitive(algorithm)));
}

buffer digest(hash algorithm, bytes message)
{
    buffer result(hash_size(algorithm));
    unsigned int size{};
    check(EVP_Digest(data(message), message.size(), result.data(), &size, md(algorithm), nullptr));
    return result;
}

buffer hmac(hash algorithm, bytes key, bytes message)
{
    buffer result(hash_size(algorithm));
    unsigned int size{};
    if (!HMAC(md(algorithm), data(key), length(key.size()), data(message), message.size(), result.data(), &size))
    {
        throw std::runtime_error("HMAC failed");
    }
    return result;
}

buffer hkdf_extract(hash algorithm, bytes salt, bytes input)
{
    return hmac(algorithm, salt, input);
}

buffer hkdf_expand(hash algorithm, bytes secret, bytes info, std::size_t size)
{
    if (size > 255 * hash_size(algorithm))
    {
        throw std::length_error("HKDF output exceeds 255 digest blocks");
    }
    buffer result(size);
    if (size == 0)
    {
        return result;
    }
#ifdef OPENSSL_IS_AWSLC
    check(HKDF_expand(result.data(), size, md(algorithm), data(secret), secret.size(), data(info), info.size()));
#else
    // Configure all HKDF parameters in one provider call. EVP_PKEY_derive wraps
    // EVP_KDF internally and otherwise sets each parameter in a separate dispatch.
    // Fetch against the current thread's default library context and property query.
    const auto hkdf =
        std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)>(EVP_KDF_fetch(nullptr, "HKDF", nullptr), EVP_KDF_free);
    std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> ctx(
        hkdf ? EVP_KDF_CTX_new(hkdf.get()) : nullptr,
        EVP_KDF_CTX_free
    );
    if (!ctx)
    {
        throw std::runtime_error("OpenSSL HKDF context allocation failed");
    }

    int mode = EVP_KDF_HKDF_MODE_EXPAND_ONLY;
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_int(OSSL_KDF_PARAM_MODE, &mode),
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, const_cast<char*>(EVP_MD_get0_name(md(algorithm))), 0),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, const_cast<unsigned char*>(data(secret)), secret.size()),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, const_cast<unsigned char*>(data(info)), info.size()),
        OSSL_PARAM_construct_end()
    };
    check(EVP_KDF_derive(ctx.get(), result.data(), size, params));
#endif
    return result;
}

buffer tls12_prf(hash algorithm, bytes secret, std::string_view label, bytes seed, std::size_t size)
{
    buffer result(size);
    if (size == 0)
    {
        return result;
    }
#ifdef OPENSSL_IS_AWSLC
    check(CRYPTO_tls1_prf(
        md(algorithm),
        result.data(),
        size,
        data(secret),
        secret.size(),
        label.data(),
        label.size(),
        data(seed),
        seed.size(),
        nullptr,
        0
    ));
#else
    auto ctx = new_kdf(EVP_PKEY_TLS1_PRF);
    check(EVP_PKEY_CTX_set_tls1_prf_md(ctx.get(), md(algorithm)));
    check(EVP_PKEY_CTX_set1_tls1_prf_secret(ctx.get(), data(secret), length(secret.size())));
    check(EVP_PKEY_CTX_add1_tls1_prf_seed(
        ctx.get(),
        reinterpret_cast<const unsigned char*>(label.data()),
        length(label.size())
    ));
    check(EVP_PKEY_CTX_add1_tls1_prf_seed(ctx.get(), data(seed), length(seed.size())));
    check(EVP_PKEY_derive(ctx.get(), result.data(), &size));
#endif
    return result;
}

void random_bytes(std::span<std::uint8_t> output)
{
    if (!output.empty())
    {
        check(RAND_bytes(output.data(), length(output.size())));
    }
}

void erase(std::span<std::uint8_t> data) noexcept
{
    if (!data.empty())
    {
        OPENSSL_cleanse(data.data(), data.size());
    }
}

struct aead::implementation
{
    cipher_ptr ctx = new_cipher();
    direction mode;

    implementation(cipher algorithm, direction value, bytes key)
        : mode(value)
    {
        if (key.size() != key_size(algorithm))
        {
            throw std::invalid_argument("invalid AEAD key size");
        }
        check(
            EVP_CipherInit_ex(ctx.get(), primitive(algorithm), nullptr, key.data(), nullptr, mode == direction::encrypt)
        );
    }

    bool crypt(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet)
    {
        if (packet.size() < 16)
        {
            throw std::invalid_argument("AEAD packet requires a 16-byte tag");
        }
        auto payload = packet.first(packet.size() - 16);
        auto tag = packet.last(16);
        const int size = length(payload.size());
        const int aad_size = length(aad.size());
        int written{};
        check(EVP_CipherInit_ex(ctx.get(), nullptr, nullptr, nullptr, nonce.data(), -1));
        if (mode == direction::decrypt)
        {
            check(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_TAG, 16, tag.data()));
        }
        if (aad_size)
        {
            check(EVP_CipherUpdate(ctx.get(), nullptr, &written, aad.data(), aad_size));
        }
        check(EVP_CipherUpdate(ctx.get(), packet.data(), &written, packet.data(), size));
        if (written != size)
        {
            throw std::runtime_error("unexpected AEAD payload length");
        }
        std::array<std::uint8_t, EVP_MAX_BLOCK_LENGTH> final{};
        if (EVP_CipherFinal_ex(ctx.get(), final.data(), &written) != 1)
        {
            if (mode == direction::decrypt)
            {
                return false;
            }
            throw std::runtime_error("AEAD encryption failed");
        }
        if (mode == direction::encrypt)
        {
            check(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_GET_TAG, 16, tag.data()));
        }
        return true;
    }
};

aead::aead(cipher algorithm, direction mode, bytes key)
    : impl_(std::make_unique<implementation>(algorithm, mode, key))
{
}

aead::~aead() = default;
aead::aead(aead&&) noexcept = default;

void aead::seal(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet)
{
    if (!impl_ || impl_->mode != direction::encrypt)
    {
        throw std::logic_error("cannot seal with a decryption context");
    }
    impl_->crypt(nonce, aad, packet);
}

bool aead::open(std::span<const std::uint8_t, 12> nonce, bytes aad, std::span<std::uint8_t> packet)
{
    if (!impl_ || impl_->mode != direction::decrypt)
    {
        throw std::logic_error("cannot open with an encryption context");
    }
    if (packet.size() < 16)
    {
        return false;
    }
    try
    {
        if (impl_->crypt(nonce, aad, packet))
        {
            return true;
        }
    }
    catch (...)
    {
        erase(packet);
        throw;
    }
    erase(packet);
    return false;
}

struct header_protection::implementation
{
    cipher algorithm;
    cipher_ptr ctx{nullptr, EVP_CIPHER_CTX_free};
    std::array<std::uint8_t, 32> key{};

    implementation(cipher selected, bytes secret)
        : algorithm(selected)
    {
        if (secret.size() != key_size(selected))
        {
            throw std::invalid_argument("invalid QUIC header protection key size");
        }
        std::ranges::copy(secret, key.begin());
        if (selected == cipher::chacha20_poly1305)
        {
#ifndef OPENSSL_IS_AWSLC
            ctx = new_cipher();
            check(EVP_EncryptInit_ex(ctx.get(), EVP_chacha20(), nullptr, key.data(), nullptr));
#endif
            // AWS-LC's CRYPTO_chacha_20 takes the key on every call and keeps no state.
        }
        else
        {
            ctx = new_cipher();
            const auto* ecb = selected == cipher::aes_128_gcm ? EVP_aes_128_ecb() : EVP_aes_256_ecb();
            check(EVP_EncryptInit_ex(ctx.get(), ecb, nullptr, key.data(), nullptr));
            check(EVP_CIPHER_CTX_set_padding(ctx.get(), 0));
        }
    }

    ~implementation()
    {
        erase(key);
    }
};

header_protection::header_protection(cipher algorithm, bytes key)
    : impl_(std::make_unique<implementation>(algorithm, key))
{
}

header_protection::~header_protection() = default;
header_protection::header_protection(header_protection&&) noexcept = default;
header_protection& header_protection::operator=(header_protection&&) noexcept = default;

std::array<std::uint8_t, 5> header_protection::mask(std::span<const std::uint8_t, 16> sample)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from QUIC header protection");
    }
    std::array<std::uint8_t, 16> block{};
    int written{};
    if (impl_->algorithm == cipher::chacha20_poly1305)
    {
#ifdef OPENSSL_IS_AWSLC
        const auto counter = std::uint32_t{sample[0]} | (std::uint32_t{sample[1]} << 8)
                             | (std::uint32_t{sample[2]} << 16) | (std::uint32_t{sample[3]} << 24);
        CRYPTO_chacha_20(block.data(), block.data(), block.size(), impl_->key.data(), sample.data() + 4, counter);
#else
        // The sample is the 16-byte counter and nonce; the key stays set from construction.
        check(EVP_EncryptInit_ex(impl_->ctx.get(), nullptr, nullptr, nullptr, sample.data()));
        check(EVP_EncryptUpdate(impl_->ctx.get(), block.data(), &written, block.data(), block.size()));
        check(std::cmp_equal(written, block.size()));
#endif
    }
    else
    {
        check(EVP_EncryptUpdate(impl_->ctx.get(), block.data(), &written, sample.data(), sample.size()));
        check(std::cmp_equal(written, block.size()));
    }
    std::array<std::uint8_t, 5> result{};
    std::copy_n(block.begin(), result.size(), result.begin());
    return result;
}

std::array<std::uint8_t, 5> header_mask(cipher algorithm, bytes key, std::span<const std::uint8_t, 16> sample)
{
    return header_protection(algorithm, key).mask(sample);
}
} // namespace pace::crypto
