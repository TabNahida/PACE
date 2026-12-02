#pragma once
#include <pace/http3/protocol.hpp>
#include "http/pool.hpp"
#include "http/url.hpp"

namespace pace::http3
{
task<void> drive_pool(http::pool_connection& pool, transport_connection transport, limits bounds);
#ifdef PACE_HAS_PROXY
task<void> drive_pool_proxied(
    http::pool_connection& pool,
    const quic::context& trust,
    proxy::address target,
    const proxy::chain& route,
    limits bounds
);
#endif
task<quic::connection> connect_url(io_context& io, const quic::context& trust, const http::http_url::destination& url);
} // namespace pace::http3
