#include <pace/crypto/hpke.hpp>
#include <pace/crypto/key_exchange.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;

namespace
{
constexpr auto kem_suite = detail::octets('K', 'E', 'M', 0, 0x20);

auto suite_id(cipher algorithm)
{
    auto suite = detail::octets('H', 'P', 'K', 'E', 0, 0x20, 0, 1, 0, 1);
    switch (algorithm)
    {
        case cipher::aes_128_gcm:
            break;
        case cipher::chacha20_poly1305:
            suite.back() = std::byte{3};
            break;
        default:
            throw std::invalid_argument("unsupported HPKE AEAD");
    }
    return suite;
}

buffer labeled(bytes suite, std::string_view label, bytes input, bytes prefix = {})
{
    constexpr std::string_view version = "HPKE-v1";
    buffer output;
    output.reserve(prefix.size() + version.size() + suite.size() + label.size() + input.size());
    output.insert(output.end(), prefix.begin(), prefix.end());
    detail::append(output, detail::text(version));
    output.insert(output.end(), suite.begin(), suite.end());
    detail::append(output, detail::text(label));
    output.insert(output.end(), input.begin(), input.end());
    return output;
}

secret_buffer extract(bytes suite, bytes salt, std::string_view label, bytes input)
{
    auto ikm = labeled(suite, label, input);
    cleanse guard(ikm);
    return hkdf_extract(hash::sha256, salt, ikm);
}

secret_buffer expand(bytes suite, bytes secret, std::string_view label, bytes info, std::size_t size)
{
    if (size > std::size_t{255} * 32)
    {
        throw std::length_error("HPKE output exceeds HKDF limit");
    }
    std::array<std::byte, 2> length{static_cast<std::byte>(size >> 8), static_cast<std::byte>(size)};
    return hkdf_expand(hash::sha256, secret, labeled(suite, label, info, length), size);
}
} // namespace

struct hpke::implementation
{
    std::array<std::byte, 10> suite;
    std::array<std::byte, 32> enc{};
    std::array<std::byte, 12> nonce{};
    secret_buffer exporter;
    std::unique_ptr<aead> traffic;
    bool exhausted = false;

    implementation(cipher algorithm, direction mode, bytes encapsulated, bytes recipient_public, bytes dh, bytes info)
        : suite(suite_id(algorithm))
    {
        if (encapsulated.size() != enc.size())
        {
            throw std::invalid_argument("HPKE X25519 encapsulated key must be 32 bytes");
        }
        std::ranges::copy(encapsulated, enc.begin());
        buffer kem_context(enc.begin(), enc.end());
        kem_context.insert(kem_context.end(), recipient_public.begin(), recipient_public.end());
        auto eae = extract(kem_suite, {}, "eae_prk", dh);
        cleanse clean_eae(eae);
        auto shared = expand(kem_suite, eae, "shared_secret", kem_context, 32);
        cleanse clean_shared(shared);
        buffer context{std::byte{0}}; // mode_base
        for (const auto& field : {extract(suite, {}, "psk_id_hash", {}), extract(suite, {}, "info_hash", info)})
        {
            context.insert(context.end(), field.begin(), field.end());
        }
        auto secret = extract(suite, shared, "secret", {});
        cleanse clean_secret(secret);
        auto key = expand(suite, secret, "key", context, key_size(algorithm));
        cleanse clean_key(key);
        traffic = std::make_unique<aead>(algorithm, mode, key);
        auto base_nonce = expand(suite, secret, "base_nonce", context, nonce.size());
        std::ranges::copy(base_nonce, nonce.begin());
        erase(base_nonce);
        exporter = expand(suite, secret, "exp", context, 32);
    }

    ~implementation()
    {
        erase(exporter);
        erase(nonce);
    }

    std::array<std::byte, 12> sequence{};

    auto next_nonce() const
    {
        if (exhausted)
        {
            throw std::overflow_error("HPKE sequence exhausted");
        }
        auto value = nonce;
        for (std::size_t i = 0; i < value.size(); ++i)
        {
            value[i] ^= sequence[i];
        }
        return value;
    }

    void advance()
    {
        for (std::byte& i : std::views::reverse(sequence))
        {
            i = static_cast<std::byte>(detail::as_uint(i) + 1);
            if (i != std::byte{0})
            {
                return;
            }
        }
        exhausted = true;
    }
};

hpke::hpke(std::unique_ptr<implementation> state)
    : impl_(std::move(state))
{
}

hpke::~hpke() = default;
hpke::hpke(hpke&&) noexcept = default;
hpke& hpke::operator=(hpke&&) noexcept = default;

hpke hpke::sender(cipher algorithm, bytes recipient_public, bytes info)
{
    key_exchange ephemeral(named_group::x25519);
    auto enc = ephemeral.offer();
    auto dh = ephemeral.finish(recipient_public);
    cleanse clean_dh(dh);
    return hpke(std::make_unique<implementation>(algorithm, direction::encrypt, enc, recipient_public, dh, info));
}

hpke hpke::recipient(cipher algorithm, std::span<const std::byte, 32> private_key, bytes encapsulated, bytes info)
{
    auto pk = x25519_public(private_key);
    auto dh = x25519_shared(private_key, encapsulated);
    cleanse clean_dh(dh);
    return hpke(std::make_unique<implementation>(algorithm, direction::decrypt, encapsulated, pk, dh, info));
}

namespace
{
void require_context(bool valid)
{
    if (!valid)
    {
        throw std::logic_error("moved-from HPKE context");
    }
}
} // namespace

std::array<std::byte, 32> hpke::encapsulated_key() const
{
    require_context(impl_ != nullptr);
    return impl_->enc;
}

buffer hpke::seal(bytes aad, bytes plaintext)
{
    require_context(impl_ != nullptr);
    if (plaintext.size() > buffer{}.max_size() - 16)
    {
        throw std::length_error("HPKE plaintext too large");
    }
    buffer packet(plaintext.size() + 16);
    std::ranges::copy(plaintext, packet.begin());
    impl_->traffic->seal(impl_->next_nonce(), aad, packet);
    impl_->advance();
    return packet;
}

std::optional<buffer> hpke::open(bytes aad, bytes ciphertext)
{
    require_context(impl_ != nullptr);
    buffer packet(ciphertext.begin(), ciphertext.end());
    if (!impl_->traffic->open(impl_->next_nonce(), aad, packet))
    {
        return std::nullopt;
    }
    impl_->advance();
    packet.resize(packet.size() - 16);
    return packet;
}

secret_buffer hpke::export_secret(bytes context, std::size_t length) const
{
    require_context(impl_ != nullptr);
    return expand(impl_->suite, impl_->exporter, "sec", context, length);
}
} // namespace pace::crypto
