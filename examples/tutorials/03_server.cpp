#include <pace/http/app.hpp>
#include <pace/http_client.hpp>

#include <chrono>
#include <iostream>

namespace http = pace::http;

int main()
{
    try
    {
        pace::http::app app;
        app.get("/health", [] { return pace::http::text("ok\n"); });
        app.post(
            "/echo",
            [](http::request request)
            { return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
        );
        app.get(
            "/slow",
            []() -> pace::task<http::response>
            {
                co_await pace::sleep_for(std::chrono::milliseconds(5));
                co_return http::text("done\n");
            }
        );
        app.get(
            "/proxy",
            []() -> pace::task<http::response>
            {
                auto reply = co_await http::async_get("http://127.0.0.1:8080/health");
                co_return http::text("upstream said: " + reply.body, reply.status);
            }
        );
        app.listen({"127.0.0.1", 8080});
        std::cout << "Listening on http://127.0.0.1:8080\n";
        app.run();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
