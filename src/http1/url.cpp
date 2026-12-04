#include "http/url.hpp"

#include <pace/http1/protocol.hpp>
#include "http/url_calls.hpp"
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
#include <pace/http2/protocol.hpp>
#include "tls/protocol_driver.hpp"
#endif
#include "net/socket_address.hpp"
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include "proxy/http_forward.hpp"
#endif
#ifdef PACE_HAS_DNS
#include <pace/dns/resolver.hpp>
#endif
#include <algorithm>
#include <charconv>

namespace pace::http1
{
using http::handler;
using http::request;
using http::response;
using http::response_head_handler;
using http::streamed_response_handler;
using http::streaming_handler;

namespace
{
using pace::http::http_url::connect_url;
using pace::http::http_url::parse_url;
task<response> send_url(
    io_context& io,
    std::string url,
    request outgoing,
    limits bounds,
    client_options options
#ifdef PACE_HAS_TLS
    ,
    const tls::config* configuration = nullptr
#endif
)
{
    const auto destination = parse_url(url);
#ifndef PACE_HAS_TLS
    if (destination.secure)
    {
        throw std::system_error(std::make_error_code(std::errc::not_supported), "https URLs require PACE TLS support");
    }
#endif
    if (options.close_timeout.count() < 0
        || (options.close_policy != client_close_policy::no_wait
            && options.close_policy != client_close_policy::graceful))
    {
        throw std::invalid_argument("invalid HTTP close options");
    }
#ifndef PACE_HAS_PROXY
    if (options.proxy)
    {
        throw std::system_error(
            std::make_error_code(std::errc::not_supported),
            "proxy routes require PACE proxy support"
        );
    }
#endif
    http::http_url::prepare_url_request(destination, outgoing);
#ifdef PACE_HAS_TLS
    if (configuration && !destination.secure)
    {
        throw std::invalid_argument("TLS configuration requires an https URL");
    }
    if (destination.secure)
    {
        std::optional<tls::config> defaults;
        if (!configuration)
        {
            defaults.emplace();
            defaults->alpn = {"http/1.1"};
            configuration = &*defaults;
        }
#ifdef PACE_HAS_PROXY
        if (options.proxy)
        {
            auto transport = co_await tls::connect(
                {destination.host, destination.port},
                destination.host,
                {.proxy = *options.proxy, .client = {.context = &io, .tls = configuration}}
            );
            outgoing.headers.push_back({"Host", destination.authority});
            secure_connection client(std::move(transport), bounds, options);
            co_return co_await client.request(std::move(outgoing));
        }
#endif
        tls::stream transport(co_await connect_url(io, destination), *configuration, tls::role::client);
#ifdef PACE_HAS_HTTP2
        if (options.allow_http2)
        {
            tls::detail::driver::set_client_alpn(transport, {"h2", "http/1.1"});
        }
        else
        {
            tls::detail::driver::set_client_alpn(transport, {"http/1.1"});
        }
#endif
        co_await transport.handshake(destination.host);
#ifdef PACE_HAS_HTTP2
        if (options.allow_http2 && transport.selected_protocol() == "h2")
        {
            http2::limits h2;
            h2.max_header_bytes = std::max<std::size_t>(1, bounds.max_header_bytes);
            h2.max_header_fields = std::max<std::size_t>(1, bounds.max_header_fields);
            h2.max_body_bytes = bounds.max_body_bytes;
            h2.max_buffered_body_bytes = std::max(h2.max_buffered_body_bytes, bounds.max_body_bytes);
            h2.max_streamed_body_bytes = bounds.max_streamed_body_bytes;
            h2.max_trailer_bytes = bounds.max_trailer_bytes;
            h2.max_trailer_fields = bounds.max_trailer_fields;
            h2.max_informational_responses = bounds.max_informational_responses;
            http2::connection connection(std::move(transport), destination.authority, h2);
            auto response = co_await connection.request(std::move(outgoing));
            const auto timeout = options.close_policy == client_close_policy::graceful
                                     ? options.close_timeout
                                     : std::chrono::milliseconds::zero();
            co_await connection.close_gracefully(timeout);
            co_return response;
        }
#endif
        outgoing.headers.push_back({"Host", destination.authority});
        secure_connection client(std::move(transport), bounds, options);
        co_return co_await client.request(std::move(outgoing));
    }
#endif
    outgoing.headers.push_back({"Host", destination.authority});
#ifdef PACE_HAS_PROXY
    if (options.proxy)
    {
        if (proxy::http_forward::available(*options.proxy))
        {
            proxy::http_forward::prepare(*options.proxy, destination, outgoing);
            auto transport = co_await proxy::http_forward::connect(*options.proxy);
            basic_connection<proxy::stream> client(std::move(transport), bounds, options);
            co_return co_await client.request(std::move(outgoing));
        }
        auto transport = co_await tcp::connect(
            destination.host,
            destination.port,
            {.proxy = *options.proxy, .client = {.context = &io}}
        );
        basic_connection<proxy::stream> client(std::move(transport), bounds, options);
        co_return co_await client.request(std::move(outgoing));
    }
#endif
    connection client(co_await connect_url(io, destination), bounds, options);
    co_return co_await client.request(std::move(outgoing));
}
} // namespace

task<response> async_fetch(
    io_context& context,
    std::string url,
    request outgoing,
    limits bounds,
    client_options options
)
{
    return send_url(context, std::move(url), std::move(outgoing), bounds, options);
}

task<response> async_get(io_context& context, std::string url, limits bounds, client_options options)
{
    return async_fetch(context, std::move(url), http::detail::get_request(), bounds, options);
}

task<response> async_post(
    io_context& context,
    std::string url,
    std::string body,
    std::string type,
    limits bounds,
    client_options options
)
{
    return async_fetch(
        context,
        std::move(url),
        http::detail::post_request(std::move(body), std::move(type)),
        bounds,
        options
    );
}

task<response> async_fetch(std::string url, request outgoing, limits bounds, client_options options)
{
    return http::detail::current_context_fetch(std::move(url), std::move(outgoing), bounds, options);
}

task<response> async_get(std::string url, limits bounds, client_options options)
{
    return http::detail::current_context_fetch(std::move(url), http::detail::get_request(), bounds, options);
}

task<response> async_post(std::string url, std::string body, std::string type, limits bounds, client_options options)
{
    return http::detail::current_context_fetch(
        std::move(url),
        http::detail::post_request(std::move(body), std::move(type)),
        bounds,
        options
    );
}
#ifdef PACE_HAS_TLS
task<response> async_fetch(
    io_context& context,
    const tls::config& configuration,
    std::string url,
    request outgoing,
    limits bounds,
    client_options options
)
{
    return send_url(context, std::move(url), std::move(outgoing), bounds, options, &configuration);
}

task<response> async_get(
    io_context& context,
    const tls::config& configuration,
    std::string url,
    limits bounds,
    client_options options
)
{
    return async_fetch(context, configuration, std::move(url), http::detail::get_request(), bounds, options);
}
#endif

response fetch(std::string url, request outgoing, blocking_options wait, limits bounds, client_options options)
{
    return http::detail::blocking_fetch(std::move(url), std::move(outgoing), std::move(wait), bounds, options);
}

#ifdef PACE_HAS_TLS
response fetch(
    const tls::config& configuration,
    std::string url,
    request outgoing,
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
} // namespace pace::http1
