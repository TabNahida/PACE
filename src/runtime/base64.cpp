#include <pace/runtime/base64.hpp>

#include <array>
#include <cstdint>

namespace pace::base64
{
namespace
{
constexpr std::string_view standard_letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::string_view url_letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

constexpr std::string_view letters_of(alphabet letters) noexcept
{
    return letters == alphabet::url ? url_letters : standard_letters;
}

// The value of each character in `letters`, or 64 for one outside it.
constexpr std::array<std::uint8_t, 256> values_of(std::string_view letters) noexcept
{
    std::array<std::uint8_t, 256> values{};
    values.fill(64);
    for (std::size_t i = 0; i < letters.size(); ++i)
    {
        values[static_cast<unsigned char>(letters[i])] = static_cast<std::uint8_t>(i);
    }
    return values;
}

constexpr auto standard_values = values_of(standard_letters);
constexpr auto url_values = values_of(url_letters);
} // namespace

std::string encode(std::span<const std::byte> bytes, alphabet letters, bool pad)
{
    const auto table = letters_of(letters);
    std::string output;
    output.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 3 <= bytes.size(); i += 3)
    {
        const auto bits = std::to_integer<unsigned>(bytes[i]) << 16U | std::to_integer<unsigned>(bytes[i + 1]) << 8U
                          | std::to_integer<unsigned>(bytes[i + 2]);
        output += table[bits >> 18U];
        output += table[(bits >> 12U) & 63U];
        output += table[(bits >> 6U) & 63U];
        output += table[bits & 63U];
    }
    const auto left = bytes.size() - i;
    if (left)
    {
        const auto bits = std::to_integer<unsigned>(bytes[i]) << 16U
                          | (left > 1 ? std::to_integer<unsigned>(bytes[i + 1]) << 8U : 0U);
        output += table[bits >> 18U];
        output += table[(bits >> 12U) & 63U];
        if (left > 1)
        {
            output += table[(bits >> 6U) & 63U];
        }
        if (pad)
        {
            output.append(3 - left, '=');
        }
    }
    return output;
}

std::string encode(std::string_view text, alphabet letters, bool pad)
{
    return encode(std::as_bytes(std::span(text.data(), text.size())), letters, pad);
}

std::optional<std::vector<std::byte>> decode(std::string_view text, alphabet letters)
{
    if (text.size() % 4 == 0 && text.ends_with('='))
    {
        text.remove_suffix(text.ends_with("==") ? 2 : 1);
    }
    // One leftover character holds only six bits, less than a byte.
    if (text.size() % 4 == 1)
    {
        return std::nullopt;
    }
    const auto& values = letters == alphabet::url ? url_values : standard_values;
    std::vector<std::byte> output;
    output.reserve(text.size() / 4 * 3 + 2);
    unsigned bits = 0;
    unsigned count = 0;
    for (const char c : text)
    {
        const auto value = values[static_cast<unsigned char>(c)];
        if (value == 64)
        {
            return std::nullopt;
        }
        bits = (bits << 6U | value) & 0xffffffU;
        count += 6;
        if (count >= 8)
        {
            count -= 8;
            output.push_back(static_cast<std::byte>((bits >> count) & 0xffU));
        }
    }
    // The bits after the last byte must be zero, so that each byte string has one encoding.
    if (bits & ((1U << count) - 1))
    {
        return std::nullopt;
    }
    return output;
}
} // namespace pace::base64
