#include "http/url.hpp"

#include <pace/http/url.hpp>
#include "http/multiplex_fields.hpp"

#include <algorithm>
#include <stdexcept>

namespace pace::http
{
namespace
{
namespace syntax = multiplex_fields;

// Short fields can be checked once before splitting. For long values use bulk character searches.
constexpr std::size_t short_field = 32;

constexpr auto unreserved = syntax::character_table("-._~");

unsigned hex_digit(unsigned char c)
{
    if (syntax::digit(c))
    {
        return c - '0';
    }
    return static_cast<unsigned>((c | 0x20) - 'a' + 10);
}

std::optional<std::string> decode(std::string_view text, bool form)
{
    if (form && text.size() > short_field && text.find('%') == std::string_view::npos)
    {
        // Only literal '+' becomes a space. An escaped %2B must still decode to '+'.
        const auto plus = text.find('+');
        if (plus == std::string_view::npos)
        {
            return std::string(text);
        }
        std::string result(text);
        std::replace(result.data() + plus, result.data() + result.size(), '+', ' ');
        return result;
    }
    const auto first = form ? text.find_first_of("%+") : text.find('%');
    if (first == std::string_view::npos)
    {
        return std::string(text);
    }
    std::string result;
    result.reserve(text.size());
    result.append(text.substr(0, first));
    for (std::size_t i = first; i < text.size(); ++i)
    {
        const auto c = text[i];
        if (c == '%')
        {
            if (text.size() - i < 3 || !syntax::hexadecimal(text[i + 1]) || !syntax::hexadecimal(text[i + 2]))
            {
                return std::nullopt;
            }
            result.push_back(static_cast<char>((hex_digit(text[i + 1]) << 4) | hex_digit(text[i + 2])));
            i += 2;
        }
        else
        {
            result.push_back(form && c == '+' ? ' ' : c);
        }
    }
    return result;
}

std::string_view trim_spaces(std::string_view text) noexcept
{
    const auto start = text.find_first_not_of(" \t");
    if (start == std::string_view::npos)
    {
        return {};
    }
    return text.substr(start, text.find_last_not_of(" \t") - start + 1);
}

// cookie-octet from RFC 6265 section 4.1.1. Empty values are allowed.
bool cookie_octets(std::string_view text) noexcept
{
    return std::all_of(
        text.begin(),
        text.end(),
        [](unsigned char c) { return c >= 0x21 && c <= 0x7e && c != '"' && c != ',' && c != ';' && c != '\\'; }
    );
}

bool valid_cookie_domain(std::string_view domain) noexcept
{
    if (domain.starts_with('.'))
    {
        domain.remove_prefix(1);
    }
    return !domain.ends_with('.') && http_url::valid_hostname(domain);
}
} // namespace

std::optional<std::string> percent_decode(std::string_view text)
{
    return decode(text, false);
}

std::string percent_encode(std::string_view text)
{
    constexpr std::string_view digits = "0123456789ABCDEF";
    std::string result;
    result.reserve(text.size());
    for (const unsigned char c : text)
    {
        if (unreserved[c])
        {
            result.push_back(static_cast<char>(c));
        }
        else
        {
            result.push_back('%');
            result.push_back(digits[c >> 4]);
            result.push_back(digits[c & 0x0f]);
        }
    }
    return result;
}

std::optional<std::string_view> query_params::get(std::string_view name) const noexcept
{
    for (const auto& [key, value] : fields_)
    {
        if (key == name)
        {
            return value;
        }
    }
    return std::nullopt;
}

std::optional<query_params> parse_query(std::string_view text, std::size_t max_fields)
{
    query_params result;
    while (!text.empty())
    {
        if (text.front() == '&')
        {
            text.remove_prefix(1);
            continue;
        }
        const auto separator = text.find('&');
        const auto field = text.substr(0, separator);
        text = separator == std::string_view::npos ? std::string_view{} : text.substr(separator + 1);
        if (result.size() == max_fields)
        {
            return std::nullopt;
        }
        if (result.empty() && !text.empty() && text.front() != '&')
        {
            // Estimate space for this field, the next and a bounded prefix of the rest.
            // A long form or a run of empty fields must not force a large reservation.
            const auto prefix = text.substr(0, 256);
            const auto more = static_cast<std::size_t>(std::count(prefix.begin(), prefix.end(), '&'));
            result.fields_.reserve(std::min({max_fields, more + 2, std::size_t{16}}));
        }
        const auto split = field.find('=');
        const auto key = field.substr(0, split);
        const auto raw = split == std::string_view::npos ? std::string_view{} : field.substr(split + 1);
        if (field.size() <= short_field
            && std::none_of(field.begin(), field.end(), [](char c) { return c == '%' || c == '+'; }))
        {
            result.fields_.emplace_back(key, raw);
            continue;
        }
        auto name = decode(key, true);
        auto value = decode(raw, true);
        if (!name || !value)
        {
            return std::nullopt;
        }
        result.fields_.emplace_back(std::move(*name), std::move(*value));
    }
    return result;
}

std::optional<std::string_view> cookie(const header_map& headers, std::string_view name) noexcept
{
    if (!syntax::valid_token(name))
    {
        return std::nullopt;
    }
    for (auto text : headers.get_all("cookie"))
    {
        while (!text.empty())
        {
            const auto separator = text.find(';');
            const auto field = text.substr(0, separator);
            text = separator == std::string_view::npos ? std::string_view{} : text.substr(separator + 1);
            const auto split = field.find('=');
            if (split == std::string_view::npos || trim_spaces(field.substr(0, split)) != name)
            {
                continue;
            }
            auto value = trim_spaces(field.substr(split + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            {
                value.remove_prefix(1);
                value.remove_suffix(1);
            }
            if (!cookie_octets(value))
            {
                return std::nullopt;
            }
            return value;
        }
    }
    return std::nullopt;
}

std::string to_string(const set_cookie& value)
{
    if (!syntax::valid_token(value.name) || !cookie_octets(value.value)
        || (!value.path.empty() && (!value.path.starts_with('/') || !cookie_octets(value.path)))
        || (!value.domain.empty() && !valid_cookie_domain(value.domain)))
    {
        throw std::invalid_argument("invalid Set-Cookie field");
    }
    std::string result = value.name + "=" + value.value;
    if (!value.path.empty())
    {
        result.append("; Path=").append(value.path);
    }
    if (!value.domain.empty())
    {
        result.append("; Domain=").append(value.domain);
    }
    if (value.max_age)
    {
        const auto age = std::max(*value.max_age, std::chrono::seconds::zero());
        result.append("; Max-Age=").append(std::to_string(age.count()));
    }
    if (value.secure)
    {
        result.append("; Secure");
    }
    if (value.http_only)
    {
        result.append("; HttpOnly");
    }
    if (value.same_site)
    {
        switch (*value.same_site)
        {
            case cookie_same_site::strict:
                result.append("; SameSite=Strict");
                break;
            case cookie_same_site::lax:
                result.append("; SameSite=Lax");
                break;
            case cookie_same_site::none:
                if (!value.secure)
                {
                    throw std::invalid_argument("SameSite=None requires Secure");
                }
                result.append("; SameSite=None");
                break;
            default:
                throw std::invalid_argument("invalid SameSite policy");
        }
    }
    return result;
}

std::optional<url> url::parse(std::string_view text)
{
    try
    {
        url result;
        auto parsed = http_url::parse_absolute_url(text, result.scheme, true);
        const auto fragment = text.find('#');
        if (fragment != std::string_view::npos
            && (result.scheme.starts_with("ws")
                || !syntax::valid_uri_chars(text.substr(fragment + 1), syntax::path_characters)))
        {
            return std::nullopt;
        }
        if (!syntax::valid_path(parsed.target, "GET"))
        {
            return std::nullopt;
        }
        result.host = std::move(parsed.host);
        result.port = parsed.port;
        result.target = std::move(parsed.target);
        result.authority = std::move(parsed.authority);
        return result;
    }
    catch (const std::invalid_argument&)
    {
        return std::nullopt;
    }
}
} // namespace pace::http
