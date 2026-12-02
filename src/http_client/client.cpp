#include <pace/http/url_calls.hpp>
#include <pace/http_client/client.hpp>
#include <pace/net/relay.hpp>
#include "http/pool.hpp"
#include "http/url.hpp"
#include "net/socket_ops.hpp"
#ifdef PACE_HAS_HTTP1
#include "http1/client_access.hpp"
#endif
#include "tls/protocol_driver.hpp"
#ifdef PACE_HAS_HTTP2
#include "http2/pool.hpp"
#endif
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#endif
#ifdef PACE_HAS_PROXY
#include "proxy/environment.hpp"
#include "proxy/http_forward.hpp"
#endif

#include <map>
#include <tuple>

namespace pace::proxy
{
class chain;
} // namespace pace::proxy

namespace pace::http
{
namespace
{
using http_url::destination;

struct selected_route
{
    std::string key;
    std::shared_ptr<const proxy::chain> proxy;
};

bool permits_http2_upgrade(const pool_options& options)
{
#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
    return options.version == protocol::http1 && options.auto_upgrade && options.auto_upgrade_http2;
#else
    (void)options;
    return false;
#endif
}

#ifdef PACE_HAS_HTTP1
bool peer_input(tcp::stream& stream)
{
    char byte = 0;
    for (;;)
    {
        if (::recv(stream.native_handle(), &byte, 1, MSG_PEEK) >= 0)
        {
            return true;
        }
        const auto error = net::last_socket_error();
        if (!net::interrupted(error))
        {
            return !net::would_block(error);
        }
    }
}

task<void> wait_idle(pool_connection& pool, native_socket_type socket, bool writing)
{
    pool.wake = [&io = pool.io, socket] { io.cancel(socket); };
    try
    {
        if (writing)
        {
            co_await pool.io.wait_ready(socket);
        }
        else
        {
            co_await pool.io.wait_readable(socket);
        }
    }
    catch (const std::system_error& error)
    {
        pool.wake = {};
        if (pool.io.stopped() || (!pool.closing && pool.jobs.empty()) || error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
    pool.wake = {};
}

task<bool> wait_for_job(pool_connection& pool, tcp::stream& stream)
{
    while (!peer_input(stream))
    {
        if (pool.closing || !pool.jobs.empty())
        {
            co_return true;
        }
        co_await wait_idle(pool, stream.native_handle(), false);
    }
    co_return false;
}

#ifdef PACE_HAS_TLS
task<bool> wait_for_job(pool_connection& pool, tls::stream& stream)
{
    tls::tls_driver driver(stream);
    std::array<char, 1> byte{};
    for (;;)
    {
        try
        {
            driver.progress();
            if (driver.read(byte))
            {
                co_return false;
            }
        }
        catch (const std::system_error&)
        {
            co_return false;
        }
        if (pool.closing || (!pool.jobs.empty() && driver.drained()))
        {
            co_return true;
        }
        co_await wait_idle(pool, driver.native_handle(), driver.write_wait());
    }
}
#endif

template <class Transport>
task<bool> wait_for_tunnel_job(pool_connection& pool, Transport& stream)
{
    auto parent = co_await this_task::cancellation();
    cancellation_source assigned(parent.expires());
    assigned.link(parent);
    const reset_pool_wake clear(pool);
    pool.wake = [&] { assigned.request_cancellation(); };
    std::array<std::byte, 1> byte{};
    try
    {
        decltype(auto) transport = relay_access::endpoint(stream);
        // Any application bytes or EOF while idle make the connection unsuitable for reuse.
        (void)co_await task_access::settle(task_access::bind(transport.read_some(byte), assigned.token()));
    }
    catch (const std::system_error& error)
    {
        if (!parent.error() && assigned.token().error() && error.code() == std::errc::operation_canceled
            && stream.is_open())
        {
            co_return true;
        }
    }
    co_return false;
}

#ifdef PACE_HAS_PROXY
task<bool> wait_for_job(pool_connection& pool, proxy::stream& stream)
{
    return wait_for_tunnel_job(pool, stream);
}
#endif

bool replayable(std::string_view method) noexcept
{
    return method == "GET" || method == "HEAD" || method == "PUT" || method == "DELETE" || method == "OPTIONS"
           || method == "TRACE";
}

template <class Transport>
task<void> drive_http1(pool_connection& pool, Transport transport, const pool_options& options, bool tunneled = false)
{
    if (std::exchange(pool.negotiating, false))
    {
        pool.prune();
        for (auto it = std::next(pool.jobs.begin(), pool.jobs.empty() ? 0 : 1); it != pool.jobs.end(); ++it)
        {
            (*it)->http1_fallback = true;
            (*it)->reschedule = true;
            (*it)->fail({});
        }
    }
    pool.serial_http1 = true;
    pool.capacity = 1;
    pool.request_limit = options.h1.max_requests_per_connection;
    basic_client<Transport> connection(std::move(transport), options.h1, options.close);
    bool reused = false;
    while (connection.is_open())
    {
        pool.refresh();
        if (pool.closing || pool.retired)
        {
            co_await connection.transport().close_gracefully();
            break;
        }
        if (pool.jobs.empty())
        {
            auto waiting = tunneled ? wait_for_tunnel_job(pool, connection.transport())
                                    : wait_for_job(pool, connection.transport());
            if (!co_await std::move(waiting))
            {
                pool.retire();
                break;
            }
            continue;
        }
        const auto job = pool.jobs.front();
        job->outgoing.headers.push_back({"Host", job->authority});
        job->submitted = true;
        bool response_started = false;
        response reply;
        std::exception_ptr failure;
        try
        {
            reply = co_await http1_client_access::send(connection, job->outgoing, response_started);
        }
        catch (const protocol_error&)
        {
            failure = std::current_exception();
        }
        catch (const std::system_error& error)
        {
            if (error.code() == std::errc::operation_canceled || error.code() == std::errc::timed_out)
            {
                throw;
            }
            failure = std::current_exception();
        }
        if (failure)
        {
            if (!reused || response_started || !replayable(job->outgoing.method) || job->abandoned)
            {
                std::rethrow_exception(failure);
            }
            pool.retire();
            job->outgoing.headers.erase_if([](const auto& field) { return ascii::iequals(field.name, "Host"); });
            job->reschedule = true;
            job->fail(std::move(failure));
            break;
        }
        reused = true;
        if (!connection.is_open() || pool.retired)
        {
            pool.retire();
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

task<void> connect_and_drive(
    pool_connection& pool,
    const destination& url,
    const pool_options& options,
    [[maybe_unused]] const std::shared_ptr<const proxy::chain>& route,
    [[maybe_unused]] bool forward_http
)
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
#ifdef PACE_HAS_PROXY
        if (route)
        {
            co_await http3::drive_pool_proxied(pool, trust, {url.host, url.port}, *route, options.h3);
            co_return;
        }
#endif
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
        }
        const auto& trust = defaults ? *defaults : *options.tls_config;
        std::optional<tls::stream> secure;
#ifdef PACE_HAS_PROXY
        if (route)
        {
            auto tunnel = co_await route->connect({url.host, url.port});
            secure.emplace(std::move(tunnel), trust);
        }
        else
#endif
        {
            secure.emplace(co_await http_url::connect_url(pool.io, url), trust);
        }
        auto& transport = *secure;
        const bool upgrade = permits_http2_upgrade(options);
        if (upgrade)
        {
            tls::tls_driver::set_client_alpn(transport, {"h2", "http/1.1"});
        }
        else if (
            route || defaults
#ifdef PACE_HAS_HTTP2
            || options.version == protocol::http1
#endif
        )
        {
            tls::tls_driver::set_client_alpn(transport, {options.version == protocol::http2 ? "h2" : "http/1.1"});
        }
        co_await transport.handshake(url.host);
#ifdef PACE_HAS_PROXY
        if (route)
        {
#ifdef PACE_HAS_HTTP2
            if (options.version == protocol::http2 || (upgrade && transport.selected_protocol() == "h2"))
            {
                if (transport.selected_protocol() != "h2")
                {
                    throw protocol_error("HTTP/2 requires negotiated ALPN h2");
                }
                pool.negotiating = false;
                pool.capacity = options.h2.max_concurrent_streams;
                pool.request_limit = options.h2.max_requests_per_connection;
                auto duplex = relay_access::endpoint(transport);
                co_await http2::drive_pool(pool, http::tunnel(duplex), options.h2, true);
                co_return;
            }
#endif
#ifdef PACE_HAS_HTTP1
            co_await drive_http1(pool, std::move(transport), options, true);
            co_return;
#endif
        }
#endif
#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP2)
        if (upgrade && transport.selected_protocol() == "h2")
        {
            pool.negotiating = false;
            pool.capacity = options.h2.max_concurrent_streams;
            pool.request_limit = options.h2.max_requests_per_connection;
            co_await http2::drive_pool(pool, std::move(transport), options.h2);
            co_return;
        }
#endif
        co_await drive_tcp(pool, std::move(transport), options);
        co_return;
#else
        throw std::system_error(std::make_error_code(std::errc::not_supported), "HTTPS requires TLS support");
#endif
    }
#ifdef PACE_HAS_PROXY
    if (route)
    {
#ifdef PACE_HAS_HTTP1
        if (forward_http)
        {
            co_await drive_http1(pool, co_await proxy::http_forward::connect(*route), options);
            co_return;
        }
#endif
        auto tunnel = co_await route->connect({url.host, url.port});
#ifdef PACE_HAS_HTTP2
        if (options.version == protocol::http2)
        {
            co_await http2::drive_pool(pool, http::tunnel::own(std::move(tunnel)), options.h2, false);
            co_return;
        }
#endif
#ifdef PACE_HAS_HTTP1
        co_await drive_http1(pool, std::move(tunnel), options);
        co_return;
#endif
    }
#endif
    co_await drive_tcp(pool, co_await http_url::connect_url(pool.io, url), options);
#endif
}

task<void> run_connection(
    std::shared_ptr<pool_connection> pool,
    destination url,
    std::shared_ptr<const pool_options> options,
    std::shared_ptr<const proxy::chain> route,
    bool forward_http
)
{
    std::exception_ptr failure;
    try
    {
        co_await task_access::bind(connect_and_drive(*pool, url, *options, route, forward_http), pool->stop.token());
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
            job->fail(failure);
        }
    }
    pool->jobs.clear();
    pool->refresh();
}

} // namespace

struct client::impl : std::enable_shared_from_this<client::impl>
{
    io_context& io;
    std::shared_ptr<const pool_options> options;
    using origin = std::tuple<bool, std::string, std::uint16_t, std::string>;
    std::multimap<origin, std::shared_ptr<pool_connection>> connections;
    std::size_t streams = 1, requests = 1;
    bool upgrade;

