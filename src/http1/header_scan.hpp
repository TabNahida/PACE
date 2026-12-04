#pragma once

#include <pace/http/header_map.hpp>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string_view>

#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE4_2__) && defined(__x86_64__)
#include <nmmintrin.h>
#endif

namespace pace::http1::header_scan
{
void parse_fields(http::header_map& fields, std::string_view text, std::size_t maximum);

inline bool valid_value_scalar(std::string_view value) noexcept
{
    return std::all_of(
        value.begin(),
        value.end(),
        [](unsigned char c) { return c == '\t' || (c >= 0x20 && c != 0x7f); }
    );
}

inline bool valid_value(std::string_view value) noexcept
{
#if defined(__ARM_NEON) && defined(__aarch64__)
    while (value.size() >= 16)
    {
        const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(value.data()));
        const auto control = vcltq_u8(bytes, vdupq_n_u8(0x20));
        const auto tab = vceqq_u8(bytes, vdupq_n_u8('\t'));
        const auto del = vceqq_u8(bytes, vdupq_n_u8(0x7f));
        if (vmaxvq_u8(vorrq_u8(vbicq_u8(control, tab), del)))
        {
            return false;
        }
        value.remove_prefix(16);
    }
#elif defined(__SSE4_2__) && defined(__x86_64__)
    const auto ranges = _mm_setr_epi8(0, 8, 10, 31, 127, 127, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    while (value.size() >= 16)
    {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(value.data()));
        if (_mm_cmpestri(ranges, 6, bytes, 16, _SIDD_UBYTE_OPS | _SIDD_CMP_RANGES) != 16)
        {
            return false;
        }
        value.remove_prefix(16);
    }
#endif
    return valid_value_scalar(value);
}

inline std::size_t find_crlf(std::string_view input) noexcept
{
    std::size_t start = 0;
#if defined(__ARM_NEON) && defined(__aarch64__)
    while (input.size() > 16)
    {
        const auto first = vld1q_u8(reinterpret_cast<const std::uint8_t*>(input.data()));
        const auto second = vld1q_u8(reinterpret_cast<const std::uint8_t*>(input.data() + 1));
        const auto matches = vandq_u8(vceqq_u8(first, vdupq_n_u8('\r')), vceqq_u8(second, vdupq_n_u8('\n')));
        if (vmaxvq_u8(matches))
        {
            // Compress the 16 matching bytes into one nibble each.
            const auto packed = vshrn_n_u16(vreinterpretq_u16_u8(matches), 4);
            const auto mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
            return start + static_cast<std::size_t>(std::countr_zero(mask) / 4);
        }
        input.remove_prefix(16);
        start += 16;
    }
#elif defined(__SSE4_2__) && defined(__x86_64__)
    const auto newline = _mm_setr_epi8('\r', '\n', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    // The scalar search is cheaper for short inputs on x86-64.
    while (input.size() >= 32)
    {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(input.data()));
        const auto index = _mm_cmpestri(newline, 2, bytes, 16, _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ORDERED);
        if (index < 15)
        {
            return start + static_cast<std::size_t>(index);
        }
        input.remove_prefix(15);
        start += 15;
    }
#endif
    const auto tail = input.find("\r\n");
    return tail == std::string_view::npos ? tail : start + tail;
}
} // namespace pace::http1::header_scan
