#include <pace/gateway.hpp>
#include <pace/version.hpp>
#include "observe.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <toml++/toml.h>

namespace
{
namespace fs = std::filesystem;
namespace http = pace::http;
namespace gateway = pace::gateway;

[[noreturn]] void invalid(const toml::node& node, std::string_view field, std::string_view message)
{
    throw std::invalid_argument(
        "line " + std::to_string(node.source().begin.line) + " (" + std::string(field) + "): " + std::string(message)
    );
}

const toml::table& table(const toml::node& node, std::string_view name, std::initializer_list<std::string_view> keys)
{
    const auto* fields = node.as_table();
    if (!fields)
    {
        invalid(node, name, "expected a table");
    }
    for (const auto& [key, value] : *fields)
    {
        if (std::ranges::find(keys, key.str()) == keys.end())
        {
            invalid(value, key.str(), "unknown field");
        }
    }
    return *fields;
}

const toml::node& required(const toml::table& fields, std::string_view name)
{
    const auto* value = fields.get(name);
    if (!value)
    {
        invalid(fields, name, "required field is missing");
    }
    return *value;
}

const toml::array& items(const toml::table& fields, std::string_view name)
{
    const auto& node = required(fields, name);
    const auto* array = node.as_array();
    if (!array || array->empty())
    {
        invalid(node, name, "expected a nonempty array");
    }
    return *array;
}

std::string text(const toml::node& node, std::string_view name, bool allow_empty = false)
{
    auto value = node.value_exact<std::string>();
    if (!value || (!allow_empty && value->empty()) || value->find('\0') != std::string::npos)
    {
        invalid(node, name, allow_empty ? "expected a string without NUL" : "expected a nonempty string without NUL");
    }
    return std::move(*value);
}

std::string field(const toml::table& fields, std::string_view name)
{
    return text(required(fields, name), name);
}

std::vector<std::string> strings(const toml::table& fields, std::string_view name)
{
    std::vector<std::string> values;
    for (const auto& node : items(fields, name))
    {
        values.push_back(text(node, name));
    }
    return values;
}

bool flag(const toml::table& fields, std::string_view name, bool fallback = false)
{
    const auto* node = fields.get(name);
    if (!node)
    {
        return fallback;
    }
    if (!node->is_boolean())
    {
        invalid(*node, name, "expected a boolean");
    }
    return node->as_boolean()->get();
}

std::size_t number(
    const toml::table& fields,
    std::string_view name,
    std::size_t fallback,
    std::size_t maximum,
    std::size_t minimum = 1
)
{
    const auto* node = fields.get(name);
    if (!node)
    {
        return fallback;
    }
    const auto value = node->value_exact<std::int64_t>();
    if (!value || *value < 0 || static_cast<std::uint64_t>(*value) < minimum
        || static_cast<std::uint64_t>(*value) > maximum)
    {
        invalid(*node, name, "expected an integer from " + std::to_string(minimum) + " to " + std::to_string(maximum));
    }
    return static_cast<std::size_t>(*value);
}

std::chrono::milliseconds duration(const toml::table& fields, std::string_view name, std::chrono::milliseconds fallback)
{
    return std::chrono::milliseconds(number(fields, name, fallback.count(), 86400000));
}

pace::tcp::endpoint endpoint(const toml::table& root)
{
    const auto& node = required(root, "listen");
    const auto value = text(node, "listen");
    try
    {
        return http::parse_listen_endpoint(value);
    }
    catch (const std::invalid_argument& e)
    {
        invalid(node, "listen", e.what());
    }
}

void proxy(http::site& site, const toml::node& node, const fs::path& base, paced::monitor& monitor)
{
    const auto& fields = table(
        node,
        "proxy",
        {"prefix",
         "upstreams",
         "balance",
         "strip_prefix",
         "timeout_ms",
         "max_connections",
         "max_idle_connections",
         "max_tunnels",
         "max_response_bytes",
         "relay_threshold",
         "idle_timeout_ms",
         "stream_idle_timeout_ms",
         "stream_timeout_ms",
         "tunnel_idle_timeout_ms",
         "tunnel_timeout_ms",
         "fail_timeout_ms",
         "preserve_host",
         "upstream_authority",
         "forwarded",
         "trusted_proxies",
         "upstream_ca",
         "cache_bytes"}
    );
    gateway::reverse_proxy_options options;
    options.strip_prefix = flag(fields, "strip_prefix");
    options.preserve_host = flag(fields, "preserve_host");
    if (fields.contains("upstream_authority"))
    {
        options.upstream_authority = field(fields, "upstream_authority");
    }
    if (fields.contains("forwarded"))
    {
        const auto mode = field(fields, "forwarded");
        using enum gateway::forwarded_headers;
        if (mode == "forwarded")
        {
            options.forwarded = forwarded;
        }
        else if (mode == "x_forwarded")
        {
            options.forwarded = x_forwarded;
        }
        else if (mode == "both")
        {
            options.forwarded = both;
        }
        else if (mode != "none")
        {
            invalid(required(fields, "forwarded"), "forwarded", "expected none, forwarded, x_forwarded or both");
        }
    }
    if (fields.contains("trusted_proxies"))
    {
        if (options.forwarded == gateway::forwarded_headers::none)
        {
            invalid(required(fields, "trusted_proxies"), "trusted_proxies", "select forwarded headers first");
        }
        options.trusted_proxies = strings(fields, "trusted_proxies");
    }
    if (const auto* ca = fields.get("upstream_ca"))
    {
#ifdef PACE_HAS_TLS
        const auto path = base / text(*ca, "upstream_ca");
        try
        {
            pace::tls::load_verify_file(options.upstream_tls.emplace(), path);
        }
        catch (const std::exception& e)
        {
            invalid(*ca, "upstream_ca", e.what());
        }
#else
        (void)base;
        invalid(*ca, "upstream_ca", "rebuild with --tls=y");
#endif
    }
    if (fields.contains("balance"))
    {
        const auto balance = field(fields, "balance");
        if (balance == "least_connections")
        {
            options.balance = gateway::load_balance::least_connections;
        }
        else if (balance != "round_robin")
        {
            invalid(required(fields, "balance"), "balance", "expected round_robin or least_connections");
        }
    }
    options.max_connections = number(fields, "max_connections", options.max_connections, 1000000);
    options.max_idle_connections = number(
        fields,
        "max_idle_connections",
        std::min(options.max_idle_connections, options.max_connections),
        options.max_connections,
        0
    );
    options.max_tunnels = number(fields, "max_tunnels", options.max_tunnels, 1000000, 0);
    options.relay_threshold = number(fields, "relay_threshold", 0, 2147483647, 0);
    options.max_response_bytes = number(fields, "max_response_bytes", options.max_response_bytes, 2147483647);
    options.cache.max_bytes = number(fields, "cache_bytes", 0, 2147483647, 0);
    options.timeout = duration(fields, "timeout_ms", options.timeout);
    options.idle_timeout = duration(fields, "idle_timeout_ms", options.idle_timeout);
    options.stream_idle_timeout = duration(fields, "stream_idle_timeout_ms", *options.stream_idle_timeout);
    options.tunnel_idle_timeout = duration(fields, "tunnel_idle_timeout_ms", *options.tunnel_idle_timeout);
    if (fields.contains("stream_timeout_ms"))
    {
        options.stream_timeout = duration(fields, "stream_timeout_ms", {});
    }
    if (fields.contains("tunnel_timeout_ms"))
    {
        options.tunnel_timeout = duration(fields, "tunnel_timeout_ms", {});
    }
    options.fail_timeout = duration(fields, "fail_timeout_ms", options.fail_timeout);
    auto prefix = field(fields, "prefix");
    auto upstreams = strings(fields, "upstreams");
    monitor.proxy(prefix, upstreams.size());
    try
    {
        site.proxy(std::move(prefix), std::move(upstreams), std::move(options));
    }
    catch (const std::exception& e)
    {
        invalid(node, "site.proxy", e.what());
    }
}

void mount_files(http::site& site, const toml::node& node, const fs::path& base)
{
    const auto& files =
        table(node, "files", {"prefix", "directory", "index", "max_file_bytes", "cache_control", "cache_bytes"});
    const auto directory = base / field(files, "directory");
    auto prefix = field(files, "prefix");
    gateway::static_files_options options;
    if (const auto* index = files.get("index"))
    {
        options.index = text(*index, "index", true);
    }
    if (const auto* control = files.get("cache_control"))
    {
        options.cache_control = text(*control, "cache_control", true);
    }
    options.max_file_bytes = number(files, "max_file_bytes", options.max_file_bytes, 2147483647);
    options.cache.max_bytes = number(files, "cache_bytes", 0, 2147483647, 0);
    try
    {
        site.mount(std::move(prefix), directory, std::move(options));
    }
    catch (const std::exception& e)
    {
        invalid(node, "site.files", e.what());
    }
}

#ifdef PACE_HAS_TLS
void certificate(http::site& site, const toml::node& node, const fs::path& base)
{
    const auto& fields = table(node, "tls", {"certificate", "key"});
    site.certificate(base / field(fields, "certificate"), base / field(fields, "key"));
}
#endif

void configure_site(http::app& app, const toml::node& node, const fs::path& base, bool secure, paced::monitor& monitor)
{
    const auto& fields = table(node, "site", {"hosts", "proxy", "files", "tls"});
    auto names = strings(fields, "hosts");
    auto& site = [&]() -> http::site&
    {
        try
        {
            return app.site(std::move(names));
        }
        catch (const std::invalid_argument& e)
        {
            invalid(required(fields, "hosts"), "hosts", e.what());
        }
    }();
    monitor.site(site.names().front());
    if (const auto* tls = fields.get("tls"))
    {
        if (!secure)
        {
            invalid(*tls, "site.tls", "requires a top-level tls table");
        }
#ifdef PACE_HAS_TLS
        certificate(site, *tls, base);
#endif
    }
    if (!fields.contains("proxy") && !fields.contains("files"))
    {
        invalid(node, "site", "expected at least one proxy or files route");
    }
    if (fields.contains("proxy"))
    {
        for (const auto& route : items(fields, "proxy"))
        {
            proxy(site, route, base, monitor);
        }
    }
    if (fields.contains("files"))
    {
        for (const auto& route : items(fields, "files"))
        {
            mount_files(site, route, base);
        }
    }
}

template <class Server>
void set_request_limits(Server& server, const toml::table& root)
{
    auto& limit = server.bounds.max_requests_per_connection;
    limit = number(root, "max_requests_per_connection", limit, 10000000);
    if (root.contains("max_request_bytes"))
    {
        const auto bytes = number(root, "max_request_bytes", 0, 2147483647);
        server.bounds.max_body_bytes = bytes;
        if constexpr (std::is_same_v<Server, pace::http1::server_options>)
        {
            // HTTP/1's streamed limit also caps outgoing responses. Admission limits only the request.
            server.admit = [bytes](const pace::http1::request_head&) { return pace::http1::admission::accept(bytes); };
        }
        else
        {
            server.bounds.max_streamed_body_bytes = bytes;
        }
    }
    server.request_timeout = duration(root, "request_timeout_ms", *server.request_timeout);
    server.send_timeout = duration(root, "send_timeout_ms", *server.send_timeout);
}

template <class Listener>
void configure_listener(Listener& listener, const toml::table& root)
{
    listener.accept_timeout = duration(root, "accept_timeout_ms", listener.accept_timeout);
    if (root.contains("max_connections"))
    {
        listener.max_connections = number(root, "max_connections", 0, 10000000);
    }
    set_request_limits(listener.http1, root);
#ifdef PACE_HAS_HTTP2
    set_request_limits(listener.http2, root);
#endif
}

void configure(http::app& app, http::run_options& options, const fs::path& path, paced::monitor& monitor)
{
    const auto base = fs::absolute(path).parent_path();
    const auto config = toml::parse_file(path.string());
    const auto& root = table(
        config,
        "config",
        {"listen",
         "workers",
         "max_requests_per_connection",
         "site",
         "tls",
         "accept_timeout_ms",
         "request_timeout_ms",
         "send_timeout_ms",
         "drain_timeout_ms",
         "max_request_bytes",
         "max_connections",
         "observability",
         "http3"}
    );
    const auto listen = endpoint(root);
    if (const auto* node = root.get("observability"))
    {
        const auto& fields = table(*node, "observability", {"listen", "access_log", "queue_capacity", "log_client_ip"});
        paced::settings settings;
        if (const auto* address = fields.get("listen"))
        {
            auto admin = endpoint(fields);
            if (admin.address != "127.0.0.1" && admin.address != "::1")
            {
                invalid(*address, "observability.listen", "expected 127.0.0.1 or [::1]");
            }
            if (admin.port == listen.port)
            {
                invalid(*address, "observability.listen", "use a separate port");
            }
            settings.listen = std::move(admin);
        }
        if (const auto* log = fields.get("access_log"))
        {
            settings.access_log = base / text(*log, "access_log");
            const auto& file = settings.access_log;
            if (!fs::is_directory(file.parent_path()) || (fs::exists(file) && !fs::is_regular_file(file))
                || (fs::exists(file) && fs::equivalent(file, path)))
            {
                invalid(*log, "observability.access_log", "expected a regular log file in an existing directory");
            }
            settings.client_ip = flag(fields, "log_client_ip");
            settings.capacity = number(fields, "queue_capacity", settings.capacity, 65536);
        }
        else if (fields.contains("queue_capacity") || fields.contains("log_client_ip") || !settings.listen)
        {
            invalid(*node, "observability", "enable listen or access_log, logging options require access_log");
        }
        monitor.configure(app, std::move(settings));
    }
    options.workers = number(root, "workers", 1, 256);
    options.drain_timeout = duration(root, "drain_timeout_ms", *options.drain_timeout);
    const bool http3 = flag(root, "http3");
    if (http3 && !root.contains("tls"))
    {
        invalid(required(root, "http3"), "http3", "requires a top-level tls table");
    }
    if (const auto* tls = root.get("tls"))
    {
#ifdef PACE_HAS_TLS
        certificate(app.default_site(), *tls, base);
        http::tls_listen_options listener;
        configure_listener(listener, root);
        if (http3)
        {
#ifdef PACE_HAS_HTTP3
            set_request_limits(listener.http3.emplace().server, root);
#else
            invalid(required(root, "http3"), "http3", "rebuild with --http3=y");
#endif
        }
        app.listen_tls(listen, std::move(listener));
        options.on_reload = [](std::exception_ptr error)
        {
            std::cerr
                << (error ? "certificate reload failed, keeping previous certificates\n" : "certificates reloaded\n");
        };
#else
        invalid(*tls, "tls", "rebuild with --tls=y");
#endif
    }
    else
    {
        http::listen_options listener;
        configure_listener(listener, root);
        app.listen(listen, std::move(listener));
    }
    for (const auto& site : items(root, "site"))
    {
        configure_site(app, site, base, root.contains("tls"), monitor);
    }
}
} // namespace

