#pragma once

#include <pace/http/header_map.hpp>
#include "http/field_scan.hpp"

#include <bit>
#include <cstdint>
#include <string_view>

#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace pace::http1::header_scan
{
void parse_fields(http::header_map& fields, std::string_view text, std::size_t maximum);

using http::field_scan::valid_target;
using http::field_scan::valid_value;
using http::field_scan::valid_value_scalar;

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
#endif
    const auto tail = input.find("\r\n");
    return tail == std::string_view::npos ? tail : start + tail;
}
} // namespace pace::http1::header_scan
