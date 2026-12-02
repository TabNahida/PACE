#pragma once
#include <pace/http3/protocol.hpp>
#include "http/pool.hpp"
#include "http/url.hpp"

namespace pace::http3
{
task<void> drive_pool(http::pool_connection& pool, transport_connection transport, limits bounds);
task<quic::connection> connect_url(io_context& io, const quic::context& trust, const http::http_url::destination& url);
} // namespace pace::http3
