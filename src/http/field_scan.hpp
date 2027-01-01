#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__SSE2__) && defined(__x86_64__)
#include <emmintrin.h>
#endif

namespace pace::http::field_scan
{
template <bool target>
inline bool allowed_byte(unsigned char c) noexcept
{
    return target ? c > 0x20 && c != 0x7f : c == '\t' || (c >= 0x20 && c != 0x7f);
}

inline bool valid_value_scalar(std::string_view value) noexcept
{
    return std::all_of(value.begin(), value.end(), allowed_byte<false>);
}

// Only field values may contain HTAB and SP. Both exclude DEL.
// HTTP/1 can ask where validation stopped to check a separator in
// the same pass. Length-delimited callers only need success/failure.
template <bool target, bool locate = false>
inline auto valid_bytes(std::string_view value) noexcept
{
    const auto size = value.size();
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
        const auto stop = vorrq_u8(control, del);
        if (vmaxvq_u8(stop))
        {
            if constexpr (locate)
            {
#if defined(__AARCH64EB__)
                // Nibble packing below assumes little-endian lane order.
                break;
#else
                const auto packed = vshrn_n_u16(vreinterpretq_u16_u8(stop), 4);
                const auto mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
                return size - value.size() + static_cast<std::size_t>(std::countr_zero(mask) / 4);
#endif
            }
            else
            {
                return false;
            }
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
        const auto mask =
            static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(control, _mm_cmpeq_epi8(bytes, _mm_set1_epi8(0x7f)))));
        if (mask)
        {
            if constexpr (locate)
            {
                return size - value.size() + static_cast<std::size_t>(std::countr_zero(mask));
            }
            else
            {
                return false;
            }
        }
        value.remove_prefix(16);
    }
#endif
    if constexpr (locate)
    {
        const auto end = std::find_if_not(value.begin(), value.end(), allowed_byte<target>);
        return size - static_cast<std::size_t>(value.end() - end);
    }
    else
    {
        return std::all_of(value.begin(), value.end(), allowed_byte<target>);
    }
}

template <bool target>
inline std::size_t valid_prefix(std::string_view input) noexcept
{
    return valid_bytes<target, true>(input);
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
