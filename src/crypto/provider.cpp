#include <pace/crypto/primitives.hpp>
#include "crypto/bytes.hpp"
#include "crypto/openssl.hpp"
#include "crypto/packet_cipher.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#ifdef OPENSSL_IS_AWSLC
#include <openssl/chacha.h>
#else
#include <openssl/core_names.h>
#include <openssl/params.h>
#endif

namespace pace::crypto
{
std::string_view provider_name() noexcept
{
#ifdef OPENSSL_IS_AWSLC
    return "aws-lc";
#elif OPENSSL_VERSION_MAJOR >= 4
    return "openssl4";
#else
    return "openssl";
#endif
}

using detail::buffer;
using detail::bytes;
using detail::raw;

namespace
{
using openssl::check;
using openssl::cipher_ptr;
using openssl::data;
using openssl::length;
using openssl::new_cipher;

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

} // namespace

std::size_t key_size(cipher algorithm)
{
    return static_cast<std::size_t>(EVP_CIPHER_key_length(primitive(algorithm)));
}

secret_buffer tls12_prf(hash algorithm, bytes secret, std::string_view label, bytes seed, std::size_t size)
{
    secret_buffer result(size);
    if (size == 0)
    {
        return result;
    }
#ifdef OPENSSL_IS_AWSLC
    check(CRYPTO_tls1_prf(
        openssl::sha_md(algorithm),
        raw(result.data()),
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
    // Supply both seed fragments together so the provider appends the label and seed in wire order.
    const std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)> prf(
        EVP_KDF_fetch(nullptr, OSSL_KDF_NAME_TLS1_PRF, nullptr),
        EVP_KDF_free
    );
    const std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> ctx(
        prf ? EVP_KDF_CTX_new(prf.get()) : nullptr,
        EVP_KDF_CTX_free
    );
    check(ctx != nullptr);
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(
            OSSL_KDF_PARAM_DIGEST,
            const_cast<char*>(EVP_MD_get0_name(openssl::sha_md(algorithm))),
            0
        ),
        OSSL_PARAM_construct_octet_string(
            OSSL_KDF_PARAM_SECRET,
            const_cast<unsigned char*>(data(secret)),
            length(secret.size())
        ),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SEED, const_cast<char*>(label.data()), length(label.size())),
        OSSL_PARAM_construct_octet_string(
            OSSL_KDF_PARAM_SEED,
            const_cast<unsigned char*>(data(seed)),
            length(seed.size())
        ),
        OSSL_PARAM_construct_end()
    };
    check(EVP_KDF_derive(ctx.get(), raw(result.data()), size, params));
#endif
    return result;
}

void random_bytes(std::span<std::byte> output)
{
    if (!output.empty())
    {
        check(RAND_bytes(raw(output.data()), length(output.size())));
    }
}

void erase(std::span<std::byte> data) noexcept
{
    if (!data.empty())
    {
#if defined(__GLIBC__) && defined(__USE_MISC) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))
        ::explicit_bzero(data.data(), data.size());
#else
        OPENSSL_cleanse(data.data(), data.size());
#endif
    }
}

secret_buffer::secret_buffer(std::size_t size)
    : storage_(size)
    , size_(size)
{
}

secret_buffer::secret_buffer(const secret_buffer& other)
    : storage_(other.begin(), other.end())
    , size_(other.size_)
{
}

secret_buffer::secret_buffer(secret_buffer&& other) noexcept
    : storage_(std::move(other.storage_))
    , size_(std::exchange(other.size_, 0))
{
}

secret_buffer& secret_buffer::operator=(const secret_buffer& other)
{
    assign(other);
    return *this;
}

secret_buffer& secret_buffer::operator=(secret_buffer&& other) noexcept
{
    if (this != &other)
    {
        storage_ = std::move(other.storage_);
        size_ = std::exchange(other.size_, 0);
    }
    return *this;
}

void secret_buffer::resize(std::size_t size)
{
    if (size < size_)
    {
        erase(std::span(*this).subspan(size));
    }
    else if (size > storage_.size())
    {
        storage_.resize(size);
    }
    size_ = size;
}

void secret_buffer::clear() noexcept
{
    erase(*this);
    size_ = 0;
}

void secret_buffer::assign(bytes input)
{
    if (input.size() > storage_.size())
    {
        storage_.resize(input.size());
    }
    if (!input.empty())
    {
        // A subspan of this buffer may overlap the destination.
        std::memmove(data(), input.data(), input.size());
    }
    resize(input.size());
}

bool constant_time_equal(bytes left, bytes right) noexcept
{
    return left.size() == right.size() && (left.empty() || CRYPTO_memcmp(left.data(), right.data(), left.size()) == 0);
}

