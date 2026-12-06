#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http1
{
struct client_access
{
    template <class Transport>
    static task<void> send(
        basic_connection<Transport>& client,
        const http::request& outgoing,
        http::response& incoming,
        bool& response_started
    )
    {
        return client.send_impl(outgoing, incoming, &response_started);
    }

    template <class Transport>
    static task<void> send(
        basic_connection<Transport>& client,
        const http::request& outgoing,
        http::response& incoming,
        const http::response_head_handler& informational,
        forwarded_head* forwarded = nullptr
    )
    {
        return client.send_impl(outgoing, incoming, nullptr, informational, forwarded);
    }
};
} // namespace pace::http1
