#pragma once

#include <pace/http/body.hpp>

namespace pace::http
{
// An HTTP/1 start callback that can also accept an owned body. Borrow the
// handler's state for the same lifetime as the other body_writer callbacks.
class buffered_response_start
{
    void* state_;
    task<void> (*start_)(void*, response&&, std::optional<std::size_t>, bool);

public:
    template <class Start>
    requires(!std::same_as<Start, buffered_response_start>)
    explicit buffered_response_start(Start& start)
        : state_(std::addressof(start))
        , start_([](void* state, response&& head, std::optional<std::size_t> length, bool buffered)
                 { return (*static_cast<Start*>(state))(std::move(head), length, buffered); })
    {
    }

    task<void> operator()(response head, std::optional<std::size_t> length) const
    {
        return start_(state_, std::move(head), length, false);
    }

    task<void> send(response reply) const
    {
        const auto length = reply.body_view().size();
        return start_(state_, std::move(reply), length, true);
    }
};
} // namespace pace::http
