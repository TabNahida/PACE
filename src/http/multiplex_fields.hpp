#pragma once

#include <pace/runtime/ascii.hpp>
#include "http/field_scan.hpp"
#include "net/socket_address.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#if defined(__SSSE3__) && defined(__x86_64__)
#include <tmmintrin.h>
#endif

namespace pace::http::multiplex_fields
{
inline bool alpha(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

inline bool hexadecimal(unsigned char c)
{
    return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

constexpr auto add_characters(std::array<bool, 256> table, std::string_view punctuation)
{
    for (const char c : punctuation)
    {
        table[static_cast<unsigned char>(c)] = true;
    }
    return table;
}

// A table of the letters, the digits and `punctuation`: one load per character on every request's fields.
constexpr std::array<bool, 256> character_table(std::string_view punctuation)
{
    std::array<bool, 256> table{};
    for (unsigned c = 0; c < table.size(); ++c)
    {
        table[c] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    }
    return add_characters(table, punctuation);
}

// tchar (RFC 9110 section 5.6.2).
inline constexpr auto token_characters = character_table("!#$%&'*+-.^_`|~");
// HTTP/2 and HTTP/3 only allow lowercase field names on the wire.
inline constexpr auto field_characters = []
{
    auto result = token_characters;
    for (auto c = 'A'; c <= 'Z'; ++c)
    {
        result[static_cast<unsigned char>(c)] = false;
    }
    return result;
}();

// unreserved and sub-delims (RFC 3986 section 2), plus the delimiters valid in each component.
inline constexpr auto uri_characters = character_table("-._~!$&'()*+,;=");
inline constexpr auto ipv_future_characters = add_characters(uri_characters, ":");
inline constexpr auto path_characters = add_characters(uri_characters, ":@/?");

inline bool valid_token(std::string_view value)
{
    return !value.empty()
           && std::all_of(value.begin(), value.end(), [](unsigned char c) { return token_characters[c]; });
}

inline std::size_t uri_prefix_length(
    std::string_view value,
    const std::array<bool, 256>& allowed = uri_characters,
    bool percent = true
)
{
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        const auto c = static_cast<unsigned char>(value[i]);
        if (allowed[c])
        {
            continue;
        }
        if (!percent || c != '%' || value.size() - i < 3 || !hexadecimal(value[i + 1]) || !hexadecimal(value[i + 2]))
        {
            return i;
        }
        i += 2;
    }
    return value.size();
}

inline bool valid_uri_chars(
    std::string_view value,
    const std::array<bool, 256>& allowed = uri_characters,
    bool percent = true
)
{
    return uri_prefix_length(value, allowed, percent) == value.size();
}

template <bool host_field>
inline bool check_authority(std::string_view value)
{
    if (value.empty())
    {
        return false;
    }
    if (value.front() == '[')
    {
        if constexpr (host_field)
        {
            if (value.find(',') != std::string_view::npos)
            {
                return false;
            }
        }
        const auto close = value.find(']');
        if (close == std::string_view::npos)
        {
            return false;
        }
        const auto address = value.substr(1, close - 1);
        if (address.starts_with('v') || address.starts_with('V'))
        {
            const auto dot = address.find('.');
            if (dot == std::string_view::npos || dot <= 1 || dot + 1 == address.size()
                || !std::all_of(address.begin() + 1, address.begin() + static_cast<std::ptrdiff_t>(dot), hexadecimal)
                || !valid_uri_chars(address.substr(dot + 1), ipv_future_characters, false))
            {
                return false;
            }
        }
        else
        {
            try
            {
                (void)net::parse_socket_address(std::string(address), 0, address_family::ipv6);
            }
            catch (const std::invalid_argument&)
            {
                return false;
            }
        }
        value.remove_prefix(close + 1);
        return value.empty() || (value.front() == ':' && std::all_of(value.begin() + 1, value.end(), digit));
    }
    // The first byte outside the reg-name must be a port delimiter.
    // The URI scanner already checks escapes, so don't search the name
    // a second time for ':' or for a combined Host field's comma.
    static constexpr auto allowed = []
    {
        auto bytes = uri_characters;
        if constexpr (host_field)
        {
            bytes[','] = false;
        }
        return bytes;
    }();
    const auto colon = uri_prefix_length(value, allowed);
    if (colon == value.size())
    {
        return true;
    }
    if (colon == 0 || value[colon] != ':')
    {
        return false;
    }
    const auto port = value.substr(colon + 1);
    return std::all_of(port.begin(), port.end(), digit);
}

inline bool valid_authority(std::string_view value)
{
    return check_authority<false>(value);
}

// An HTTP/1 Host field value: uri-host [":" port] (RFC 9112 section 3.2, RFC 9110 section 7.2). An empty value is
// rejected although the grammar allows it for targets without an authority (which an HTTP server never serves), and
// so is a comma: it is a valid sub-delim, but in practice it means two Host lines were combined.
inline bool valid_host_field(std::string_view value)
{
    return check_authority<true>(value);
}

inline bool valid_regular_field(std::string_view name, std::string_view value)
{
    if (name.empty() || name == "connection" || name == "proxy-connection" || name == "keep-alive" || name == "upgrade"
        || name == "transfer-encoding" || (name == "te" && !ascii::iequals(value, "trailers")))
    {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](unsigned char c) { return field_characters[c]; });
}

inline bool valid_field_value(std::string_view value)
{
    return (value.empty()
            || (value.front() != ' ' && value.front() != '\t' && value.back() != ' ' && value.back() != '\t'))
           && field_scan::valid_value(value);
}

// Reg-name, port and percent-triplet syntax already exclude raw whitespace
// and controls. Check IP literals as field values too: the platform address
// parser may use C strings and stop at an embedded NUL.
inline bool valid_authority_field(std::string_view value)
{
    return (!value.starts_with('[') || valid_field_value(value)) && valid_authority(value);
}

inline bool valid_scheme(std::string_view scheme)
{
    return !scheme.empty() && alpha(scheme.front())
           && std::all_of(
               scheme.begin() + 1,
               scheme.end(),
               [](unsigned char c) { return alpha(c) || digit(c) || c == '+' || c == '-' || c == '.'; }
           );
}

// For each low nibble the set of permitted high nibbles fits in a
// byte. Non-ASCII bytes have no bit and '%' needs scalar escape checks.
#if (defined(__ARM_NEON) && defined(__aarch64__)) || (defined(__SSSE3__) && defined(__x86_64__))
inline bool plain_path_block(std::span<const char, 16> block) noexcept
{
    static constexpr auto masks = []
    {
        std::array<std::uint8_t, 16> result{};
        for (unsigned c = 0; c < 128; ++c)
        {
            if (path_characters[c])
            {
                result[c & 15U] |= static_cast<std::uint8_t>(1U << (c >> 4));
            }
        }
        return result;
    }();
    static constexpr std::array<std::uint8_t, 16> bits{1, 2, 4, 8, 16, 32, 64, 128};
#if defined(__ARM_NEON) && defined(__aarch64__)
    const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(block.data()));
    const auto possible = vqtbl1q_u8(vld1q_u8(masks.data()), vandq_u8(bytes, vdupq_n_u8(15)));
    const auto selected = vqtbl1q_u8(vld1q_u8(bits.data()), vshrq_n_u8(bytes, 4));
    return vminvq_u8(vandq_u8(possible, selected)) != 0;
#else
    const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(block.data()));
    const auto possible = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(masks.data())), bytes);
    const auto high = _mm_and_si128(_mm_srli_epi16(bytes, 4), _mm_set1_epi8(15));
    const auto selected = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(bits.data())), high);
    return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(possible, selected), _mm_setzero_si128())) == 0;
#endif
}
#endif

inline bool valid_path_chars(std::string_view path)
{
#if (defined(__ARM_NEON) && defined(__aarch64__)) || (defined(__SSSE3__) && defined(__x86_64__))
    if (path.size() >= 16)
    {
        // Overlap the last block with already accepted bytes. An escape
        // cannot straddle that overlap because a plain block excludes '%'.
        while (plain_path_block(std::span{path}.first<16>()))
        {
            if (path.size() == 16)
            {
                return true;
            }
            path.remove_prefix(std::min<std::size_t>(16, path.size() - 16));
        }
    }
#endif
    return valid_uri_chars(path, path_characters);
}

inline bool valid_path(std::string_view path, std::string_view method)
{
    return !path.empty() && (path.front() == '/' ? valid_path_chars(path) : (method == "OPTIONS" && path == "*"));
}
} // namespace pace::http::multiplex_fields
