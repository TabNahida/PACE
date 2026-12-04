#pragma once
#include <pace/http_client/client.hpp>
#include "http/url.hpp"
#include "http3/pool.hpp"

#include <map>
#include <mutex>

namespace pace::http
{
struct service_route
{
    http_url::destination endpoint;
    std::vector<std::byte> ech;
    std::string alt_used;
    std::vector<std::string> hints;
    bool require_ech = false;
    bool h3 = true;
    bool h2 = false;
    bool h1 = false;
};

class upgrade_cache
{
public:
    using clock = std::chrono::steady_clock;
    using origin = std::pair<std::string, std::uint16_t>;

    static std::shared_ptr<upgrade_cache> get(io_context& io);
    static origin key(const http_url::destination& url);
    static origin endpoint_key(const http_url::destination& url);

    std::vector<service_route> alternatives(const origin& name);
    bool broken(const origin& name);
    void failed(const origin& name, std::chrono::milliseconds base);
    void succeeded(const origin& name);
    void network_changed();
    bool suppressed(const origin& name, const origin& endpoint);
    void misdirected(const origin& name, const origin& endpoint, std::chrono::milliseconds delay);
    void observe(const http_url::destination& url, const header_map& headers);

private:
    struct alternative
    {
        service_route service;
        clock::time_point expires;
        bool persist = false;
    };

    struct entry
    {
        std::vector<alternative> services;
        std::map<origin, clock::time_point> suppressed;
        clock::time_point broken_until{};
        unsigned failures = 0;
    };

    std::mutex mutex_;
    std::map<origin, entry> entries_;

    entry& insert(const origin& name);
};

struct https_routes
{
    std::vector<service_route> services;
    bool require_ech = false;
};

task<https_routes> discover_routes(io_context&, const http_url::destination&, const pool_options&);
tls::config quic_trust(const pool_options& options, std::span<const std::byte> ech = {});
task<quic::connection> connect_service(
    io_context&,
    const http_url::destination&,
    const service_route&,
    const tls::config&,
    const pool_options&
);

#if defined(PACE_HAS_TLS) && (defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2))
struct pool_connection;

struct connection_choice
{
    struct h3_connection
    {
        http3::ready_transport transport;
        service_route route;
    };

    std::optional<h3_connection> quic;
    bool reuse_tcp = false;
    std::optional<tls::stream> tcp;
};

task<connection_choice> race_transports(
    io_context&,
    const http_url::destination&,
    const pool_options&,
    upgrade_cache&,
    const std::weak_ptr<pool_connection>&,
    const https_routes&,
    task<tls::stream>&,
    bool probe
);
#endif
} // namespace pace::http