    impl(io_context& context, pool_options settings)
        : io(context)
        , options(std::make_shared<pool_options>(std::move(settings)))
        , upgrade(permits_http2_upgrade(*options))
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
#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP2)
        if (upgrade && (!options->h2.max_concurrent_streams || !options->h2.max_requests_per_connection))
        {
            throw std::invalid_argument("invalid HTTP/2 pool limits");
        }
#endif
        if (!streams || !requests || options->idle_timeout.count() < 0)
        {
            throw std::invalid_argument("invalid HTTP pool limits");
        }
    }

    void remove(pool_connection& pool)
    {
        pool.close();
        std::erase_if(connections, [&](const auto& entry) { return entry.second.get() == &pool; });
    }

    void set_idle(pool_connection& pool)
    {
        if (pool.retired || pool.issued >= pool.request_limit || !options->max_idle_connections)
        {
            remove(pool);
            return;
        }
        if (pool.idle_since)
        {
            return;
        }
        pool.idle_since = std::chrono::steady_clock::now();
        if (options->idle_timeout.count())
        {
            pool.idle_timer = io.call_after(options->idle_timeout, [this, &pool] { remove(pool); });
        }
        std::size_t idle_count = 0;
        auto* oldest = &pool;
        for (const auto& [key, entry] : connections)
        {
            if (entry->idle_since)
            {
                ++idle_count;
                if (entry->idle_since < oldest->idle_since)
                {
                    oldest = entry.get();
                }
            }
        }
        if (idle_count > options->max_idle_connections)
        {
            remove(*oldest);
        }
    }

