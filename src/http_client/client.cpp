#include <pace/http/url_calls.hpp>
#include <pace/http_client/client.hpp>
#include <pace/net/relay.hpp>
#include "http/pool.hpp"
#include "http/url.hpp"
#include "net/socket_ops.hpp"
#include "runtime/owned_wait.hpp"
#ifdef PACE_HAS_HTTP1
#include "http1/client_access.hpp"
#endif
#include "tls/protocol_driver.hpp"
#ifdef PACE_HAS_DNS
#include "dns/happy_eyeballs.hpp"
#endif
#ifdef PACE_HAS_HTTP2
#include "http2/pool.hpp"
#endif
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#include "http_client/upgrade.hpp"
#endif
#ifdef PACE_HAS_PROXY
#include "proxy/environment.hpp"
#include "proxy/http_forward.hpp"
#endif

#include <map>
#include <ranges>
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

struct client_connection : pool_connection
{
    using pool_connection::pool_connection;

    bool selecting_transport = false;
    bool http3 = false;
    bool retry_over_tcp = false;
    bool tcp_only = false;
    bool default_route = false;
    bool probing = false;
    std::string alternative;
#ifdef PACE_HAS_HTTP3
    std::optional<upgrade_cache::origin> endpoint;
    upgrade_cache::clock::time_point next_probe{};
#endif
};

bool permits_http2_upgrade(const pool_options& options)
{
#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
    return options.version == protocol::http1
           && (options.upgrades == upgrade_policy::http2 || options.upgrades == upgrade_policy::any);
#else
    (void)options;
    return false;
#endif
}

#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP3)
bool replayable(std::string_view method) noexcept
{
    return method == "GET" || method == "HEAD" || method == "PUT" || method == "DELETE" || method == "OPTIONS"
           || method == "TRACE";
}

#endif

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

task<void> wait_idle(pool_connection& pool, native_socket_type socket)
{
    pool.wake = [&io = pool.io, socket] { io.cancel(socket); };
    try
    {
        co_await owned_wait(pool.io.wait_readable(socket));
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
        co_await wait_idle(pool, stream.native_handle());
    }
    co_return false;
}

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

#ifdef PACE_HAS_TLS
task<bool> wait_for_job(pool_connection& pool, tls::stream& stream)
{
    return wait_for_tunnel_job(pool, stream);
}
#endif

#ifdef PACE_HAS_PROXY
task<bool> wait_for_job(pool_connection& pool, proxy::stream& stream)
{
    return wait_for_tunnel_job(pool, stream);
}
#endif

