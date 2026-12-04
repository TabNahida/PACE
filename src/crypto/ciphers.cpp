#include <pace/crypto/primitives.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "crypto/openssl.hpp"
#include "crypto/update_context.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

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
    const std::byte* iv = nullptr
)
{
    const auto* algorithm = key.size() == 16 ? aes128 : key.size() == 24 ? aes192 : key.size() == 32 ? aes256 : nullptr;
    if (!algorithm)
    {
        throw std::invalid_argument("invalid key size for this AES mode");
    }

    auto ctx = openssl::new_cipher();
    check(EVP_CipherInit_ex(ctx.get(), algorithm, nullptr, raw(key.data()), raw(iv), mode == direction::encrypt));
    check(EVP_CIPHER_CTX_set_padding(ctx.get(), 0));
    return ctx;
}

void aes_update(EVP_CIPHER_CTX* ctx, bytes input, std::span<std::byte> output, int size)
{
    if (size != 0)
    {
        int written{};
        check(EVP_CipherUpdate(ctx, raw(output.data()), &written, raw(input.data()), size));
        check(written == size);
    }
}

std::uint32_t load_le32(std::span<const std::byte, 4> input)
{
    return std::to_integer<std::uint32_t>(input[0]) | (std::to_integer<std::uint32_t>(input[1]) << 8)
           | (std::to_integer<std::uint32_t>(input[2]) << 16) | (std::to_integer<std::uint32_t>(input[3]) << 24);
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
    std::span<const std::byte, 32> key,
    std::span<const std::byte, 16> nonce,
    std::span<std::byte, 32> output
)
{
    std::array<std::uint32_t, 16> state{0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    const cleanse guard(std::as_writable_bytes(std::span(state)));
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
        output[i] = static_cast<std::byte>(word >> ((i % 4) * 8));
    }
}
} // namespace

struct aes_block::implementation
{
    cipher_ptr ctx;
};

aes_block::aes_block(direction mode, bytes key)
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

std::array<std::byte, 16> aes_block::operator()(std::span<const std::byte, 16> input)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from AES block context");
    }
    std::array<std::byte, 16> output{};
    aes_update(impl_->ctx.get(), input, output, static_cast<int>(input.size()));
    return output;
}

struct aes_cbc::implementation
{
    cipher_ptr ctx;
};

aes_cbc::aes_cbc(direction mode, bytes key)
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

void aes_cbc::crypt(std::span<const std::byte, 16> iv, std::span<std::byte> input)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from AES CBC context");
    }
    if (input.size() % iv.size() != 0)
    {
        throw std::invalid_argument("AES CBC requires whole blocks");
    }
    const auto size = length(input.size());
    check(EVP_CipherInit_ex(impl_->ctx.get(), nullptr, nullptr, nullptr, raw(iv.data()), -1));
    aes_update(impl_->ctx.get(), input, input, size);
}

struct legacy::aes_cfb128::implementation
{
    cipher_ptr ctx;
};

legacy::aes_cfb128::aes_cfb128(direction mode, bytes key, std::span<const std::byte, 16> iv)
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

void legacy::aes_cfb128::update(std::span<std::byte> input)
{
    if (!impl_)
    {
        throw std::logic_error("AES CFB128 context is already consumed");
    }
    const auto size = length(input.size());
    update_context(impl_, [&](implementation& state) { aes_update(state.ctx.get(), input, input, size); });
}

struct xchacha20_poly1305::implementation
{
    direction mode;
    std::array<std::byte, 32> key_data{};

    implementation(direction value, std::span<const std::byte, 32> key)
        : mode(value)
    {
        std::copy(key.begin(), key.end(), key_data.begin());
    }

    ~implementation()
    {
        erase(key_data);
    }

    implementation(const implementation&) = delete;
    implementation& operator=(const implementation&) = delete;

    bool crypt(std::span<const std::byte, 24> nonce, bytes aad, std::span<std::byte> packet)
    {
        std::array<std::byte, 32> subkey{};
        const cleanse guard(subkey);
        hchacha20(key_data, nonce.first<16>(), subkey);
        std::array<std::byte, 12> derived_nonce{};
        std::copy(nonce.last<8>().begin(), nonce.last<8>().end(), derived_nonce.begin() + 4);
        aead context(cipher::chacha20_poly1305, mode, subkey);
        if (mode == direction::encrypt)
        {
            context.seal(derived_nonce, aad, packet);
            return true;
        }
        return context.open(derived_nonce, aad, packet);
    }
};

xchacha20_poly1305::xchacha20_poly1305(direction mode, std::span<const std::byte, 32> key)
    : impl_(std::make_unique<implementation>(mode, key))
{
}

xchacha20_poly1305::~xchacha20_poly1305() = default;
xchacha20_poly1305::xchacha20_poly1305(xchacha20_poly1305&&) noexcept = default;
xchacha20_poly1305& xchacha20_poly1305::operator=(xchacha20_poly1305&&) noexcept = default;

void xchacha20_poly1305::seal(std::span<const std::byte, 24> nonce, bytes aad, std::span<std::byte> packet)
{
    if (!impl_ || impl_->mode != direction::encrypt)
    {
        throw std::logic_error("cannot seal with a decryption context");
    }
    if (packet.size() < 16)
    {
        throw std::invalid_argument("AEAD packet requires a 16-byte tag");
    }
    length(packet.size() - 16);
    length(aad.size());
    impl_->crypt(nonce, aad, packet);
}

bool xchacha20_poly1305::open(std::span<const std::byte, 24> nonce, bytes aad, std::span<std::byte> packet)
{
    if (!impl_ || impl_->mode != direction::decrypt)
    {
        throw std::logic_error("cannot open with an encryption context");
    }
    if (packet.size() < 16)
    {
        return false;
    }
    length(packet.size() - 16);
    length(aad.size());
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
