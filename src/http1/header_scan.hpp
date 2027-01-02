#pragma once

#include <pace/http/header_map.hpp>
#include "http/field_scan.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string_view>

#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__AVX2__) && defined(__x86_64__)
#include <immintrin.h>
#elif defined(__SSE2__) && defined(__x86_64__)
#include <emmintrin.h>
#endif

namespace pace::http1::header_scan
{
void parse_fields(http::header_map& fields, std::string_view text, std::size_t maximum);

using http::field_scan::valid_target;
using http::field_scan::valid_value;
using http::field_scan::valid_value_scalar;

// Find a complete CRLF or the empty line ending the field section.
// Keep the trailing one or three bytes in the next window so a delimiter
// split between vectors is still returned at its first byte.
template <bool empty_line>
inline std::size_t find_separator(std::string_view input, std::size_t start = 0) noexcept
{
    if (start > input.size())
    {
        return std::string_view::npos;
    }
    input.remove_prefix(start);
#if defined(__AVX2__) && defined(__x86_64__)
    // Consume whole AVX2 windows first. The narrower scan below handles
    // short lines and the final overlap without reading past the view.
    constexpr std::size_t stride = 32 - (empty_line ? 3 : 1);
    while (input.size() >= 32)
    {
        const auto bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(input.data()));
        const auto cr = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('\r'))));
        const auto lf = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(bytes, _mm256_set1_epi8('\n'))));
        auto matches = cr & (lf >> 1U);
        if constexpr (empty_line)
        {
            matches &= matches >> 2U;
        }
        if (matches)
        {
            return start + static_cast<std::size_t>(std::countr_zero(matches));
        }
        input.remove_prefix(stride);
        start += stride;
    }
#endif
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(__AARCH64EB__)
    constexpr std::size_t width = 17;
#elif defined(__SSE2__) && defined(__x86_64__)
    constexpr std::size_t width = 16;
#else
    constexpr std::size_t width = 0;
#endif
    if constexpr (width != 0)
    {
        constexpr std::size_t step = width - (empty_line ? 3 : 1);
        while (input.size() >= width)
        {
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(__AARCH64EB__)
            const auto first = vld1q_u8(reinterpret_cast<const std::uint8_t*>(input.data()));
            const auto second = vld1q_u8(reinterpret_cast<const std::uint8_t*>(input.data() + 1));
            auto matches = vandq_u8(vceqq_u8(first, vdupq_n_u8('\r')), vceqq_u8(second, vdupq_n_u8('\n')));
            if constexpr (empty_line)
            {
                matches = vandq_u8(matches, vextq_u8(matches, vdupq_n_u8(0), 2));
            }
            if (vmaxvq_u8(matches))
            {
                // Compress the 16 matching bytes into one nibble each.
                const auto packed = vshrn_n_u16(vreinterpretq_u16_u8(matches), 4);
                const auto mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
                return start + static_cast<std::size_t>(std::countr_zero(mask) / 4);
            }
#elif defined(__SSE2__) && defined(__x86_64__)
            const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(input.data()));
            const auto cr = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, _mm_set1_epi8('\r'))));
            const auto lf = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(bytes, _mm_set1_epi8('\n'))));
            auto matches = cr & (lf >> 1U);
            if constexpr (empty_line)
            {
                matches &= matches >> 2U;
            }
            if (matches)
            {
                return start + static_cast<std::size_t>(std::countr_zero(matches));
            }
#endif
            // Align the last load to the end of the view, even when it
            // overlaps more than usual. No input padding is required.
            const auto tail = input.size() - width;
            if (tail == 0)
            {
                return std::string_view::npos;
            }
            const auto taken = std::min(tail, step);
            input.remove_prefix(taken);
            start += taken;
        }
    }
    const auto tail = input.find(empty_line ? "\r\n\r\n" : "\r\n");
    return tail == std::string_view::npos ? tail : start + tail;
}

inline std::size_t find_crlf(std::string_view input) noexcept
{
    return find_separator<false>(input);
}

inline std::size_t find_fields_end(std::string_view input, std::size_t start = 0) noexcept
{
    return find_separator<true>(input, start);
}
} // namespace pace::http1::header_scan