template <class Transport>
task<void> drive_http1(
    pool_connection& pool,
    Transport transport,
    const pool_options& options,
    [[maybe_unused]] bool tunneled = false
)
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
    http1::basic_connection<Transport> connection(
        std::move(transport),
        options.h1,
        {.close_policy = options.h1_close_policy, .close_linger = options.h1_close_linger}
    );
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
        response reply{.body = {}, .content_type = {}};
        std::exception_ptr failure;
        try
        {
            co_await http1::client_access::send(connection, job->outgoing, reply, response_started);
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

#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2)
task<tcp::stream> connect_origin(io_context& io, const destination& url, [[maybe_unused]] const pool_options& options)
{
#ifdef PACE_HAS_DNS
    if (!url.numeric)
    {
        dns::resolver lookup(io, options.dns);
        auto connect = [&](std::string address)
        { return tcp::connect({std::move(address), url.port}, {.context = &io}); };
        co_return co_await dns::detail::connect_hostname<tcp::stream>(lookup, url.host, connect);
    }
#endif
    co_return co_await http_url::connect_url(io, url);
}

#ifdef PACE_HAS_TLS
void configure_alpn(tls::stream& transport, const pool_options& options, bool require_alpn)
{
    if (permits_http2_upgrade(options))
    {
        tls::detail::driver::set_client_alpn(transport, {"h2", "http/1.1"});
    }
    else if (
        require_alpn
#ifdef PACE_HAS_HTTP2
        || options.version == protocol::http1
#endif
    )
    {
        tls::detail::driver::set_client_alpn(transport, {options.version == protocol::http2 ? "h2" : "http/1.1"});
    }
}

task<tls::stream> connect_secure(
    io_context& io,
    const destination& url,
    const pool_options& options,
    [[maybe_unused]] const std::shared_ptr<const proxy::chain>& route
#ifdef PACE_HAS_HTTP3
    ,
    const service_route* service = nullptr,
    std::string_view address = {}
#endif
)
{
    std::optional<tls::config> defaults;
    if (!options.tls)
    {
        defaults.emplace();
    }
    const auto& trust = defaults ? *defaults : *options.tls;
    std::optional<tls::stream> secure;
#ifdef PACE_HAS_PROXY
    if (route)
    {
        auto tunnel = co_await route->connect({url.host, url.port});
        secure.emplace(std::move(tunnel), trust, std::span<const std::byte>{}, tls::role::client);
    }
    else
#endif
    {
#ifdef PACE_HAS_HTTP3
        if (service)
        {
            const tcp::endpoint peer{std::string(address), service->endpoint.port};
            auto socket = co_await tcp::connect(peer, {.context = &io});
            secure.emplace(std::move(socket), trust, tls::role::client);
        }
        else
#endif
        {
            auto socket = co_await connect_origin(io, url, options);
            secure.emplace(std::move(socket), trust, tls::role::client);
        }
    }
#ifdef PACE_HAS_HTTP3
    if (service)
    {
        if (service->h2 && service->h1)
        {
            tls::detail::driver::set_client_alpn(*secure, {"h2", "http/1.1"});
        }
        else
        {
            tls::detail::driver::set_client_alpn(*secure, {service->h2 ? "h2" : "http/1.1"});
        }
    }
    else
#endif
    {
        configure_alpn(*secure, options, route || defaults.has_value());
    }
    co_await secure->handshake(url.host);
#ifdef PACE_HAS_HTTP3
    if (service)
    {
        const auto alpn = secure->selected_protocol();
        if (!((service->h2 && alpn == "h2") || (service->h1 && (alpn.empty() || alpn == "http/1.1"))))
        {
            throw protocol_error("HTTPS service selected an incompatible TCP ALPN");
        }
    }
#endif
#ifdef PACE_HAS_HTTP2
    if (options.version == protocol::http2 && secure->selected_protocol() != "h2")
    {
        throw protocol_error("HTTP/2 requires negotiated ALPN h2");
    }
#endif
    co_return std::move(*secure);
}

#ifdef PACE_HAS_HTTP3
#ifdef PACE_HAS_DNS
task<tls::stream> connect_tcp_service(
    io_context& io,
    const destination& url,
    const pool_options& options,
    const std::shared_ptr<const proxy::chain>& proxy,
    const service_route& service
)
{
    dns::resolver lookup(io, options.dns);
    auto dial = [&](std::string address) -> task<tls::stream>
    { co_return co_await connect_secure(io, url, options, proxy, &service, address); };
    if (!service.hints.empty())
    {
        dns::detail::address_race<tls::stream, decltype(dial)>
            race(lookup, service.endpoint.host, dial, deadline::after(options.dns.timeout));
        for (const auto& address : service.hints)
        {
            race.queue(address, address.find(':') == std::string::npos ? 1 : 0);
        }
        co_return co_await with_task_group([&](task_group& group) { return race.run(group); });
    }
    co_return co_await dns::detail::connect_hostname<tls::stream>(lookup, service.endpoint.host, dial);
}
#endif

task<tls::stream> connect_discovered_tcp(
    io_context& io,
    const destination& url,
    const pool_options& options,
    const std::shared_ptr<const proxy::chain>& proxy,
    const https_routes& routes,
    [[maybe_unused]] bool default_route
)
{
    if (routes.require_ech)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "DNS HTTPS service requires ECH");
    }
#ifdef PACE_HAS_DNS
    const auto token = co_await this_task::cancellation();
    if (!default_route)
    {
        for (const auto& service : routes.services)
        {
            // The OpenSSL byte-stream client cannot offer DNS ECH.
            if (!service.require_ech && service.ech.empty() && (service.h1 || service.h2))
            {
                try
                {
                    co_return co_await connect_tcp_service(io, url, options, proxy, service);
                }
                catch (const std::system_error&) // includes protocol_error
                {
                    token.throw_if_cancelled();
                }
            }
        }
    }
