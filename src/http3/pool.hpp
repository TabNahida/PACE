#pragma once
#include <pace/http3/protocol.hpp>
#include "http/pool.hpp"
#include "http/url.hpp"

#include <array>
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif

namespace pace::http3
{
struct connection_access
{
    static task<void> settings(connection& client);
    static std::optional<std::size_t> capacity(const connection& client) noexcept;
    static void observe_capacity(connection& client, std::function<void()> observer);
    static bool extended_connect(const connection& client) noexcept;
    static task<std::pair<http::response, std::optional<http::tunnel>>> open_tunnel(
        connection& client,
        http::request request,
        http::streamed_response_handler receive,
        http::response_head_handler informational
    );
};

using control_streams = std::array<quic::stream, 3>;

struct ready_transport
{
    transport_connection connection;
    control_streams control;
};

task<ready_transport> open_control_streams(transport_connection transport, deadline expires);
task<void> drive_pool(http::pool_connection& pool, ready_transport transport, limits bounds);
task<void> drive_pool(http::pool_connection& pool, transport_connection transport, limits bounds);
task<void> drive_transport_pool(http::pool_connection& pool, transport_connection& transport, limits bounds);
task<http::response> exchange_proxied(
    transport_connection& transport,
    const std::string& authority,
    http::request outgoing,
    limits bounds
);
#ifdef PACE_HAS_PROXY
task<void> drive_pool_proxied(
    http::pool_connection& pool,
    const tls::config& trust,
    const quic::transport_options& transport_options,
    proxy::address target,
    const proxy::chain& route,
    limits bounds
);
#endif
task<quic::connection> connect_url(
    io_context& io,
    const tls::config& trust,
    const http::http_url::destination& url,
    const quic::transport_options& options
);
} // namespace pace::http3
