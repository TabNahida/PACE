#include <pace/proxy/chain.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/base64.hpp>
#include "http/datagram.hpp"
#include "http/multiplex_fields.hpp"
#include "http/url.hpp"
#include "net/client_operation.hpp"
#include "proxy/connect_ip.hpp"
#include "proxy/connect_udp.hpp"
#include "proxy/datagram_route.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/environment.hpp"
#include "proxy/http_connect.hpp"
#include "proxy/http_forward.hpp"
#include "proxy/stream_access.hpp"
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
#include <pace/http2/protocol.hpp>
#include "http2/pool.hpp"
#endif

#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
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

// Unlike http::basic_authorization, sends whatever the proxy URL's userinfo decoded to, as PACE always has.
std::string basic(const credentials& login)
{
    return base64::encode(login.username + ":" + login.password);
}

std::string connect_authority(const address& dest)
{
    (void)socks5::wire::encode_request(command::connect, dest);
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

task<http::tunnel> h2_connect(
    stream transport,
    const address& destination,
    const std::optional<credentials>& login,
    const http::header_map& fields
)
{
    http2::connection connection(
        http::tunnel::own(std::move(transport)),
        connect_authority(destination),
        http::scheme::https
    );
    http::request request{.method = "CONNECT", .target = {}, .version = {}, .body = {}};
    if (login)
    {
        request.headers.push_back({"Proxy-Authorization", "Basic " + basic(*login), true});
    }
    for (const auto& field : fields)
    {
        request.headers.push_back(field);
    }
    // The forwarding form reports a refused CONNECT's response instead of throwing, so its status maps to
    // reply::denied as over HTTP/1.1.
    http::streamed_response_handler discard_body;
    http::response_head_handler no_interim;
    auto [head, inner] = co_await http2::connection_access::open_tunnel(
        connection,
        std::move(request),
        std::move(discard_body),
        std::move(no_interim)
    );
    if (!inner)
    {
        throw connect_refused(head.status);
    }
    co_return http::tunnel::own(h2_proxy_stream{std::move(connection), std::move(*inner)});
}

constexpr bool negotiate_http2 = true;
#else
constexpr bool negotiate_http2 = false;
#endif

void require_running_context(const client_options& options)
{
    if (options.context && options.context != &this_context())
    {
        throw std::logic_error("proxy operation must run on its selected io_context");
    }
}

// The HTTP/1.1 CONNECT exchange: replays bytes read past the final 2xx head.
task<void> http1_connect(
    stream& conn,
    const address& dest,
    const std::optional<credentials>& login,
    const http::header_map& fields
)
{
    auto authority = connect_authority(dest);
    auto request = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n";
    if (login)
    {
        request += "Proxy-Authorization: Basic " + basic(*login) + "\r\n";
    }
    for (const auto& field : fields)
    {
        request += field.name + ": " + field.value + "\r\n";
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
                    detail::stream_access::replay(conn, std::string_view(head).substr(end));
                }
                co_return;
            }
            if (status / 100 != 1 || status == 101)
            {
                throw connect_refused(status);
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

// One HTTP CONNECT hop through the proxy at the other end of `transport`, within `timeout`: HTTP/2 when its ALPN
// selected h2, HTTP/1.1 otherwise. Used by chains and by http_connect() over a caller's transport.
task<stream> connect_hop(
    stream transport,
    const address& next,
    const std::optional<credentials>& login,
    std::chrono::milliseconds timeout,
    http::header_map fields = {}
)
{
    const auto expires = deadline::after(timeout);
    for (const auto& field : fields)
    {
        const auto name = ascii::to_lower(field.name);
        if (!http::multiplex_fields::valid_regular_field(name, field.value)
            || !http::multiplex_fields::valid_field_value(field.value) || name == "host" || name == "content-length"
            || name == "te" || name == "trailer" || name == "proxy-authorization" || name == "expect")
        {
            throw std::invalid_argument("invalid or reserved CONNECT field");
        }
    }
    if (transport.selected_protocol() == "h2")
    {
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
        if (!transport.supports_concurrent_io())
        {
            // An HTTP/2 connection reads frames while it writes.
            throw std::system_error(
                std::make_error_code(std::errc::operation_not_supported),
                "HTTP/2 CONNECT needs a transport that allows a concurrent read and write"
            );
        }
        auto local = transport.local_endpoint();
        auto peer = transport.remote_endpoint();
        auto tunnel = co_await with_deadline(expires, h2_connect(std::move(transport), next, login, fields));
        co_return detail::stream_access::tunnel(std::move(tunnel), std::move(local), std::move(peer));
#else
        throw std::system_error(
            std::make_error_code(std::errc::operation_not_supported),
            "HTTP/2 CONNECT requires the http2 and tls modules"
        );
#endif
    }
    co_await with_deadline(expires, http1_connect(transport, next, login, fields));
    co_return transport;
}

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
    append_hop(url, client_authenticator{});
}

void chain::append_hop(std::string_view url, client_authenticator auth)
{
    auto split = url.find("://");
    if (split == std::string_view::npos)
    {
        throw std::invalid_argument("missing proxy scheme");
    }
    auto scheme = ascii::to_lower(std::string(url.substr(0, split)));
    const bool socks = scheme == "socks5" || scheme == "socks5h";
    if (!socks && scheme != "http" && scheme != "https" && scheme != "masque")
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
            (void)socks5::wire::encode_credentials(*login);
        }
        authority.remove_prefix(at + 1);
    }
    auto peer = http::http_url::parse_url(
        ((scheme == "https" || scheme == "masque") ? std::string("https://") : std::string("http://"))
        + std::string(authority)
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

std::string environment_url(const address& destination, std::string_view scheme)
{
    if (scheme.empty() || scheme.size() > 32
        || scheme.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789+-.") != std::string_view::npos)
    {
        throw std::invalid_argument("invalid proxy environment scheme");
    }
    // CGI exposes the request's Proxy header as HTTP_PROXY (httpoxy), so ignore it inside a CGI request.
    const bool cgi = std::getenv("REQUEST_METHOD") != nullptr;
    const auto env = [cgi](const std::string& name, bool uppercase) -> const char*
    {
#if defined(_WIN32)
        // Windows environment names ignore case, so http_proxy is HTTP_PROXY there.
        if (cgi && name == "http_proxy")
        {
            return nullptr;
        }
#endif
        const char* value = std::getenv(name.c_str());
        if (!value && uppercase)
        {
            std::string upper(name);
            std::ranges::transform(
                upper,
                upper.begin(),
                [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }
            );
            if (upper != "HTTP_PROXY" || !cgi)
            {
                value = std::getenv(upper.c_str());
            }
        }
        return value;
    };
    if (const auto* list = env("no_proxy", true); list && bypass(list, destination))
    {
        return {};
    }
    const char* url = env(std::string(scheme) + "_proxy", true);
    if (!url || !*url)
    {
        url = env("all_proxy", true);
    }
    return url ? url : "";
}

chain chain::from_environment(const address& destination, std::string_view scheme)
{
    chain result;
    if (auto url = environment_url(destination, scheme); !url.empty())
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
    auto transport = co_await detail::dial(count ? hops_.front().proxy : target, std::move(options));
    address bound = from_endpoint(transport.local_endpoint());
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& hop = hops_[i];
        auto next = i + 1 < count ? hops_[i + 1].proxy : target;
        const auto operation = i + 1 < count ? command::connect : cmd;
        if (hop.scheme == "masque")
        {
            throw std::system_error(make_error_code(reply::command_unsupported), "masque:// requires CONNECT-UDP");
        }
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
                    deadline::after(handshake.authentication_timeout),
                    transport.start_proxy_tls(hop.proxy.host, trust, negotiate_http2 && !forward, forward)
                );
            }
            if (forward)
            {
                break;
            }
            transport = co_await connect_hop(std::move(transport), next, hop.login, handshake.request_timeout);
        }
        else
        {
            if (hop.auth)
            {
                co_await hop.auth(transport, handshake, operation);
            }
            else if (hop.login)
            {
                const authentication auth{password_method{*hop.login, {}}};
                co_await auth.negotiate(transport, role::client, handshake);
            }
            else
            {
                const authentication auth{no_auth{}};
                co_await auth.negotiate(transport, role::client, handshake);
            }
            if (hop.scheme == "socks5" && !numeric(next.host))
            {
                auto hosts = co_await resolve_addresses(next.host);
                next.host = std::move(hosts.front());
            }
            bound = co_await detail::request_command(transport, operation, std::move(next), handshake);
        }
    }
    co_return connection{std::move(transport), std::move(bound)};
}

