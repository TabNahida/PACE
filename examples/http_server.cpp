#include <pace/http/app.hpp>

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv)
{
    try
    {
        const auto port = argc > 1 ? std::stoul(argv[1]) : 8080;
        const auto workers = argc > 2 ? std::stoul(argv[2]) : 1;
        if (port > 65535 || workers == 0)
        {
            throw std::invalid_argument("invalid port or worker count");
        }
        pace::http::app app;
        app.get("/", [] { return pace::http::response{.body = "Hello from PACE!\n"}; });
        app.post(
            "/echo",
            [](pace::http::request request) { return pace::http::response{.body = std::move(request.body)}; }
        );
        app.listen({"0.0.0.0", static_cast<std::uint16_t>(port)});
        std::cout << "PACE HTTP listening on http://127.0.0.1:" << port << " with " << workers
                  << " worker(s); Ctrl+C to stop\n";
        // Each worker has its own event loop. Ctrl+C or SIGTERM stops every worker gracefully.
        app.run({.workers = workers});
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
