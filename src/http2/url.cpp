#include <pace/http2/protocol.hpp>
#include <pace/runtime/task_group.hpp>
#ifdef PACE_HAS_HTTP2
#include "http/url.hpp"
#include "http/url_calls.hpp"
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif

namespace pace::http2
{
namespace
{
template <class Transport>
task<http::response> request_once(
    Transport transport,
    const http::http_url::destination& destination,
    http::request request,
    limits bounds
)
{
    connection client(std::move(transport), destination.authority, bounds);
    auto response = co_await client.request(std::move(request));
    co_await client.close_gracefully();
    co_return response;
}

#ifdef PACE_HAS_PROXY
task<http::response> proxied_once(
    proxy::stream transport,
    const http::http_url::destination& destination,
    http::request request,
    limits bounds,
    http::scheme scheme
)
{
    if (scheme == http::scheme::https && transport.selected_protocol() != "h2")
    {
        throw http::protocol_error("HTTP/2 requires negotiated ALPN h2");
    }
    connection client(http::tunnel::own(std::move(transport)), destination.authority, scheme, bounds);
    auto response = co_await client.request(std::move(request));
    co_await client.close_gracefully();
    co_return response;
}
#endif

task<http::response> send_url(
    io_context& io,
    std::string url,
    http::request request,
    limits bounds,
    client_options options
#ifdef PACE_HAS_TLS
    ,
    const tls::config* trust = nullptr
#endif
)
{
    const auto destination = pace::http::http_url::parse_url(url);
#ifndef PACE_HAS_PROXY
    if (options.proxy)
    {
        throw std::system_error(
            std::make_error_code(std::errc::not_supported),
            "proxy routes require PACE proxy support"
        );
    }
#endif
    pace::http::http_url::prepare_url_request(destination, request);
#ifdef PACE_HAS_TLS
    if (trust && !destination.secure)
    {
        throw std::invalid_argument("TLS configuration requires https URL");
    }
    if (destination.secure)
    {
        std::optional<tls::config> defaults;
        if (!trust)
        {
            defaults.emplace();
            defaults->alpn = {"h2"};
            trust = &*defaults;
        }
#ifdef PACE_HAS_PROXY
        if (options.proxy)
        {
            auto stream = co_await tcp::connect(
                destination.host,
                destination.port,
                {.proxy = *options.proxy, .client = {.context = &io}}
            );
            co_await stream.start_tls(destination.host, trust);
            co_return co_await proxied_once(
                std::move(stream),
                destination,
                std::move(request),
                bounds,
                http::scheme::https
            );
        }
#endif
        tls::stream transport(co_await pace::http::http_url::connect_url(io, destination), *trust, tls::role::client);
        co_await transport.handshake(destination.host);
        co_return co_await request_once(std::move(transport), destination, std::move(request), bounds);
    }
#else
    if (destination.secure)
    {
        throw std::system_error(std::make_error_code(std::errc::not_supported), "HTTPS requires TLS support");
    }
#endif
#ifdef PACE_HAS_PROXY
    if (options.proxy)
    {
        auto stream = co_await tcp::connect(
            destination.host,
            destination.port,
            {.proxy = *options.proxy, .client = {.context = &io}}
        );
        co_return co_await proxied_once(std::move(stream), destination, std::move(request), bounds, http::scheme::http);
    }
#endif
    auto transport = co_await pace::http::http_url::connect_url(io, destination);
    co_return co_await request_once(std::move(transport), destination, std::move(request), bounds);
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
#ifdef PACE_HAS_TLS
task<http::response> async_fetch(
    io_context& io,
    const tls::config& configuration,
    std::string url,
    http::request outgoing,
    limits bounds,
    client_options options
)
{
    return send_url(io, std::move(url), std::move(outgoing), bounds, options, &configuration);
}
#endif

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

#ifdef PACE_HAS_TLS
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
#endif
} // namespace pace::http2
#endif
