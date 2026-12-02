#pragma once

#include <pace/http/types.hpp>
#ifdef PACE_HAS_TLS
#include "tls/protocol_driver.hpp"
#endif

namespace pace::http
{
template <class Endpoint>
std::optional<tcp::endpoint> describe_endpoint(Endpoint get) noexcept
{
    try
    {
        return get();
    }
    catch (...) // NOLINT(bugprone-empty-catch): endpoint metadata is optional
    {
        return {};
    }
}

template <class Stream>
std::shared_ptr<const connection_info> describe_connection(const Stream& stream) noexcept
{
    try
    {
        auto info = std::make_shared<connection_info>();
        const auto describe_addresses = [&](const auto& transport)
        {
            info->peer = describe_endpoint([&] { return transport.remote_endpoint(); });
            info->local = describe_endpoint([&] { return transport.local_endpoint(); });
        };
#ifdef PACE_HAS_TLS
        if constexpr (std::same_as<Stream, tls::stream>)
        {
            if (const auto* transport = tls::tls_driver::tcp_transport(stream))
            {
                describe_addresses(*transport);
            }
        }
        else
#endif
            if constexpr (requires {
                              stream.remote_endpoint();
                              stream.local_endpoint();
                          })
        {
            describe_addresses(stream);
        }
        if constexpr (requires { stream.proxy_header(); })
        {
            info->proxy_header = stream.proxy_header();
        }
        if constexpr (requires { stream.server_name(); })
        {
            info->secure = true;
            info->server_name = stream.server_name();
        }
        if constexpr (requires { stream.negotiated_alpn(); })
        {
            info->secure = true;
        }
        return info;
    }
    catch (...) // NOLINT(bugprone-empty-catch): metadata allocation must not fail the connection
    {
        return {};
    }
}
} // namespace pace::http
