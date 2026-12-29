#pragma once
#include <pace/runtime/task_group.hpp>
#include <pace/websocket/stream.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <chrono>
#include <string>
#include <variant>

namespace pace::test
{
template <class Transport>
pace::task<void> push_while_reading(websocket::basic_stream<Transport>& socket)
{
    co_await pace::with_task_group(
        {.deadline = pace::deadline::after(std::chrono::seconds(3))},
        [&](pace::task_group& group) -> pace::task<void>
        {
            const auto push = [&]() -> pace::task<void>
            {
                co_await socket.context().yield();
                bool rejected = false;
                try
                {
                    (void)co_await socket.receive();
                }
                catch (const std::logic_error&)
                {
                    rejected = true;
                }
                require(rejected && socket.is_open(), "second receive disturbed a pending read");
                co_await socket.ping(pace::as_bytes("ping"));
                const std::array<websocket::message, 2> data{{{std::string("push")}, {std::string("update")}}};
                co_await socket.send_batch(data);
            };
            auto sent = group.spawn(push());
            const auto reply = co_await socket.receive();
            require(reply && std::get<std::string>(reply->payload) == "ack", "push acknowledgement missing");
            co_await std::move(sent);
        }
    );
}

template <class Transport>
pace::task<void> acknowledge_push(websocket::basic_stream<Transport>& socket)
{
    for (const auto* expected : {"push", "update"})
    {
        const auto value = co_await socket.receive();
        require(value && std::get<std::string>(value->payload) == expected, "pending read prevented a push");
    }
    co_await socket.send_text("ack");
}
} // namespace pace::test