#endif
    co_return co_await connect_secure(io, url, options, proxy);
}
#endif

#endif

#endif

#if defined(PACE_HAS_TLS) && (defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2))
task<void> drive_secure(
    pool_connection& pool,
    tls::stream transport,
    const pool_options& options,
    [[maybe_unused]] bool tunneled
)
{
    [[maybe_unused]] const bool upgrade = permits_http2_upgrade(options);

#ifdef PACE_HAS_PROXY
    if (tunneled)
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
            co_await http2::drive_pool(pool, http::tunnel::borrow(duplex), options.h2, scheme::https);
            co_return;
        }
#endif
#ifdef PACE_HAS_HTTP1
        co_await drive_http1(pool, std::move(transport), options, true);
        co_return;
#endif
    }
#endif
#ifdef PACE_HAS_HTTP2
    if (options.version == protocol::http2 || (upgrade && transport.selected_protocol() == "h2"))
    {
        pool.negotiating = false;
        pool.capacity = options.h2.max_concurrent_streams;
        pool.request_limit = options.h2.max_requests_per_connection;
        co_await http2::drive_pool(pool, std::move(transport), options.h2);
        co_return;
    }
#endif
    co_await drive_tcp(pool, std::move(transport), options);
}
#endif

task<void> connect_and_drive(
    client_connection& pool,
    const destination& url,
    const pool_options& options,
    [[maybe_unused]] const std::shared_ptr<const proxy::chain>& route,
    [[maybe_unused]] bool forward_http,
    [[maybe_unused]] const std::weak_ptr<pool_connection>& existing_tcp
)
{
#ifdef PACE_HAS_HTTP3
    if (options.version == protocol::http3)
    {
        if (!url.secure)
        {
            throw std::invalid_argument("HTTP/3 requires an https URL");
        }
#ifdef PACE_HAS_PROXY
        if (route)
        {
            const auto trust = quic_trust(options);
            co_await http3::drive_pool_proxied(
                pool,
                trust,
                options.http3_transport,
                {url.host, url.port},
                *route,
                options.h3
            );
            co_return;
        }
#endif
        const service_route service{url, {}, {}, {}};
        const auto trust = quic_trust(options);
        auto transport = co_await connect_service(pool.io, url, service, trust, options);
        co_await http3::drive_pool(pool, std::move(transport), options.h3);
        co_return;
    }
#endif
#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2)
    if (url.secure)
    {
#ifdef PACE_HAS_TLS
#ifdef PACE_HAS_HTTP3
        if (pool.selecting_transport)
        {
            auto cache = upgrade_cache::get(pool.io);
            auto routes = co_await discover_routes(pool.io, url, options);
            auto tcp = connect_discovered_tcp(pool.io, url, options, route, routes, pool.default_route);
            if (pool.tcp_only)
            {
                auto transport = co_await std::move(tcp);
                pool.selecting_transport = false;
                co_await drive_secure(pool, std::move(transport), options, false);
                co_return;
            }
            auto choice =
                co_await race_transports(pool.io, url, options, *cache, existing_tcp, routes, tcp, pool.probing);
            pool.selecting_transport = false;
            if (choice.quic)
            {
                pool.http3 = true;
                pool.probing = false;
                pool.endpoint = upgrade_cache::endpoint_key(choice.quic->route.endpoint);
                pool.alternative = std::move(choice.quic->route.alt_used);
                pool.negotiating = false;
                pool.capacity = options.h3.max_concurrent_streams;
                pool.request_limit = options.h3.max_requests_per_connection;
                for (const auto& job : pool.jobs)
                {
                    if (!pool.alternative.empty())
                    {
                        job->outgoing.headers.push_back({"alt-used", pool.alternative});
                    }
                }
                co_await http3::drive_pool(pool, std::move(choice.quic->transport), options.h3);
            }
            else if (choice.reuse_tcp)
            {
                pool.retry_over_tcp = true;
                pool.retire();
            }
            else if (choice.tcp)
            {
                co_await drive_secure(pool, std::move(*choice.tcp), options, false);
            }
            co_return;
        }
#endif
        auto transport = co_await connect_secure(pool.io, url, options, route);
        co_await drive_secure(pool, std::move(transport), options, static_cast<bool>(route));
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
            co_await http2::drive_pool(pool, http::tunnel::own(std::move(tunnel)), options.h2, scheme::http);
            co_return;
        }
#endif
#ifdef PACE_HAS_HTTP1
        co_await drive_http1(pool, std::move(tunnel), options);
        co_return;
#endif
    }
