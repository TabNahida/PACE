#pragma once
#include <pace/http/types.hpp>
#include <pace/net/address.hpp>
#include <pace/net/tcp.hpp>
#include "http/host_pattern.hpp"
#include "http/multiplex_fields.hpp"
#include "net/socket_address.hpp"
#ifdef PACE_HAS_DNS
#include <pace/dns/resolver.hpp>
#endif
#include <array>
#include <cstdint>

namespace pace::http::http_url
{
struct destination
{
    bool secure = false;
    bool numeric = false;
    std::string host, authority, target;
    std::uint16_t port = 80;
};

// Validate a DNS name up to the end of the authority or a port separator.
// A final root dot counts towards the 253-byte limit.
inline std::size_t hostname_length(std::string_view text) noexcept
{
    static constexpr auto allowed = multiplex_fields::character_table("-");
    std::size_t length = 0;
    while (!text.empty() && text.front() != ':')
    {
        const auto label = multiplex_fields::uri_prefix_length(text.substr(0, 64), allowed, false);
        if (!label || label > 63 || text.front() == '-' || text[label - 1] == '-')
        {
            return 0;
        }
        length += label;
        text.remove_prefix(label);
        if (!text.empty() && text.front() != ':')
        {
            if (text.front() != '.')
            {
                return 0;
            }
            ++length;
            text.remove_prefix(1);
        }
        if (length > 253)
        {
            return 0;
        }
    }
    return length;
}

// The URL host may have a final root dot. Cookie domains use the same label rules without that dot.
inline bool valid_hostname(std::string_view host) noexcept
{
    return !host.empty() && host.size() <= 253 && hostname_length(host) == host.size();
}

// The accumulator is at most 65535 before each digit. Even arbitrarily
// many leading zeros keep their usual decimal meaning.
inline std::uint16_t parse_port(std::string_view port) noexcept
{
    std::uint32_t number = 0;
    for (const auto c : port)
    {
        const auto digit = static_cast<unsigned>(c) - '0';
        if (digit > 9)
        {
            return 0;
        }
        number = 10 * number + digit;
        if (number > 65535)
        {
            return 0;
        }
    }
    return static_cast<std::uint16_t>(number);
}

// An alphabetic first character rules out numeric literals. A validated
// DNS name and port also satisfy the HTTP/1 Host grammar. Other forms
// still need the normal authority parsers, including IP validation.
inline bool is_dns_site(std::string_view value) noexcept
{
    if (value.empty() || !multiplex_fields::alpha(value.front()))
    {
        return false;
    }
    const auto length = hostname_length(value);
    return length && (length == value.size() || parse_port(value.substr(length + 1)) != 0);
}

// A strict subset of site authorities also accepted as Host and :authority.
// Keep ambiguous spellings, numeric hostnames and IPv6 on the full path.
inline bool is_origin_site(std::string_view value) noexcept
{
    if (value.empty() || !multiplex_fields::digit(value.front()))
    {
        return is_dns_site(value);
    }
    std::array<std::uint8_t, 4> octets{};
    const auto end = net::dotted_decimal_prefix(value, octets);
    return end && (end == value.size() || (value[end] == ':' && parse_port(value.substr(end + 1))));
}

struct host_port_view
{
    std::string_view name;
    std::optional<std::uint16_t> port;
    bool numeric = false;
};

// Parse and validate a borrowed authority. A site lookup can also request
// the canonical IP spelling without parsing the literal a second time.
inline host_port_view split_host_port(std::string_view authority, std::string* canonical_ip = nullptr)
{
    if (authority.empty() || authority.find('@') != std::string_view::npos)
    {
        throw std::invalid_argument("URL needs a host; userinfo is unsupported");
    }
    host_port_view result;
    auto& host = result.name;
    std::string_view port;
    bool explicit_port = false;
    const bool bracketed = authority.front() == '[';
    bool ipv4 = false;
    if (bracketed)
    {
        result.numeric = true;
        const auto end = authority.find(']');
        if (end == std::string_view::npos)
        {
            throw std::invalid_argument("unterminated IPv6 URL host");
        }
        host = authority.substr(1, end - 1);
        if (end + 1 != authority.size())
        {
            if (authority[end + 1] != ':')
            {
                throw std::invalid_argument("invalid URL authority");
            }
            explicit_port = true;
            port = authority.substr(end + 2);
        }
    }
    else
    {
        // A complete dotted decimal already has its canonical spelling.
        // An address prefix alone proves nothing about a longer DNS label.
        std::size_t colon = 0;
        if (authority.front() >= '0' && authority.front() <= '9')
        {
            std::array<std::uint8_t, 4> octets{};
            colon = net::dotted_decimal_prefix(authority, octets);
            ipv4 = colon && (colon == authority.size() || authority[colon] == ':');
        }
        if (!ipv4)
        {
            static constexpr auto digits_dots = multiplex_fields::add_characters({}, "0123456789.");
            colon = multiplex_fields::uri_prefix_length(authority, digits_dots, false);
        }
        result.numeric = colon == authority.size() || authority[colon] == ':';
        if (!result.numeric)
        {
            colon = authority.find(':', colon);
        }
        host = authority.substr(0, colon);
        if (colon < authority.size())
        {
            explicit_port = true;
            port = authority.substr(colon + 1);
        }
    }
    if (explicit_port)
    {
        const auto parsed = parse_port(port);
        if (!parsed)
        {
            throw std::invalid_argument("invalid URL port");
        }
        result.port = parsed;
    }
    if (ipv4)
    {
        if (canonical_ip)
        {
            *canonical_ip = host;
        }
    }
    // Do not fall back to DNS for a malformed numeric literal.
    else if (result.numeric)
    {
        const auto family = bracketed ? address_family::ipv6 : address_family::ipv4;
        if (host.size() < INET6_ADDRSTRLEN)
        {
            const auto address = net::ip_address::parse(host);
            if (!address || address->family() != family)
            {
                throw std::invalid_argument("invalid URL host");
            }
            if (canonical_ip)
            {
                *canonical_ip = address->to_string();
            }
        }
        else
        {
            // Keep the native parser's acceptance of unusually long
            // spellings beyond ip_address::parse's fixed buffer.
            try
            {
                const auto address = net::parse_socket_address(std::string(host), result.port.value_or(0), family);
                if (canonical_ip)
                {
                    *canonical_ip = net::socket_endpoint<tcp::endpoint>(address.data(), address.length).address;
                }
            }
            catch (const std::invalid_argument&)
            {
                throw std::invalid_argument("invalid URL host");
            }
        }
    }
    else if (!valid_hostname(host))
    {
        throw std::invalid_argument("invalid URL hostname");
    }
    return result;
}

// URL clients retain the original spelling. Host and SNI routing need an owned canonical name.
inline parsed_authority parse_host_port(std::string_view authority, bool normalize)
{
    parsed_authority result;
    const auto parts = split_host_port(authority, normalize ? &result.name : nullptr);
    result.port = parts.port;
    result.numeric = parts.numeric;
    if (!normalize || !parts.numeric)
    {
        result.name = parts.name;
    }
    if (normalize)
    {
        if (result.name.ends_with('.'))
        {
            result.name.pop_back();
        }
        result.name = ascii::to_lower(std::move(result.name));
    }
    return result;
}

inline destination parse_absolute_url(std::string_view url, std::string& scheme, bool allow_websocket)
{
    destination result;
    for (unsigned char c : url)
    {
        if (c <= 32 || c >= 127 || c == '\\')
        {
            throw std::invalid_argument("URL must be ASCII without spaces or backslashes");
        }
    }
    const auto scheme_end = url.find("://");
    if (scheme_end < 2 || scheme_end > 5)
    {
        throw std::invalid_argument("expected an absolute URL");
    }
    scheme = ascii::to_lower(std::string(url.substr(0, scheme_end)));
    const bool websocket = allow_websocket && (scheme == "ws" || scheme == "wss");
    if (!websocket && scheme != "http" && scheme != "https")
    {
        throw std::invalid_argument("expected an absolute http or https URL");
    }
    result.secure = scheme == "https" || scheme == "wss";
    result.port = result.secure ? 443 : 80;
    url.remove_prefix(scheme_end + 3);
    const auto authority_end = url.find_first_of("/?#");
    const auto authority = url.substr(0, authority_end);
    auto parsed = parse_host_port(authority, false);
    result.authority = authority;
    result.host = std::move(parsed.name);
    result.numeric = parsed.numeric;
    result.port = parsed.port.value_or(result.port);
    auto target = authority_end == std::string_view::npos ? std::string_view{} : url.substr(authority_end);
    target = target.substr(0, target.find('#'));
    result.target = target.empty() || target.front() == '?' ? "/" + std::string(target) : std::string(target);
    return result;
}

inline destination parse_url(std::string_view url)
{
    std::string scheme;
    return parse_absolute_url(url, scheme, false);
}

inline bool valid_connect_authority(std::string_view authority)
{
    try
    {
        return split_host_port(authority).port.has_value();
    }
    catch (const std::invalid_argument&)
    {
        return false;
    }
}

inline void require_numeric(const destination& url)
{
    if (!url.numeric)
    {
        throw std::system_error(
            std::make_error_code(std::errc::not_supported),
            "hostname URLs require PACE DNS support"
        );
    }
}

inline task<tcp::stream> connect_url(io_context& io, const destination& url)
{
#ifdef PACE_HAS_DNS
    if (!url.numeric)
    {
        co_return co_await tcp::connect(url.host, url.port, {.context = &io});
    }
#else
    require_numeric(url);
#endif
    co_return co_await tcp::connect({url.host, url.port}, {.context = &io});
}

inline void prepare_url_request(const destination& url, http::request& request)
{
    request.target = url.target;
    request.keep_alive = false;
    for (const auto& header : request.headers)
    {
        if (ascii::iequals(header.name, "host") || header.name.starts_with(':'))
        {
            throw std::invalid_argument("URL client manages authority and target");
        }
    }
}
} // namespace pace::http::http_url
