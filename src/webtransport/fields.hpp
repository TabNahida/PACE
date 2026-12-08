#pragma once

#include <pace/runtime/ascii.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The header fields of WebTransport session establishment (draft-ietf-webtrans-http3-17 section 3): Structured Field
// (RFC 9651) strings in WT-Available-Protocols and WT-Protocol, and the default Origin check.
namespace pace::webtransport::fields
{
namespace detail
{
inline void skip_spaces(std::string_view& input) noexcept
{
    while (!input.empty() && (input.front() == ' ' || input.front() == '\t'))
    {
        input.remove_prefix(1);
    }
}

// An sf-string at the start of `input`.
inline std::optional<std::string> take_string(std::string_view& input)
{
    if (!input.starts_with('"'))
    {
        return std::nullopt;
    }
    input.remove_prefix(1);
    std::string value;
    while (!input.empty())
    {
        const auto c = static_cast<unsigned char>(input.front());
        input.remove_prefix(1);
        if (c == '\\')
        {
            if (input.empty() || (input.front() != '"' && input.front() != '\\'))
            {
                return std::nullopt;
            }
            value.push_back(input.front());
            input.remove_prefix(1);
        }
        else if (c == '"')
        {
            return value;
        }
        else if (c < 0x20 || c > 0x7e)
        {
            return std::nullopt;
        }
        else
        {
            value.push_back(static_cast<char>(c));
        }
    }
    return std::nullopt;
}

// Parameters after an item (";key" or ";key=value"); their values are skipped without interpretation.
inline bool skip_parameters(std::string_view& input)
{
    while (input.starts_with(';'))
    {
        input.remove_prefix(1);
        skip_spaces(input);
        if (input.empty() || !((input.front() >= 'a' && input.front() <= 'z') || input.front() == '*'))
        {
            return false;
        }
        while (!input.empty()
               && ((input.front() >= 'a' && input.front() <= 'z') || (input.front() >= '0' && input.front() <= '9')
                   || input.front() == '_' || input.front() == '-' || input.front() == '.' || input.front() == '*'))
        {
            input.remove_prefix(1);
        }
        if (input.starts_with('='))
        {
            input.remove_prefix(1);
            if (input.starts_with('"'))
            {
                if (!take_string(input))
                {
                    return false;
                }
            }
            else
            {
                const auto end = input.find_first_of(";, \t");
                if (end == 0)
                {
                    return false;
                }
                input.remove_prefix(end == std::string_view::npos ? input.size() : end);
            }
        }
    }
    return true;
}
} // namespace detail

// The strings of an sf-list of strings; empty when the field is absent or not such a list, which the draft says to
// ignore (section 3.3).
inline std::optional<std::vector<std::string>> parse_string_list(std::string_view input)
{
    std::vector<std::string> values;
    detail::skip_spaces(input);
    if (input.empty())
    {
        return std::nullopt;
    }
    while (true)
    {
        auto value = detail::take_string(input);
        if (!value || !detail::skip_parameters(input))
        {
            return std::nullopt;
        }
        values.push_back(std::move(*value));
        detail::skip_spaces(input);
        if (input.empty())
        {
            return values;
        }
        if (!input.starts_with(','))
        {
            return std::nullopt;
        }
        input.remove_prefix(1);
        detail::skip_spaces(input);
        if (input.empty())
        {
            return std::nullopt;
        }
    }
}

// The string of an sf-item that is a string, ignoring its parameters.
inline std::optional<std::string> parse_string_item(std::string_view input)
{
    detail::skip_spaces(input);
    auto value = detail::take_string(input);
    if (!value || !detail::skip_parameters(input))
    {
        return std::nullopt;
    }
    detail::skip_spaces(input);
    return input.empty() ? value : std::nullopt;
}

// `value` (printable ASCII) as an sf-string.
inline std::string serialize_string(std::string_view value)
{
    std::string result = "\"";
    for (const char c : value)
    {
        if (c == '"' || c == '\\')
        {
            result.push_back('\\');
        }
        result.push_back(c);
    }
    result.push_back('"');
    return result;
}

inline std::string serialize_list(const std::vector<std::string>& values)
{
    std::string result;
    for (const auto& value : values)
    {
        if (!result.empty())
        {
            result.append(", ");
        }
        result.append(serialize_string(value));
    }
    return result;
}

// Whether `origin` (an Origin field value) is https:// with the request authority `host`; the port 443 may be
// implied on either side.
inline bool same_origin(std::string_view origin, std::string_view host)
{
    constexpr std::string_view scheme = "https://";
    if (origin.size() <= scheme.size() || !ascii::iequals(origin.substr(0, scheme.size()), scheme) || host.empty())
    {
        return false;
    }
    origin.remove_prefix(scheme.size());
    const auto normalize = [](std::string_view authority)
    {
        std::string value = ascii::to_lower(std::string(authority));
        if (value.ends_with(":443"))
        {
            value.resize(value.size() - 4);
        }
        return value;
    };
    if (origin.find_first_of("/?#@") != std::string_view::npos)
    {
        return false;
    }
    return normalize(origin) == normalize(host);
}
} // namespace pace::webtransport::fields