#endif
    auto transport = co_await connect_origin(pool.io, url, options);
    co_await drive_tcp(pool, std::move(transport), options);
#endif
}

task<void> run_connection(
    std::shared_ptr<client_connection> pool,
    destination url,
    std::shared_ptr<const pool_options> options,
    std::shared_ptr<const proxy::chain> route,
    bool forward_http,
    std::weak_ptr<pool_connection> existing_tcp
)
{
    std::exception_ptr failure;
    try
    {
        co_await task_access::bind(
            connect_and_drive(*pool, url, *options, route, forward_http, existing_tcp),
            pool->stop.token()
        );
        if (std::any_of(pool->jobs.begin(), pool->jobs.end(), [](const auto& job) { return !job->done; }))
        {
            throw protocol_error("connection closed before response");
        }
    }
    catch (...)
    {
        failure = std::current_exception();
    }
#ifdef PACE_HAS_HTTP3
    const bool failed_http3 = pool->http3 && failure && !pool->closing && !pool->stop.token().error();
    if (failed_http3)
    {
        upgrade_cache::get(pool->io)->failed(upgrade_cache::key(url), options->http3_retry_delay);
        pool->retry_over_tcp = true;
    }
#endif
    pool->retired = true;
    pool->wake = {};
    for (const auto& job : pool->jobs)
    {
        if (!job->done)
        {
#ifdef PACE_HAS_HTTP3
            if (failed_http3 && !job->abandoned
                && (!job->submitted || (!job->response_started && replayable(job->outgoing.method))))
            {
                job->reschedule = true;
            }
#endif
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
    std::multimap<origin, std::shared_ptr<client_connection>> connections;
    std::size_t streams = 1, requests = 1;
    bool upgrade;
    bool closed = false;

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
#ifdef PACE_HAS_HTTP3
        if (options->http3_race_delay.count() < 0 || options->http3_race_delay > std::chrono::hours(24)
            || options->http3_retry_delay.count() <= 0 || options->http3_retry_delay > std::chrono::hours(24)
            || !options->h3.max_concurrent_streams || !options->h3.max_requests_per_connection)
        {
            throw std::invalid_argument("invalid HTTP/3 pool limits");
        }
#endif
        if (!streams || !requests || (options->idle_timeout && options->idle_timeout->count() <= 0))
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
        if (options->idle_timeout)
        {
            pool.idle_timer = io.call_after(*options->idle_timeout, [this, &pool] { remove(pool); });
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
            if (auto key = proxy::environment_url({url.host, url.port}, url.secure ? "https" : "http"); !key.empty())
            {
                auto route = std::make_shared<proxy::chain>();
                route->append(key);
                return {std::move(key), std::move(route)};
            }
        }
#endif
        return {};
    }

    bool can_upgrade([[maybe_unused]] const destination& url, [[maybe_unused]] const selected_route& route) const
    {
#if defined(PACE_HAS_HTTP3) && defined(PACE_HAS_TLS)
        return url.secure && !route.proxy && options->version != protocol::http3
               && (options->upgrades == upgrade_policy::http3 || options->upgrades == upgrade_policy::any);
#else
        return false;
#endif
    }

    std::shared_ptr<client_connection> acquire(
        const destination& url,
        bool http1_fallback,
        bool tcp_fallback,
        [[maybe_unused]] bool default_route,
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
        bool discover = false;
        bool use_h3 = false;
        bool probe = false;
        std::vector<std::string> alternatives;
#ifndef PACE_HAS_HTTP3
        (void)tcp_fallback;
#else
        discover = can_upgrade(url, route);
        std::shared_ptr<upgrade_cache> cache;
        upgrade_cache::origin name;
        if (discover && !tcp_fallback && !http1_fallback)
        {
            cache = upgrade_cache::get(io);
            name = upgrade_cache::key(url);
            use_h3 = !cache->broken(name);
            for (const auto& service : cache->alternatives(name))
            {
                alternatives.push_back(service.alt_used);
            }
        }
#endif
        std::shared_ptr<client_connection> tcp;
        [[maybe_unused]] bool probing = false;
        for (auto it = first; it != last; ++it)
        {
            auto& pool = *it->second;
            pool.prune();
            if (pool.probing && !pool.retired)
            {
                probing = true;
                continue;
            }
            if (!pool.retired && pool.issued < pool.request_limit && pool.jobs.size() < pool.capacity
                && (!http1_fallback || !pool.negotiating || pool.jobs.empty()) && pool.default_route == default_route)
            {
                bool use_connection = use_h3;
#ifdef PACE_HAS_HTTP3
                if (cache && pool.endpoint && cache->suppressed(name, *pool.endpoint))
                {
                    use_connection = false;
                }
#endif
                if ((pool.selecting_transport && use_connection && !pool.tcp_only)
                    || (pool.http3 && use_connection
                        && (pool.alternative.empty()
                            || std::ranges::find(alternatives, pool.alternative) != alternatives.end())))
                {
                    return it->second;
                }
                if (!pool.http3 && !pool.selecting_transport && !tcp)
                {
                    tcp = it->second;
                }
            }
        }
        if (tcp && alternatives.empty())
        {
#ifdef PACE_HAS_HTTP3
#ifdef PACE_HAS_DNS
            const auto now = upgrade_cache::clock::now();
            probe = use_h3 && !probing && !url.numeric && tcp->next_probe <= now;
            if (probe)
            {
                tcp->next_probe = now + options->http3_retry_delay;
            }
#endif
#endif
            if (!probe)
            {
                return tcp;
            }
        }
        auto pool = std::make_shared<client_connection>(io);
        pool->selecting_transport = discover;
        pool->tcp_only = !use_h3 || (probing && !probe);
        pool->default_route = default_route;
        pool->probing = probe;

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
#ifdef PACE_HAS_HTTP3
        if (discover)
        {
            pool->capacity = std::min(pool->capacity, options->h3.max_concurrent_streams);
            pool->request_limit = std::min(pool->request_limit, options->h3.max_requests_per_connection);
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
            io.spawn(run_connection(pool, url, options, route.proxy, forward_http, tcp));
        }
        catch (...)
        {
            connections.erase(it);
            throw;
        }
        return probe ? tcp : pool;
    }
};

client::client(io_context& io, pool_options options)
    : state_(std::make_shared<impl>(io, std::move(options)))
{
}

client::~client()
{
    close();
}

client::client(client&& other) noexcept = default;

client& client::operator=(client&& other) noexcept
{
    if (this != &other)
    {
        close();
        state_ = std::move(other.state_);
    }
    return *this;
}

void client::close() noexcept
{
    if (!state_ || state_->closed)
    {
        return;
    }
    state_->closed = true;
    for (auto& entry : state_->connections)
    {
        entry.second->close();
        if (entry.second->probing)
        {
            entry.second->cancel();
        }
    }
}

bool client::is_open() const noexcept
{
    return state_ && !state_->closed;
}

task<response> client::fetch(std::string url, request outgoing)
{
    if (!state_ || state_->closed)
    {
        throw std::logic_error("HTTP client is closed");
    }
    if (io_context::current() != &state_->io)
    {
        throw std::logic_error("HTTP client used outside its owning context");
    }
    (co_await this_task::cancellation()).throw_if_cancelled();
    const auto target = http_url::parse_url(url);
    const auto route = state_->route_for(target);
    const bool keep_alive = outgoing.keep_alive;
    http_url::prepare_url_request(target, outgoing);
#ifdef PACE_HAS_HTTP3
    if (state_->can_upgrade(target, route))
    {
        outgoing.headers.erase_if([](const auto& field) { return ascii::iequals(field.name, "alt-used"); });
    }
#endif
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
    bool tcp_fallback = false;
    bool default_route = false;
    for (;;)
    {
        auto job = std::make_shared<pool_request>(state_->io, std::move(outgoing), target.authority);
        auto pool = state_->acquire(target, http1_fallback, tcp_fallback, default_route, route, forward_http);
        if (!pool->alternative.empty())
        {
            job->outgoing.headers.push_back({"alt-used", pool->alternative});
        }
        pool->jobs.push_back(job);
        pool->idle_timer.cancel();
        pool->idle_since.reset();
        ++pool->issued;
        pool->notify();
        try
        {
            if (auto result = co_await job->reply.receive())
            {
#ifdef PACE_HAS_HTTP3
                if (
                    state_->can_upgrade(target, route)
#ifdef PACE_HAS_TLS
                    && (pool->http3 || !state_->options->tls || !state_->options->tls->insecure_skip_verify)
#endif
                )
                {
                    auto cache = upgrade_cache::get(state_->io);
                    if (result->status == 421)
                    {
                        if (pool->endpoint)
                        {
                            cache->misdirected(
                                upgrade_cache::key(target),
                                *pool->endpoint,
                                state_->options->http3_retry_delay
                            );
                            pool->retire();
                            pool->notify();
                            if (!tcp_fallback && replayable(job->outgoing.method))
                            {
                                tcp_fallback = true;
                                default_route = true;
                                reassigned = true;
                                outgoing = std::move(job->outgoing);
                                outgoing.headers.erase_if([](const auto& field)
                                                          { return ascii::iequals(field.name, "alt-used"); });
                                continue;
                            }
                        }
                    }
                    else
                    {
                        cache->observe(target, result->headers);
                    }
                }
#endif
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
            if (!job->http1_fallback && !pool->retry_over_tcp && std::exchange(reassigned, true))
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
            if (pool->retry_over_tcp)
            {
                tcp_fallback = true;
                reassigned = true;
            }
            outgoing = std::move(job->outgoing);
#ifdef PACE_HAS_HTTP3
            if (pool->http3)
            {
                outgoing.headers.erase_if([](const auto& field) { return ascii::iequals(field.name, "alt-used"); });
            }
#endif
            continue;
        }
        if (job->failure)
        {
            std::rethrow_exception(job->failure);
        }
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
}

#ifdef PACE_HAS_HTTP3
void client::notify_network_change()
{
    if (!state_ || io_context::current() != &state_->io)
    {
        throw std::logic_error("HTTP client used outside its owning context");
    }
    upgrade_cache::get(state_->io)->network_changed();
}
#endif

task<response> client::get(std::string url)
{
    return fetch(std::move(url), detail::get_request());
}

task<response> client::post(std::string url, std::string body, std::string content_type)
{
    return fetch(std::move(url), detail::post_request(std::move(body), std::move(content_type)));
}

task<response> async_fetch(protocol version, std::string url, request outgoing)
{
    switch (version)
    {
#ifdef PACE_HAS_HTTP1
        case protocol::http1:
            co_return co_await http1::async_fetch(this_context(), std::move(url), std::move(outgoing));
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
    return async_fetch(version, std::move(url), detail::get_request());
}

task<response> async_post(protocol version, std::string url, std::string body, std::string content_type)
{
    return async_fetch(version, std::move(url), detail::post_request(std::move(body), std::move(content_type)));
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
    return fetch(version, std::move(url), detail::get_request(), std::move(wait));
}

response post(protocol version, std::string url, std::string body, std::string content_type, blocking_options wait)
{
    return fetch(
        version,
        std::move(url),
        detail::post_request(std::move(body), std::move(content_type)),
        std::move(wait)
    );
}

task<response> async_fetch(std::string url, request outgoing)
{
    return async_fetch(pool_options{}.version, std::move(url), std::move(outgoing));
}

task<response> async_get(std::string url)
{
    return async_get(pool_options{}.version, std::move(url));
}

task<response> async_post(std::string url, std::string body, std::string content_type)
{
    return async_post(pool_options{}.version, std::move(url), std::move(body), std::move(content_type));
}

response fetch(std::string url, request outgoing, blocking_options wait)
{
    return fetch(pool_options{}.version, std::move(url), std::move(outgoing), std::move(wait));
}

response get(std::string url, blocking_options wait)
{
    return get(pool_options{}.version, std::move(url), std::move(wait));
}

response post(std::string url, std::string body, std::string content_type, blocking_options wait)
{
    return post(pool_options{}.version, std::move(url), std::move(body), std::move(content_type), std::move(wait));
}
} // namespace pace::http
