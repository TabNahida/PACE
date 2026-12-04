#include "tls/record.hpp"

#include "crypto/cleanse.hpp"
#include "tls/wire.hpp"

#include <algorithm>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace pace::tls
{
namespace
{
constexpr std::size_t max_plaintext = 1 << 14;

std::array<std::byte, 5> header(content_type type, std::size_t size)
{
    return {
        static_cast<std::byte>(type),
        std::byte{3},
        std::byte{3},
        static_cast<std::byte>(size >> 8),
        static_cast<std::byte>(size)
    };
}

std::array<std::byte, 8> sequence_bytes(std::uint64_t value)
{
    std::array<std::byte, 8> result{};
    for (std::byte& i : std::views::reverse(result))
    {
        i = static_cast<std::byte>(value);
        value >>= 8;
    }
    return result;
}

auto nonce(std::array<std::byte, 12> iv, std::span<const std::byte, 8> counter)
{
    for (std::size_t i = 0; i < counter.size(); ++i)
    {
        iv[4 + i] ^= counter[i];
    }
    return iv;
}

auto tls12_aad(std::uint64_t sequence, content_type type, std::size_t size)
{
    std::array<std::byte, 13> aad{};
    std::ranges::copy(sequence_bytes(sequence), aad.begin());
    std::ranges::copy(header(type, size), aad.begin() + 8);
    return aad;
}

bool valid_type(content_type type, record_version version)
{
    return type == content_type::handshake || type == content_type::alert || type == content_type::application
           || (version == record_version::tls12 && type == content_type::change_cipher_spec);
}

[[noreturn]] void bad_record()
{
    wire::reject("invalid protected TLS record", wire::alert_description::bad_record_mac);
}

// An authenticated record, or an outer record type, that TLS does not allow here.
[[noreturn]] void unexpected_record()
{
    wire::reject("unexpected protected TLS record", wire::alert_description::unexpected_message);
}
} // namespace

crypto::secret_buffer expand_label(
    crypto::hash algorithm,
    std::span<const std::byte> secret,
    std::string_view label,
    std::span<const std::byte> context,
    std::size_t length
)
{
    constexpr std::string_view prefix = "tls13 ";
    if (length > 65535 || label.empty() || label.size() > 255 - prefix.size() || context.size() > 255)
    {
        throw std::invalid_argument("invalid TLS HKDF label");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): only the written prefix is passed to the provider.
    std::array<std::byte, 2 + 1 + 255 + 1 + 255 + 1> info;
    info[0] = static_cast<std::byte>(length >> 8);
    info[1] = static_cast<std::byte>(length);
    info[2] = static_cast<std::byte>(prefix.size() + label.size());
    auto* end = std::ranges::copy(wire::text(prefix), info.data() + 3).out;
    end = std::ranges::copy(wire::text(label), end).out;
    *end++ = static_cast<std::byte>(context.size());
    end = std::ranges::copy(context, end).out;
    const auto encoded = std::span<const std::byte>(info.data(), static_cast<std::size_t>(end - info.data()));
    const auto digest_size = crypto::hash_size(algorithm);
    if (length > 0 && length <= digest_size && secret.size() == digest_size)
    {
        // RFC 5869 T(1) uses an empty previous block and appends the counter to info.
        *end = std::byte{1};
        auto result = crypto::hmac(algorithm, secret, std::span<const std::byte>(info.data(), encoded.size() + 1));
        crypto::erase(std::span(result).subspan(length));
        result.resize(length);
        return result;
    }
    return crypto::hkdf_expand(algorithm, secret, encoded, length);
}

record_protection::record_protection(
    record_version version,
    crypto::cipher algorithm,
    crypto::direction direction,
    std::span<const std::byte> key,
    std::span<const std::byte> iv
)
    : version_(version)
    , direction_(direction)
    , aead_(algorithm, direction, key)
    , explicit_nonce_(version == record_version::tls12 && algorithm != crypto::cipher::chacha20_poly1305)
    // Only the writer enforces the confidentiality limit. TLS 1.3 rekeys before reaching it.
    , limit_(
          direction == crypto::direction::decrypt || algorithm == crypto::cipher::chacha20_poly1305
              ? ~std::uint64_t{0}
              : (version == record_version::tls12 ? tls12_aes_gcm_record_limit : std::uint64_t{1} << 24)
      )
{
    if (iv.size() != (explicit_nonce_ ? 4 : 12))
    {
        throw std::invalid_argument("incorrect TLS fixed IV length");
    }
    std::ranges::copy(iv, iv_.begin());
}

record_protection::~record_protection()
{
    crypto::erase(iv_);
}

record_protection record_protection::tls12(
    crypto::cipher algorithm,
    crypto::direction direction,
    std::span<const std::byte> key,
    std::span<const std::byte> iv
)
{
    return {record_version::tls12, algorithm, direction, key, iv};
}

record_protection record_protection::tls13(
    crypto::cipher algorithm,
    crypto::direction direction,
    std::span<const std::byte> secret
)
{
    auto hash = algorithm == crypto::cipher::aes_256_gcm ? crypto::hash::sha384 : crypto::hash::sha256;
    if (secret.size() != crypto::hash_size(hash))
    {
        throw std::invalid_argument("incorrect TLS 1.3 traffic secret length");
    }
    auto key = expand_label(hash, secret, "key", {}, crypto::key_size(algorithm));
    crypto::cleanse clean_key{key};
    auto iv = expand_label(hash, secret, "iv", {}, 12);
    crypto::cleanse clean_iv{iv};
    return {record_version::tls13, algorithm, direction, key, iv};
}

void record_protection::check_epoch(crypto::direction direction) const
{
    if (direction != direction_ || failed_ || sequence_ >= limit_)
    {
        throw std::logic_error("TLS record epoch unavailable");
    }
}

bool record_protection::needs_rekey() const noexcept
{
    return version_ == record_version::tls13 && limit_ != ~std::uint64_t{0} && sequence_ >= limit_ / 2;
}

bool record_protection::can_write_before_close(std::size_t records) const noexcept
{
    return limit_ == ~std::uint64_t{0} || (sequence_ < limit_ && records < limit_ - sequence_);
}

std::vector<std::byte> record_protection::seal(
    content_type type,
    std::span<const std::byte> plaintext,
    std::size_t padding
)
{
    check_epoch(crypto::direction::encrypt);
    if (version_ == record_version::tls12 && type == content_type::application && !can_write_before_close(1))
    {
        throw record_key_exhausted();
    }
    if (!valid_type(type, version_) || plaintext.size() > max_plaintext || padding > max_plaintext - plaintext.size()
        || (padding && version_ == record_version::tls12) || (plaintext.empty() && type != content_type::application))
    {
        throw std::invalid_argument("invalid TLS plaintext");
    }
    const bool tls13 = version_ == record_version::tls13;
    const auto counter = sequence_bytes(sequence_);
    const std::size_t offset = 5 + (explicit_nonce_ ? 8 : 0);
    const auto size = offset + plaintext.size() + (tls13 ? padding + 1 : 0) + 16;
    std::vector<std::byte> result(size);
    auto outer = header(tls13 ? content_type::application : type, size - 5);
    std::ranges::copy(outer, result.begin());
    if (explicit_nonce_)
    {
        std::ranges::copy(counter, result.begin() + 5);
    }
    std::ranges::copy(plaintext, result.begin() + static_cast<std::ptrdiff_t>(offset));
    if (tls13)
    {
        result[offset + plaintext.size()] = static_cast<std::byte>(type);
    }
    auto aad = tls12_aad(sequence_, type, plaintext.size());
    failed_ = true;
    aead_.seal(
        nonce(iv_, counter),
        tls13 ? std::span<const std::byte>(outer) : std::span<const std::byte>(aad),
        std::span(result).subspan(offset)
    );
    ++sequence_;
    failed_ = false;
    return result;
}

std::optional<std::vector<std::byte>> record_protection::unseal(std::span<const std::byte> record)
{
    const bool tls13 = version_ == record_version::tls13;
    const std::size_t offset = 5 + (explicit_nonce_ ? 8 : 0);
    if (record.size() < offset + 16 || record.size() > offset + 16 + max_plaintext + (tls13 ? 1 : 0)
        || record[1] != std::byte{3} || record[2] != std::byte{3}
        || record.size() - 5
               != ((std::to_integer<std::size_t>(record[3]) << 8) | std::to_integer<std::size_t>(record[4])))
    {
        return std::nullopt;
    }
    auto type = static_cast<content_type>(record[0]);
    if ((tls13 && type != content_type::application) || !valid_type(type, version_))
    {
        return std::nullopt;
    }
    auto counter = sequence_bytes(sequence_);
    if (explicit_nonce_)
    {
        std::ranges::copy(record.subspan<5, 8>(), counter.begin());
    }
    auto aad = tls12_aad(sequence_, type, record.size() - offset - 16);
    auto encrypted = record.subspan(offset);
    std::vector<std::byte> payload(encrypted.begin(), encrypted.end());
    if (!aead_.open(nonce(iv_, counter), tls13 ? record.first(5) : std::span<const std::byte>(aad), payload))
    {
        return std::nullopt;
    }
    payload.resize(payload.size() - 16);
    return payload;
}

bool record_protection::authenticates(std::span<const std::byte> record)
{
    check_epoch(crypto::direction::decrypt);
    return unseal(record).has_value();
}

plaintext_record record_protection::open(std::span<const std::byte> record)
{
    check_epoch(crypto::direction::decrypt);
    failed_ = true;
    const bool tls13 = version_ == record_version::tls13;
    if (record.size() >= 5
        && ((tls13 && record[0] != std::byte{23}) || !valid_type(static_cast<content_type>(record[0]), version_)))
    {
        unexpected_record();
    }
    auto opened = unseal(record);
    if (!opened)
    {
        bad_record();
    }
    auto type = static_cast<content_type>(record[0]);
    auto& payload = *opened;
    if (tls13)
    {
        while (!payload.empty() && payload.back() == std::byte{0})
        {
            payload.pop_back();
        }
        if (payload.empty())
        {
            unexpected_record(); // RFC 8446 section 5.4: no non-zero octet.
        }
        type = static_cast<content_type>(payload.back());
        payload.pop_back();
        if (!valid_type(type, version_))
        {
            unexpected_record();
        }
    }
    if (payload.empty() && type != content_type::application)
    {
        unexpected_record(); // RFC 8446 section 5.1.
    }
    ++sequence_;
    failed_ = false;
    return {type, std::move(payload)};
}
} // namespace pace::tls