task<stream> http_connect(
    any_stream transport,
    address target,
    std::optional<credentials> login,
    handshake_options options
)
{
    return http_connect(std::move(transport), std::move(target), std::move(login), options, {});
}

task<stream> http_connect(
    any_stream transport,
    address target,
    std::optional<credentials> login,
    handshake_options options,
    http::header_map fields
)
{
    stream conn(std::move(transport));
    co_return co_await connect_hop(std::move(conn), target, login, options.request_timeout, std::move(fields));
}

task<stream> chain::connect(address destination, client_options options) const
{
    auto work = [](const chain& route, address target, tcp::connect_options transport) -> task<stream>
    {
        auto result = co_await route.establish(route.hops_.size(), command::connect, std::move(target), transport);
        co_return std::move(result.transport);
    };
    auto transport = std::move(options.transport);
    co_return co_await net::client_operation(options, work(*this, std::move(destination), std::move(transport)));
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

namespace
{
http::header_map upgrade_fields(std::string_view head)
{
    http::header_map headers;
    head.remove_prefix(head.find("\r\n") + 2);
    while (head != "\r\n")
    {
        const auto end = head.find("\r\n");
        const auto line = head.substr(0, end);
        const auto colon = line.find(':');
        auto value = line.substr(colon + 1);
        const auto first = value.find_first_not_of(" \t");
        if (first != std::string_view::npos)
        {
            value = value.substr(first, value.find_last_not_of(" \t") - first + 1);
        }
        else
        {
            value = {};
        }
        headers.push_back({std::string(line.substr(0, colon)), std::string(value)});
        head.remove_prefix(end + 2);
    }
    return headers;
}

} // namespace

task<http::datagram_tunnel> chain::upgrade_datagrams(
    stream transport,
    const std::string& authority,
    const http::request& request,
    std::string_view protocol
)
{
    auto wire = "GET https://" + authority + request.target + " HTTP/1.1\r\nHost: " + authority
                + "\r\nConnection: Upgrade\r\nUpgrade: " + std::string(protocol) + "\r\nCapsule-Protocol: ?1\r\n";
    if (const auto auth = request.header("Proxy-Authorization"); !auth.empty())
    {
        wire.append("Proxy-Authorization: ").append(auth).append("\r\n");
    }
    co_await pace::write(transport, wire + "\r\n");
    constexpr std::size_t limit = 16384;
    constexpr std::string_view delimiter = "\r\n\r\n";
    std::array<char, 1024> buffer{};
    std::string response;
    std::size_t total = 0;
    while (total < limit)
    {
        const auto size = co_await transport.read_some(
            as_writable_bytes(std::span(buffer)).first(std::min(buffer.size(), limit - total))
        );
        if (!size)
        {
            throw http::protocol_error("EOF in " + std::string(protocol) + " response");
        }
        const auto search = response.size() > 3 ? response.size() - 3 : 0;
        total += size;
        response.append(buffer.data(), size);
        for (auto marker = response.find(delimiter, search); marker != std::string::npos;
             marker = response.find(delimiter))
        {
            const auto end = marker + delimiter.size();
            const auto head = std::string_view(response).substr(0, end);
            const auto status = connect_status(head);
            if (status == 101)
            {
                http::response incoming{.status = status, .body = {}, .headers = upgrade_fields(head)};
                http::datagram_access::validate(incoming);
                if (!head.starts_with("HTTP/1.1 ") || !has_upgrade_token(incoming.headers, protocol))
                {
                    throw http::protocol_error("invalid " + std::string(protocol) + " Upgrade response");
                }
                transport.replay(std::string_view(response).substr(end));
                co_return http::datagram_tunnel(http::tunnel::own(std::move(transport)));
            }
            if (status / 100 != 1)
            {
                throw std::system_error(
                    make_error_code(reply::denied),
                    std::string(protocol) + " returned " + std::to_string(status)
                );
            }
            response.erase(0, end);
        }
    }
    throw std::system_error(
        std::make_error_code(std::errc::message_size),
        std::string(protocol) + " response exceeds 16 KiB"
    );
}

#ifdef PACE_HAS_HTTP3
namespace
{
task<quic::connection> dial_masque(
    const address& peer,
    const tls::config* trust,
    const quic::transport_options& transport
)
{
    std::optional<tls::config> defaults;
    if (!trust)
    {
        defaults.emplace();
        defaults->alpn = {"h3"};
        trust = &*defaults;
    }
    const auto url = http::http_url::parse_url("https://" + connect_authority(peer));
    co_return co_await http3::connect_url(this_context(), *trust, url, transport);
}
} // namespace
#endif

task<opened_datagrams> datagram_route::open(
    const chain& route,
    http::request request,
    std::string_view protocol,
    client_options options
)
{
    const auto& hop = route.hops_.back();
    if (hop.scheme == "http" || hop.scheme.starts_with("socks5"))
    {
        throw std::system_error(
            make_error_code(reply::command_unsupported),
            std::string(protocol) + " requires https:// or masque://"
        );
    }
    request.method = "CONNECT";
    request.connect_protocol = std::string(protocol);
    if (hop.login)
    {
        request.headers.push_back({"Proxy-Authorization", "Basic " + basic(*hop.login), true});
    }
    const auto authority = connect_authority(hop.proxy);
    const auto expires = deadline::after(route.handshake.request_timeout);
    if (hop.scheme == "masque")
    {
#ifdef PACE_HAS_HTTP3
        if (route.hops_.size() != 1)
        {
            throw std::invalid_argument("masque:// requires a direct HTTP/3 proxy hop");
        }
        auto transport =
            co_await with_deadline(expires, dial_masque(hop.proxy, route.quic_trust, route.quic_transport));
        auto local = transport.local_endpoint();
        auto connection = std::make_shared<http3::connection>(std::move(transport), authority);
        auto tunnel = co_await with_deadline(expires, connection->open_datagrams(std::move(request)));
        co_return opened_datagrams{connection, std::move(tunnel), std::move(local), connection};
#else
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "masque:// requires HTTP/3");
#endif
    }

    auto prior = co_await with_deadline(
        expires,
        route.establish(route.hops_.size() - 1, command::connect, hop.proxy, std::move(options.transport))
    );
    auto& transport = prior.transport;
    co_await with_deadline(expires, transport.start_proxy_tls(hop.proxy.host, route.trust, negotiate_http2, false));
    const auto socket = transport.local_endpoint();
    udp::endpoint local{socket.address, socket.port, socket.family, socket.scope_id};
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
    if (transport.selected_protocol() == "h2")
    {
        auto connection = std::make_shared<http2::connection>(
            http::tunnel::own(std::move(transport)),
            authority,
            http::scheme::https
        );
        auto tunnel = co_await with_deadline(expires, connection->open_datagrams(std::move(request)));
        co_return opened_datagrams{std::move(connection), std::move(tunnel), std::move(local), nullptr};
    }
#endif
    auto tunnel =
        co_await with_deadline(expires, chain::upgrade_datagrams(std::move(transport), authority, request, protocol));
    co_return opened_datagrams{nullptr, std::move(tunnel), std::move(local), nullptr};
}