int main(int argc, char** argv)
{
    const std::string_view action = argc > 1 ? argv[1] : "";
    if (argc == 2 && action == "--version")
    {
        std::cout << "paced " << PACE_VERSION_STRING << " crypto=" << paced::crypto_backend() << '\n';
        return 0;
    }
    if (argc == 2 && action == "--features")
    {
        // Only build-time constants and known provider names enter this JSON.
        std::cout << R"({"version":")" << PACE_VERSION_STRING << R"(","crypto":")" << paced::crypto_backend()
                  << R"(","features":["http1")"
#ifdef PACE_HAS_TLS
                  << R"(,"tls")"
#endif
#ifdef PACE_HAS_HTTP2
                  << R"(,"http2")"
#endif
#ifdef PACE_HAS_HTTP3
                  << R"(,"http3")"
#endif
#ifdef PACE_HAS_DNS
                  << R"(,"dns")"
#endif
#ifdef PACE_HAS_IO_URING
                  << R"(,"io_uring")"
#endif
#if defined(PACE_HAS_CRYPTO) && defined(PACED_MLDSA_BOTAN)
                  << R"(,"mldsa_botan")"
#endif
                  << "]}\n";
        return 0;
    }
    if (argc != 4 || (action != "check" && action != "run") || std::string_view(argv[2]) != "-c")
    {
        std::cerr << "usage: paced --version | --features | (check|run) -c FILE.toml\n";
        return 2;
    }
    try
    {
        paced::monitor monitor;
        http::app app;
        http::run_options options;
        configure(app, options, argv[3], monitor);
        if (action == "check")
        {
            // serve() validates and loads certificates synchronously. Only starting the task binds sockets.
            (void)app.serve();
            std::cout << "configuration OK\n";
            return 0;
        }
        options.on_listening = [&monitor](std::span<const pace::tcp::endpoint> bound)
        {
            monitor.start();
            for (const auto& address : bound)
            {
                const bool v6 = address.address.find(':') != std::string::npos;
                std::cout << "listening on " << (v6 ? "[" : "") << address.address << (v6 ? "]" : "") << ':'
                          << address.port << std::endl;
            }
        };
        app.run(std::move(options));
    }
    catch (const toml::parse_error& e)
    {
        std::cerr << argv[3] << ':' << e.source().begin << ": " << e.description() << '\n';
        return 1;
    }
    catch (const std::exception& e)
    {
        std::cerr << argv[3] << ": " << e.what() << '\n';
        return 1;
    }
}
