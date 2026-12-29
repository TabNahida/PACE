#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>

#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__) && defined(__x86_64__)
#include <emmintrin.h>
#endif

namespace pace::http::field_scan
{
inline bool valid_value_scalar(std::string_view value) noexcept
{
    return std::all_of(
        value.begin(),
        value.end(),
        [](unsigned char c) { return c == '\t' || (c >= 0x20 && c != 0x7f); }
    );
}

// Only field values may contain HTAB and SP. Both exclude DEL.
template <bool target>
inline bool valid_bytes(std::string_view value) noexcept
{
#if defined(__ARM_NEON) && defined(__aarch64__)
    while (value.size() >= 16)
    {
        const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(value.data()));
        auto control = vcltq_u8(bytes, vdupq_n_u8(target ? 0x21 : 0x20));
        if constexpr (!target)
        {
            control = vbicq_u8(control, vceqq_u8(bytes, vdupq_n_u8('\t')));
        }
        const auto del = vceqq_u8(bytes, vdupq_n_u8(0x7f));
        if (vmaxvq_u8(vorrq_u8(control, del)))
        {
            return false;
        }
        value.remove_prefix(16);
    }
#elif defined(__SSE2__) && defined(__x86_64__)
    while (value.size() >= 16)
    {
        const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(value.data()));
        auto control = _mm_cmpeq_epi8(bytes, _mm_min_epu8(bytes, _mm_set1_epi8(target ? 0x20 : 0x1f)));
        if constexpr (!target)
        {
            control = _mm_andnot_si128(_mm_cmpeq_epi8(bytes, _mm_set1_epi8('\t')), control);
        }
        if (_mm_movemask_epi8(_mm_or_si128(control, _mm_cmpeq_epi8(bytes, _mm_set1_epi8(0x7f)))) != 0)
        {
            return false;
        }
        value.remove_prefix(16);
    }
#endif
    if constexpr (target)
    {
        return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c > 0x20 && c != 0x7f; });
    }
    return valid_value_scalar(value);
}

inline bool valid_value(std::string_view value) noexcept
{
    return valid_bytes<false>(value);
}

inline bool valid_target(std::string_view target) noexcept
{
    return !target.empty() && valid_bytes<true>(target);
}
} // namespace pace::http::field_scan
