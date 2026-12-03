#include <pace/crypto/provider.hpp>
#include "crypto/cleanse.hpp"
#include "crypto/openssl.hpp"

#include <algorithm>
#include <bit>
#include <utility>

#ifdef OPENSSL_IS_AWSLC
#include <openssl/aead.h>
#endif

namespace pace::crypto
{
namespace
{
using openssl::check;
using openssl::cipher_ptr;
using openssl::length;

cipher_ptr aes_context(
    bytes key,
    direction mode,
    const EVP_CIPHER* aes128,
    const EVP_CIPHER* aes192,
    const EVP_CIPHER* aes256,
    const std::uint8_t* iv = nullptr
)
{
    const auto* algorithm = key.size() == 16 ? aes128 : key.size() == 24 ? aes192 : key.size() == 32 ? aes256 : nullptr;
    if (!algorithm)
    {
        throw std::invalid_argument("invalid key size for this AES mode");
    }

    auto ctx = openssl::new_cipher();
    check(EVP_CipherInit_ex(ctx.get(), algorithm, nullptr, key.data(), iv, mode == direction::encrypt));
    check(EVP_CIPHER_CTX_set_padding(ctx.get(), 0));
    return ctx;
}

void aes_update(EVP_CIPHER_CTX* ctx, bytes input, std::span<std::uint8_t> output)
{
    const auto size = length(input.size());
    if (size != 0)
    {
        int written{};
        check(EVP_CipherUpdate(ctx, output.data(), &written, input.data(), size));
        check(written == size);
    }
}

#ifndef OPENSSL_IS_AWSLC
std::uint32_t load_le32(std::span<const std::uint8_t, 4> input)
{
    return std::uint32_t{input[0]} | (std::uint32_t{input[1]} << 8) | (std::uint32_t{input[2]} << 16)
           | (std::uint32_t{input[3]} << 24);
}

void quarter_round(std::uint32_t& a, std::uint32_t& b, std::uint32_t& c, std::uint32_t& d)
{
    a += b;
    d = std::rotl(d ^ a, 16);
    c += d;
    b = std::rotl(b ^ c, 12);
    a += b;
    d = std::rotl(d ^ a, 8);
    c += d;
    b = std::rotl(b ^ c, 7);
}

// draft-irtf-cfrg-xchacha-03 section 2.2: use the first and last rows of the state without feed-forward.
void hchacha20(
    std::span<const std::uint8_t, 32> key,
    std::span<const std::uint8_t, 16> nonce,
    std::span<std::uint8_t, 32> output
)
{
    std::array<std::uint32_t, 16> state{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    const cleanse guard({reinterpret_cast<std::uint8_t*>(state.data()), sizeof(state)});
    for (std::size_t i = 0; i < 8; ++i)
    {
        state[4 + i] = load_le32(key.subspan(i * 4).first<4>());
    }
    for (std::size_t i = 0; i < 4; ++i)
    {
        state[12 + i] = load_le32(nonce.subspan(i * 4).first<4>());
    }
    for (int i = 0; i < 10; ++i)
    {
        quarter_round(state[0], state[4], state[8], state[12]);
        quarter_round(state[1], state[5], state[9], state[13]);
        quarter_round(state[2], state[6], state[10], state[14]);
        quarter_round(state[3], state[7], state[11], state[15]);
        quarter_round(state[0], state[5], state[10], state[15]);
        quarter_round(state[1], state[6], state[11], state[12]);
        quarter_round(state[2], state[7], state[8], state[13]);
        quarter_round(state[3], state[4], state[9], state[14]);
    }
    for (std::size_t i = 0; i < output.size(); ++i)
    {
        const auto word = state[i < 16 ? i / 4 : i / 4 + 8];
        output[i] = static_cast<std::uint8_t>(word >> ((i % 4) * 8));
    }
}
#endif
} // namespace

struct aes_block::implementation
{
    cipher_ptr ctx;
};

aes_block::aes_block(bytes key, direction mode)
    : impl_(
          std::make_unique<implementation>(
              aes_context(key, mode, EVP_aes_128_ecb(), EVP_aes_192_ecb(), EVP_aes_256_ecb())
          )
      )
{
}

aes_block::~aes_block() = default;
aes_block::aes_block(aes_block&&) noexcept = default;
aes_block& aes_block::operator=(aes_block&&) noexcept = default;

std::array<std::uint8_t, 16> aes_block::operator()(std::span<const std::uint8_t, 16> input)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from AES block context");
    }
    std::array<std::uint8_t, 16> output{};
    aes_update(impl_->ctx.get(), input, output);
    return output;
}

struct aes_cbc::implementation
{
    cipher_ptr ctx;
};

aes_cbc::aes_cbc(bytes key, direction mode)
    : impl_(
          std::make_unique<implementation>(
              aes_context(key, mode, EVP_aes_128_cbc(), EVP_aes_192_cbc(), EVP_aes_256_cbc())
          )
      )
{
}

aes_cbc::~aes_cbc() = default;
aes_cbc::aes_cbc(aes_cbc&&) noexcept = default;
aes_cbc& aes_cbc::operator=(aes_cbc&&) noexcept = default;

