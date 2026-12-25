#include <pace/http/router.hpp>
#include "http/host_pattern.hpp"
#include "http/url.hpp"

namespace pace::http
{
parsed_authority parse_authority(std::string_view value)
{
    if (value.find_first_of("/?#") != std::string_view::npos)
    {
        throw std::invalid_argument("invalid HTTP authority");
    }
    auto url = http_url::parse_url("http://" + std::string(value));
    const bool has_port = value.find(':', value.starts_with('[') ? value.find(']') : 0) != std::string_view::npos;
    if (url.host.ends_with('.'))
    {
        url.host.pop_back();
    }
    if (url.numeric)
    {
        const auto address = net::parse_socket_address(url.host, 0);
        url.host = net::socket_endpoint<tcp::endpoint>(address.data(), address.length).address;
    }
    return {ascii::to_lower(std::move(url.host)), has_port ? std::optional{url.port} : std::nullopt, url.numeric};
}

host_pattern host_pattern::parse(std::string_view pattern)
{
    const bool wildcard = pattern.starts_with("*.");
    auto parsed = parse_authority(pattern.substr(wildcard ? 2 : 0));
    if (wildcard && parsed.numeric)
    {
        throw std::invalid_argument("a wildcard virtual host requires a DNS suffix");
    }
    return {std::move(parsed.name), parsed.port, wildcard};
}

task<response> router::unmatched(std::span<const route> methods)
{
    if (methods.empty())
    {
        return detail::immediate_response({.status = 404, .body = "Not Found\n"});
    }
    const bool has_head =
        std::any_of(methods.begin(), methods.end(), [](const route& entry) { return entry.method == "HEAD"; });
    std::string allow;
    for (const auto& entry : methods)
    {
        if (!allow.empty())
        {
            allow += ", ";
        }
        allow += entry.method;
        if (entry.method == "GET" && !has_head)
        {
            allow += ", HEAD";
        }
    }
    return detail::immediate_response(
        {.status = 405, .body = "Method Not Allowed\n", .headers = {{"Allow", std::move(allow)}}}
    );
}

router& router::host(std::string_view pattern, router routes)
{
    if (routes.hosts_)
    {
        throw std::invalid_argument("a virtual host needs a path router");
    }
    auto parsed = host_pattern::parse(pattern);
    if (!hosts_)
    {
        hosts_ = std::make_shared<std::vector<virtual_host>>();
    }
    else
    {
        if (std::any_of(
                hosts_->begin(),
                hosts_->end(),
                [&](const virtual_host& entry)
                { return entry.name == parsed.name && entry.port == parsed.port && entry.wildcard == parsed.wildcard; }
            ))
        {
            throw std::invalid_argument("duplicate virtual host");
        }
        if (hosts_.use_count() != 1)
        {
            hosts_ = std::make_shared<std::vector<virtual_host>>(*hosts_);
        }
    }
    hosts_->push_back(
        {std::move(parsed.name), parsed.port, parsed.wildcard, std::make_shared<router>(std::move(routes))}
    );
    return *this;
}

const router::virtual_host* router::find_host(std::string_view name, std::uint16_t port) const noexcept
{
    return best_host(*hosts_, name, port, std::identity{});
}

unsigned router::select_host(const request& incoming, const router*& selected) const
{
    const auto* connection = incoming.connection.get();
    const bool secure = (connection && connection->secure) || incoming.version == "HTTP/3";
    try
    {
        const auto default_port = connection && connection->authority_default_port
                                      ? connection->authority_default_port
                                      : static_cast<std::uint16_t>(secure ? 443 : 80);
        const bool classic_connect = incoming.method == "CONNECT" && incoming.connect_protocol.empty();
        const bool has_sni = connection && !connection->server_name.empty();
        const virtual_host* match = nullptr;
        if (classic_connect)
        {
            if (has_sni)
            {
                match = find_host(parse_authority(connection->server_name).name, default_port);
            }
        }
        else
        {
            const auto authority = parse_authority(incoming.header(header_names::host));
            const auto port = authority.port.value_or(default_port);
            match = find_host(authority.name, port);
            if (has_sni && find_host(parse_authority(connection->server_name).name, port) != match)
            {
                return 421;
            }
        }
        if (match)
        {
            selected = match->routes.get();
        }
        else if ((routes_ && !routes_->empty()) || patterns_ || (mounts_ && !mounts_->empty()))
        {
            selected = this;
        }
        else
        {
            return secure ? 421 : 404;
        }
        return 0;
    }
    catch (const std::invalid_argument&)
    {
        return 400;
    }
}

task<response> router::route_virtual_host(request& incoming, bool borrowed) const
{
    const router* selected = nullptr;
    if (const auto status = select_host(incoming, selected))
    {
        return detail::immediate_response({.status = status, .body = {}});
    }
    return selected->route_request(incoming, borrowed);
}
} // namespace pace::http
