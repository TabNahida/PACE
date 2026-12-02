#include <pace/proxy/chain.hpp>
#include <pace/runtime/ascii.hpp>
#include "http/url.hpp"
#include "net/client_operation.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/environment.hpp"
#include "proxy/http_connect.hpp"
#include "proxy/http_forward.hpp"
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
#include <pace/http2/protocol.hpp>
#endif

#include <array>
#include <charconv>
#include <cstdlib>

namespace pace::proxy
{
namespace
{
std::string decode(std::string_view escaped)
{
    std::string out;
    while (!escaped.empty())
    {
        char next = escaped.front();
        escaped.remove_prefix(1);
        if (next == '%')
        {
            if (escaped.size() < 2)
            {
                throw std::invalid_argument("short proxy credential escape");
            }
            unsigned value{};
            const auto digits = escaped.substr(0, 2);
            auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
            if (error != std::errc{} || end != digits.data() + digits.size())
            {
                throw std::invalid_argument("invalid proxy credential escape");
            }
            next = static_cast<char>(value);
            escaped.remove_prefix(2);
        }
        out.push_back(next);
    }
    return out;
}

std::string basic(const credentials& login)
{
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto data = login.username + ":" + login.password;
    std::string output;
    unsigned bits = 0;
    unsigned count = 0;
    for (unsigned char ch : data)
    {
        bits = (bits << 8) | ch;
        count += 8;
        while (count >= 6)
        {
            count -= 6;
            output += alphabet[(bits >> count) & 63U];
        }
    }
    if (count)
    {
        output += alphabet[(bits << (6 - count)) & 63U];
    }
    while (output.size() % 4)
    {
        output += '=';
    }
    return output;
}

std::string connect_authority(const address& dest)
{
    (void)encode_request(command::connect, dest);
    return (dest.host.find(':') == std::string_view::npos ? dest.host : "[" + dest.host + "]") + ":"
           + std::to_string(dest.port);
}

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
struct h2_proxy_stream
{
    http2::connection connection;
    http::tunnel inner;

    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        return inner.read_some(bytes);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return inner.write_all(bytes);
    }

    task<void> shutdown_write()
    {
        return inner.shutdown_write();
    }

    io_context& context() const noexcept
    {
        return inner.context();
    }

    void close() noexcept
    {
        inner.close();
        connection.close();
    }
};

task<http::tunnel> h2_connect(stream transport, const address& destination, const std::optional<credentials>& login)
{
    http2::connection connection(http::tunnel::own(std::move(transport)), connect_authority(destination), {}, true);
    http::request request{.method = "CONNECT", .target = {}, .version = {}, .body = {}};
    if (login)
    {
        request.headers.push_back({"Proxy-Authorization", "Basic " + basic(*login), true});
    }
    auto inner = co_await connection.open_tunnel(std::move(request));
    co_return http::tunnel::own(h2_proxy_stream{std::move(connection), std::move(inner)});
}

constexpr bool negotiate_http2 = true;
#else
constexpr bool negotiate_http2 = false;
#endif

} // namespace

task<void> chain::http_connect(stream& conn, const address& dest, const std::optional<credentials>& login)
{
    auto authority = connect_authority(dest);
    auto request = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
    if (login)
    {
        request += "Proxy-Authorization: Basic " + basic(*login) + "\r\n";
    }
    co_await pace::write(conn, request + "\r\n");
    constexpr std::size_t maximum = 16384;
    constexpr std::string_view terminator = "\r\n\r\n";
    std::array<char, 1024> buffer{};
    std::string head;
    std::size_t total = 0;
    for (unsigned reads = 1; total < maximum; ++reads)
    {
        auto bytes = as_writable_bytes(std::span(buffer)).first(std::min(buffer.size(), maximum - total));
        const auto size = co_await conn.read_some(bytes);
        if (!size)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_reset), "EOF in CONNECT response head");
        }
        // Only the last three bytes of the previous read can start a new delimiter.
        const auto search = head.size() > 3 ? head.size() - 3 : 0;
        total += size;
        head.append(buffer.data(), size);
        for (auto marker = head.find(terminator, search); marker != std::string::npos; marker = head.find(terminator))
        {
            const auto end = marker + terminator.size();
            const auto status = connect_status(std::string_view(head).substr(0, end));
            if (status / 100 == 2)
            {
                if (end < head.size())
                {
                    conn.replay(std::string_view(head).substr(end));
                }
                co_return;
            }
            if (status / 100 != 1 || status == 101)
            {
                throw std::system_error(make_error_code(reply::denied), "proxy returned " + std::to_string(status));
            }
            head.erase(0, end);
        }
        // Some compilers accumulate native stack frames on consecutive synchronous coroutine transfers.
        if (reads % 32 == 0)
        {
            co_await conn.context().yield();
        }
    }
    throw std::system_error(std::make_error_code(std::errc::message_size), "CONNECT response exceeds 16 KiB");
}

