#include <pace/http3/protocol.hpp>
#ifdef PACE_HAS_HTTP3
#include "http/url_calls.hpp"
#include "http3/pool.hpp"
#include "http3/proxy_client.hpp"
#include "quic/driver.hpp"
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif
#ifdef PACE_HAS_DNS
#include "dns/happy_eyeballs.hpp"
#endif

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pace::http3
{
task<quic::connection> connect_url(
    io_context& io,
    const tls::config& trust,
    const http::http_url::destination& url,
    const quic::transport_options& options
)
{
    auto connect = [&](std::string address)
    { return quic::detail::driver::dial(io, trust, {std::move(address), url.port}, url.host, options); };
#ifdef PACE_HAS_DNS
    if (!url.numeric)
    {
        dns::resolver lookup(io);
        co_return co_await dns::detail::connect_hostname<quic::connection>(lookup, url.host, connect);
    }
#else
    http::http_url::require_numeric(url);
#endif
    co_return co_await connect(url.host);
}

namespace
{
task<http::response> send_url(
    io_context& io,
    std::string url,
    http::request request,
    limits bounds,
    client_options settings,
    const tls::config* trust = nullptr
)
{
    const auto destination = pace::http::http_url::parse_url(url);
#ifndef PACE_HAS_PROXY
    if (settings.proxy)
    {
        throw std::system_error(
            std::make_error_code(std::errc::not_supported),
            "proxy routes require PACE proxy support"
        );
    }
#endif
    if (!destination.secure)
    {
        throw std::invalid_argument("HTTP/3 requires an https URL");
    }
    pace::http::http_url::prepare_url_request(destination, request);
    std::optional<tls::config> defaults;
    if (!trust)
    {
        defaults.emplace();
        defaults->alpn = {"h3"};
        trust = &*defaults;
    }
    const quic::transport_options default_transport;
    const auto& options = settings.transport ? *settings.transport : default_transport;
#ifdef PACE_HAS_PROXY
    if (settings.proxy && !settings.proxy->empty())
    {
        co_return co_await fetch_proxied(
            io,
            *trust,
            options,
            {destination.host, destination.port},
            *settings.proxy,
            destination.authority,
            std::move(request),
            bounds
        );
    }
#endif
    auto transport = co_await connect_url(io, *trust, destination, options);
    std::vector<http::request> requests;
    requests.push_back(std::move(request));
    auto replies = co_await async_exchange(std::move(transport), destination.authority, std::move(requests), bounds);
    co_return std::move(replies.front());
}
} // namespace

task<http::response> async_fetch(std::string url, http::request outgoing, limits bounds, client_options options)
{
    return http::detail::current_context_fetch(std::move(url), std::move(outgoing), bounds, options);
}

task<http::response> async_fetch(
    io_context& io,
    std::string url,
    http::request outgoing,
    limits bounds,
    client_options options
)
{
    return send_url(io, std::move(url), std::move(outgoing), bounds, options);
}

task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds,
    client_options options
)
{
    auto h3 = configuration;
    h3.alpn = {"h3"};
    co_return co_await send_url(io, std::move(url), std::move(outgoing), bounds, options, &h3);
}

http::response fetch(
    std::string url,
    http::request outgoing,
    blocking_options wait,
    limits bounds,
    client_options options
)
{
    return http::detail::blocking_fetch(std::move(url), std::move(outgoing), std::move(wait), bounds, options);
}

http::response fetch(
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    blocking_options wait,
    limits bounds,
    client_options options
)
{
    return http::detail::blocking_fetch_with(
        configuration,
        std::move(url),
        std::move(outgoing),
        std::move(wait),
        bounds,
        options
    );
}
} // namespace pace::http3
#endif
