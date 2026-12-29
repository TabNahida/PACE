#pragma once

#include <pace/http1/protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace pace::gateway
{
struct static_files_options;
struct reverse_proxy_options;
} // namespace pace::gateway

namespace pace::http1
{
/// A small HTTP/1 application: routes, static mounts and proxies on an internal router, served with serve, run or
/// run_workers. Configure it before serving; configuration is not synchronized. No signal handling. Passing
/// options to mount or proxy needs <pace/gateway.hpp>, which declares them.
class app
{
    http::router routes_;

public:
    app() = default;

    // Keep app({}) unambiguous: an empty list prefers the non-template move constructor.
    template <class = void>
    explicit app(http::router_options options)
        : routes_(options)
    {
    }

    /// Register a literal or patterned route. Invalid or duplicate routes throw std::invalid_argument.
    template <class Function>
    app& route(std::string method, std::string path, Function&& function)
    {
        routes_.add(std::move(method), std::move(path), std::forward<Function>(function));
        return *this;
    }

    /// route("GET", path, function).
    template <class Function>
    app& get(std::string path, Function&& function)
    {
        return route("GET", std::move(path), std::forward<Function>(function));
    }

    /// route("POST", path, function).
    template <class Function>
    app& post(std::string path, Function&& function)
    {
        return route("POST", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& put(std::string path, Function&& function)
    {
        return route("PUT", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& patch(std::string path, Function&& function)
    {
        return route("PATCH", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& del(std::string path, Function&& function)
    {
        return route("DELETE", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& head(std::string path, Function&& function)
    {
        return route("HEAD", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& options(std::string path, Function&& function)
    {
        return route("OPTIONS", std::move(path), std::forward<Function>(function));
    }

    /// Handle methods left unmatched by explicit routes and HEAD fallback on this path.
    template <class Function>
    app& any(std::string path, Function&& function)
    {
        routes_.any(std::move(path), std::forward<Function>(function));
        return *this;
    }

    /// Mount a router before serving. The router sees the complete path.
    app& mount_routes(std::string prefix, http::router routes)
    {
        routes_.mount(std::move(prefix), std::move(routes));
        return *this;
    }

    /// Serves files under `directory` for paths under `prefix` with a static_files service. Throws
    /// std::invalid_argument for invalid options or prefix and std::system_error when the directory cannot be opened.
    app& mount(std::string prefix, std::filesystem::path directory);
    /// mount with static_files options.
    app& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);

    /// Forwards requests under `prefix` to the upstream base URLs with a reverse_proxy service. Throws
    /// std::invalid_argument for invalid options, prefix or upstream URLs.
    app& proxy(std::string prefix, std::vector<std::string> upstreams);
    /// proxy with reverse_proxy options.
    app& proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options);
    /// proxy with a list of upstream base URLs.
    app& proxy(std::string prefix, std::initializer_list<std::string> upstreams);
    /// proxy with a list of upstream base URLs and reverse_proxy options.
    app& proxy(
        std::string prefix,
        std::initializer_list<std::string> upstreams,
        gateway::reverse_proxy_options options
    );
    /// proxy with one upstream base URL.
    app& proxy(std::string prefix, std::string upstream);
    /// proxy with one upstream base URL and reverse_proxy options.
    app& proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options);

    /// Serves on `workers` contexts, context 0 on this thread and the others on new threads. On Windows context 0
    /// distributes new connections before the first I/O. On POSIX each context listens on the port. Returns when
    /// the runtime stops. Throws std::invalid_argument for zero workers and std::system_error on bind failure.
    void run_workers(std::size_t workers, tcp::endpoint endpoint, const server_options& options = {}) const;

    /// A task that binds `endpoint` when it starts and serves a copy of the router without borrowing *this.
    [[nodiscard]] task<void> serve(io_context& io, tcp::endpoint endpoint, server_options options = {}) const
    {
        return http1::serve(io, std::move(endpoint), routes_, std::move(options));
    }

    /// A task that serves a copy of the router on `listener`, which must outlive it.
    [[nodiscard]] task<void> serve(tcp::listener& listener, server_options options = {}) const
    {
        return http1::serve(listener, routes_, std::move(options));
    }

    /// Serves `endpoint` on a fresh context on this thread until that context stops. Throws std::logic_error inside
    /// a running PACE context and std::system_error on bind failure.
    void run(tcp::endpoint endpoint, server_options options = {}) const;

    /// run on 127.0.0.1:`port` (loopback only).
    void run(std::uint16_t port = 8080, server_options options = {}) const
    {
        run({"127.0.0.1", port}, std::move(options));
    }

    /// A copy of the routes, for HTTP/2, HTTP/3 or TLS servers. Dynamic copies share updates.
    [[nodiscard]] http::router routes() const
    {
        return routes_;
    }
};
} // namespace pace::http1
