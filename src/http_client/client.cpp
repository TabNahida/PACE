#include <pace/http/url_calls.hpp>
#include <pace/http_client/client.hpp>
#include "http/pool.hpp"
#include "http/url.hpp"
#ifdef PACE_HAS_HTTP2
#include "http2/pool.hpp"
#endif
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#endif

#include <map>
#include <tuple>

namespace pace::http
{
namespace
{
using http_url::destination;

#ifdef PACE_HAS_HTTP1
template <class Transport>
task<void> drive_http1(pool_connection& pool, Transport transport, const pool_options& options)
{
    basic_client<Transport> connection(std::move(transport), options.h1, options.close);
    while (connection.is_open())
    {
        if (pool.closing)
        {
            co_await connection.transport().close_gracefully();
            break;
        }
        pool.prune();
        if (pool.jobs.empty())
        {
            (void)co_await pool.available.receive();
            continue;
        }
        const auto job = pool.jobs.front();
        job->submitted = true;
        auto reply = co_await connection.send(std::move(job->outgoing));
        if (!connection.is_open())
        {
            pool.retired = true;
        }
        job->complete(std::move(reply));
    }
}
#endif

#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2)
template <class Transport>
task<void> drive_tcp(pool_connection& pool, Transport transport, const pool_options& options)
{
#ifdef PACE_HAS_HTTP1
    if (options.version == protocol::http1)
    {
        return drive_http1(pool, std::move(transport), options);
    }
#endif
#ifdef PACE_HAS_HTTP2
    if (options.version == protocol::http2)
    {
        return http2::drive_pool(pool, std::move(transport), options.h2);
    }
#endif
    throw std::system_error(std::make_error_code(std::errc::not_supported), "HTTP protocol unavailable");
}

#endif

task<void> connect_and_drive(pool_connection& pool, const destination& url, const pool_options& options)
{
#ifdef PACE_HAS_HTTP3
    if (options.version == protocol::http3)
    {
        if (!url.secure)
        {
            throw std::invalid_argument("HTTP/3 requires an https URL");
        }
        std::optional<quic::context> defaults;
        if (!options.quic_config)
        {
            defaults.emplace();
            defaults->set_alpn_protocols({"h3"});
        }
        const auto& trust = defaults ? *defaults : *options.quic_config;
        auto transport = co_await http3::connect_url(pool.io, trust, url);
        co_await http3::drive_pool(pool, std::move(transport), options.h3);
        co_return;
    }
#endif
#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2)
    if (url.secure)
    {
#ifdef PACE_HAS_TLS
        std::optional<tls::context> defaults;
        if (!options.tls_config)
        {
            defaults.emplace();
            defaults->set_alpn_protocols({options.version == protocol::http2 ? "h2" : "http/1.1"});
        }
        const auto& trust = defaults ? *defaults : *options.tls_config;
        tls::stream transport(co_await http_url::connect_url(pool.io, url), trust);
        co_await transport.handshake(url.host);
        co_await drive_tcp(pool, std::move(transport), options);
        co_return;
#else
        throw std::system_error(std::make_error_code(std::errc::not_supported), "HTTPS requires TLS support");
#endif
    }
    co_await drive_tcp(pool, co_await http_url::connect_url(pool.io, url), options);
#endif
}

task<void> run_connection(
    std::shared_ptr<pool_connection> pool,
    destination url,
    std::shared_ptr<const pool_options> options
)
{
    std::exception_ptr failure;
    try
    {
        co_await task_access::bind(connect_and_drive(*pool, url, *options), pool->stop.token());
        if (std::any_of(pool->jobs.begin(), pool->jobs.end(), [](const auto& job) { return !job->done; }))
        {
            throw protocol_error("connection closed before response");
        }
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    pool->retired = true;
    pool->wake = {};
    for (const auto& job : pool->jobs)
    {
        if (!job->done)
        {
            job->failure = failure;
            job->done = true;
            job->reply.close();
        }
    }
    pool->jobs.clear();
}

} // namespace

struct client::impl
{
    io_context& io;
    std::shared_ptr<const pool_options> options;
    using origin = std::tuple<bool, std::string, std::uint16_t>;
    std::multimap<origin, std::shared_ptr<pool_connection>> connections;
    std::size_t streams = 1, requests = 1;

    impl(io_context& context, pool_options settings)
        : io(context)
        , options(std::make_shared<pool_options>(std::move(settings)))
    {
        switch (options->version)
        {
#ifdef PACE_HAS_HTTP1
            case protocol::http1:
                requests = options->h1.max_requests_per_connection;
                break;
#endif
#ifdef PACE_HAS_HTTP2
            case protocol::http2:
                requests = options->h2.max_requests_per_connection;
                streams = options->h2.max_concurrent_streams;
                break;
#endif
#ifdef PACE_HAS_HTTP3
            case protocol::http3:
                requests = options->h3.max_requests_per_connection;
                streams = options->h3.max_concurrent_streams;
                break;
#endif
            default:
                throw std::system_error(std::make_error_code(std::errc::not_supported), "HTTP protocol unavailable");
        }
        if (!streams || !requests)
        {
            throw std::invalid_argument("invalid HTTP pool limits");
        }
    }