task<udp_association> chain::associate(address destination, client_options options) const
{
    require_running_context(options);
    if (hops_.empty() || hops_.back().scheme.starts_with("socks5"))
    {
        co_return co_await associate(std::move(options));
    }
    const connect_udp_template uri(
        connect_udp_path.empty() ? default_connect_udp_template : std::string_view(connect_udp_path)
    );
    http::request request{.method = "CONNECT", .target = uri.expand(destination)};
    auto opened = co_await datagram_route::open(*this, std::move(request), "connect-udp", std::move(options));
    co_return udp_association(
        std::make_shared<udp_association::masque_state>(
            std::move(opened.session),
            std::move(opened.tunnel),
            std::move(destination),
            std::move(opened.local),
            std::move(opened.http3_session)
        )
    );
}

task<ip_tunnel> chain::connect_ip(ip_scope scope, client_options options) const
{
    require_running_context(options);
    if (hops_.empty())
    {
        throw std::system_error(
            make_error_code(reply::command_unsupported),
            "CONNECT-IP requires an https:// or masque:// proxy"
        );
    }
    const connect_ip_template uri(
        connect_ip_path.empty() ? default_connect_ip_template : std::string_view(connect_ip_path)
    );
    http::request request{.method = "CONNECT", .target = uri.expand(scope)};
    const auto expires = deadline::after(handshake.request_timeout);
    auto opened = co_await datagram_route::open(*this, std::move(request), "connect-ip", std::move(options));
    co_return co_await ip_tunnel_access::client(std::move(opened), std::move(scope), expires);
}

