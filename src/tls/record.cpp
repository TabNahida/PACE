#include "tls/record.hpp"

#include "crypto/cleanse.hpp"
#include "crypto/packet_cipher.hpp"
#include "tls/wire.hpp"

#include <algorithm>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

#include <openssl/evp.h>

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
    std::vector<std::byte> result;
    append_sealed(result, type, plaintext, padding);
    return result;
}

void record_source::advance(std::size_t count)
{
    head = head.subspan(count);
    while (head.empty() && !tail.empty())
    {
        head = std::as_bytes(std::span(tail.front()));
        tail = tail.subspan(1);
    }
}

void record_source::copy_to(std::span<std::byte> destination)
{
    while (!destination.empty())
    {
        const auto count = std::min(head.size(), destination.size());
        std::ranges::copy(head.first(count), destination.begin());
        advance(count);
        destination = destination.subspan(count);
    }
}

void record_protection::append_sealed(
    std::vector<std::byte>& output,
    content_type type,
    std::span<const std::byte> plaintext,
    std::size_t padding
)
{
    record_source source{plaintext};
    append_sealed(output, type, source, plaintext.size(), padding);
}

template <class Buffer>
void record_protection::append_sealed(
    Buffer& output,
    content_type type,
    record_source& source,
    std::size_t length,
    std::size_t padding
)
{
    check_epoch(crypto::direction::encrypt);
    if (version_ == record_version::tls12 && type == content_type::application && !can_write_before_close(1))
    {
        throw record_key_exhausted();
    }
    if (!valid_type(type, version_) || length > max_plaintext || padding > max_plaintext - length
        || (padding && version_ == record_version::tls12) || (length == 0 && type != content_type::application))
    {
        throw std::invalid_argument("invalid TLS plaintext");
    }
    const bool tls13 = version_ == record_version::tls13;
    const auto counter = sequence_bytes(sequence_);
    const std::size_t offset = 5 + (explicit_nonce_ ? 8 : 0);
    const auto size = offset + length + (tls13 ? padding + 1 : 0) + 16;
    const auto start = output.size();
    if (output.empty())
    {
        output.reserve(size);
    }
    const auto outer = header(tls13 ? content_type::application : type, size - 5);
    output.insert(output.end(), outer.begin(), outer.end());
    if (explicit_nonce_)
    {
        output.insert(output.end(), counter.begin(), counter.end());
    }
    // For large application records, write ciphertext directly from a few
    // borrowed slices. Bound the number of provider calls for fragmented input.
    std::array<std::span<const std::byte>, 6> parts;
    std::size_t count = 0;
    const auto suffix = static_cast<std::byte>(type);
#ifndef OPENSSL_IS_AWSLC
    if (tls13 && type == content_type::application && length >= max_plaintext / 2 && !padding
        && (source.head.size() < length || std::is_same_v<Buffer, record_output>))
    {
        auto input = source;
        input.advance(0);
        auto left = length;
        while (left && !input.head.empty() && count + 1 < parts.size())
        {
            const auto n = std::min(left, input.head.size());
            parts[count++] = input.head.first(n);
            input.advance(n);
            left -= n;
        }
        if (!left)
        {
            parts[count++] = std::span(&suffix, 1);
            source = input;
        }
        else
        {
            count = 0;
        }
    }
#endif
    if (!count)
    {
        auto remaining = length;
        while (remaining)
        {
            const auto part = source.head.first(std::min(remaining, source.head.size()));
            output.insert(output.end(), part.begin(), part.end());
            source.advance(part.size());
            remaining -= part.size();
        }
        if (tls13)
        {
            output.push_back(suffix);
        }
    }
    if (count)
    {
        // seal_parts fills the complete ciphertext and tag or throws.
        output.resize(start + size);
    }
    else
    {
        // In-place records can include plaintext padding, which must be zero.
        output.resize(start + size, std::byte{});
    }
    auto result = std::span(output).subspan(start);
    failed_ = true;
    if (count)
    {
        crypto::packet_cipher::seal_parts(
            aead_,
            nonce(iv_, counter),
            outer,
            std::span(parts).first(count),
            result.subspan(offset)
        );
    }
    else if (tls13)
    {
        aead_.seal(nonce(iv_, counter), outer, result.subspan(offset));
    }
    else
    {
        aead_.seal(nonce(iv_, counter), tls12_aad(sequence_, type, length), result.subspan(offset));
    }
    ++sequence_;
    failed_ = false;
}