void aes_cbc::crypt(std::span<const std::uint8_t, 16> iv, std::span<std::uint8_t> input)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from AES CBC context");
    }
    if (input.size() % iv.size() != 0)
    {
        throw std::invalid_argument("AES CBC requires whole blocks");
    }
    check(EVP_CipherInit_ex(impl_->ctx.get(), nullptr, nullptr, nullptr, iv.data(), -1));
    aes_update(impl_->ctx.get(), input, input);
}

struct legacy::aes_cfb128::implementation
{
    cipher_ptr ctx;
};

legacy::aes_cfb128::aes_cfb128(bytes key, direction mode, std::span<const std::uint8_t, 16> iv)
    : impl_(
          std::make_unique<implementation>(
              aes_context(key, mode, EVP_aes_128_cfb128(), nullptr, EVP_aes_256_cfb128(), iv.data())
          )
      )
{
}

legacy::aes_cfb128::~aes_cfb128() = default;
legacy::aes_cfb128::aes_cfb128(aes_cfb128&&) noexcept = default;
legacy::aes_cfb128& legacy::aes_cfb128::operator=(aes_cfb128&&) noexcept = default;

void legacy::aes_cfb128::update(std::span<std::uint8_t> input)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from AES CFB128 context");
    }
    aes_update(impl_->ctx.get(), input, input);
}

struct xchacha20_poly1305::implementation
{
    direction mode;
#ifdef OPENSSL_IS_AWSLC
    EVP_AEAD_CTX ctx{};
    // The native context retains a key even after provider cleanup.
    const cleanse wipe_ctx{{reinterpret_cast<std::uint8_t*>(&ctx), sizeof(ctx)}};

    implementation(direction value, std::span<const std::uint8_t, 32> key)
        : mode(value)
    {
        check(EVP_AEAD_CTX_init(&ctx, EVP_aead_xchacha20_poly1305(), key.data(), key.size(), 16, nullptr));
    }

    ~implementation()
    {
        EVP_AEAD_CTX_cleanup(&ctx);
    }
#else
    std::array<std::uint8_t, 32> key_data{};

    implementation(direction value, std::span<const std::uint8_t, 32> key)
        : mode(value)
    {
        std::copy(key.begin(), key.end(), key_data.begin());
    }

    ~implementation()
    {
        erase(key_data);
    }
#endif

    implementation(const implementation&) = delete;
    implementation& operator=(const implementation&) = delete;

    bool crypt(std::span<const std::uint8_t, 24> nonce, bytes aad, std::span<std::uint8_t> packet)
    {
#ifdef OPENSSL_IS_AWSLC
        const auto payload = packet.first(packet.size() - 16);
        std::size_t written{};
        if (mode == direction::encrypt)
        {
            check(EVP_AEAD_CTX_seal(
                &ctx,
                packet.data(),
                &written,
                packet.size(),
                nonce.data(),
                nonce.size(),
                payload.data(),
                payload.size(),
                openssl::data(aad),
                aad.size()
            ));
            check(written == packet.size());
            return true;
        }
        return EVP_AEAD_CTX_open(
                   &ctx,
                   packet.data(),
                   &written,
                   payload.size(),
                   nonce.data(),
                   nonce.size(),
                   packet.data(),
                   packet.size(),
                   openssl::data(aad),
                   aad.size()
               )
               == 1;
#else
        std::array<std::uint8_t, 32> subkey{};
        const cleanse guard(subkey);
        hchacha20(key_data, nonce.first<16>(), subkey);
        std::array<std::uint8_t, 12> derived_nonce{};
        std::copy(nonce.last<8>().begin(), nonce.last<8>().end(), derived_nonce.begin() + 4);
        aead context(cipher::chacha20_poly1305, mode, subkey);
        if (mode == direction::encrypt)
        {
            context.seal(derived_nonce, aad, packet);
            return true;
        }
        return context.open(derived_nonce, aad, packet);
#endif
    }
};

xchacha20_poly1305::xchacha20_poly1305(direction mode, std::span<const std::uint8_t, 32> key)
    : impl_(std::make_unique<implementation>(mode, key))
{
}

xchacha20_poly1305::~xchacha20_poly1305() = default;
xchacha20_poly1305::xchacha20_poly1305(xchacha20_poly1305&&) noexcept = default;
xchacha20_poly1305& xchacha20_poly1305::operator=(xchacha20_poly1305&&) noexcept = default;

void xchacha20_poly1305::seal(std::span<const std::uint8_t, 24> nonce, bytes aad, std::span<std::uint8_t> packet)
{
    if (!impl_ || impl_->mode != direction::encrypt)
    {
        throw std::logic_error("cannot seal with a decryption context");
    }
    if (packet.size() < 16)
    {
        throw std::invalid_argument("AEAD packet requires a 16-byte tag");
    }
    impl_->crypt(nonce, aad, packet);
}

bool xchacha20_poly1305::open(std::span<const std::uint8_t, 24> nonce, bytes aad, std::span<std::uint8_t> packet)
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
} // namespace pace::crypto
