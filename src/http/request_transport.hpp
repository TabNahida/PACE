#pragma once

#include <pace/http/types.hpp>

namespace pace::http
{
template <class Stream>
std::shared_ptr<const connection_info> describe_connection(const Stream& stream)
{
    auto info = std::make_shared<connection_info>();
    if constexpr (requires {
                      stream.remote_endpoint();
                      stream.local_endpoint();
                  })
    {
        info->peer = stream.remote_endpoint();
        info->local = stream.local_endpoint();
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
} // namespace pace::http
