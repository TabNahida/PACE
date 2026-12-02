#ifdef PACE_HAS_HTTP3
#include "http_client/upgrade.hpp"

#include "http/pool.hpp"
#include "tls/protocol_driver.hpp"
#ifdef PACE_HAS_DNS
#include "dns/happy_eyeballs.hpp"
#endif

#include <pace/runtime/runtime.hpp>

#include <algorithm>
#include <limits>
#include <ranges>
#include <string_view>

namespace pace::http
{
namespace
{
using http_url::destination;

void skip_space(std::string_view& input)
{
    input.remove_prefix(std::min(input.find_first_not_of(" \t"), input.size()));
}

std::string_view token(std::string_view& input)
{
    constexpr std::string_view chars = "!#$%&'*+-.^`_|~0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    const auto size = std::min(input.find_first_not_of(chars), input.size());
    const auto value = input.substr(0, size);
    input.remove_prefix(size);
    return value;
}

bool take(std::string_view& input, char c)
{
    skip_space(input);
    if (!input.starts_with(c))
    {
        return false;
    }
    input.remove_prefix(1);
    return true;
}

std::string_view alt_member(std::string_view& field)
{
    bool quoted_value = false;
    for (std::size_t i = 0; i < field.size(); ++i)
    {
        if (quoted_value && field[i] == '\\' && i + 1 < field.size())
        {
            ++i;
        }
        else if (field[i] == '"')
        {
            quoted_value = !quoted_value;
        }
        else if (!quoted_value && field[i] == ',')
        {
            const auto member = field.substr(0, i);
            field.remove_prefix(i + 1);
            return member;
        }
    }
    return std::exchange(field, {});
}

std::optional<std::string> quoted(std::string_view& input)
{
    if (!take(input, '"'))
    {
        return {};
    }
    std::string result;
    while (!input.empty())
    {
        const char c = input.front();
        input.remove_prefix(1);
        if (c == '"')
        {
            return result;
        }
        if (c == '\\')
        {
            if (input.empty())
            {
                break;
            }
            result.push_back(input.front());
            input.remove_prefix(1);
        }
        else
        {
            result.push_back(c);
        }
    }
    return {};
}

std::optional<std::uint32_t> seconds_value(std::string_view value)
{
    if (value.empty())
    {
        return {};
    }
    std::uint32_t seconds = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (end != value.data() + value.size())
    {
        return {};
    }
    if (error == std::errc::result_out_of_range)
    {
        return std::numeric_limits<std::uint32_t>::max();
    }
    return error == std::errc{} ? std::optional{seconds} : std::nullopt;
}

std::optional<service_route> alt_service(const destination& url, std::string authority)
{
    if (authority.starts_with(':'))
    {
        const auto host = url.host.find(':') == std::string::npos ? url.host : "[" + url.host + "]";
        authority.insert(0, host);
    }
    if (!http_url::valid_connect_authority(authority))
    {
        return {};
    }
    auto endpoint = http_url::parse_url("https://" + authority);
    return service_route{std::move(endpoint), {}, std::move(authority), {}};
}

#ifdef PACE_HAS_DNS
std::optional<bool> requires_ech(const dns::service_binding& binding)
{
    const auto mandatory = std::ranges::find(binding.parameters, 0, &dns::service_parameter::key);
    if (mandatory == binding.parameters.end())
    {
        return false;
    }
    bool ech = false;
    const auto& value = mandatory->value;
    // The DNS decoder checks that every mandatory key is present, unique and sorted.
    for (std::size_t i = 0; i + 1 < value.size(); i += 2)
    {
        const auto key = static_cast<unsigned char>(value[i]) * 256u + static_cast<unsigned char>(value[i + 1]);
        if (key < 1 || key > 6)
        {
            return {};
        }
        ech = ech || key == 5;
    }
    return ech;
}
#endif
} // namespace

std::shared_ptr<upgrade_cache> upgrade_cache::get(io_context& io)
{
    static const auto key = std::make_shared<char>();
    auto create = [] { return std::make_shared<upgrade_cache>(); };
    auto* runtime = io.worker_runtime();
    return std::static_pointer_cast<upgrade_cache>(
        runtime ? runtime->shared_state(key, create) : io.local_state(key, create)
    );
}

upgrade_cache::origin upgrade_cache::key(const destination& url)
{
    auto host = ascii::to_lower(url.host);
    if (host.find(':') != std::string::npos)
    {
        const auto address = net::parse_socket_address(host, url.port, address_family::ipv6);
        host = net::socket_endpoint<tcp::endpoint>(address.data(), address.length).address;
    }
    return {std::move(host), url.port};
}

upgrade_cache::origin upgrade_cache::endpoint_key(const destination& url)
{
    auto endpoint = key(url);
    if (endpoint.first.ends_with('.'))
    {
        endpoint.first.pop_back();
    }
    return endpoint;
}

upgrade_cache::entry& upgrade_cache::insert(const origin& name)
{
    constexpr std::size_t max_origins = 256;
    if (!entries_.contains(name) && entries_.size() >= max_origins)
    {
        entries_.erase(entries_.begin());
    }
    return entries_[name];
}

std::vector<service_route> upgrade_cache::alternatives(const origin& name)
{
    const std::scoped_lock lock(mutex_);
    const auto found = entries_.find(name);
    if (found == entries_.end())
    {
        return {};
    }
    auto& entry = found->second;
    const auto now = clock::now();
    std::erase_if(entry.services, [now](const auto& alt) { return alt.expires <= now; });
    std::vector<service_route> services;
    if (entry.broken_until <= now)
    {
        for (const auto& alt : entry.services)
        {
            const auto blocked = entry.suppressed.find(endpoint_key(alt.service.endpoint));
            if (blocked == entry.suppressed.end() || blocked->second <= now)
            {
                services.push_back(alt.service);
            }
        }
    }
    return services;
}

bool upgrade_cache::broken(const origin& name)
{
    const std::scoped_lock lock(mutex_);
    const auto found = entries_.find(name);
    return found != entries_.end() && found->second.broken_until > clock::now();
}

void upgrade_cache::failed(const origin& name, std::chrono::milliseconds base)
{
    const std::scoped_lock lock(mutex_);
    auto& entry = insert(name);
    const auto now = clock::now();
    if (entry.broken_until <= now)
    {
        constexpr unsigned max_exponent = 8;
        entry.broken_until = now + base * (1u << entry.failures);
        entry.failures = std::min(entry.failures + 1, max_exponent);
    }
}

void upgrade_cache::succeeded(const origin& name)
{
    const std::scoped_lock lock(mutex_);
    if (auto found = entries_.find(name); found != entries_.end())
    {
        found->second.broken_until = {};
        found->second.failures = 0;
    }
}

bool upgrade_cache::suppressed(const origin& name, const origin& endpoint)
{
    const std::scoped_lock lock(mutex_);
    if (const auto found = entries_.find(name); found != entries_.end())
    {
        const auto route = found->second.suppressed.find(endpoint);
        return route != found->second.suppressed.end() && route->second > clock::now();
    }
    return false;
}

void upgrade_cache::misdirected(const origin& name, const origin& endpoint, std::chrono::milliseconds delay)
{
    const std::scoped_lock lock(mutex_);
    auto& routes = insert(name).suppressed;
    const auto now = clock::now();
    std::erase_if(routes, [now](const auto& entry) { return entry.second <= now; });
    constexpr std::size_t max_routes = 8;
    if (routes.size() >= max_routes && !routes.contains(endpoint))
    {
        routes.erase(routes.begin());
    }
    routes[endpoint] = now + delay;
}

void upgrade_cache::network_changed()
{
    const std::scoped_lock lock(mutex_);
    for (auto& [name, entry] : entries_)
    {
        std::erase_if(entry.services, [](const auto& alternative) { return !alternative.persist; });
        entry.broken_until = {};
        entry.failures = 0;
        entry.suppressed.clear();
    }
}

void upgrade_cache::observe(const destination& url, const header_map& headers)
{
    std::vector<alternative> services;
    bool update = false;
    bool clear = false;
    auto age = seconds_value(headers.get("age")).value_or(0);
    auto now = clock::now();
    for (const auto& field : headers)
    {
        if (!ascii::iequals(field.name, "alt-svc"))
        {
            continue;
        }
        std::string_view remaining = field.value;
        while (!remaining.empty())
        {
            auto input = alt_member(remaining);
            skip_space(input);
            const auto protocol = token(input);
            skip_space(input);
            if (protocol == "clear" && input.empty())
            {
                clear = true;
                break;
            }
            if (protocol.empty() || !take(input, '='))
            {
                continue;
            }
            auto authority = quoted(input);
            if (!authority)
            {
                continue;
            }
            std::uint32_t lifetime = 86400;
            bool persist = false;
            bool valid = true;
            while (take(input, ';'))
            {
                skip_space(input);
                const auto parameter = token(input);
                if (parameter.empty() || !take(input, '='))
                {
                    valid = false;
                    break;
                }
                skip_space(input);
                const bool is_quoted = input.starts_with('"');
                const auto value = is_quoted ? quoted(input) : std::optional{std::string(token(input))};
                if (!value || (!is_quoted && value->empty()))
                {
                    valid = false;
                    break;
                }
                if (ascii::iequals(parameter, "ma"))
                {
                    auto parsed = seconds_value(*value);
                    valid = valid && parsed.has_value();
                    lifetime = parsed.value_or(0);
                }
                if (ascii::iequals(parameter, "persist"))
                {
                    persist = persist || *value == "1";
                }
            }
            skip_space(input);
            if (valid && input.empty())
            {
                update = true;
                constexpr std::size_t max_services = 8;
                if (protocol == "h3" && lifetime > age && services.size() < max_services)
                {
                    if (auto service = alt_service(url, std::move(*authority)))
                    {
                        services.push_back({std::move(*service), now + std::chrono::seconds(lifetime - age), persist});
                    }
                }
            }
        }
    }
    if (clear || update)
    {
        const std::scoped_lock lock(mutex_);
        auto& entry = insert(key(url));
        entry.services = clear ? std::vector<alternative>{} : std::move(services);
    }
}

#ifdef PACE_HAS_DNS
namespace
{
bool offers_http2(const pool_options& options)
{
#ifdef PACE_HAS_HTTP2
    return options.version == protocol::http2
           || (options.version == protocol::http1 && options.auto_upgrade && options.auto_upgrade_http2);
#else
    (void)options;
    return false;
#endif
}

task<https_routes> https_services(dns::resolver& lookup, const destination& url, const pool_options& options)
{
    std::string name = url.host.ends_with('.') ? url.host : url.host + ".";
    if (url.port != 443)
    {
        name = "_" + std::to_string(url.port) + "._https." + name;
    }
    auto response = co_await lookup.query(name, dns::record_type::https);
    auto alias =
        std::ranges::find_if(response.records, [](const auto& rr) { return rr.as_service_binding()->priority == 0; });
    if (alias != response.records.end())
    {
        const auto target = alias->as_service_binding()->target;
        if (target == ".")
        {
            co_return https_routes{};
        }
        try
        {
            response = co_await lookup.query(target + ".", dns::record_type::https);
        }
        catch (const std::system_error& error)
        {
            if (!dns::missing(error.code()))
            {
                throw;
            }
            auto endpoint = url;
            endpoint.host = target + ".";
            co_return https_routes{
                {{std::move(endpoint),
                  {},
                  {},
                  {},
                  false,
                  false,
                  offers_http2(options),
                  options.version == protocol::http1}}
            };
        }
        if (std::ranges::any_of(
                response.records,
                [](const auto& rr) { return rr.as_service_binding()->priority == 0; }
            ))
        {
            co_return https_routes{};
        }
    }
    std::ranges::stable_sort(response.records, {}, [](const auto& rr) { return rr.as_service_binding()->priority; });
    https_routes routes;
    for (const auto& rr : response.records)
    {
        const auto& binding = *rr.as_service_binding();
        const auto alpn = binding.alpn();
        const auto mandatory_ech = requires_ech(binding);
        const bool no_default =
            std::ranges::find(binding.parameters, 2, &dns::service_parameter::key) != binding.parameters.end();
        const bool h3 = std::ranges::find(alpn, "h3") != alpn.end();
        const bool h2 = offers_http2(options) && std::ranges::find(alpn, "h2") != alpn.end();
        const bool h1 =
            options.version == protocol::http1 && (!no_default || std::ranges::find(alpn, "http/1.1") != alpn.end());
        if (!mandatory_ech || (!h3 && !h2 && !h1))
        {
            continue;
        }
        auto endpoint = url;
        endpoint.port = binding.port().value_or(url.port);
        if (!endpoint.port)
        {
            continue;
        }
        // A root TargetName means the owner with any port prefix removed.
        auto host = response.canonical_name;
        const auto prefix = host.find("._https.");
        if (host.starts_with('_') && prefix != std::string::npos)
        {
            host.erase(0, prefix + std::string_view("._https.").size());
        }
        endpoint.host = (binding.target == "." ? host : binding.target) + ".";
        auto hints = binding.ipv6hint();
        auto ipv4 = binding.ipv4hint();
        hints.insert(hints.end(), std::make_move_iterator(ipv4.begin()), std::make_move_iterator(ipv4.end()));
        routes.services.push_back(
            {std::move(endpoint),
             std::string(binding.ech().value_or("")),
             {},
             std::move(hints),
             *mandatory_ech,
             h3,
             h2,
             h1}
        );
    }
    routes.require_ech = !routes.services.empty()
                         && std::ranges::all_of(
                             routes.services,
                             [](const auto& service) { return !service.ech.empty() || service.require_ech; }
                         );
    co_return routes;
}
} // namespace
#endif

task<https_routes> discover_routes(
    [[maybe_unused]] io_context& io,
    [[maybe_unused]] const destination& url,
    [[maybe_unused]] const pool_options& options
)
{
#ifdef PACE_HAS_DNS
    if (!url.numeric)
    {
        dns::resolver lookup(io, options.dns_config);
        try
        {
            co_return co_await https_services(lookup, url, options);
        }
        catch (const std::system_error& error)
        {
            if (!dns::missing(error.code()))
            {
                throw;
            }
        }
    }
#endif
    co_return https_routes{};
}

quic::context quic_trust(const pool_options& options, std::string_view ech)
{
#ifdef PACE_HAS_NATIVE_TLS
    if (options.http3_tls)
    {
        auto settings = *options.http3_tls;
        settings.alpn = {"h3"};
        if (!ech.empty())
        {
            settings.ech_configs.assign(ech.begin(), ech.end());
        }
        return {quic::role::client, settings};
    }
#endif
    if (options.quic_config)
    {
        if (!ech.empty())
        {
            throw std::invalid_argument("opaque QUIC configuration cannot carry DNS ECH");
        }
        return *options.quic_config;
    }
#ifdef PACE_HAS_NATIVE_TLS
    std::optional<tls::config> settings;
#ifdef PACE_HAS_TLS
    if (options.tls_config && options.version != protocol::http3)
    {
        settings = tls::tls_driver::quic_settings(*options.tls_config);
        if (!settings)
        {
            throw std::invalid_argument("TCP TLS policy cannot be used for HTTP/3");
        }
    }
#endif
    if (settings || !ech.empty())
    {
        auto native = settings.value_or(tls::config{});
        native.alpn = {"h3"};
        native.ech_configs.assign(ech.begin(), ech.end());
        return {quic::role::client, native};
    }
#else
#ifdef PACE_HAS_TLS
    if (options.tls_config && options.version != protocol::http3)
    {
        throw std::invalid_argument("TCP TLS policy cannot be used for HTTP/3");
    }
#endif
    if (!ech.empty())
    {
        throw std::invalid_argument("QUIC backend does not support ECH");
    }
#endif
    quic::context trust;
    trust.set_alpn_protocols({"h3"});
    return trust;
}

task<quic::connection> connect_service(
    io_context& io,
    const destination& origin,
    const service_route& service,
    const quic::context& trust,
    const pool_options& options
)
{
    const auto& endpoint = service.endpoint;
    auto dial = [&](std::string address) -> task<quic::connection>
    {
        auto connection = co_await quic::connect(io, trust, {std::move(address), endpoint.port}, origin.host);
        if (options.version != protocol::http3 && connection.selected_protocol() != "h3")
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "HTTP/3 requires ALPN h3");
        }
#ifdef PACE_HAS_NATIVE_TLS
        if (service.require_ech && !connection.ech_accepted())
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "HTTP/3 service requires ECH");
        }
