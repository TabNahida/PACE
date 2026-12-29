#include <pace/gateway/services.hpp>
#include <pace/http1/app.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/runtime.hpp>
#include "gateway/listener.hpp"
#include "gateway/worker_balance.hpp"

#include <memory>

namespace pace::http1
{
app& app::mount(std::string prefix, std::filesystem::path directory)
{
    return mount(std::move(prefix), std::move(directory), gateway::static_files_options{});
}

app& app::mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options)
{
    auto service = gateway::static_files(prefix, std::move(directory), std::move(options));
    routes_.mount(std::move(prefix), std::move(service));
    return *this;
}

app& app::proxy(std::string prefix, std::vector<std::string> upstreams)
{
    return proxy(std::move(prefix), std::move(upstreams), gateway::reverse_proxy_options{});
}

app& app::proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options)
{
    auto service = gateway::reverse_proxy(prefix, std::move(upstreams), std::move(options));
    routes_.mount(std::move(prefix), std::move(service));
    return *this;
}

app& app::proxy(std::string prefix, std::initializer_list<std::string> upstreams)
{
    return proxy(std::move(prefix), std::vector<std::string>(upstreams), gateway::reverse_proxy_options{});
}

app& app::proxy(
    std::string prefix,
    std::initializer_list<std::string> upstreams,
    gateway::reverse_proxy_options options
)
{
    return proxy(std::move(prefix), std::vector<std::string>(upstreams), std::move(options));
}

app& app::proxy(std::string prefix, std::string upstream)
{
    return proxy(std::move(prefix), std::vector<std::string>{std::move(upstream)}, gateway::reverse_proxy_options{});
}

app& app::proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options)
{
    return proxy(std::move(prefix), std::vector<std::string>{std::move(upstream)}, std::move(options));
}

void app::run(tcp::endpoint endpoint, server_options options) const
{
    pace::run([&](io_context& io) { return serve(io, std::move(endpoint), std::move(options)); });
}

void app::run_workers(std::size_t workers, tcp::endpoint endpoint, const server_options& options) const
{
    runtime pool(workers);
    const auto acceptors = gateway::tcp_acceptor_count(workers);
    std::unique_ptr<gateway::worker_balance> balance;
    if (acceptors < workers)
    {
        balance = std::make_unique<gateway::worker_balance>(workers);
        for (std::size_t i = 0; i < workers; ++i)
        {
            balance->add(pool.context(i));
        }
    }
    std::vector<tcp::listener> listeners;
    listeners.reserve(acceptors);
    for (std::size_t i = 0; i < acceptors; ++i)
    {
        listeners.emplace_back(pool.context(i), endpoint, tcp::listen_options{.reuse_port = acceptors > 1});
        if (endpoint.port == 0)
        {
            endpoint.port = listeners.back().local_endpoint().port;
        }
    }
    for (std::size_t i = 0; i < workers; ++i)
    {
        auto* listener = i < acceptors ? &listeners[i] : nullptr;
        pool.context(i).spawn(serve_tcp_worker(listener, routes_, options, balance.get(), i));
    }
    pool.run_on_current_thread();
}
} // namespace pace::http1
