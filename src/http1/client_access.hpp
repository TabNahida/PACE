#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http1
{
struct client_access
{
    template <class Transport>
    static task<http::response> send(
        basic_connection<Transport>& client,
        const http::request& outgoing,
        bool& response_started
    )
    {
        return client.send_impl(outgoing, &response_started);
    }

    template <class Transport>
    static task<http::response> send(
        basic_connection<Transport>& client,
        const http::request& outgoing,
        const http::response_head_handler& informational
    )
    {
        return client.send_impl(outgoing, nullptr, informational);
    }
};
} // namespace pace::http1
