#pragma once
#include <pace/http/types.hpp>
#include <pace/net/tcp.hpp>
#include "http/host_pattern.hpp"
#include "net/socket_address.hpp"
#ifdef PACE_HAS_DNS
#include <pace/dns/resolver.hpp>
#endif
#include <charconv>

namespace pace::http::http_url
{
struct destination
{
    bool secure = false;
    bool numeric = false;
    std::string host, authority, target;
    std::uint16_t port = 80;
};

// The URL host may have a final root dot. Cookie domains use the same label rules without that dot.
inline bool valid_hostname(std::string_view host) noexcept
{
    if (host.empty() || host.size() > 253)
    {
        return false;
    }
    while (!host.empty())
    {
        const auto dot = host.find('.');
        const auto label = host.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
        {
            return false;
        }
        for (char c : label)
        {
            if ((c < 'a' || c > 'z') && (c < 'A' || c > 'Z') && (c < '0' || c > '9') && c != '-')
            {
                return false;
            }
        }
        if (dot == std::string_view::npos)
        {
            break;
        }
        host.remove_prefix(dot + 1);
    }
    return true;
}

// Parse the authority alone for Host, SNI and CONNECT. URL clients retain the original spelling.
inline parsed_authority parse_host_port(std::string_view authority, bool normalize)
{
    if (authority.empty() || authority.find('@') != std::string_view::npos)
    {
        throw std::invalid_argument("URL needs a host; userinfo is unsupported");
    }
    parsed_authority result;
    std::string_view host;
    std::string_view port;
    bool explicit_port = false;
    const bool bracketed = authority.front() == '[';
    if (bracketed)
    {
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
        const auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (colon != std::string_view::npos)
        {
            explicit_port = true;
            port = authority.substr(colon + 1);
        }
    }
    if (explicit_port)
    {
        unsigned parsed = 0;
        const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), parsed);
        if (error != std::errc{} || end != port.data() + port.size() || parsed == 0 || parsed > 65535)
        {
            throw std::invalid_argument("invalid URL port");
        }
        result.port = static_cast<std::uint16_t>(parsed);
    }
    result.name = host;
    // Host dispatch parses an authority on every request. Only a bracketed literal or a
    // digits-and-dots host needs numeric parsing. Never fall back to DNS for either.
    if (bracketed || host.find_first_not_of("0123456789.") == std::string_view::npos)
    {
        try
        {
            const auto address = net::parse_socket_address(
                result.name,
                result.port.value_or(0),
                bracketed ? address_family::ipv6 : address_family::ipv4
            );
            if (normalize)
            {
                result.name = net::socket_endpoint<tcp::endpoint>(address.data(), address.length).address;
            }
        }
        catch (const std::invalid_argument&)
        {
            throw std::invalid_argument("invalid URL host");
        }
        result.numeric = true;
    }
    else if (!valid_hostname(host))
    {
        throw std::invalid_argument("invalid URL hostname");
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
        return parse_host_port(authority, false).port.has_value();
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
