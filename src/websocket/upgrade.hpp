#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pace::websocket
{
inline std::string base64(std::span<const unsigned char> bytes)
{
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    for (std::size_t i = 0; i < bytes.size(); i += 3)
    {
        const auto left = bytes.size() - i;
        const unsigned bits = static_cast<unsigned>(bytes[i]) << 16
                              | (left > 1 ? static_cast<unsigned>(bytes[i + 1]) << 8 : 0)
                              | (left > 2 ? bytes[i + 2] : 0);
        output += alphabet[bits >> 18];
        output += alphabet[(bits >> 12) & 63];
        output += left > 1 ? alphabet[(bits >> 6) & 63] : '=';
        output += left > 2 ? alphabet[bits & 63] : '=';
    }
    return output;
}

inline bool valid_key(std::string_view key)
{
    if (key.size() != 24 || key.substr(22) != "==")
    {
        return false;
    }
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (std::size_t i = 0; i < 22; ++i)
    {
        if (alphabet.find(key[i]) == std::string_view::npos)
        {
            return false;
        }
    }
    return (alphabet.find(key[21]) & 15) == 0; // Canonical encoding of exactly 16 bytes.
}

inline std::string accept_key(std::string_view key)
{
    // SHA-1 is required by RFC 6455 for this public upgrade challenge. It is not
    // used for certificate verification or as a general security primitive.
    std::string bytes(key);
    bytes += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const std::uint64_t bits = bytes.size() * 8;
    bytes += static_cast<char>(0x80);
    while (bytes.size() % 64 != 56)
    {
        bytes += '\0';
    }
    for (int shift = 56; shift >= 0; shift -= 8)
    {
        bytes += static_cast<char>(bits >> shift);
    }
    std::array<std::uint32_t, 5> hash{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    for (std::size_t block = 0; block < bytes.size(); block += 64)
    {
        std::array<std::uint32_t, 80> words{};
        for (std::size_t i = 0; i < 16; ++i)
        {
            for (std::size_t n = 0; n < 4; ++n)
            {
                words[i] = (words[i] << 8) | static_cast<unsigned char>(bytes[block + i * 4 + n]);
            }
        }
        for (std::size_t i = 16; i < words.size(); ++i)
        {
            words[i] = std::rotl(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
        }
        auto [a, b, c, d, e] = hash;
        for (unsigned i = 0; i < 80; ++i)
        {
            const auto f = i < 20   ? (b & c) | (~b & d)
                           : i < 40 ? b ^ c ^ d
                           : i < 60 ? (b & c) | (b & d) | (c & d)
                                    : b ^ c ^ d;
            const std::uint32_t k = i < 20 ? 0x5a827999 : i < 40 ? 0x6ed9eba1 : i < 60 ? 0x8f1bbcdc : 0xca62c1d6;
            const auto next = std::rotl(a, 5) + f + e + k + words[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = next;
        }
        hash[0] += a;
        hash[1] += b;
        hash[2] += c;
        hash[3] += d;
        hash[4] += e;
    }
    std::array<unsigned char, 20> digest{};
    for (std::size_t i = 0; i < digest.size(); ++i)
    {
        digest[i] = static_cast<unsigned char>(hash[i / 4] >> (24 - (i % 4) * 8));
    }
    return base64(digest);
}
} // namespace pace::websocket
