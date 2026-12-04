#include <pace/http2/protocol.hpp>
#include <pace/runtime/task_group.hpp>
#ifdef PACE_HAS_HTTP2
#include "http/url.hpp"
#include "http/url_calls.hpp"

namespace pace::http2
{
#ifdef PACE_HAS_PROXY
task<std::vector<http::response>> async_exchange(
    proxy::stream transport,
    std::string authority,
    std::vector<http::request> requests,
    limits bounds,
    bool secure
)
{
    if (secure && transport.selected_protocol() != "h2")
    {
        throw http::protocol_error("HTTP/2 requires negotiated ALPN h2");
    }
    if (requests.empty() || requests.size() > bounds.max_concurrent_streams
        || requests.size() > bounds.max_requests_per_connection)
    {
        throw std::invalid_argument("HTTP/2 batch exceeds configured stream limit");
    }
    connection client(http::tunnel::own(std::move(transport)), std::move(authority), bounds, secure);
    std::vector<http::response> responses(requests.size());
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            for (std::size_t index = 0; index < requests.size(); ++index)
            {
                (void)group.spawn(
                    [&, index]() -> task<void>
                    { responses[index] = co_await client.request(std::move(requests[index])); }
                );
            }
            co_await group.join();
        }
    );
    co_await client.close_gracefully();
    co_return responses;
}
#endif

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
    bool secure
)
{
    std::vector<http::request> requests;
    requests.push_back(std::move(request));
    auto replies =
        co_await async_exchange(std::move(transport), destination.authority, std::move(requests), bounds, secure);
    co_return std::move(replies.front());
}
#endif

task<http::response> send_url(
    io_context& io,
    std::string url,
    http::request request,
    limits bounds
#ifdef PACE_HAS_TLS
    ,
    const tls::config* trust = nullptr
#endif
)
{
    const auto destination = pace::http::http_url::parse_url(url);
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
        if (bounds.proxy)
        {
            auto stream = co_await tcp::connect(
                destination.host,
                destination.port,
                {.proxy = *bounds.proxy, .client = {.context = &io}}
            );
            co_await stream.start_tls(destination.host, trust);
            co_return co_await proxied_once(std::move(stream), destination, std::move(request), bounds, true);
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
    if (bounds.proxy)
    {
        auto stream = co_await tcp::connect(
            destination.host,
            destination.port,
            {.proxy = *bounds.proxy, .client = {.context = &io}}
        );
        co_return co_await proxied_once(std::move(stream), destination, std::move(request), bounds, false);
    }
#endif
    auto transport = co_await pace::http::http_url::connect_url(io, destination);
    co_return co_await request_once(std::move(transport), destination, std::move(request), bounds);
}
} // namespace

task<http::response> async_fetch(std::string url, http::request request, limits bounds)
{
    return http::detail::current_context_fetch(std::move(url), std::move(request), bounds);
}

task<http::response> async_fetch(io_context& io, std::string url, http::request request, limits bounds)
{
    return send_url(io, std::move(url), std::move(request), bounds);
}
#ifdef PACE_HAS_TLS
task<http::response> async_fetch(
    io_context& io,
    const tls::config& trust,
    std::string url,
    http::request request,
    limits bounds
)
{
    return send_url(io, std::move(url), std::move(request), bounds, &trust);
}
#endif

http::response fetch(std::string url, http::request request, blocking_options wait, limits bounds)
{
    return http::detail::blocking_fetch(std::move(url), std::move(request), std::move(wait), bounds);
}

#ifdef PACE_HAS_TLS
http::response fetch(
    const tls::config& trust,
    std::string url,
    http::request request,
    blocking_options wait,
    limits bounds
)
{
    return http::detail::blocking_fetch_with(trust, std::move(url), std::move(request), std::move(wait), bounds);
}
#endif
} // namespace pace::http2
#endif
