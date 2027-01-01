#include "crypto/cleanse.hpp"
#include "crypto/packet_cipher.hpp"
#include "quic/native/wire.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <string>

namespace pace::quic::wire
{
namespace
{
using crypto::cipher;
using crypto::direction;
constexpr auto salt1 = octets(
    0x38,
    0x76,
    0x2c,
    0xf7,
    0xf5,
    0x59,
    0x34,
    0xb3,
    0x4d,
    0x17,
    0x9a,
    0xe6,
    0xa4,
    0xc8,
    0x0c,
    0xad,
    0xcc,
    0xbb,
    0x7f,
    0x0a
);
constexpr auto salt2 = octets(
    0x0d,
    0xed,
    0xe3,
    0xde,
    0xf7,
    0x00,
    0xa6,
    0xdb,
    0x81,
    0x93,
    0x81,
    0xbe,
    0x6e,
    0x26,
    0x9d,
    0xcb,
    0xf9,
    0xbd,
    0x2e,
    0xd9
);
constexpr auto retry_key1 =
    octets(0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a, 0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e);
constexpr auto retry_nonce1 = octets(0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63, 0x2b, 0xf2, 0x23, 0x98, 0x25, 0xbb);
constexpr auto retry_key2 =
    octets(0x8f, 0xb4, 0xb0, 0x1b, 0x56, 0xac, 0x48, 0xe2, 0x60, 0xfb, 0xcb, 0xce, 0xad, 0x7c, 0xcc, 0x92);
constexpr auto retry_nonce2 = octets(0xd8, 0x69, 0x69, 0xbc, 0x2d, 0x7c, 0x6d, 0x99, 0x90, 0xef, 0xb0, 0x4a);

crypto::hash digest_for(cipher suite)
{
    return suite == cipher::aes_256_gcm ? crypto::hash::sha384 : crypto::hash::sha256;
}

crypto::secret_buffer derive(std::uint32_t version, cipher suite, bytes secret, const char* label, std::size_t length)
{
    return tls::expand_label(
        digest_for(suite),
        secret,
        std::string(version == v2 ? "quicv2 " : "quic ") + label,
        {},
        length
    );
}

crypto::aead make_aead(std::uint32_t version, cipher suite, direction mode, bytes secret)
{
    auto key = derive(version, suite, secret, "key", key_size(suite));
    crypto::cleanse wipe(key);
    return {suite, mode, key};
}

crypto::header_protection make_hp(std::uint32_t version, cipher suite, bytes secret)
{
    auto key = derive(version, suite, secret, "hp", key_size(suite));
    crypto::cleanse wipe(key);
    return {suite, key};
}
} // namespace

protection::protection(std::uint32_t version, cipher suite, direction mode, bytes secret, bytes hp_secret)
    : aead_(make_aead(version, suite, mode, secret))
    , hp_(std::make_shared<crypto::header_protection>(make_hp(version, suite, hp_secret)))
    , iv_(derive(version, suite, secret, "iv", 12))
{
}

protection protection::initial(std::uint32_t version, bytes destination, bool server_secret, direction mode)
{
    auto root = crypto::hkdf_extract(crypto::hash::sha256, version == v2 ? salt2 : salt1, destination);
    crypto::cleanse wipe_root(root);
    auto secret = tls::expand_label(crypto::hash::sha256, root, server_secret ? "server in" : "client in", {}, 32);
    crypto::cleanse wipe_secret(secret);
    return {version, cipher::aes_128_gcm, mode, secret, secret};
}

std::array<std::byte, 12> protection::nonce(std::uint64_t number, std::uint32_t path_id) const
{
    std::array<std::byte, 12> result{};
    // Every supported suite derives a 12-byte IV. Keep this copy fixed
    // size so packet preparation does not need an out-of-line memcpy.
    if (iv_.size() != result.size())
    {
        throw std::logic_error("invalid QUIC IV length");
    }
    std::copy_n(iv_.begin(), result.size(), result.begin());
    for (unsigned i = 0; i < 4; ++i)
    {
        result[3 - i] ^= static_cast<std::byte>(path_id >> (8 * i));
    }
    for (std::size_t i = 0; i < 8; ++i)
    {
        result[11 - i] ^= static_cast<std::byte>(number >> (8 * i));
    }
    return result;
}

buffer protection::seal(buffer header, bytes payload, std::uint64_t number, std::uint32_t path_id)
{
    const auto size = header.size();
    header.reserve(size + payload.size() + 16);
    append(header, payload);
    header.resize(header.size() + 16);
    seal(header, size, number, path_id);
    return header;
}

void protection::seal(std::span<std::byte> packet, std::size_t header_size, std::uint64_t number, std::uint32_t path_id)
{
    if (packet.empty() || number > maximum)
    {
        throw std::logic_error("invalid QUIC packet protection input");
    }
    const auto width = (as_uint(packet.front()) & 3U) + 1;
    if (header_size <= width || header_size > packet.size() || packet.size() - header_size < 20 - width)
    {
        throw std::logic_error("invalid QUIC packet protection input");
    }
    const auto offset = header_size - width;
    aead_.seal(nonce(number, path_id), packet.first(header_size), packet.subspan(header_size));
    const auto mask = hp_->mask(packet.subspan(offset + 4).first<16>());
    packet[0] ^= mask[0] & std::byte{(as_uint(packet[0]) & 128U) != 0 ? std::uint8_t{15} : std::uint8_t{31}};
    for (unsigned i = 0; i < width; ++i)
    {
        packet[offset + i] ^= mask[i + 1];
    }
}

std::shared_ptr<crypto::header_protection> protection::seal_short_payload(
    std::span<std::byte> packet,
    bytes destination,
    std::byte flags,
    std::uint64_t number,
    bytes payload
)
{
    const auto offset = 1 + destination.size();
    const auto header = offset + 4;
    if (destination.size() > 20 || number > maximum || packet.size() != header + payload.size() + 16)
    {
        throw std::logic_error("invalid short QUIC packet");
    }
    packet.front() = std::byte{0x43} ^ flags;
    std::ranges::copy(destination, packet.begin() + 1);
    for (unsigned i = 0; i < 4; ++i)
    {
        packet[offset + i] = static_cast<std::byte>(number >> (24 - 8 * i));
    }
    crypto::packet_cipher::seal(aead_, nonce(number, 0), packet.first(header), payload, packet.subspan(header));
    return hp_;
}

std::optional<plaintext> protection::open(
    bytes packet,
    std::size_t offset,
    std::uint64_t expected,
    std::uint32_t path_id
)
{
    if (!offset || offset > packet.size() || packet.size() - offset < 20)
    {
        return {};
    }
    const auto mask = hp_->mask(packet.subspan(offset + 4).first<16>());
    const auto flags = static_cast<std::uint8_t>(
        as_uint(packet[0]) ^ (as_uint(mask[0]) & ((as_uint(packet[0]) & 128U) != 0 ? 15U : 31U))
    );
    const auto width = (flags & 3U) + 1;
    const auto header_size = offset + width;
    const auto body = packet.subspan(header_size);
    // Keep the associated data after the ciphertext so the plaintext can be
    // returned from the same allocation without shifting it.
    buffer storage;
    storage.reserve(packet.size());
    append(storage, body);
    append(storage, packet.first(header_size));
    auto aad = std::span(storage).subspan(body.size());
    aad.front() = std::byte{flags};
    std::uint32_t truncated{};
    for (unsigned i = 0; i < width; ++i)
    {
        aad[offset + i] ^= mask[i + 1];
        truncated = (truncated << 8) | as_uint(aad[offset + i]);
    }
    const auto number = recover_number(expected, truncated, width);
    if (number > maximum || !aead_.open(nonce(number, path_id), aad, std::span(storage).first(body.size())))
    {
        return {};
    }
    if (flags & (flags & 128 ? 12 : 24))
    {
        throw error(10, "invalid authenticated QUIC reserved bits");
    }
    storage.resize(body.size() - 16);
    return plaintext{std::move(storage), number, flags};
}

crypto::secret_buffer update_secret(std::uint32_t version, cipher suite, bytes secret)
{
    return derive(version, suite, secret, "ku", crypto::hash_size(digest_for(suite)));
}

buffer retry_tag(std::uint32_t version, bytes original_destination, bytes packet)
{
    buffer aad;
    integer(aad, 1, original_destination.size());
    append(aad, original_destination);
    append(aad, packet);
    crypto::aead key(cipher::aes_128_gcm, direction::encrypt, version == v2 ? retry_key2 : retry_key1);
    buffer tag(16);
    key.seal(version == v2 ? retry_nonce2 : retry_nonce1, aad, tag);
    return tag;
}

bool valid_retry(std::uint32_t version, bytes original_destination, bytes packet)
{
    if (packet.size() < 16)
    {
        return false;
    }
    auto tag = retry_tag(version, original_destination, packet.first(packet.size() - 16));
    return std::equal(tag.begin(), tag.end(), packet.last(16).begin());
}
} // namespace pace::quic::wire
