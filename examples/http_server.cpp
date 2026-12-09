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
#if defined(_WIN32)
        if (workers > 1)
        {
            throw std::invalid_argument("several workers share the port with SO_REUSEPORT; use one worker on Windows");
        }
#endif
        pace::http::app app;
        app.get("/", [] { return pace::http::response{.body = "Hello from PACE!\n"}; });
        app.post(
            "/echo",
            [](pace::http::request request) { return pace::http::response{.body = std::move(request.body)}; }
        );
        app.listen({"0.0.0.0", static_cast<std::uint16_t>(port)});
        std::cout << "PACE HTTP listening on http://127.0.0.1:" << port << " with " << workers
                  << " worker(s); Ctrl+C to stop\n";
        // Each worker runs its own event loop and its own listener on the port (SO_REUSEPORT when there are several),
        // and the kernel spreads the connections. Ctrl+C or SIGTERM stops every worker gracefully.
        app.run({.workers = workers});
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