namespace
{
std::string bypass_host(std::string_view host)
{
    if (host.starts_with('[') && host.ends_with(']'))
    {
        host = host.substr(1, host.size() - 2);
    }
    if (host.ends_with('.'))
    {
        host.remove_suffix(1);
    }
    return ascii::to_lower(std::string(host));
}

bool dns_name(std::string_view host)
{
    constexpr std::string_view characters = "abcdefghijklmnopqrstuvwxyz0123456789-_.";
    return !host.empty() && host.front() != '.' && host.back() != '.' && host.find("..") == std::string_view::npos
           && host.find_first_not_of(characters) == std::string_view::npos;
}

bool bypass(std::string_view list, const address& destination)
{
    const auto host = bypass_host(destination.host);
    const auto ip = parse_ip(host);
    const auto host_is_dns = ip.family == AF_UNSPEC && dns_name(host);
    while (!list.empty())
    {
        auto comma = list.find(',');
        auto item = list.substr(0, comma);
        list.remove_prefix(comma == std::string_view::npos ? list.size() : comma + 1);
        auto start = item.find_first_not_of(" \t");
        if (start == std::string_view::npos)
        {
            continue;
        }
        item = item.substr(start, item.find_last_not_of(" \t") - start + 1);
        if (item == "*")
        {
            return true;
        }
        if (item.find('/') != std::string_view::npos)
        {
            if (ip.family != AF_UNSPEC && in_subnet(host, item))
            {
                return true;
            }
            continue;
        }
        auto end = item.rfind(':');
        if (end != std::string_view::npos && (item.find(':') == end || (item.front() == '[' && item.find(']') < end)))
        {
            if (item.substr(end + 1) != std::to_string(destination.port))
            {
                continue;
            }
            item = item.substr(0, end);
        }
        if (item.starts_with('.'))
        {
            item.remove_prefix(1);
        }
        const auto suffix = bypass_host(item);
        const auto rule = parse_ip(suffix);
        if (ip.family != AF_UNSPEC || rule.family != AF_UNSPEC)
        {
            if (ip.family != AF_UNSPEC && ip == rule)
            {
                return true;
            }
            continue;
        }
        if (host_is_dns && dns_name(suffix) && (host == suffix || host.ends_with("." + suffix)))
        {
            return true;
        }
    }
    return false;
}
} // namespace

chain::chain(const std::vector<std::string>& urls)
{
    for (const auto& url : urls)
    {
        append(url);
    }
}

void chain::append(std::string_view url)
{
    append(url, client_authenticator{});
}

void chain::append(std::string_view url, client_authenticator auth)
{
    auto split = url.find("://");
    if (split == std::string_view::npos)
    {
        throw std::invalid_argument("missing proxy scheme");
    }
    auto scheme = ascii::to_lower(std::string(url.substr(0, split)));
    const bool socks = scheme == "socks5" || scheme == "socks5h";
    if (!socks && scheme != "http" && scheme != "https")
    {
        throw std::invalid_argument("unsupported proxy scheme");
    }
    std::string_view authority(url);
    authority.remove_prefix(split + 3);
    if (authority.ends_with('/'))
    {
        authority.remove_suffix(1);
    }
    if (authority.find_first_of("/?#") != std::string_view::npos)
    {
        throw std::invalid_argument("proxy URL requires an authority");
    }
    std::optional<credentials> login;
    if (auto at = authority.find('@'); at != std::string_view::npos)
    {
        auto info = authority.substr(0, at);
        auto colon = info.find(':');
        if (colon == std::string_view::npos)
        {
            throw std::invalid_argument("proxy URL needs username and password");
        }
        login = credentials{decode(info.substr(0, colon)), decode(info.substr(colon + 1))};
        if (socks)
        {
            (void)encode_credentials(*login);
        }
        authority.remove_prefix(at + 1);
    }
    auto peer = http::http_url::parse_url(
        (scheme == "https" ? std::string("https://") : std::string("http://")) + std::string(authority)
    );
    auto host_end = authority.starts_with('[') ? authority.find(']') : 0;
    if (socks && authority.find(':', host_end) == std::string_view::npos)
    {
        peer.port = 1080;
    }
    if (auth && (!socks || login))
    {
        throw std::invalid_argument("a SOCKS auth policy needs a SOCKS URL without userinfo");
    }
    hops_.push_back({std::move(scheme), {std::move(peer.host), peer.port}, std::move(login), std::move(auth)});
}

std::string environment_url(const address& destination, bool secure)
{
    const auto env = [](const char* name, const char* fallback)
    {
        const char* value = std::getenv(name);
        return value ? value : std::getenv(fallback);
    };
    if (const auto* list = env("no_proxy", "NO_PROXY"); list && bypass(list, destination))
    {
        return {};
    }
    const char* url = secure ? env("https_proxy", "HTTPS_PROXY") : env("http_proxy", "HTTP_PROXY");
    if (!url || !*url)
    {
        url = env("all_proxy", "ALL_PROXY");
    }
    return url ? url : "";
}

chain chain::from_environment(const address& destination, bool secure)
{
    chain result;
    if (auto url = environment_url(destination, secure); !url.empty())
    {
        result.append(url);
    }
    return result;
}

