#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http
{
struct http1_client_access
{
    template <class Transport>
    static task<response> send(basic_client<Transport>& client, const request& outgoing, bool& response_started)
    {
        return client.send_impl(outgoing, &response_started);
    }

    template <class Transport>
    static task<response> send(
        basic_client<Transport>& client,
        const request& outgoing,
        const response_head_handler& informational
    )
    {
        return client.send_impl(outgoing, nullptr, informational);
    }
};
} // namespace pace::http