    std::shared_ptr<pool_connection> acquire(const destination& url)
    {
        const origin key{url.secure, ascii::to_lower(url.host), url.port};
        auto [first, last] = connections.equal_range(key);
        for (auto it = first; it != last; ++it)
        {
            auto& pool = *it->second;
            pool.prune();
            if (!pool.retired && pool.issued < requests && pool.jobs.size() < streams)
            {
                return it->second;
            }
        }
        // Bound retained idle transports when a long-lived client visits many origins.
        std::size_t idle = 0;
        std::erase_if(
            connections,
            [&](const auto& entry)
            {
                auto& pool = *entry.second;
                pool.prune();
                if (pool.jobs.empty() && (pool.retired || pool.issued >= requests || ++idle >= 16))
                {
                    pool.close();
                    return true;
                }
                return false;
            }
        );
        auto pool = std::make_shared<pool_connection>(io, url.authority);
        auto it = connections.emplace(key, pool);
        try
        {
            io.spawn(run_connection(pool, url, options));
        }
        catch (...)
        {
            connections.erase(it);
            throw;
        }
        return pool;
    }
};

client::client(io_context& io, pool_options options)
    : state_(std::make_unique<impl>(io, std::move(options)))
{
}

client::~client()
{
    for (auto& entry : state_->connections)
    {
        entry.second->close();
    }
}

task<response> client::fetch(std::string url, request outgoing)
{
    if (io_context::current() != &state_->io)
    {
        throw std::logic_error("HTTP client used outside its owning context");
    }
    (co_await this_task::cancellation()).throw_if_cancelled();
    const auto target = http_url::parse_url(url);
    const bool keep_alive = outgoing.keep_alive;
    http_url::prepare_url_request(target, outgoing);
    if (state_->options->version == protocol::http1)
    {
        outgoing.keep_alive = keep_alive;
        outgoing.headers.push_back({"Host", target.authority});
    }
    auto job = std::make_shared<pool_request>(state_->io, std::move(outgoing));
    auto pool = state_->acquire(target);
    pool->jobs.push_back(job);
    ++pool->issued;
    pool->notify();
    try
    {
        if (auto result = co_await job->reply.receive())
        {
            co_return std::move(*result);
        }
    }
    catch (...)
    {
        job->abandoned = true;
        if (std::none_of(
                pool->jobs.begin(),
                pool->jobs.end(),
                [](const auto& call) { return !call->abandoned && !call->done; }
            ))
        {
            pool->cancel();
        }
        throw;
    }
    if (job->failure)
    {
        std::rethrow_exception(job->failure);
    }
    throw std::system_error(std::make_error_code(std::errc::operation_canceled));
}

task<response> client::get(std::string url)
{
    return fetch(std::move(url), url_calls::get_request());
}

task<response> client::post(std::string url, std::string body, std::string type)
{
    return fetch(std::move(url), url_calls::post_request(std::move(body), std::move(type)));
}

inline namespace url_client
{
task<response> async_fetch(protocol version, std::string url, request outgoing)
{
    switch (version)
    {
#ifdef PACE_HAS_HTTP1
        case protocol::http1:
            co_return co_await http::async_fetch(this_context(), std::move(url), std::move(outgoing));
#endif
#ifdef PACE_HAS_HTTP2
        case protocol::http2:
            co_return co_await http2::async_fetch(this_context(), std::move(url), std::move(outgoing));
#endif
#ifdef PACE_HAS_HTTP3
        case protocol::http3:
            co_return co_await http3::async_fetch(this_context(), std::move(url), std::move(outgoing));
#endif
        default:
            throw std::system_error(std::make_error_code(std::errc::not_supported), "HTTP protocol unavailable");
    }
}

task<response> async_get(protocol version, std::string url)
{
    return async_fetch(version, std::move(url), url_calls::get_request());
}

task<response> async_post(protocol version, std::string url, std::string body, std::string type)
{
    return async_fetch(version, std::move(url), url_calls::post_request(std::move(body), std::move(type)));
}

response fetch(protocol version, std::string url, request outgoing, blocking_options wait)
{
    return blocking_call(
        [&](io_context&) { return async_fetch(version, std::move(url), std::move(outgoing)); },
        std::move(wait)
    );
}

response get(protocol version, std::string url, blocking_options wait)
{
    return fetch(version, std::move(url), url_calls::get_request(), std::move(wait));
}

response post(protocol version, std::string url, std::string body, std::string type, blocking_options wait)
{
    return fetch(version, std::move(url), url_calls::post_request(std::move(body), std::move(type)), std::move(wait));
}
} // namespace url_client
} // namespace pace::http
