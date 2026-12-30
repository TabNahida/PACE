#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http1
{
struct forwarded_head;

// Borrowed by the plain origin and the gateway receive callback during one
// exchange. A read view is valid until the next read or callback completion.
struct gateway_body
{
    std::size_t window;
    tcp::stream* stream = nullptr;
    std::string_view prefix{};
    std::size_t remaining = 0;
    bool probe = false;
    std::unique_ptr<std::byte[]> storage{};

    task<std::string_view> read();
};

// Per exchange, including when a routed transport is borrowed from the idle pool.
struct gateway_send
{
    gateway_body* body = nullptr;
    bool omit_keep_alive = false;
};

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
        gateway_send gateway = {}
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
