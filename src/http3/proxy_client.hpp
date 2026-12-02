#pragma once
#include <pace/http3/protocol.hpp>
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>

namespace pace::http3
{
task<http::response> fetch_proxied(
    io_context& io,
    const quic::context& trust,
    proxy::address target,
    std::string authority,
    http::request request,
    limits bounds
);
} // namespace pace::http3
#endif