template void record_protection::append_sealed(record_output&, content_type, record_source&, std::size_t, std::size_t);
template void record_protection::append_sealed(
    std::vector<std::byte>&,
    content_type,
    record_source&,
    std::size_t,
    std::size_t
);

template <class Packet>
std::optional<std::span<const std::byte>> record_protection::unseal(std::span<const std::byte> record, Packet writable)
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
    const auto packet = writable(offset);
    const bool valid = tls13 ? aead_.open(nonce(iv_, counter), record.first(5), packet)
                             : aead_.open(nonce(iv_, counter), tls12_aad(sequence_, type, packet.size() - 16), packet);
    if (valid)
    {
        return packet.first(packet.size() - 16);
    }
    return std::nullopt;
}

bool record_protection::authenticates(std::span<const std::byte> record)
{
    check_epoch(crypto::direction::decrypt);
    std::vector<std::byte> payload;
    return unseal(
               record,
               [&](std::size_t offset)
               {
                   const auto encrypted = record.subspan(offset);
                   payload.assign(encrypted.begin(), encrypted.end());
                   return std::span(payload);
               }
    ).has_value();
}

plaintext_record record_protection::open(std::span<const std::byte> record)
{
    std::vector<std::byte> payload;
    auto type = append_opened(record, payload);
    return {type, std::move(payload)};
}

content_type record_protection::append_opened(std::span<const std::byte> record, std::vector<std::byte>& payload)
{
    const auto start = payload.size();
    try
    {
        const auto opened = open_record(
            record,
            [&](std::size_t offset)
            {
                const auto encrypted = record.subspan(offset);
                payload.insert(payload.end(), encrypted.begin(), encrypted.end());
                return std::span(payload).subspan(start);
            }
        );
        payload.resize(start + opened.payload.size());
        return opened.type;
    }
    catch (...)
    {
        payload.resize(start);
        throw;
    }
}

record_view record_protection::open_in_place(std::span<std::byte> record)
{
    return open_record(record, [record](std::size_t offset) { return record.subspan(offset); });
}

template <class Packet>
record_view record_protection::open_record(std::span<const std::byte> record, Packet writable)
{
    check_epoch(crypto::direction::decrypt);
    failed_ = true;
    const bool tls13 = version_ == record_version::tls13;
    if (record.size() >= 5
        && ((tls13 && record[0] != std::byte{23}) || !valid_type(static_cast<content_type>(record[0]), version_)))
    {
        unexpected_record();
    }
    const std::size_t overhead = 5 + (explicit_nonce_ ? 8 : 0) + 16;
    if (record.size() > overhead + max_plaintext + (tls13 ? 1 : 0))
    {
        // RFC 8446 section 5.4 and RFC 5246 section 6.2.3: a protected record whose plaintext can only exceed the
        // limit, whatever its tag.
        wire::reject("TLS record overflow", wire::alert_description::record_overflow);
    }
    auto opened = unseal(record, writable);
    if (!opened)
    {
        bad_record();
    }
    auto payload = *opened;
    auto type = static_cast<content_type>(record[0]);
    if (tls13)
    {
        while (!payload.empty() && payload.back() == std::byte{0})
        {
            payload = payload.first(payload.size() - 1);
        }
        if (payload.empty())
        {
            unexpected_record(); // RFC 8446 section 5.4: no non-zero octet.
        }
        type = static_cast<content_type>(payload.back());
        payload = payload.first(payload.size() - 1);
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
    return {type, payload};
}
} // namespace pace::tls
