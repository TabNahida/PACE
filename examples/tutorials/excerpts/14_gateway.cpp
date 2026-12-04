// The excerpts of tutorial chapter 14 (docs/tutorial/14-gateway.md), compiled by scripts/check_snippets.py.
#include <pace/gateway.hpp>
#include <pace/http1.hpp>

#include <chrono>

void add_a_proxy(pace::http1::app& app)
{
    // [doc:tutorial-gateway-proxy]
    app.proxy("/api", "http://127.0.0.1:9000");
    // [doc:end]
}

void balance(pace::http1::app& app)
{
    // [doc:tutorial-gateway-balance]
    app.proxy("/api", {"http://127.0.0.1:9000", "http://127.0.0.1:9001"});
    // [doc:end]
}

void cache_files(pace::http1::app& app)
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

void cache_responses(pace::http1::app& app)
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

void use_workers(pace::http1::app& app)
{
    // [doc:tutorial-gateway-workers]
    app.run_workers(4, {"0.0.0.0", 8080});
    // [doc:end]
}
