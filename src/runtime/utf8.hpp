#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

namespace pace::detail
{
namespace utf8
{
inline bool valid_scalar(std::string_view text) noexcept
{
    std::size_t index = 0;
    while (index < text.size())
    {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t length = 0;
        std::uint32_t value = 0;
        if (lead < 0x80)
        {
            ++index;
            continue;
        }
        if ((lead & 0xe0) == 0xc0)
        {
            length = 2;
            value = lead & 0x1fU;
        }
        else if ((lead & 0xf0) == 0xe0)
        {
            length = 3;
            value = lead & 0x0fU;
        }
        else if ((lead & 0xf8) == 0xf0)
        {
            length = 4;
            value = lead & 0x07U;
        }
        else
        {
            return false;
        }
        if (text.size() - index < length)
        {
            return false;
        }
        for (std::size_t i = 1; i < length; ++i)
        {
            const auto next = static_cast<unsigned char>(text[index + i]);
            if ((next & 0xc0) != 0x80)
            {
                return false;
            }
            value = (value << 6) | (next & 0x3fU);
        }
        constexpr std::uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
        if (value < minimum[length] || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        {
            return false;
        }
        index += length;
    }
    return true;
}

#if (defined(__SSE2__) || defined(__aarch64__)) && defined(__has_builtin)
#if __has_builtin(__builtin_shufflevector)
// Check 16 positions at once. The preceding three bytes determine whether
// each position needs a continuation. Four lead bytes also constrain its range.
using block = std::uint8_t __attribute__((vector_size(16)));

template <int offset, int... indices>
inline block preceding(block previous, block current, std::integer_sequence<int, indices...>) noexcept
{
    return __builtin_shufflevector(previous, current, (16 - offset + indices)...);
}

inline bool ascii_block(block bytes) noexcept
{
    const auto words = std::bit_cast<std::array<std::uint64_t, 2>>(bytes);
    return ((words[0] | words[1]) & 0x8080808080808080ULL) == 0;
}

inline bool valid_multibyte(std::string_view text) noexcept
{
    const auto valid = [](block prev, block b)
    {
        constexpr std::make_integer_sequence<int, 16> lanes{};
        const auto p1 = preceding<1>(prev, b, lanes);
        const auto p2 = preceding<2>(prev, b, lanes);
        const auto p3 = preceding<3>(prev, b, lanes);
        const auto continuation = (b & 0xc0) == 0x80;
        const auto required = ((p1 & 0xc0) == 0xc0) | ((p2 & 0xe0) == 0xe0) | ((p3 & 0xf0) == 0xf0);
        // Bias unsigned comparisons so SSE2 can compare signed bytes directly.
        using signed_block = std::int8_t __attribute__((vector_size(16)));
        const auto biased = std::bit_cast<signed_block>(b ^ 0x80);
        const auto below_a0 = biased < 0x20;
        const auto below_90 = biased < 0x10;
        const auto bad_lead = ((b & 0xfe) == 0xc0) | (biased > 0x74); // 0xf5 and above
        const auto overlong = ((p1 == 0xe0) & below_a0) | ((p1 == 0xf0) & below_90);
        const auto surrogate = (p1 == 0xed) & ~below_a0;
        const auto too_large = (p1 == 0xf4) & ~below_90;
        const auto invalid = (continuation ^ required) | bad_lead | overlong | surrogate | too_large;
        const auto words = std::bit_cast<std::array<std::uint64_t, 2>>(invalid);
        return (words[0] | words[1]) == 0;
    };
    block prev{};
    while (text.size() >= sizeof(block))
    {
        block current;
        std::memcpy(&current, text.data(), sizeof(current));
        // An ASCII byte immediately after a lead still has to be checked.
        if (!ascii_block(prev | current) && !valid(prev, current))
        {
            return false;
        }
        prev = current;
        text.remove_prefix(sizeof(current));
    }
    // A zero after an incomplete sequence is an invalid continuation,
    // even when the input ends at the exact block boundary.
    block tail{};
    if (!text.empty())
    {
        std::memcpy(&tail, text.data(), text.size());
    }
    return valid(prev, tail);
}

#define PACE_VECTOR_UTF8
#endif
#endif

template <class Word>
inline bool ascii_edges(std::string_view text) noexcept
{
    // The two loads may overlap, but neither reads outside the message.
    Word front;
    Word back;
    const auto* first = text.data();
    std::memcpy(&front, first, sizeof(front));
    std::memcpy(&back, first + text.size() - sizeof(back), sizeof(back));
    return ((front | back) & static_cast<Word>(0x8080808080808080ULL)) == 0;
}

} // namespace utf8

inline bool valid_utf8(std::string_view value) noexcept
{
    if (value.size() >= 4 && value.size() < 8 && utf8::ascii_edges<std::uint32_t>(value))
    {
        return true;
    }
#ifdef PACE_VECTOR_UTF8
    // Combine complete ASCII blocks before testing for a high bit. Only
    // skip a group when it cannot contain even part of a multi-byte sequence.
    while (value.size() >= 64)
    {
        std::array<utf8::block, 4> blocks{};
        std::memcpy(blocks.data(), value.data(), 64);
        if (!utf8::ascii_block(blocks[0] | blocks[1] | blocks[2] | blocks[3]))
        {
            return utf8::valid_multibyte(value);
        }
        value.remove_prefix(64);
    }
#endif
    while (value.size() >= 16)
    {
        if (!utf8::ascii_edges<std::uint64_t>(value.substr(0, 16)))
        {
            break;
        }
        value.remove_prefix(16);
    }
#ifdef PACE_VECTOR_UTF8
    if (value.size() >= 32)
    {
        return utf8::valid_multibyte(value);
    }
#undef PACE_VECTOR_UTF8
#endif
    if (value.size() >= 8 && value.size() < 16 && utf8::ascii_edges<std::uint64_t>(value))
    {
        return true;
    }
    return utf8::valid_scalar(value);
}
} // namespace pace::detail