    selected_route route_for([[maybe_unused]] const destination& url) const
    {
#ifdef PACE_HAS_PROXY
        if (options->proxy)
        {
            if (options->proxy->empty())
            {
                return {};
            }
            return {{}, std::shared_ptr<const proxy::chain>(options, &*options->proxy)};
        }
        if (options->use_environment_proxy)
        {
            if (auto key = proxy::environment_url({url.host, url.port}, url.secure); !key.empty())
            {
                auto route = std::make_shared<proxy::chain>();
                route->append(key);
                return {std::move(key), std::move(route)};
            }
        }
#endif
        return {};
    }

    std::shared_ptr<pool_connection> acquire(
        const destination& url,
        bool http1_fallback,
        const selected_route& route,
        bool forward_http
    )
    {
        auto host = ascii::to_lower(url.host);
        if (host.find(':') != std::string::npos)
        {
            const auto address = net::parse_socket_address(host, url.port, address_family::ipv6);
            host = net::socket_endpoint<tcp::endpoint>(address.data(), address.length).address;
        }
        const origin
            key{url.secure, forward_http ? std::string{} : std::move(host), forward_http ? 0 : url.port, route.key};
        auto [first, last] = connections.equal_range(key);
        for (auto it = first; it != last; ++it)
        {
            auto& pool = *it->second;
            pool.prune();
            if (!pool.retired && pool.issued < pool.request_limit && pool.jobs.size() < pool.capacity
                && (!http1_fallback || !pool.negotiating || pool.jobs.empty()))
            {
                return it->second;
            }
        }
        auto pool = std::make_shared<pool_connection>(io);
        pool->capacity = streams;
        pool->request_limit = requests;
#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP2)
        if (upgrade && url.secure)
        {
            pool->negotiating = true;
            pool->capacity = http1_fallback ? 1 : options->h2.max_concurrent_streams;
            pool->request_limit = std::min(requests, options->h2.max_requests_per_connection);
        }
#endif
        pool->on_idle = [owner = weak_from_this()](pool_connection& idle)
        {
            if (auto self = owner.lock())
            {
                self->set_idle(idle);
            }
        };
        auto it = connections.emplace(key, pool);
        try
        {
            io.spawn(run_connection(pool, url, options, route.proxy, forward_http));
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
    : state_(std::make_shared<impl>(io, std::move(options)))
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
    const auto route = state_->route_for(target);
    const bool keep_alive = outgoing.keep_alive;
    http_url::prepare_url_request(target, outgoing);
    outgoing.keep_alive = keep_alive;
    bool forward_http = false;
#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_HTTP1)
    forward_http = !target.secure && state_->options->version == protocol::http1 && route.proxy
                   && proxy::http_forward::available(*route.proxy);
    if (forward_http)
    {
        proxy::http_forward::prepare(*route.proxy, target, outgoing);
    }
#endif
    bool reassigned = false;
    bool http1_fallback = false;
    for (;;)
    {
        auto job = std::make_shared<pool_request>(state_->io, std::move(outgoing), target.authority);
        auto pool = state_->acquire(target, http1_fallback, route, forward_http);
        pool->jobs.push_back(job);
        pool->idle_timer.cancel();
        pool->idle_since.reset();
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
            const bool exchanging_http1 = pool->serial_http1 && job->submitted && !job->done;
            const bool unused_connection = !pool->wake
                                           && std::none_of(
                                               pool->jobs.begin(),
                                               pool->jobs.end(),
                                               [](const auto& call) { return !call->done && !call->abandoned; }
                                           );
            if (exchanging_http1 || unused_connection)
            {
                pool->cancel();
            }
            else
            {
                pool->notify();
            }
            throw;
        }
        if (job->reschedule)
        {
            if (!job->http1_fallback && std::exchange(reassigned, true))
            {
                if (job->failure)
                {
                    std::rethrow_exception(job->failure);
                }
                throw protocol_error("HTTP connection retired before request submission");
            }
            if (job->submitted)
            {
                pool->retire();
            }
            http1_fallback = http1_fallback || job->http1_fallback;
            outgoing = std::move(job->outgoing);
            continue;
        }
        if (job->failure)
        {
            std::rethrow_exception(job->failure);
        }
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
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
