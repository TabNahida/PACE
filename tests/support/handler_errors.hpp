#pragma once
#include <pace/http/router.hpp>
#include "support/pace_test.hpp"

#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace pace::test
{
struct handler_failures
{
    int calls = 0;
    bool correct = true;

    static http::handler routes(io_context& io)
    {
        http::router routes;
        auto fail = [](http::request message) -> http::response
        {
            message.method = "changed";
            message.target.clear();
            throw std::runtime_error("private cause");
        };
        routes.get("/sync", fail);
        routes.get("/default", fail);
        routes.get("/throw", fail);
        routes.get(
            "/async",
            [&io]() -> task<http::response>
            {
                co_await io.yield();
                throw std::runtime_error("private cause");
            }
        );
        routes.get(
            "/stream",
            [&io](http::request, http::body_reader&, http::body_writer&) -> task<void>
            {
                co_await io.yield();
                throw std::runtime_error("private cause");
            }
        );
        routes.get(
            "/late",
            [](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
            {
                co_await writer.start({}, 9);
                co_await writer.write("part");
                throw std::runtime_error("private cause");
            }
        );
        routes.get("/ok", [] { return http::text("ok"); });
        return http::make_handler(std::move(routes));
    }

    std::optional<http::response> operator()(const http::handler_failure& failure)
    {
        ++calls;
        correct = correct && failure.method == "GET" && failure.response_started == (failure.target == "/late");
        if (!failure.error)
        {
            correct = false;
            return {};
        }
        try
        {
            std::rethrow_exception(failure.error);
        }
        catch (const std::runtime_error& error)
        {
            correct = correct && std::string_view(error.what()) == "private cause";
        }
        catch (...)
        {
            correct = false;
        }
        if (failure.target == "/default")
        {
            return {};
        }
        if (failure.target == "/throw")
        {
            throw std::runtime_error("another private cause");
        }
        return http::text("handled " + std::string(failure.target), 503);
    }

    static std::vector<http::request> batch()
    {
        std::vector<http::request> messages;
        for (const auto* path :
             {"/sync?long=preserve-the-whole-path", "/async", "/stream", "/default", "/throw", "/ok"})
        {
            messages.push_back({.method = "GET", .target = path});
        }
        return messages;
    }

    void check(const std::vector<http::response>& replies) const
    {
        const auto messages = batch();
        require(messages.size() == replies.size(), "one reply per request");
        for (std::size_t i = 0; i < 3; ++i)
        {
            require(
                replies[i].status == 503 && replies[i].body == "handled " + messages[i].target,
                "handler replacement"
            );
        }
        for (std::size_t i = 3; i < 5; ++i)
        {
            require(replies[i].status == 500 && replies[i].body == "Internal Server Error\n", "safe fallback");
        }
        require(replies[5].status == 200 && replies[5].body == "ok", "unaffected sibling");
        require(calls == 5 && correct, "reported each original handler failure once");
    }
};
} // namespace pace::test
