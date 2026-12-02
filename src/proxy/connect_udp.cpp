#include "proxy/connect_udp.hpp"

#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/url.hpp"
#include "proxy/endpoints.hpp"

#include <atomic>
#include <charconv>

namespace pace::proxy
{
namespace
{
constexpr std::string_view host_variable = "{target_host}";
constexpr std::string_view port_variable = "{target_port}";
constexpr std::size_t encoded_host_limit = std::size_t{3} * 254;

bool unreserved(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-'
           || c == '_' || c == '~';
}

std::string encode_host(std::string_view host)
{
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string encoded;
    for (unsigned char c : host)
    {
        if (unreserved(static_cast<char>(c)))
        {
            encoded.push_back(static_cast<char>(c));
        }
        else
        {
            encoded.push_back('%');
            encoded.push_back(hex[c >> 4]);
            encoded.push_back(hex[c & 15]);
        }
    }
    return encoded;
}

std::optional<std::string> decode_host(std::string_view encoded)
{
    std::string host;
    while (!encoded.empty())
    {
        if (encoded.front() == '%' && encoded.size() >= 3)
        {
            unsigned value{};
            const auto* end = encoded.data() + 3;
            const auto parsed = std::from_chars(encoded.data() + 1, end, value, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0)
            {
                return {};
            }
            host.push_back(static_cast<char>(value));
            encoded.remove_prefix(3);
        }
        else if (unreserved(encoded.front()))
        {
            host.push_back(encoded.front());
            encoded.remove_prefix(1);
        }
        else
        {
            return {};
        }
    }
    return host;
}

bool valid_host(const std::string& host)
{
    if (numeric(host))
    {
        return true;
    }
    auto name = std::string_view(host);
    if (name.ends_with('.'))
    {
        name.remove_suffix(1);
    }
    if (name.empty() || name.size() > 253 || name.find_first_not_of("0123456789.") == std::string_view::npos)
    {
        return false;
    }
    while (!name.empty())
    {
        const auto dot = name.find('.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-'
            || label.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")
                   != std::string_view::npos)
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            return true;
        }
        name.remove_prefix(dot + 1);
    }
    return false;
}

std::optional<address> decode_target(std::string_view encoded, std::string_view port)
{
    if (port.empty() || port.size() > 5 || encoded.empty() || encoded.size() > encoded_host_limit)
    {
        return {};
    }
    unsigned value{};
    const auto* first = port.data();
    const auto* end = first + port.size();
    const auto parsed = std::from_chars(first, end, value);
    auto host = decode_host(encoded);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0 || value > 65535 || !host || !valid_host(*host))
    {
        return {};
    }
    return address{std::move(*host), static_cast<std::uint16_t>(value)};
}

std::optional<std::string> request_path(const http::request& request)
{
    if (request.target.starts_with('/'))
    {
        return request.target;
    }
    if (request.version != "HTTP/1.1")
    {
        return {};
    }
    try
    {
        const auto url = http::http_url::parse_url(request.target);
        if (request.target.find('#') == std::string::npos && ascii::iequals(url.authority, request.header("Host")))
        {
            return url.target;
        }
    }
    catch (const std::invalid_argument&)
    {
        return {};
    }
    return {};
}

} // namespace

bool has_connect_udp_upgrade(const http::header_map& headers)
{
    const auto* upgrade = headers.find("Upgrade");
    if (upgrade == headers.end() || !ascii::iequals(upgrade->value, "connect-udp")
        || std::find_if(
               upgrade + 1,
               headers.end(),
               [](const auto& field) { return ascii::iequals(field.name, "Upgrade"); }
           ) != headers.end())
    {
        return false;
    }
    for (const auto& entry : headers)
    {
        if (!ascii::iequals(entry.name, "Connection"))
        {
            continue;
        }
        auto tokens = std::string_view(entry.value);
        while (!tokens.empty())
        {
            const auto comma = tokens.find(',');
            auto token = tokens.substr(0, comma);
            auto first = token.find_first_not_of(" \t");
            if (first != std::string_view::npos
                && ascii::iequals(token.substr(first, token.find_last_not_of(" \t") - first + 1), "upgrade"))
            {
                return true;
            }
            tokens.remove_prefix(comma == std::string_view::npos ? tokens.size() : comma + 1);
        }
    }
    return false;
}

namespace
{
bool is_connect_udp(const http::request& req)
{
    return req.connect_protocol == "connect-udp" || ascii::iequals(req.header("Upgrade"), "connect-udp");
}

bool valid_request(const http::request& req)
{
    const auto& headers = req.headers;
    const bool h1 = req.version == "HTTP/1.1";
    if (headers.find("Content-Length") != headers.end() || headers.find("Content-Type") != headers.end()
        || headers.find("Transfer-Encoding") != headers.end() || req.chunked || !req.body.empty())
    {
        return false;
    }
    if (h1)
    {
        return req.method == "GET" && has_connect_udp_upgrade(headers) && !req.header("host").empty();
    }
    return (req.version == "HTTP/2" || req.version == "HTTP/3") && req.method == "CONNECT"
           && req.connect_protocol == "connect-udp";
}

struct session_slot
{
    std::atomic<std::size_t>& active;
    bool acquired = false;

