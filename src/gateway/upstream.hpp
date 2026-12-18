#pragma once

#include <pace/gateway/services.hpp>
#include <pace/http/body.hpp>
#include "http/url.hpp"
#include "runtime/reactor_signal.hpp"

#include <variant>

#ifdef PACE_HAS_HTTP2
#include "http2/pool.hpp"
#endif
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#endif

namespace pace::gateway
{
using http::body_reader;
using http::header_map;
using http::request;
using http::response;
using http::response_head_handler;
using http::streamed_response_handler;
using http::tunnel;
namespace http_url = http::http_url;

struct upstream_destination : http_url::destination
{
    upstream_protocol protocol = upstream_protocol::http1;
};

upstream_destination parse_upstream(std::string_view url, const reverse_proxy_options& options);

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
using multiplex_transport = std::variant<
#ifdef PACE_HAS_HTTP2
    http2::connection
#endif
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_HTTP3)
    ,
#endif
#ifdef PACE_HAS_HTTP3
    http3::connection
#endif
    >;

struct session_key
{
    std::string_view authority;
    std::string_view scope;
    bool operator==(const session_key&) const = default;
};

struct upstream_session
{
    upstream_session(multiplex_transport value, std::string name);

    multiplex_transport transport;
    // The :authority of every request on the session: the upstream's, or a client's with preserve_host.
    std::string authority, scope;

    session_key key() const noexcept
    {
        return {authority, scope};
    }

    std::size_t active = 0;
    deadline::clock::time_point last_used = deadline::clock::now();

    bool reusable() const;
    std::optional<std::size_t> capacity() const;
    bool extended_connect() const;
    bool credit_limited() const noexcept;
    void observe_capacity(const std::shared_ptr<pace::detail::reactor_signal>& signal);
    task<void> wait_for_settings();
    task<response> send(const request& req, const response_head_handler& informational);
    task<response> send(
        const request& req,
        std::function<task<std::string>()> upload,
        std::function<task<void>(const response&, body_reader&)> receive,
        std::function<header_map()> trailers,
        std::optional<std::size_t> content_length,
        response_head_handler informational
    );
    task<std::pair<response, std::optional<tunnel>>> open_tunnel(
        const request& req,
        streamed_response_handler receive,
        response_head_handler informational
    );
};

struct upstream_pool
{
    std::vector<std::shared_ptr<upstream_session>> sessions;
    std::shared_ptr<pace::detail::reactor_signal> capacity_changed;
    bool connecting = false;

    // Sessions serve the requests of one key each; see upstream_session::key. At most
    // max(1, max_idle_connections) keys hold sessions at once.
    void prune(const reverse_proxy_options& options);
    // Whether a new session for `key` would pass max_connections or the bound on keys.
    bool full_for(const reverse_proxy_options& options, session_key key) const;
    // Closes the idle session of another key that was used longest ago; false when there is none.
    bool evict_idle(session_key key);
    bool available(const reverse_proxy_options& options, session_key key) const;
    bool can_wait_for_credit(session_key key) const;
    void notify();
    task<std::shared_ptr<upstream_session>> acquire(
        const reverse_proxy_options& options,
        session_key key,
        std::function<task<std::shared_ptr<upstream_session>>()> dial,
        bool wait_for_credit,
        deadline expires
    );
};
#endif
} // namespace pace::gateway
