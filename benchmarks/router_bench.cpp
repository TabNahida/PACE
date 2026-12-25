#include <pace/http/router.hpp>
#include <pace/runtime/run.hpp>

#include <chrono>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

// Isolates route lookup and handler ownership from network and parser costs.
// Run with both the old and new headers, using identical compiler flags.
int main(int argc, char** argv)
{
    const auto routes_count = argc > 1 ? std::stoul(argv[1]) : 1024;
    const auto iterations = argc > 2 ? std::stoul(argv[2]) : 200000;
    if (!routes_count || routes_count > 100000 || !iterations || iterations > 100000000)
    {
        return 2;
    }
    const std::string_view mode = argc > 3 ? argv[3] : "literal";
    if (
        mode != "literal" && mode != "param" && mode != "prefix" && mode != "wildcard"
#ifdef PACE_HAS_HTTP_REGEX
        && mode != "regex"
#endif
    )
    {
        return 2;
    }
    // Activate the standard library's multithreaded reference-counting path.
    std::thread([] {}).join();
    pace::http::router routes;
    for (std::size_t i = 0; i < routes_count; ++i)
    {
        auto prefix = "/route/" + std::to_string(i);
        // Spread otherwise identical routes over up to 128 padding lengths.
        if (mode == "prefix")
        {
            prefix.append(i % 128, 'x');
        }
        if (mode == "literal")
        {
            routes.get(prefix, [](pace::http::request) { return pace::http::text("ok"); });
        }
        else if (mode == "param" || mode == "prefix")
        {
            routes.get(
                prefix + "/:id",
                [](const pace::http::request& req) { return pace::http::text(std::string(req.path_param("id"))); }
            );
        }
        else if (mode == "wildcard")
        {
            routes.get(
                prefix + "/*",
                [](const pace::http::request& req) { return pace::http::text(std::string(req.path_param("*"))); }
            );
        }
#ifdef PACE_HAS_HTTP_REGEX
        else
        {
            routes.get_regex(
                prefix + "/(?P<id>[^/]+)",
                [](const pace::http::request& req) { return pace::http::text(std::string(req.path_param("id"))); }
            );
        }
#endif
    }
    const auto target = mode == "prefix"
                            ? "/route/0/ok"
                            : "/route/" + std::to_string(routes_count - 1) + (mode == "literal" ? "" : "/ok");
    pace::run(
        [&]() -> pace::task<void>
        {
            for (std::size_t i = 0; i < 5000; ++i)
            {
                (void)co_await routes({.method = "GET", .target = target});
            }
            std::size_t completed = 0;
            const auto start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < iterations; ++i)
            {
                const auto response = co_await routes({.method = "GET", .target = target});
                if (response.status != 200 || response.body != "ok")
                {
                    throw std::runtime_error("wrong route result");
                }
                ++completed;
            }
            const auto ns =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
            std::cout << "{";
            if (mode != "literal")
            {
                std::cout << "\"mode\":\"" << mode << "\",";
            }
            std::cout << "\"routes\":" << routes_count << ",\"iterations\":" << completed
                      << ",\"ns_per_operation\":" << static_cast<double>(ns) / completed << "}\n";
        }
    );
}
