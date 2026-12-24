#pragma once

#include <pace/gateway/observer.hpp>
#include <pace/http/body.hpp>
#include <pace/runtime/ascii.hpp>

#include <algorithm>
#include <atomic>

namespace pace::http1
{
class socket_deadline;
struct forwarded_head;
} // namespace pace::http1

namespace pace::http
{
namespace detail
{
struct proxy_observation
{
    std::unique_ptr<gateway::request_observer> record;
    std::shared_ptr<gateway::pool_counts> pool;
    gateway::request_outcome outcome;

    void selected(std::string_view prefix, std::size_t index) noexcept
    {
        if (record)
        {
            pool = record->selected(prefix, index);
        }
    }
};
} // namespace detail

inline bool wants_event_stream(const request& incoming)
{
    return std::ranges::any_of(
        incoming.headers,
        [](const auto& field)
        {
            return ascii::iequals(field.name, "accept")
                   && std::ranges::search(
                          field.value,
                          std::string_view("text/event-stream"),
                          [](char a, char b) { return ascii::to_lower(a) == ascii::to_lower(b); }
                      ).begin()
                          != field.value.end();
        }
    );
}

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
