#include "gateway/upstream.hpp"

#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>

#include <algorithm>
#include <string_view>
#include <vector>

namespace pace::gateway
{
using http::body_reader;
using http::header_map;
using http::request;
using http::response;
using http::response_head_handler;
using http::tunnel;
namespace http_url = http::http_url;

upstream_destination parse_upstream(std::string_view url, const reverse_proxy_options& options)
{
    if (url.find_first_of("?#") != std::string::npos)
    {
        throw std::invalid_argument("upstream base must not contain query/fragment");
    }
    auto protocol = upstream_protocol::http1;
    auto scheme = ascii::to_lower(std::string(url.substr(0, url.find("://"))));
    std::string normalized;
    if (scheme == "h2" || scheme == "h2c" || scheme == "h3")
    {
        if (!url.substr(scheme.size()).starts_with("://"))
        {
            throw std::invalid_argument("upstream requires an absolute URL");
        }
        protocol = scheme == "h3" ? upstream_protocol::http3 : upstream_protocol::http2;
        normalized = (scheme == "h2c" ? "http" : "https") + std::string(url.substr(scheme.size()));
        url = normalized;
    }
#ifndef PACE_HAS_HTTP2
    if (protocol == upstream_protocol::http2)
    {
        throw std::invalid_argument("HTTP/2 upstream requires the HTTP/2 module");
    }
#endif
#ifndef PACE_HAS_HTTP3
    if (protocol == upstream_protocol::http3)
    {
        throw std::invalid_argument("HTTP/3 upstream requires the HTTP/3 module");
    }
#endif
    if (protocol == upstream_protocol::http3 && options.upstream_proxy_protocol)
    {
        throw std::invalid_argument("HTTP/3 upstreams cannot carry a TCP PROXY header");
    }
    auto target = http_url::parse_url(url);
#ifndef PACE_HAS_TLS
    if (target.secure && protocol != upstream_protocol::http3)
    {
        throw std::invalid_argument("HTTPS upstream requires the TLS module");
    }
#endif
#ifndef PACE_HAS_DNS
    if (!target.numeric)
    {
        throw std::invalid_argument("hostname upstream requires the DNS module");
    }
#endif
    // The forwarded suffix supplies the separating slash on every exchange.
    if (target.target.ends_with('/'))
    {
        target.target.pop_back();
    }
    return {std::move(target), protocol};
}

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
namespace
{
template <class Client>
struct client_api;
#ifdef PACE_HAS_HTTP2
template <>
struct client_api<http2::connection> : http2::connection_access
{
    using stream = http::request_stream;
};
#endif
#ifdef PACE_HAS_HTTP3
template <>
struct client_api<http3::connection> : http3::connection_access
{
    using stream = http::request_stream;
};
#endif
} // namespace

upstream_session::upstream_session(multiplex_transport value, std::string name)
    : transport(std::move(value))
    , authority(std::move(name))
{
}

bool upstream_session::reusable() const
{
    return capacity().has_value();
}

std::optional<std::size_t> upstream_session::capacity() const
{
    return std::visit(
        []<class Client>(const Client& client) { return client_api<Client>::capacity(client); },
        transport
    );
}

bool upstream_session::extended_connect() const
{
    return std::visit(
        []<class Client>(const Client& client) { return client_api<Client>::extended_connect(client); },
        transport
    );
}

bool upstream_session::credit_limited() const noexcept
{
#ifdef PACE_HAS_HTTP3
    return std::holds_alternative<http3::connection>(transport);
#else
    return false;
#endif
}

void upstream_session::observe_capacity(const std::shared_ptr<pace::detail::reactor_signal>& signal)
{
#ifdef PACE_HAS_HTTP3
    if (auto* client = std::get_if<http3::connection>(&transport))
    {
        http3::connection_access::observe_capacity(
            *client,
            [observer = std::weak_ptr(signal)]
            {
                if (const auto current = observer.lock())
                {
                    current->notify();
                }
            }
        );
    }
#else
    (void)signal;
#endif
}

task<void> upstream_session::wait_for_settings()
{
    return std::visit([]<class Client>(Client& client) { return client_api<Client>::settings(client); }, transport);
}

task<response> upstream_session::send(const request& req, const response_head_handler& informational)
{
    return std::visit(
        [&]<class Client>(Client& client)
        {
            using stream = client_api<Client>::stream;
            return client.request(req, stream{{}, {}, {}, {}, informational});
        },
        transport
    );
}

task<response> upstream_session::send(
    const request& req,
    std::function<task<std::string>()> upload,
    std::function<task<void>(const response&, body_reader&)> receive,
    std::function<header_map()> trailers,
    std::optional<std::size_t> content_length,
    response_head_handler informational
)
{
    return std::visit(
        [&]<class Client>(Client& client)
        {
            using stream = client_api<Client>::stream;
            return client.request(
                req,
                stream{
                    std::move(upload),
                    std::move(receive),
                    content_length,
                    std::move(trailers),
                    std::move(informational)
                }
            );
        },
        transport
    );
}

task<std::pair<response, std::optional<tunnel>>> upstream_session::open_tunnel(
    const request& req,
    streamed_response_handler receive,
    response_head_handler informational
)
{
    return std::visit(
        [&]<class Client>(Client& client)
        { return client_api<Client>::open_tunnel(client, req, std::move(receive), std::move(informational)); },
        transport
    );
}

void upstream_pool::prune(const reverse_proxy_options& options)
{
    const auto now = deadline::clock::now();
    std::size_t idle = 0;
    std::erase_if(
        sessions,
        [&](const auto& session)
        {
            return !session->reusable()
                   || (session->active == 0
                       && (now - session->last_used >= options.idle_timeout || idle++ >= options.max_idle_connections));
        }
    );
}

bool upstream_pool::full_for(const reverse_proxy_options& options, std::string_view authority) const
{
    if (sessions.size() >= options.max_connections)
    {
        return true;
    }
    std::vector<std::string_view> authorities;
    for (const auto& session : sessions)
    {
        if (session->authority == authority)
        {
            return false;
        }
        if (std::ranges::find(authorities, session->authority) == authorities.end())
        {
            authorities.emplace_back(session->authority);
        }
    }
    return authorities.size() >= std::max<std::size_t>(1, options.max_idle_connections);
}

bool upstream_pool::evict_idle(std::string_view authority)
{
    auto oldest = sessions.end();
    for (auto it = sessions.begin(); it != sessions.end(); ++it)
    {
        if ((*it)->authority != authority && (*it)->active == 0
            && (oldest == sessions.end() || (*it)->last_used < (*oldest)->last_used))
        {
            oldest = it;
        }
    }
    if (oldest == sessions.end())
    {
        return false;
    }
    sessions.erase(oldest);
    return true;
}

bool upstream_pool::available(const reverse_proxy_options& options, std::string_view authority) const
{
    // An idle session of another authority gives way to a new one.
    return connecting || !full_for(options, authority)
           || std::ranges::any_of(
               sessions,
               [&](const auto& session)
               {
                   return session->authority == authority ? session->active < session->capacity().value_or(0)
                                                          : session->active == 0;
               }
           );
}

bool upstream_pool::can_wait_for_credit(std::string_view authority) const
{
    return std::ranges::any_of(
        sessions,
        [&](const auto& session) { return session->authority == authority && session->credit_limited(); }
    );
}

void upstream_pool::notify()
{
    if (capacity_changed)
    {
        capacity_changed->notify();
    }
}

task<std::shared_ptr<upstream_session>> upstream_pool::acquire(
    const reverse_proxy_options& options,
    std::string authority,
    std::function<task<std::shared_ptr<upstream_session>>()> dial,
    bool wait_for_credit,
    deadline expires
)
{
    if (!capacity_changed)
    {
        capacity_changed = std::make_shared<pace::detail::reactor_signal>(this_context());
    }
    bool dialed = false;
    while (!expires.expired())
    {
        prune(options);
        for (const auto& session : sessions)
        {
            if (session->authority == authority && session->active < session->capacity().value_or(0))
            {
                co_return session;
            }
        }
        if (connecting)
        {
            co_await capacity_changed->wait(expires.time());
            continue;
        }
        // A full pool makes room by closing the least recently used idle sessions of other authorities.
        while (!dialed && full_for(options, authority) && evict_idle(authority))
        {
        }
        if (dialed || full_for(options, authority))
        {
            if (!wait_for_credit || !can_wait_for_credit(authority))
            {
                co_return nullptr;
            }
            co_await capacity_changed->wait(expires.time());
            continue;
        }
        connecting = true;

        struct finish_dial
        {
            upstream_pool& pool;

            explicit finish_dial(upstream_pool& pool)
                : pool(pool)
            {
            }

            finish_dial(const finish_dial&) = delete;
            finish_dial& operator=(const finish_dial&) = delete;

            ~finish_dial()
            {
                pool.connecting = false;
                pool.notify();
            }
        } guard{*this};

        auto dialing = dial();
        auto session = co_await with_deadline(expires, std::move(dialing));
        if (session->credit_limited())
        {
            session->observe_capacity(capacity_changed);
        }
        sessions.push_back(session);
        if (session->capacity().value_or(0))
        {
            co_return session;
        }
        if (!session->credit_limited())
        {
            co_return nullptr;
        }
        dialed = true;
    }
    co_return nullptr;
}
#endif
} // namespace pace::gateway
