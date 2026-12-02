#include <pace/http3/protocol.hpp>
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#include "http3/proxy_client.hpp"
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
task<quic::connection> connect_url(io_context& io, const quic::context& trust, const http::http_url::destination& url)
{
    auto connect = [&](std::string address)
    { return quic::connect(io, trust, {std::move(address), url.port}, url.host); };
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
    const quic::context* trust = nullptr
)
{
    const auto destination = pace::http::http_url::parse_url(url);
    if (!destination.secure)
    {
        throw std::invalid_argument("HTTP/3 requires an https URL");
    }
    pace::http::http_url::prepare_url_request(destination, request);
    std::optional<quic::context> defaults;
    if (!trust)
    {
        defaults.emplace();
        defaults->set_alpn_protocols({"h3"});
        trust = &*defaults;
    }
#ifdef PACE_HAS_PROXY
    if (bounds.proxy && !bounds.proxy->empty())
    {
        co_return co_await fetch_proxied(
            io,
            *trust,
            {destination.host, destination.port},
            destination.authority,
            std::move(request),
            bounds
        );
    }
#endif
    auto transport = co_await connect_url(io, *trust, destination);
    std::vector<http::request> requests;
    requests.push_back(std::move(request));
    auto replies = co_await async_exchange(std::move(transport), destination.authority, std::move(requests), bounds);
    co_return std::move(replies.front());
}
} // namespace

task<http::response> async_fetch(std::string url, http::request request, limits bounds)
{
    return http::url_calls::current(std::move(url), std::move(request), bounds);
}

task<http::response> async_fetch(io_context& io, std::string url, http::request request, limits bounds)
{
    return send_url(io, std::move(url), std::move(request), bounds);
}

task<http::response> async_fetch(
    io_context& io,
    const quic::context& trust,
    std::string url,
    http::request request,
    limits bounds
)
{
    return send_url(io, std::move(url), std::move(request), bounds, &trust);
}

#ifdef PACE_HAS_NATIVE_TLS
task<http::response> async_fetch(
    io_context& io,
    const tls::config& settings,
    std::string url,
    http::request request,
    limits bounds
)
{
    auto h3 = settings;
    h3.alpn = {"h3"};
    // The QUIC configuration lives in this frame until the exchange completes.
    const quic::context context(quic::role::client, h3);
    co_return co_await send_url(io, std::move(url), std::move(request), bounds, &context);
}
#endif

http::response fetch(std::string url, http::request request, blocking_options wait, limits bounds)
{
    return http::url_calls::blocking(std::move(url), std::move(request), std::move(wait), bounds);
}

http::response fetch(
    const quic::context& trust,
    std::string url,
    http::request request,
    blocking_options wait,
    limits bounds
)
{
    return http::url_calls::trusted(trust, std::move(url), std::move(request), std::move(wait), bounds);
}

#ifdef PACE_HAS_NATIVE_TLS
http::response fetch(
    const tls::config& settings,
    std::string url,
    http::request request,
    blocking_options wait,
    limits bounds
)
{
    return http::url_calls::trusted(settings, std::move(url), std::move(request), std::move(wait), bounds);
}
#endif
} // namespace pace::http3
#endif
