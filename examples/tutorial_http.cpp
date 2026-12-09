#include <pace/http/app.hpp>
#include <pace/http_client.hpp>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
pace::http::app make_app()
{
    pace::http::app app;
    app.get("/health", [] { return pace::http::response{.body = "ok\n"}; });
    app.post(
        "/echo",
        [](pace::http::request request)
        { return pace::http::response{.body = std::move(request.body), .content_type = "application/octet-stream"}; }
    );
    app.get(
        "/slow",
        []() -> pace::task<pace::http::response>
        {
            co_await pace::sleep_for(std::chrono::milliseconds(5));
            co_return pace::http::response{.body = "done\n"};
        }
    );
    return app;
}

pace::task<void> check_response(pace::http::app& app, std::string origin)
{
    const auto response = co_await pace::http::async_get(origin + "/health?probe=1");
    if (response.status != 200 || response.body != "ok\n")
    {
        throw std::runtime_error("HTTP response mismatch");
    }
    const auto delayed = co_await pace::http::async_get(origin + "/slow");
    if (delayed.body != "done\n")
    {
        throw std::runtime_error("async route mismatch");
    }
    std::cout << "HTTP /health and /slow verified\n";
    app.stop();
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string_view mode = argc > 1 ? argv[1] : "selftest";
        if (argc > 2 || (mode != "selftest" && mode != "serve"))
        {
            throw std::invalid_argument("usage: tutorial_http [selftest|serve]");
        }
        auto app = make_app();
        const pace::http1::limits bounds{
            .max_header_bytes = 8192,
            .max_body_bytes = 65536,
            .max_requests_per_connection = 100
        };
        const std::uint16_t port = mode == "selftest" ? 0 : 8080;
        app.listen({"127.0.0.1", port}, {.http1 = {.bounds = bounds}});
        if (mode == "selftest")
        {
            // serve() binds on this context; once it listens, the check runs beside it and stops the app.
            pace::run(
                [&app](pace::io_context& io) -> pace::task<void>
                {
                    co_await app.serve(
                        {.on_listening = [&](std::span<const pace::tcp::endpoint> endpoints)
                         {
                             const auto& bound = endpoints.front();
                             io.spawn(check_response(app, "http://127.0.0.1:" + std::to_string(bound.port)));
                         }}
                    );
                }
            );
        }
        else
        {
            std::cout << "HTTP on http://127.0.0.1:8080 (Ctrl-C to stop)\n";
            app.run(); // stops gracefully on Ctrl-C or SIGTERM
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