#endif
        co_return connection;
    };
#ifdef PACE_HAS_DNS
    if (!endpoint.numeric)
    {
        dns::resolver lookup(io, options.dns_config);
        if (!service.hints.empty())
        {
            // Hints can start a connection before the authoritative address lookups finish.
            dns::detail::address_race<quic::connection, decltype(dial)>
                race(lookup, endpoint.host, dial, deadline::after(options.dns_config.timeout));
            for (const auto& address : service.hints)
            {
                race.queue(address, address.find(':') == std::string::npos ? 1 : 0);
            }
            co_return co_await with_task_group([&](task_group& group) { return race.run(group, std::nullopt); });
        }
        co_return co_await dns::detail::connect_hostname<quic::connection>(lookup, endpoint.host, dial);
    }
#else
    http_url::require_numeric(endpoint);
#endif
    co_return co_await dial(endpoint.host);
}

#if defined(PACE_HAS_TLS) && (defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2))
namespace
{
io_context::timer_handle start_tcp_after(
    io_context& io,
    std::chrono::milliseconds delay,
    bool& start,
    channel<int>& changed
)
{
    return io.call_after(
        delay,
        [&]
        {
            start = true;
            changed.try_send(1);
        }
    );
}
} // namespace

task<connection_choice> race_transports(
    io_context& io,
    const destination& url,
    const pool_options& options,
    upgrade_cache& cache,
    const std::weak_ptr<pool_connection>& existing_tcp,
    const https_routes& discovered,
    task<tls::stream>& tcp,
    bool probe
)
{
    const auto origin = upgrade_cache::key(url);
    auto services = discovered.require_ech ? std::vector<service_route>{} : cache.alternatives(origin);
    if (!cache.broken(origin))
    {
        for (const auto& service : discovered.services)
        {
            if (service.h3 && !cache.suppressed(origin, upgrade_cache::endpoint_key(service.endpoint)))
            {
                auto route = service;
                route.require_ech = route.require_ech || discovered.require_ech;
                services.push_back(std::move(route));
            }
        }
    }
    if (services.empty() && probe)
    {
        co_return connection_choice{};
    }
    channel<int> changed(io, 1);
    connection_choice choice;
    std::exception_ptr tcp_failure;
    bool quic_finished = services.empty();
    bool attempted_quic = false;
    const bool allow_tcp = !probe && !discovered.require_ech;
    bool start_tcp = quic_finished;

    auto race = [&](task_group& group) -> task<void>
    {
        io_context::timer_handle timer;
        if (!quic_finished)
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    const auto token = co_await this_task::cancellation();
                    for (const auto& service : services)
                    {
                        try
                        {
                            if (service.require_ech && service.ech.empty())
                            {
                                continue;
                            }
                            const auto trust = quic_trust(options, service.ech);
                            if (!trust.verifies_peer())
                            {
                                continue;
                            }
                            attempted_quic = true;
                            auto connection = co_await connect_service(io, url, service, trust, options);
                            auto budget = std::max(options.http3_race_delay, std::chrono::milliseconds(50));
                            auto transport =
                                co_await http3::open_control_streams(std::move(connection), deadline::after(budget));
                            if (!choice.tcp && !choice.reuse_tcp)
                            {
                                choice.quic.emplace(connection_choice::h3_connection{std::move(transport), service});
                            }
                            break;
                        }
                        catch (const std::system_error&)
                        {
                            token.throw_if_cancelled();
                        }
                        catch (const std::invalid_argument&)
                        {
                            token.throw_if_cancelled();
                        }
                    }
                    quic_finished = true;
                    start_tcp = true;
                    changed.try_send(1);
                }
            );
            if (allow_tcp)
            {
                timer = start_tcp_after(io, options.http3_race_delay, start_tcp, changed);
            }
        }
        bool tcp_started = false;
        while (!choice.quic && !choice.tcp && !choice.reuse_tcp && (!quic_finished || (allow_tcp && !tcp_failure)))
        {
            if (allow_tcp && start_tcp && !tcp_started)
            {
                tcp_started = true;
                if (auto existing = existing_tcp.lock(); existing && !existing->retired
                                                         && existing->issued < existing->request_limit
                                                         && existing->jobs.size() < existing->capacity)
                {
                    choice.reuse_tcp = true;
                    break;
                }
                (void)group.spawn(
                    [&]() -> task<void>
                    {
                        try
                        {
                            auto transport = co_await std::move(tcp);
                            if (!choice.quic)
                            {
                                choice.tcp.emplace(std::move(transport));
                            }
                        }
                        catch (...)
                        {
                            tcp_failure = std::current_exception();
                        }
                        changed.try_send(1);
                    }
                );
            }
            (void)co_await changed.receive();
        }
        group.cancel();
    };
    co_await with_task_group(race);
    if (choice.quic)
    {
        cache.succeeded(origin);
    }
    else if (attempted_quic)
    {
        cache.failed(origin, options.http3_retry_delay);
    }
    if (tcp_failure && !choice.quic)
    {
        std::rethrow_exception(tcp_failure);
    }
    if (!probe && discovered.require_ech && !choice.quic)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "DNS HTTPS service requires ECH");
    }
    co_return choice;
}
#endif

} // namespace pace::http
#endif
