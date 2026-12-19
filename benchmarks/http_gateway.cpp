#include <pace/gateway.hpp>
#include <pace/http1.hpp>
#include <pace/runtime/runtime.hpp>

#include <array>
#include <atomic>
#include <iostream>

int main(int argc, char** argv)
{
    try
    {
        if (argc != 7)
        {
            throw std::invalid_argument(
                "usage: pace_http_gateway MODE PORT WORKERS RESOURCE CACHE_BYTES PAYLOAD_BYTES"
            );
        }
        const std::string mode = argv[1];
        const auto port = static_cast<std::uint16_t>(std::stoul(argv[2]));
        const auto workers = std::stoul(argv[3]);
        const auto bytes = std::stoull(argv[5]);
        pace::http1::app app;
        if (mode == "static")
        {
            pace::gateway::static_files_options options;
            options.cache = {.max_bytes = bytes, .ttl = std::chrono::seconds(60)};
            options.cache_control = "public, max-age=60";
            app.mount("/", argv[4], options);
        }
        else if (mode == "proxy" || mode == "proxy-site")
        {
            pace::gateway::reverse_proxy_options options;
            options.cache = {.max_bytes = bytes, .ttl = std::chrono::seconds(60)};
            options.max_connections = 1024;
            options.max_idle_connections = 256;
            std::vector<std::string> upstreams;
            std::string resource = argv[4];
            std::size_t start = 0;
            for (;;)
            {
                auto comma = resource.find(',', start);
                upstreams.push_back(resource.substr(start, comma == resource.npos ? resource.npos : comma - start));
                if (comma == resource.npos)
                {
                    break;
                }
                start = comma + 1;
            }
            if (mode == "proxy-site")
            {
                // Same listener, Host check and proxy settings as the TOML frontend.
                pace::http::app sites;
                pace::http::listen_options listener;
                listener.http1.bounds.max_requests_per_connection = 10000000;
                sites.listen({"127.0.0.1", port}, listener);
                options.strip_prefix = false;
                sites.site({"localhost"}).proxy("/", std::move(upstreams), options);
                sites.run({.workers = workers});
                return 0;
            }
            app.proxy("/", std::move(upstreams), options);
        }
        else if (mode == "origin" || mode == "counted-origin")
        {
            const std::string payload(std::stoul(argv[6]), 'x');
            std::shared_ptr<std::atomic<std::uint64_t>> requests;
            std::shared_ptr<std::atomic<std::uint64_t>> connections;
            if (mode == "counted-origin")
            {
                requests = std::make_shared<std::atomic<std::uint64_t>>(0);
                connections = std::make_shared<std::atomic<std::uint64_t>>(0);
                app.get(
                    "/connections",
                    [connections] { return pace::http::text(std::to_string(connections->load())); }
                );
                app.get("/count", [requests] { return pace::http::text(std::to_string(requests->load())); });
            }
            app.get(
                "/data.bin",
                [payload, requests, connections](const pace::http::request& request)
                {
                    if (requests)
                    {
                        // All upstream peers are IPv4 loopback. The connection object is
                        // shared across requests and stays on the accepting worker.
                        thread_local std::array<std::weak_ptr<const pace::http::connection_info>, 65536> seen;
                        auto& previous = seen.at(request.connection->peer.value().port);
                        if (previous.owner_before(request.connection) || request.connection.owner_before(previous))
                        {
                            previous = request.connection;
                            connections->fetch_add(1, std::memory_order_relaxed);
                        }
                        requests->fetch_add(1, std::memory_order_relaxed);
                    }
                    return pace::http::response{
                        .body = payload,
                        .content_type = "application/octet-stream",
                        .headers = {{"Cache-Control", "public, max-age=60"}}
                    };
                }
            );
        }
        else
        {
            throw std::invalid_argument("unknown gateway mode");
        }
        pace::http1::limits limits;
        limits.max_requests_per_connection = 10000000;

        // Build the same listener-per-context setup as app::run_workers so we can report
        // the backend of each serving context, including any fallback at construction.
        pace::runtime pool(workers);
        std::vector<pace::tcp::listener> listeners;
        listeners.reserve(workers);
        pace::tcp::endpoint endpoint{"127.0.0.1", port};
        for (std::size_t i = 0; i < workers; ++i)
        {
            auto& io = pool.context(i);
            listeners.emplace_back(io, endpoint, pace::tcp::listen_options{.reuse_port = workers > 1});
            if (endpoint.port == 0)
            {
                endpoint.port = listeners.back().local_endpoint().port;
            }
            io.spawn(app.serve(listeners.back(), {.bounds = limits}));
        }
        std::cout << "workers";
        for (std::size_t i = 0; i < workers; ++i)
        {
            std::cout << ' ' << pace::to_string(pool.context(i).backend());
        }
        std::cout << std::endl;
        pool.run_on_current_thread();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
