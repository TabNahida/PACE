// The excerpts of tutorial chapter 7 (docs/tutorial/07-structured-concurrency.md), compiled by
// scripts/check_snippets.py.
#include <pace/http_client.hpp>
#include <pace/runtime.hpp>

#include <chrono>
#include <iostream>
#include <string>
using namespace std::chrono_literals;

pace::task<std::string> two_requests()
{
    co_return co_await pace::with_task_group(
        {.deadline = pace::deadline::after(2s)},
        // [doc:tutorial-structured-requests]
        [](pace::task_group& group) -> pace::task<std::string>
        {
            auto first = group.spawn(pace::http::async_get("http://127.0.0.1:8080/health"));
            auto second = group.spawn(pace::http::async_get("http://127.0.0.1:8080/health"));
            auto a = co_await std::move(first);
            auto b = co_await std::move(second);
            co_return a.body + b.body;
        }
        // [doc:end]
    );
}

pace::task<void> one_deadline()
{
    // [doc:tutorial-structured-deadline]
    try
    {
        auto reply = co_await pace::with_deadline(
            pace::deadline::after(100ms),
            pace::http::async_get("http://127.0.0.1:8080/health")
        );
        std::cout << reply.body;
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::timed_out)
        {
            throw;
        }
        std::cout << "request timed out\n";
    }
    // [doc:end]
}

pace::task<void> shared_data()
{
    // [doc:tutorial-structured-own]
    co_await pace::with_task_group(
        [](pace::task_group& group) -> pace::task<void>
        {
            auto& text = group.own(std::string("owned until every child finishes"));
            (void)group.spawn(
                [&text]() -> pace::task<void>
                {
                    co_await pace::sleep_for(5ms);
                    std::cout << text << '\n';
                }
            );
            co_return; // text stays alive while the child waits
        }
    );
    // [doc:end]
}
