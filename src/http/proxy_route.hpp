#pragma once

#include <pace/http/body.hpp>

namespace pace::http1
{
class socket_deadline;
struct forwarded_head;
} // namespace pace::http1

namespace pace::http
{
struct proxy_request_fields
{
    std::span<const std::string> nominated;
    bool close_named;
    const response_head_handler& inform;
    http1::socket_deadline& io;
    http1::forwarded_head& head;
};

// A gateway route can accept a complete HTTP/1 request directly while forwarding
// interim heads. Other protocols and requests with a body use its streaming entry.
struct proxy_route
{
    detail::streaming_function stream;
    std::function<task<void>(request&, response&, const proxy_request_fields&)> forward;

    task<void> operator()(request incoming, body_reader& reader, body_writer& writer) const
    {
        return stream(std::move(incoming), reader, writer);
    }
};
} // namespace pace::http
