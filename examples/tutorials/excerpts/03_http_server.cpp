// The excerpts of tutorial chapter 3 (docs/tutorial/03-http-server.md), compiled by scripts/check_snippets.py.
// examples/tutorials/03_server.cpp is the complete program they add up to.
#include <pace/http/app.hpp>
#include <pace/http_client.hpp>

#include <chrono>

void read_the_server()
{
    // [doc:tutorial-http-server-start]
    pace::http::app app;
    app.get("/health", [] { return pace::http::text("ok\n"); });
    app.post("/echo", [](pace::http::request request) { return pace::http::text(std::move(request.body)); });
    app.listen({"127.0.0.1", 8080});
    app.run();
    // [doc:end]
}

namespace http = pace::http;

void add_routes(pace::http::app& app)
{
    // [doc:tutorial-http-server-echo]
    app.post(
        "/echo",
        [](http::request request)
        { return http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
    );
    // [doc:end]
    // [doc:tutorial-http-server-slow]
    app.get(
        "/slow",
        []() -> pace::task<http::response>
        {
            co_await pace::sleep_for(std::chrono::milliseconds(5));
            co_return http::text("done\n");
        }
    );
    // [doc:end]
    // [doc:tutorial-http-server-proxy]
    app.get(
        "/proxy",
        []() -> pace::task<http::response>
        {
            auto reply = co_await http::async_get("http://127.0.0.1:8080/health");
            co_return http::text("upstream said: " + reply.body, reply.status);
        }
    );
    // [doc:end]
}
