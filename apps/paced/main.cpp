#include <pace/gateway.hpp>
#include "http/host_pattern.hpp"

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

std::string text(const toml::node& node, std::string_view name)
{
    auto value = node.value_exact<std::string>();
    if (!value || value->empty() || value->find('\0') != std::string::npos)
    {
        invalid(node, name, "expected a nonempty string without NUL");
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

std::size_t positive(const toml::table& fields, std::string_view name, std::size_t fallback, std::size_t maximum)
{
    const auto* node = fields.get(name);
    if (!node)
    {
        return fallback;
    }
    const auto value = node->value_exact<std::int64_t>();
    if (!value || *value <= 0 || static_cast<std::uint64_t>(*value) > maximum)
    {
        invalid(*node, name, "expected an integer from 1 to " + std::to_string(maximum));
    }
    return static_cast<std::size_t>(*value);
}

pace::tcp::endpoint endpoint(const toml::table& root)
{
    const auto& node = required(root, "listen");
    const auto value = text(node, "listen");
    http::parsed_authority address;
    try
    {
        address = http::parse_authority(value);
    }
    catch (const std::invalid_argument& e)
    {
        invalid(node, "listen", e.what());
    }
    if (!address.numeric || !address.port)
    {
        invalid(node, "listen", "expected an IP address and port, e.g. 127.0.0.1:8080 or [::1]:8080");
    }
    return {address.name, *address.port};
}

void proxy(http::site& site, const toml::node& node)
{
    const auto& fields =
        table(node, "proxy", {"prefix", "upstreams", "balance", "strip_prefix", "timeout_ms", "max_connections"});
    gateway::reverse_proxy_options options;
    options.strip_prefix = false;
    if (const auto* strip = fields.get("strip_prefix"))
    {
        if (!strip->is_boolean())
        {
            invalid(*strip, "strip_prefix", "expected a boolean");
        }
        options.strip_prefix = strip->as_boolean()->get();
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
    options.max_connections = positive(fields, "max_connections", options.max_connections, 1000000);
    options.max_idle_connections = std::min(options.max_idle_connections, options.max_connections);
    options.timeout = std::chrono::milliseconds(positive(fields, "timeout_ms", options.timeout.count(), 86400000));
    auto prefix = field(fields, "prefix");
    auto upstreams = strings(fields, "upstreams");
    try
    {
        site.proxy(std::move(prefix), std::move(upstreams), std::move(options));
    }
    catch (const std::exception& e)
    {
        invalid(node, "site.proxy", e.what());
    }
}

#ifdef PACE_HAS_TLS
void certificate(http::site& site, const toml::node& node, const fs::path& base)
{
    const auto& fields = table(node, "tls", {"certificate", "key"});
    site.certificate(base / field(fields, "certificate"), base / field(fields, "key"));
}
#endif

void configure_site(http::app& app, const toml::node& node, const fs::path& base, bool secure)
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
            proxy(site, route);
        }
    }
    if (fields.contains("files"))
    {
        for (const auto& route : items(fields, "files"))
        {
            const auto& files = table(route, "files", {"prefix", "directory"});
            const auto directory = base / field(files, "directory");
            const auto prefix = field(files, "prefix");
            try
            {
                site.mount(prefix, directory);
            }
            catch (const std::exception& e)
            {
                invalid(route, "site.files", e.what());
            }
        }
    }
}

void configure(http::app& app, http::run_options& options, const fs::path& path)
{
    const auto base = fs::absolute(path).parent_path();
    const auto config = toml::parse_file(path.string());
    const auto& root = table(config, "config", {"listen", "workers", "max_requests_per_connection", "site", "tls"});
    const auto listen = endpoint(root);
    options.workers = positive(root, "workers", 1, 256);
    pace::http1::server_options server;
    auto& limit = server.bounds.max_requests_per_connection;
    limit = positive(root, "max_requests_per_connection", limit, 10000000);
    if (const auto* tls = root.get("tls"))
    {
#ifdef PACE_HAS_TLS
        certificate(app.default_site(), *tls, base);
        app.listen_tls(listen, {.http1 = server});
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
        app.listen(listen, {.http1 = server});
    }
    for (const auto& site : items(root, "site"))
    {
        configure_site(app, site, base, root.contains("tls"));
    }
}
} // namespace

int main(int argc, char** argv)
{
    const std::string_view action = argc > 1 ? argv[1] : "";
    if (argc != 4 || (action != "check" && action != "run") || std::string_view(argv[2]) != "-c")
    {
        std::cerr << "usage: paced (check|run) -c FILE.toml\n";
        return 2;
    }
    try
    {
        http::app app;
        http::run_options options;
        configure(app, options, argv[3]);
        if (action == "check")
        {
            // serve() validates and loads certificates synchronously. Only starting the task binds sockets.
            (void)app.serve();
            std::cout << "configuration OK\n";
            return 0;
        }
        options.on_listening = [](std::span<const pace::tcp::endpoint> bound)
        {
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
