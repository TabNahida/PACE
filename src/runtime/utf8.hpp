#pragma once
#include <cstdint>
#include <string_view>

namespace pace::detail
{
inline bool valid_utf8(std::string_view text) noexcept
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
} // namespace pace::detail
