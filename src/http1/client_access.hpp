#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http1
{
struct forwarded_head;

struct client_access
{
    template <class Transport>
    static task<void> send_impl(
        basic_connection<Transport>& client,
        const http::request& outgoing,
        http::response& incoming,
        bool* response_started,
        const http::response_head_handler& informational = {},
        forwarded_head* forwarded = nullptr,
        http::request_stream* streaming = nullptr,
        std::optional<http::tunnel>* upgrade = nullptr,
        std::size_t preferred_input = 0
    );

    template <class Transport>
    static task<void> send(
        basic_connection<Transport>& client,
        const http::request& outgoing,
        http::response& incoming,
        bool& response_started
    )
    {
        return send_impl(client, outgoing, incoming, &response_started);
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
        return send_impl(client, outgoing, incoming, nullptr, informational, forwarded);
    }
};
} // namespace pace::http1
