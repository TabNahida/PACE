#pragma once

#include <pace/gateway/services.hpp>
#include "http/url.hpp"

#include <variant>

#ifdef PACE_HAS_HTTP2
#include "http2/pool.hpp"
#endif
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#endif

namespace pace::http
{
enum class upstream_protocol
{
    http1,
    http2,
    http3
};

struct upstream_destination : http_url::destination
{
    upstream_protocol protocol = upstream_protocol::http1;
};

upstream_destination parse_upstream(std::string_view url, const proxy_options& options);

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

struct upstream_session
{
    explicit upstream_session(multiplex_transport value);

    multiplex_transport transport;
    std::size_t active = 0;
    deadline::clock::time_point last_used = deadline::clock::now();
    bool retired = false;

    bool reusable() const;
    std::size_t capacity() const;
    bool extended_connect() const;
    task<void> wait_for_settings();
    task<response> send(const request& req);
    task<response> send(
        const request& req,
        std::function<task<std::string>()> upload,
        std::function<task<void>(const response&, body_reader&)> receive,
        std::function<header_map()> trailers,
        std::optional<std::size_t> content_length
    );
    task<std::pair<response, std::optional<tunnel>>> open_tunnel(const request& req);
};

struct upstream_pool
{
    std::vector<std::shared_ptr<upstream_session>> sessions;
    std::list<channel<bool>*> waiting;
    bool connecting = false;

    void prune(const proxy_options& options);
    task<std::shared_ptr<upstream_session>> acquire(
        const proxy_options& options,
        std::function<task<std::shared_ptr<upstream_session>>()> dial
    );
};
#endif
} // namespace pace::http
