// The excerpts of tutorial chapter 12 (docs/tutorial/12-http2.md), compiled by scripts/check_snippets.py.
#include <pace/http2.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<void> two_requests(pace::tcp::endpoint endpoint)
{
    // [doc:tutorial-http2-connection]
    pace::http2::connection connection(co_await pace::tcp::connect(endpoint), "localhost");
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            pace::http::request one;
            one.method = "GET";
            one.target = "/one";
            auto two = one;
            two.target = "/two";
            auto pending = group.spawn(connection.request(std::move(one)));
            const auto second = co_await connection.request(std::move(two));
            const auto first = co_await std::move(pending);
            std::cout << first.body << '\n' << second.body << '\n';
        }
    );
    co_await connection.close_gracefully();
    // [doc:end]
}
