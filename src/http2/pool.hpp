#pragma once
#include <pace/http2/protocol.hpp>
#include "http/pool.hpp"

namespace pace::http2
{
struct connection_access
{
    static task<void> settings(connection& client);
    static std::size_t capacity(const connection& client) noexcept;
    static bool extended_connect(const connection& client) noexcept;
    static task<std::pair<http::response, std::optional<http::tunnel>>> open_tunnel(
        connection& client,
        http::request request
    );
};

task<void> drive_pool(http::pool_connection& pool, tcp::stream transport, limits bounds);
task<void> drive_pool(http::pool_connection& pool, http::tunnel transport, limits bounds, bool secure);
#ifdef PACE_HAS_TLS
task<void> drive_pool(http::pool_connection& pool, tls::stream transport, limits bounds);
#endif
} // namespace pace::http2
