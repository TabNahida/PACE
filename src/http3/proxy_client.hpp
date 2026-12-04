#pragma once
#include <pace/http3/protocol.hpp>
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>

namespace pace::http3
{
task<http::response> fetch_proxied(
    io_context& io,
    const tls::config& trust,
    const quic::transport_options& transport_options,
    proxy::address target,
    const proxy::chain& route,
    std::string authority,
    http::request request,
    limits bounds
);
} // namespace pace::http3
#endif