    session_slot(std::atomic<std::size_t>& count, std::size_t limit)
        : active(count)
    {
        auto previous = active.load(std::memory_order_relaxed);
        while (previous < limit)
        {
            if (active.compare_exchange_weak(previous, previous + 1, std::memory_order_relaxed))
            {
                acquired = true;
                break;
            }
        }
    }

    session_slot(const session_slot&) = delete;
    session_slot& operator=(const session_slot&) = delete;

    ~session_slot()
    {
        if (acquired)
        {
            active.fetch_sub(1, std::memory_order_relaxed);
        }
    }
};

using clock = std::chrono::steady_clock;

struct udp_relay
{
    http::datagram_tunnel& tunnel;
    udp::socket& socket;
    udp::endpoint target;
    clock::time_point last_activity = clock::now();

    task<void> to_target()
    {
        while (auto incoming = co_await tunnel.receive())
        {
            const auto payload = udp_payload(*incoming);
            if (payload && payload->size() <= udp_payload_limit)
            {
                try
                {
                    co_await socket.send_to(as_bytes(*payload), target);
                    last_activity = clock::now();
                }
                catch (const std::system_error& error)
                {
                    if (error.code() != std::errc::message_size)
                    {
                        throw;
                    }
                }
            }
        }
    }

    task<void> to_client()
    {
        for (;;)
        {
            const auto incoming = co_await socket.receive();
            if (!incoming.truncated && incoming.sender.address == target.address && incoming.sender.port == target.port
                && incoming.data.size() <= udp_limit(tunnel))
            {
                if (co_await send_udp(tunnel, as_bytes(incoming.data)))
                {
                    last_activity = clock::now();
                }
            }
        }
    }

    task<void> idle(std::chrono::milliseconds timeout) const
    {
        auto& io = socket.context();
        while (clock::now() < last_activity + timeout)
        {
            co_await io.sleep_for(last_activity + timeout - clock::now());
        }
    }
};

task<void> stop_on_exit(task_group& group, task<void> work)
{
    try
    {
        co_await std::move(work);
    }
    catch (const std::system_error&)
    {
        group.cancel();
        co_return;
    }
    catch (const http::protocol_error&)
    {
        group.cancel();
        co_return;
    }
    group.cancel();
}

task<unsigned> relay_target(
    const connect_udp_options& options,
    access_request access,
    socket_options socket_options,
    const http::request& req,
    http::body_writer& writer
)
{
    const auto token = co_await this_task::cancellation();
    std::vector<std::string> resolved;
    try
    {
        resolved =
            co_await with_deadline(deadline::after(options.setup_timeout), resolve_addresses(access.target.host));
    }
    catch (const std::system_error&)
    {
        if (token.stop_requested())
        {
            throw;
        }
        co_return 502;
    }
    auto& io = this_context();
    std::optional<udp::socket> socket;
    udp::endpoint destination;
    bool permitted = false;
    for (auto& host : resolved)
    {
        access.target.host = normalize_host(std::move(host));
        if (options.authorize_endpoint && !options.authorize_endpoint(access))
        {
            continue;
        }
        permitted = true;
        const bool ipv6 = access.target.host.find(':') != std::string::npos;
        try
        {
            udp::bind_options bind{.interface_index = socket_options.interface_index.value_or(0)};
            socket.emplace(io, udp::endpoint{ipv6 ? "::" : "0.0.0.0", 0}, bind);
            try
            {
                socket->set_dont_fragment(true);
            }
            catch (const std::system_error& error)
            {
                if (error.code() != std::errc::operation_not_supported && error.code() != std::errc::no_protocol_option)
                {
                    socket.reset();
                    throw;
                }
            }
        }
        catch (const std::system_error&)
        {
            continue;
        }
        destination = {access.target.host, access.target.port};
        break;
    }
    if (!socket)
    {
        co_return permitted ? 502 : 403;
    }
    http::response head{};
    if (req.version == "HTTP/1.1")
    {
        head.status = 101;
        head.headers.push_back({"Upgrade", "connect-udp"});
    }
    auto tunnel = co_await writer.accept_datagrams(std::move(head));
    udp_relay relay{tunnel, *socket, std::move(destination)};
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(stop_on_exit(group, relay.to_target()));
            (void)group.spawn(stop_on_exit(group, relay.to_client()));
            (void)group.spawn(stop_on_exit(group, relay.idle(options.idle_timeout)));
            co_await group.join();
        }
    );
    co_return 0;
}

