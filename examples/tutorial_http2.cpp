#include <pace/pace.hpp>

#include <iostream>

pace::task<pace::http::response> hello(pace::http::request request)
{
    co_return pace::http::response{.body = "Hello, " + request.target + "!"};
}

pace::task<void> client(pace::io_context& io, pace::tcp::endpoint endpoint)
{
    auto first = co_await pace::http2::async_get(co_await pace::tcp::connect(endpoint), "localhost", "/hello");
    if (first.status != 200 || first.body != "Hello, /hello!")
    {
        throw std::runtime_error("HTTP2 GET mismatch");
    }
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
            const auto first_reply = co_await std::move(pending);
            std::cout << first_reply.body << '\n' << second.body << '\n';
        }
    );
    co_await connection.close_gracefully();
    io.stop();
}

int main()
{
    try
    {
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        io.spawn(pace::http2::serve(listener, hello));
        io.spawn(client(io, listener.local_endpoint()));
        io.run();
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
