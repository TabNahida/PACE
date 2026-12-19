#pragma once
#include <pace/http/types.hpp>
#include <pace/net/tcp.hpp>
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

inline destination parse_url(std::string_view url)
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
    auto scheme = std::string(url.substr(0, scheme_end));
    for (char& c : scheme)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    if (scheme_end == std::string_view::npos || (scheme != "http" && scheme != "https"))
    {
        throw std::invalid_argument("expected an absolute http or https URL");
    }
    result.secure = scheme == "https";
    result.port = result.secure ? 443 : 80;
    url.remove_prefix(scheme_end + 3);
    const auto authority_end = url.find_first_of("/?#");
    const auto authority = url.substr(0, authority_end);
    if (authority.empty() || authority.find('@') != std::string_view::npos)
    {
        throw std::invalid_argument("URL needs a host; userinfo is unsupported");
    }
    result.authority = authority;
    std::string_view host;
    std::string_view port;
    bool explicit_port = false;
    bool bracketed = authority.front() == '[';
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
    result.host = host;
    // Host dispatch parses an authority on every request. Only a bracketed literal or a
    // digits-and-dots host needs numeric parsing. Never fall back to DNS for either.
    if (bracketed || host.find_first_not_of("0123456789.") == std::string_view::npos)
    {
        try
        {
            (void)net::parse_socket_address(
                result.host,
                result.port,
                bracketed ? address_family::ipv6 : address_family::ipv4
            );
        }
        catch (const std::invalid_argument&)
        {
            throw std::invalid_argument("invalid URL host");
        }
        result.numeric = true;
    }
    else
    {
        if (host.size() > 253)
        {
            throw std::invalid_argument("invalid URL host");
        }
        auto remaining = host;
        while (!remaining.empty())
        {
            const auto dot = remaining.find('.');
            const auto label = remaining.substr(0, dot);
            if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
            {
                throw std::invalid_argument("invalid URL hostname label");
            }
            for (char c : label)
            {
                if ((c < 'a' || c > 'z') && (c < 'A' || c > 'Z') && (c < '0' || c > '9') && c != '-')
                {
                    throw std::invalid_argument("invalid URL hostname");
                }
            }
            if (dot == std::string_view::npos)
            {
                break;
            }
            remaining.remove_prefix(dot + 1);
        }
    }
    auto target = authority_end == std::string_view::npos ? std::string_view{} : url.substr(authority_end);
    target = target.substr(0, target.find('#'));
    result.target = target.empty() || target.front() == '?' ? "/" + std::string(target) : std::string(target);
    return result;
}

inline bool valid_connect_authority(std::string_view authority)
{
    const auto host_end = authority.starts_with('[') ? authority.find(']') : 0;
    if (authority.find_first_of("/?#") != std::string_view::npos
        || authority.find(':', host_end) == std::string_view::npos)
    {
        return false;
    }
    try
    {
        (void)parse_url("http://" + std::string(authority));
        return true;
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