struct connect_udp_handler
{
    connect_udp_options options;
    std::atomic<std::size_t> active{0};

    explicit connect_udp_handler(connect_udp_options value)
        : options(std::move(value))
    {
    }

    task<unsigned> handle(http::request& req, http::body_writer& writer)
    {
        const auto path = request_path(req);
        auto target = path ? options.uri.parse(*path) : std::nullopt;
        if (!target || !valid_request(req))
        {
            co_return 400;
        }
        std::string user;
        if (options.authenticate)
        {
            auto identity = options.authenticate(req);
            if (!identity)
            {
                co_return 407;
            }
            user = std::move(*identity);
        }
        access_request access{
            req.connection ? req.connection->peer.value_or(tcp::endpoint{"", 0}) : tcp::endpoint{"", 0},
            std::move(user),
            command::udp_associate,
            std::move(*target)
        };
        const auto decision = options.authorize ? options.authorize(access) : access_decision{.allow = false};
        if (!decision.allow)
        {
            co_return 403;
        }
        if (decision.target)
        {
            access.target = *decision.target;
        }
        if (!valid_host(access.target.host) || !access.target.port)
        {
            co_return 400;
        }
        const session_slot slot(active, options.max_sessions);
        if (!slot.acquired)
        {
            co_return 503;
        }
        co_return co_await relay_target(options, std::move(access), decision.socket, req, writer);
    }
};
} // namespace

connect_udp_template::connect_udp_template(std::string_view pattern)
{
    const auto host = pattern.find(host_variable);
    const auto port = pattern.find(port_variable);
    if (host == std::string_view::npos || port == std::string_view::npos || !pattern.starts_with('/')
        || pattern.find_first_of("#\\") != std::string_view::npos || pattern.size() > 4096
        || std::ranges::any_of(pattern, [](unsigned char c) { return c <= 0x20 || c >= 0x7f; }))
    {
        throw std::invalid_argument("invalid CONNECT-UDP URI template");
    }
    host_first_ = host < port;
    const auto first = std::min(host, port);
    const auto second = std::max(host, port);
    const auto end_first = first + (host_first_ ? host_variable.size() : port_variable.size());
    prefix_ = pattern.substr(0, first);
    delimiter_ = pattern.substr(end_first, second - end_first);
    suffix_ = pattern.substr(second + (host_first_ ? port_variable.size() : host_variable.size()));
    for (const auto* literal : {&prefix_, &delimiter_, &suffix_})
    {
        if (literal->find_first_of("{}") != std::string::npos)
        {
            throw std::invalid_argument("CONNECT-UDP template needs one simple expansion per variable");
        }
    }
}

std::string connect_udp_template::expand(const address& target) const
{
    if (!target.port || !valid_host(target.host))
    {
        throw std::invalid_argument("invalid CONNECT-UDP target");
    }
    auto host = encode_host(target.host);
    auto port = std::to_string(target.port);
    return prefix_ + (host_first_ ? host : port) + delimiter_ + (host_first_ ? port : host) + suffix_;
}

std::optional<address> connect_udp_template::parse(std::string_view path) const
{
    if (!path.starts_with(prefix_) || !path.ends_with(suffix_) || path.size() <= prefix_.size() + suffix_.size())
    {
        return {};
    }
    path.remove_prefix(prefix_.size());
    path.remove_suffix(suffix_.size());
    if (path.size() > delimiter_.size() + encoded_host_limit + 5)
    {
        return {};
    }
    std::optional<address> result;
    for (auto middle = path.find(delimiter_, 1); middle < path.size(); middle = path.find(delimiter_, middle + 1))
    {
        const auto left = path.substr(0, middle);
        const auto right = path.substr(middle + delimiter_.size());
        auto target = host_first_ ? decode_target(left, right) : decode_target(right, left);
        if (target)
        {
            if (result)
            {
                return {};
            }
            result = std::move(target);
        }
    }
    return result;
}

http::handler connect_udp(connect_udp_options options)
{
    if (!options.max_sessions || options.idle_timeout.count() <= 0 || options.setup_timeout.count() <= 0)
    {
        throw std::invalid_argument("invalid CONNECT-UDP session limits");
    }
    auto state = std::make_shared<connect_udp_handler>(std::move(options));
    return http::streaming_route{
        [state](http::request req, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            const auto result = co_await state->handle(req, writer);
            if (result)
            {
                http::response head{};
                head.status = result;
                if (result == 407)
                {
                    head.headers.push_back({"Proxy-Authenticate", "Basic realm=\"CONNECT-UDP\""});
                }
                if (result == 502)
                {
                    head.headers.push_back({"Proxy-Status", "PACE; error=destination_unavailable"});
                }
                co_await writer.start(std::move(head), 0);
            }
        },
        [](const http::request&) { return http::immediate_response(http::text("", 405)); },
        is_connect_udp
    };
}
} // namespace pace::proxy