bool secret_buffer::operator==(const secret_buffer& other) const noexcept
{
    return constant_time_equal(*this, other);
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
        check(EVP_CipherInit_ex(
            ctx.get(),
            primitive(algorithm),
            nullptr,
            raw(key.data()),
            nullptr,
            mode == direction::encrypt
        ));
    }

    template <class Input>
    bool crypt(std::span<const std::byte, 12> nonce, bytes aad, std::span<std::byte> packet, Input input)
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
        check(EVP_CipherInit_ex(ctx.get(), nullptr, nullptr, nullptr, raw(nonce.data()), -1));
        if (mode == direction::decrypt)
        {
            check(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_AEAD_SET_TAG, 16, tag.data()));
        }
        if (aad_size)
        {
            check(EVP_CipherUpdate(ctx.get(), nullptr, &written, raw(aad.data()), aad_size));
        }
        const auto update = [&](const std::byte* data, int count)
        {
            check(EVP_CipherUpdate(ctx.get(), raw(payload.data()), &written, raw(data), count));
            if (written != count)
            {
                throw std::runtime_error("unexpected AEAD payload length");
            }
        };
        if constexpr (std::is_pointer_v<Input>)
        {
            update(input, size);
        }
        else
        {
            // The caller checked the total before starting the operation. All
            // fragments share the same AAD, finalization and tag.
            for (const auto part : input)
            {
                update(part.data(), length(part.size()));
                payload = payload.subspan(part.size());
            }
        }
        std::array<unsigned char, EVP_MAX_BLOCK_LENGTH> final{};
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
aead& aead::operator=(aead&&) noexcept = default;

void aead::seal(std::span<const std::byte, 12> nonce, bytes aad, std::span<std::byte> packet)
{
    if (!impl_ || impl_->mode != direction::encrypt)
    {
        throw std::logic_error("cannot seal with a decryption context");
    }
    impl_->crypt(nonce, aad, packet, packet.data());
}

void packet_cipher::seal(
    aead& key,
    std::span<const std::byte, 12> nonce,
    bytes aad,
    bytes plaintext,
    std::span<std::byte> output
)
{
    if (!key.impl_ || key.impl_->mode != direction::encrypt || output.size() < aead::tag_size
        || plaintext.size() != output.size() - aead::tag_size)
    {
        throw std::logic_error("invalid QUIC packet seal");
    }
    key.impl_->crypt(nonce, aad, output, plaintext.data());
}

void packet_cipher::seal_parts(
    aead& key,
    std::span<const std::byte, 12> nonce,
    bytes aad,
    std::span<const bytes> parts,
    std::span<std::byte> output
)
{
    if (!key.impl_ || key.impl_->mode != direction::encrypt || output.size() < aead::tag_size)
    {
        throw std::logic_error("invalid record seal");
    }
    auto left = output.size() - aead::tag_size;
    for (const auto part : parts)
    {
        if (part.empty() || part.size() > left)
        {
            throw std::logic_error("invalid record fragment");
        }
        left -= part.size();
    }
    if (left || parts.empty())
    {
        throw std::logic_error("incomplete record");
    }
    key.impl_->crypt(nonce, aad, output, parts);
}

bool aead::open(std::span<const std::byte, 12> nonce, bytes aad, std::span<std::byte> packet)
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
        if (impl_->crypt(nonce, aad, packet, packet.data()))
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
    std::array<std::byte, 32> key{};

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
            check(EVP_EncryptInit_ex(ctx.get(), EVP_chacha20(), nullptr, raw(key.data()), nullptr));
#endif
            // AWS-LC's CRYPTO_chacha_20 takes the key on every call and keeps no state.
        }
        else
        {
            ctx = new_cipher();
            const auto* ecb = selected == cipher::aes_128_gcm ? EVP_aes_128_ecb() : EVP_aes_256_ecb();
            check(EVP_EncryptInit_ex(ctx.get(), ecb, nullptr, raw(key.data()), nullptr));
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

std::array<std::byte, 5> header_protection::mask(std::span<const std::byte, 16> sample)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from QUIC header protection");
    }
    std::array<std::byte, 16> block{};
    int written{};
    if (impl_->algorithm == cipher::chacha20_poly1305)
    {
#ifdef OPENSSL_IS_AWSLC
        const auto counter =
            std::to_integer<std::uint32_t>(sample[0]) | (std::to_integer<std::uint32_t>(sample[1]) << 8)
            | (std::to_integer<std::uint32_t>(sample[2]) << 16) | (std::to_integer<std::uint32_t>(sample[3]) << 24);
        CRYPTO_chacha_20(
            raw(block.data()),
            raw(block.data()),
            block.size(),
            raw(impl_->key.data()),
            raw(sample.data() + 4),
            counter
        );
#else
        // The sample is the 16-byte counter and nonce; the key stays set from construction.
        check(EVP_EncryptInit_ex(impl_->ctx.get(), nullptr, nullptr, nullptr, raw(sample.data())));
        check(EVP_EncryptUpdate(impl_->ctx.get(), raw(block.data()), &written, raw(block.data()), block.size()));
        check(std::cmp_equal(written, block.size()));
#endif
    }
    else
    {
        check(EVP_EncryptUpdate(impl_->ctx.get(), raw(block.data()), &written, raw(sample.data()), sample.size()));
        check(std::cmp_equal(written, block.size()));
    }
    std::array<std::byte, 5> result{};
    std::copy_n(block.begin(), result.size(), result.begin());
    return result;
}

void packet_cipher::masks(header_protection& key, std::span<std::array<std::byte, 16>> samples)
{
    if (key.impl_->algorithm == cipher::chacha20_poly1305)
    {
        for (auto& sample : samples)
        {
            const auto mask = key.mask(sample);
            std::ranges::copy(mask, sample.begin());
        }
        return;
    }
    auto blocks = std::as_writable_bytes(samples);
    const int size = length(blocks.size());
    int written{};
    check(EVP_EncryptUpdate(key.impl_->ctx.get(), raw(blocks.data()), &written, raw(blocks.data()), size));
    check(written == size);
}

std::array<std::byte, 5> header_mask(cipher algorithm, bytes key, std::span<const std::byte, 16> sample)
{
    return header_protection(algorithm, key).mask(sample);
}
} // namespace pace::crypto
