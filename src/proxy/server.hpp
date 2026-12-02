#pragma once

#include <pace/proxy/server.hpp>

namespace pace::proxy
{
struct shared_port
{
    std::chrono::milliseconds timeout;
    std::function<task<void>(tcp::stream, std::string, deadline)> handoff;

    task<void> dispatch(tcp::stream&& socket, std::string&& prefix, deadline accepted) const
    {
        return handoff(std::move(socket), std::move(prefix), accepted);
    }
};

task<void> serve_shared_listener(
    tcp::listener& listener,
    server_options options,
    authenticator auth,
    bool requires_authentication,
    std::optional<shared_port> port
);
} // namespace pace::proxy
