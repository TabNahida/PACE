#pragma once

#include <pace/runtime/ascii.hpp>
#include "http/field_scan.hpp"
#include "net/socket_address.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace pace::http::multiplex_fields
{
inline bool alpha(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

inline bool hexadecimal(unsigned char c)
{
    return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

constexpr auto add_characters(std::array<bool, 256> table, std::string_view punctuation)
{
    for (const char c : punctuation)
    {
        table[static_cast<unsigned char>(c)] = true;
    }
    return table;
}

// A table of the letters, the digits and `punctuation`: one load per character on every request's fields.
constexpr std::array<bool, 256> character_table(std::string_view punctuation)
{
    std::array<bool, 256> table{};
    for (unsigned c = 0; c < table.size(); ++c)
    {
        table[c] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    }
    return add_characters(table, punctuation);
}

// tchar (RFC 9110 section 5.6.2).
inline constexpr auto token_characters = character_table("!#$%&'*+-.^_`|~");
// HTTP/2 and HTTP/3 only allow lowercase field names on the wire.
inline constexpr auto field_characters = []
{
    auto result = token_characters;
    for (auto c = 'A'; c <= 'Z'; ++c)
    {
        result[static_cast<unsigned char>(c)] = false;
    }
    return result;
}();

// unreserved and sub-delims (RFC 3986 section 2), plus the delimiters valid in each component.
inline constexpr auto uri_characters = character_table("-._~!$&'()*+,;=");
inline constexpr auto ipv_future_characters = add_characters(uri_characters, ":");
inline constexpr auto path_characters = add_characters(uri_characters, ":@/?");

inline bool valid_token(std::string_view value)
{
    return !value.empty()
           && std::all_of(value.begin(), value.end(), [](unsigned char c) { return token_characters[c]; });
}

inline bool valid_uri_chars(
    std::string_view value,
    const std::array<bool, 256>& allowed = uri_characters,
    bool percent = true
)
{
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        const auto c = static_cast<unsigned char>(value[i]);
        if (allowed[c])
        {
            continue;
        }
        if (!percent || c != '%' || value.size() - i < 3 || !hexadecimal(value[i + 1]) || !hexadecimal(value[i + 2]))
        {
            return false;
        }
        i += 2;
    }
    return true;
}

inline bool valid_authority(std::string_view value)
{
    if (value.empty())
    {
        return false;
    }
    if (value.front() == '[')
    {
        const auto close = value.find(']');
        if (close == std::string_view::npos)
        {
            return false;
        }
        const auto address = value.substr(1, close - 1);
        if (address.starts_with('v') || address.starts_with('V'))
        {
            const auto dot = address.find('.');
            if (dot == std::string_view::npos || dot <= 1 || dot + 1 == address.size()
                || !std::all_of(address.begin() + 1, address.begin() + static_cast<std::ptrdiff_t>(dot), hexadecimal)
                || !valid_uri_chars(address.substr(dot + 1), ipv_future_characters, false))
            {
                return false;
            }
        }
        else
        {
            try
            {
                (void)net::parse_socket_address(std::string(address), 0, address_family::ipv6);
            }
            catch (const std::invalid_argument&)
            {
                return false;
            }
        }
        value.remove_prefix(close + 1);
        return value.empty() || (value.front() == ':' && std::all_of(value.begin() + 1, value.end(), digit));
    }
    const auto colon = value.find(':');
    if (colon == 0 || !valid_uri_chars(value.substr(0, colon)))
    {
        return false;
    }
    // Iterate one view: MSVC debug iterators reject ranges that mix views of the same characters.
    const auto port = colon == std::string_view::npos ? std::string_view{} : value.substr(colon + 1);
    return std::all_of(port.begin(), port.end(), digit);
}

// An HTTP/1 Host field value: uri-host [":" port] (RFC 9112 section 3.2, RFC 9110 section 7.2). An empty value is
// rejected although the grammar allows it for targets without an authority (which an HTTP server never serves), and
// so is a comma: it is a valid sub-delim, but in practice it means two Host lines were combined.
inline bool valid_host_field(std::string_view value)
{
    return valid_authority(value) && value.find(',') == std::string_view::npos;
}

inline bool valid_regular_field(std::string_view name, std::string_view value)
{
    if (name.empty() || name == "connection" || name == "proxy-connection" || name == "keep-alive" || name == "upgrade"
        || name == "transfer-encoding" || (name == "te" && !ascii::iequals(value, "trailers")))
    {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](unsigned char c) { return field_characters[c]; });
}

inline bool valid_field_value(std::string_view value)
{
    return (value.empty()
            || (value.front() != ' ' && value.front() != '\t' && value.back() != ' ' && value.back() != '\t'))
           && field_scan::valid_value(value);
}

inline bool valid_scheme(std::string_view scheme)
{
    return !scheme.empty() && alpha(scheme.front())
           && std::all_of(
               scheme.begin() + 1,
               scheme.end(),
               [](unsigned char c) { return alpha(c) || digit(c) || c == '+' || c == '-' || c == '.'; }
           );
}

inline bool valid_path(std::string_view path, std::string_view method)
{
    return !path.empty()
           && (path.front() == '/' ? valid_uri_chars(path, path_characters) : (method == "OPTIONS" && path == "*"));
}
} // namespace pace::http::multiplex_fields