task<connection> chain::establish(
    std::size_t count,
    command cmd,
    address target,
    tcp::connect_options options,
    bool forward_http
) const
{
    auto transport = co_await dial(count ? hops_.front().proxy : target, std::move(options));
    address bound = from_endpoint(transport.local_endpoint());
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& hop = hops_[i];
        auto next = i + 1 < count ? hops_[i + 1].proxy : target;
        const auto operation = i + 1 < count ? command::connect : cmd;
        if (hop.scheme == "http" || hop.scheme == "https")
        {
            if (operation != command::connect)
            {
                throw std::system_error(make_error_code(reply::command_unsupported));
            }
            const bool forward = forward_http && i + 1 == count;
            if (hop.scheme == "https")
            {
                co_await with_deadline(
                    deadline::after(limits.authentication),
                    transport.start_proxy_tls(hop.proxy.host, trust, negotiate_http2 && !forward, forward)
                );
            }
            if (forward)
            {
                break;
            }
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
            if (transport.selected_protocol() == "h2")
            {
                auto local = transport.local_endpoint();
                auto peer = transport.peer_endpoint();
                auto tunnel = co_await with_deadline(
                    deadline::after(limits.request),
                    h2_connect(std::move(transport), next, hop.login)
                );
                transport = stream(std::move(tunnel), std::move(local), std::move(peer));
                continue;
            }
#endif
            co_await with_deadline(deadline::after(limits.request), http_connect(transport, next, hop.login));
        }
        else
        {
            if (hop.auth)
            {
                co_await hop.auth(transport, limits, operation);
            }
            else if (hop.login)
            {
                authentication auth{password_method{*hop.login, {}}};
                co_await auth.negotiate(transport, side::client, limits);
            }
            else
            {
                authentication auth{no_auth{}};
                co_await auth.negotiate(transport, side::client, limits);
            }
            if (hop.scheme == "socks5" && !numeric(next.host))
            {
                auto hosts = co_await resolve_addresses(next.host);
                next.host = std::move(hosts.front());
            }
            bound = co_await request_command(transport, operation, std::move(next), limits);
        }
    }
    co_return connection{std::move(transport), std::move(bound)};
}

task<stream> chain::connect(address destination, tcp::connect_options options) const
{
    auto result = co_await establish(hops_.size(), command::connect, std::move(destination), std::move(options));
    co_return std::move(result.transport);
}

bool http_forward::available(const chain& route) noexcept
{
    return !route.hops_.empty() && (route.hops_.back().scheme == "http" || route.hops_.back().scheme == "https");
}

task<stream> http_forward::connect(const chain& route)
{
    auto result = co_await route.establish(route.hops_.size(), command::connect, {}, {}, true);
    co_return std::move(result.transport);
}

void http_forward::prepare(const chain& route, const http::http_url::destination& url, http::request& request)
{
    request.target = "http://" + url.authority + url.target;
    if (const auto& login = route.hops_.back().login)
    {
        request.headers.erase_if([](const auto& field) { return ascii::iequals(field.name, "Proxy-Authorization"); });
        request.headers.push_back({"Proxy-Authorization", "Basic " + basic(*login), true});
    }
}

task<udp_association> chain::associate() const
{
    if (hops_.empty())
    {
        throw std::invalid_argument("UDP ASSOCIATE requires a SOCKS5 proxy");
    }
    std::vector<connection> controls;
    for (std::size_t i = 0; i < hops_.size(); ++i)
    {
        auto ctl = co_await establish(i + 1, command::udp_associate, {}, {});
        if (ctl.bound.host == "0.0.0.0" || ctl.bound.host == "::")
        {
            ctl.bound.host = hops_[i].proxy.host;
        }
        controls.emplace_back(std::move(ctl));
    }
    co_return co_await udp_association::attach(std::move(controls), hops_.back().scheme == "socks5", std::nullopt);
}
} // namespace pace::proxy

namespace pace::tcp
{
task<proxy::stream> connect(std::string hostname, std::uint16_t port, proxy::connect_options options)
{
    co_return co_await net::client_operation(
        options.client,
        options.proxy.connect({std::move(hostname), port}, std::move(options.client.transport))
    );
}

task<proxy::stream> connect(endpoint target, proxy::connect_options options)
{
    return connect(std::move(target.address), target.port, std::move(options));
}
} // namespace pace::tcp
#ifdef PACE_HAS_TLS
namespace pace::tls
{
task<stream> connect(tcp::endpoint target, std::string peer_name, proxy::connect_options options)
{
    auto work = [&]() -> task<stream>
    {
        auto tunnel = co_await options.proxy.connect(
            {std::move(target.address), target.port},
            std::move(options.client.transport)
        );
        std::optional<context> trust;
        const auto* config = options.client.tls;
        if (!config)
        {
            config = &trust.emplace();
        }
        stream secure(std::move(tunnel), *config);
        co_await secure.handshake(std::move(peer_name));
        co_return secure;
    };
    co_return co_await net::client_operation(options.client, work());
}
} // namespace pace::tls
#endif
