// The excerpts of tutorial chapter 14 (docs/tutorial/14-gateway.md), compiled by scripts/check_snippets.py.
#include <pace/http/app.hpp>

#include <chrono>

void add_a_proxy(pace::http::app& app)
{
    // [doc:tutorial-gateway-proxy]
    app.proxy("/api", "http://127.0.0.1:9000");
    // [doc:end]
}

void balance(pace::http::app& app)
{
    // [doc:tutorial-gateway-balance]
    app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"});
    // [doc:end]
}

void route_requests(pace::http::app& app)
{
    // [doc:tutorial-gateway-route]
    pace::gateway::reverse_proxy_options options;
    options.route = [](const pace::http::request& req) -> pace::task<pace::gateway::upstream_route>
    {
        pace::gateway::upstream_route route;
        if (req.method != "GET")
        {
            route.rejection = pace::http::text("Read only", 403);
            co_return route;
        }
        route.reuse_scope = "local-api-v1";
        route.max_response_bytes = 1024 * 1024;
        route.connect = [](const pace::gateway::upstream_target& target) -> pace::task<pace::any_stream>
        {
            pace::tcp::endpoint peer{target.host, target.port};
            auto socket = co_await pace::tcp::connect(peer);
            co_return pace::any_stream(std::move(socket));
        };
        co_return route;
    };
    app.proxy("/api", "http://127.0.0.1:9000", options);
    // [doc:end]
}

void cache_files(pace::http::app& app)
{
    // [doc:tutorial-gateway-file-cache]
    using namespace std::chrono_literals;
    pace::gateway::static_files_options files;
    files.cache.max_bytes = 16 * 1024 * 1024;
    files.cache.ttl = 10s;
    files.cache_control = "public, max-age=10";
    app.mount("/", "./public", files);
    // [doc:end]
}

void cache_responses(pace::http::app& app)
{
    using namespace std::chrono_literals;
    // [doc:tutorial-gateway-proxy-options]
    pace::gateway::reverse_proxy_options proxy;
    proxy.balance = pace::gateway::load_balance::least_connections;
    proxy.timeout = 2s;
    proxy.cache.max_bytes = 32 * 1024 * 1024;
    proxy.cache.ttl = 10s;
    app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"}, proxy);
    // [doc:end]
}

void use_workers(pace::http::app& app)
{
    // [doc:tutorial-gateway-workers]
    app.run({.workers = 4});
    // [doc:end]
}
