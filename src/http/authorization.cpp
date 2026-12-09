#include <pace/http/authorization.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/base64.hpp>

#include <algorithm>
#include <cstddef>
#include <stdexcept>

namespace pace::http
{
namespace
{
constexpr bool control(char c) noexcept
{
    const auto byte = static_cast<unsigned char>(c);
    return byte < 0x20 || byte == 0x7f;
}

constexpr bool blank(char c) noexcept
{
    return c == ' ' || c == '\t';
}

// Nonzero unless `left` equals `right`; reads every byte of `right` whatever the contents.
std::size_t difference(std::string_view left, std::string_view right) noexcept
{
    std::size_t result = left.size() ^ right.size();
    for (std::size_t i = 0; i < right.size(); ++i)
    {
        const auto mine = i < left.size() ? static_cast<unsigned char>(left[i]) : 0U;
        result |= mine ^ static_cast<unsigned char>(right[i]);
    }
    return result;
}
} // namespace

bool basic_credentials::matches(std::string_view expected_username, std::string_view expected_password) const noexcept
{
    const auto user = difference(username, expected_username);
    const auto secret = difference(password, expected_password);
    return (user | secret) == 0;
}

std::optional<basic_credentials> parse_basic_authorization(std::string_view value)
{
    while (!value.empty() && blank(value.front()))
    {
        value.remove_prefix(1);
    }
    while (!value.empty() && blank(value.back()))
    {
        value.remove_suffix(1);
    }
    constexpr std::string_view scheme = "basic";
    if (value.size() <= scheme.size() || !ascii::iequals(value.substr(0, scheme.size()), scheme)
        || value[scheme.size()] != ' ')
    {
        return std::nullopt;
    }
    value.remove_prefix(scheme.size());
    while (!value.empty() && value.front() == ' ')
    {
        value.remove_prefix(1);
    }
    const auto decoded = base64::decode(value);
    if (!decoded)
    {
        return std::nullopt;
    }
    const std::string_view text(reinterpret_cast<const char*>(decoded->data()), decoded->size());
    const auto colon = text.find(':');
    if (colon == std::string_view::npos || std::ranges::any_of(text, control))
    {
        return std::nullopt;
    }
    return basic_credentials{std::string(text.substr(0, colon)), std::string(text.substr(colon + 1))};
}

std::string basic_authorization(std::string_view username, std::string_view password)
{
    if (username.find(':') != std::string_view::npos || std::ranges::any_of(username, control)
        || std::ranges::any_of(password, control))
    {
        throw std::invalid_argument("Basic credentials need a user name without ':' and no control characters");
    }
    std::string pair;
    pair.reserve(username.size() + 1 + password.size());
    pair.append(username).append(":").append(password);
    return "Basic " + base64::encode(pair);
}
} // namespace pace::http