task<udp_association> chain::associate(client_options options) const
{
    require_running_context(options);
    if (hops_.empty())
    {
        throw std::invalid_argument("UDP ASSOCIATE requires a SOCKS5 proxy");
    }
    if (std::ranges::any_of(hops_, [](const auto& hop) { return !hop.scheme.starts_with("socks5"); }))
    {
        throw std::system_error(make_error_code(reply::command_unsupported), "CONNECT-UDP requires a UDP destination");
    }
    std::vector<connection> controls;
    for (std::size_t i = 0; i < hops_.size(); ++i)
    {
        auto ctl = co_await establish(i + 1, command::udp_associate, {}, options.transport);
        if (ctl.bound.host.empty() || ctl.bound.host == "0.0.0.0" || ctl.bound.host == "::")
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
    co_return co_await options.proxy.get().connect({std::move(hostname), port}, std::move(options.client));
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
        auto tunnel = co_await options.proxy.get().connect({std::move(target.address), target.port}, options.client);
        std::optional<tls::config> trust;
        const auto* config = options.client.tls;
        if (!config)
        {
            config = &trust.emplace();
        }
        stream secure(std::move(tunnel), *config, role::client);
        co_await secure.handshake(std::move(peer_name));
        co_return secure;
    };
    co_return co_await net::client_operation(options.client, work());
}
} // namespace pace::tls
#endif
