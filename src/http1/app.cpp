#include <pace/gateway/services.hpp>
#include <pace/http1/app.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/runtime.hpp>

namespace pace::http1
{
app& app::mount(std::string prefix, std::filesystem::path directory)
{
    return mount(std::move(prefix), std::move(directory), http::static_options{});
}

app& app::mount(std::string prefix, std::filesystem::path directory, http::static_options options)
{
    auto service = http::static_files(prefix, std::move(directory), std::move(options));
    routes_.mount(std::move(prefix), std::move(service));
    return *this;
}

app& app::proxy(std::string prefix, std::vector<std::string> upstreams)
{
    return proxy(std::move(prefix), std::move(upstreams), http::proxy_options{});
}

app& app::proxy(std::string prefix, std::vector<std::string> upstreams, http::proxy_options options)
{
    auto service = http::reverse_proxy(prefix, std::move(upstreams), std::move(options));
    routes_.mount(std::move(prefix), std::move(service));
    return *this;
}

app& app::proxy(std::string prefix, std::initializer_list<std::string> upstreams)
{
    return proxy(std::move(prefix), std::vector<std::string>(upstreams), http::proxy_options{});
}

app& app::proxy(std::string prefix, std::initializer_list<std::string> upstreams, http::proxy_options options)
{
    return proxy(std::move(prefix), std::vector<std::string>(upstreams), std::move(options));
}

app& app::proxy(std::string prefix, std::string upstream)
{
    return proxy(std::move(prefix), std::vector<std::string>{std::move(upstream)}, http::proxy_options{});
}

app& app::proxy(std::string prefix, std::string upstream, http::proxy_options options)
{
    return proxy(std::move(prefix), std::vector<std::string>{std::move(upstream)}, std::move(options));
}

void app::run(tcp::endpoint endpoint, limits bounds) const
{
    pace::run([&](io_context& io) { return serve(io, std::move(endpoint), bounds); });
}

void app::run_workers(std::size_t workers, tcp::endpoint endpoint, limits bounds) const
{
    runtime pool(workers);
    std::vector<tcp::listener> listeners;
    listeners.reserve(workers);
    for (std::size_t i = 0; i < workers; ++i)
    {
        listeners.emplace_back(pool.context(i), endpoint, tcp::listen_options{.reuse_port = workers > 1});
        if (endpoint.port == 0)
        {
            endpoint.port = listeners.back().local_endpoint().port;
        }
        pool.context(i).spawn(serve(listeners.back(), bounds));
    }
    pool.run_on_current_thread();
}
} // namespace pace::http1
