#include <pace/http1/forward_proxy.hpp>
#include <pace/runtime/ascii.hpp>
#include "http/multiplex_fields.hpp"
#include "http/url.hpp"
#include "http1/header_scan.hpp"
#include "http1/reason_phrase.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pace::http1
{
namespace
{
using ascii::iequals;

void validate(const proxy_handler& handle, const proxy_server_options& options)
{
    if (!handle)
    {
        throw std::invalid_argument("serve_proxy needs a handler");
    }
    if (!std::ranges::all_of(
            options.realm,
            [](unsigned char c) { return c >= 0x20 && c < 0x7f && c != '"' && c != '\\'; }
        ))
    {
        throw std::invalid_argument("invalid forward-proxy realm");
    }
}

// The host and port of an authority the HTTP/1 server has already validated. Throws std::invalid_argument for one
// that names no host PACE can reach.
proxy_target split_authority(std::string_view authority, bool secure)
{
    auto url = http::http_url::parse_url(std::string(secure ? "https://" : "http://").append(authority));
    return {std::move(url.host), url.port};
}

// The connection options of every Connection field.
std::vector<std::string_view> connection_options(const http::request& head)
{
    std::vector<std::string_view> tokens;
    for (const auto& field : head.headers)
    {
        if (!iequals(field.name, "connection"))
        {
            continue;
        }
        std::string_view value = field.value;
        while (!value.empty())
        {
            const auto comma = value.find(',');
            auto token = value.substr(0, comma);
            const auto first = token.find_first_not_of(" \t");
            if (first != std::string_view::npos)
            {
                tokens.push_back(token.substr(first, token.find_last_not_of(" \t") - first + 1));
            }
            if (comma == std::string_view::npos)
            {
                break;
            }
            value.remove_prefix(comma + 1);
        }
    }
    return tokens;
}

// Fields that concern only the client's connection to the proxy (RFC 9110 section 7.6.1).
bool hop_by_hop(std::string_view name) noexcept
{
    return iequals(name, "connection") || iequals(name, "keep-alive") || iequals(name, "proxy-connection")
           || iequals(name, "proxy-authorization") || iequals(name, "proxy-authenticate") || iequals(name, "te");
}

// The head for the origin: the request line in origin form, Host first, the end-to-end fields as received (framing
// included, since the body follows as received), and a Connection field for one request on the connection.
std::string forwarded_head(const http::request& head, bool upgrade)
{
    const auto nominated = connection_options(head);
    std::string result;
    result.reserve(256);
    result.append(head.method).append(" ").append(head.target).append(" ").append(head.version).append("\r\n");
    result.append("Host: ").append(head.header("Host")).append("\r\n");
    for (const auto& field : head.headers)
    {
        const std::string_view name = field.name;
        if (iequals(name, "host") || hop_by_hop(name))
        {
            continue;
        }
        if (iequals(name, "upgrade"))
        {
            if (!upgrade)
            {
                continue;
            }
        }
        else if (std::ranges::any_of(nominated, [&](std::string_view token) { return iequals(token, name); }))
        {
            continue;
        }
        result.append(name).append(": ").append(field.value).append("\r\n");
    }
    result.append(upgrade ? "Connection: Upgrade\r\n\r\n" : "Connection: close\r\n\r\n");
    return result;
}

// Answers a request the proxy does not hand over. The server keeps the connection when the request had no body.
task<void> refuse(http::body_writer& writer, http::response reply)
{
    const auto body = std::exchange(reply.body, {});
    auto starting = writer.start(std::move(reply), body.size());
    co_await std::move(starting);
    co_await writer.write(body);
}

task<void> refuse(http::body_writer& writer, unsigned status, std::string_view body)
{
    return refuse(writer, http::response{.status = status, .body = std::string(body)});
}

task<void> take_session(
    http::request incoming,
    http::body_writer& writer,
    const proxy_server_options& options,
    std::optional<proxy_request>& session
)
{
    auto type = proxy_request::kind::forward;
    proxy_target target;
    try
    {
        if (incoming.method == "CONNECT")
        {
            type = proxy_request::kind::connect;
            target = split_authority(incoming.target, false);
        }
        else if (incoming.form == http::target_form::absolute)
        {
            const bool secure = incoming.target_scheme == "https";
            if (secure && !options.forward_https)
            {
                co_await refuse(writer, 400, "https:// targets are not forwarded\n");
                co_return;
            }
            target = split_authority(incoming.target_authority, secure);
        }
        else
        {
            const auto host = incoming.header("Host");
            if (!options.forward_origin_form || host.empty())
            {
                co_await refuse(writer, 400, "Not a proxy request\n");
                co_return;
            }
            target = split_authority(host, incoming.connection && incoming.connection->secure);
        }
    }
    catch (const std::invalid_argument&)
    {
        target.port = 0;
    }
    if (target.port == 0)
    {
        co_await refuse(writer, 400, "Bad Request\n");
        co_return;
    }

    std::string user;
    if (options.verify)
    {
        bool accepted = false;
        if (auto credentials = http::parse_basic_authorization(incoming.header("Proxy-Authorization")))
        {
            const proxy_login login{std::move(*credentials), incoming.connection};
            accepted = co_await options.verify(login);
            if (accepted)
            {
                user = login.credentials.username;
            }
        }
        if (!accepted)
        {
            http::response challenge{.status = 407, .body = "Proxy Authentication Required\n"};
            challenge.headers.push_back({"Proxy-Authenticate", "Basic realm=\"" + options.realm + "\""});
            auto refusing = refuse(writer, std::move(challenge));
            co_await std::move(refusing);
            co_return;
        }
    }

    std::string head;
    if (type == proxy_request::kind::forward)
    {
        const bool upgrade = !incoming.header("Upgrade").empty()
                             && std::ranges::any_of(
                                 connection_options(incoming),
                                 [](std::string_view token) { return iequals(token, "upgrade"); }
                             );
        head = forwarded_head(incoming, upgrade);
    }
    const bool answer_now = type == proxy_request::kind::connect && !options.defer_connect_answer;
    std::optional<http::tunnel> connection;
    if (answer_now)
    {
        http::response established{.status = 200, .body = {}, .content_type = {}};
        auto accepting = writer.accept_tunnel(std::move(established), http::tunnel_ownership::owned);
        connection.emplace(co_await std::move(accepting));
    }
    else
    {
        auto taking = writer.takeover(http::tunnel_ownership::owned);
        connection.emplace(co_await std::move(taking));
    }
    session.emplace(
        proxy_request{
            .type = type,
            .target = std::move(target),
            .user = std::move(user),
            .forwarded_head = std::move(head),
            .connection = std::move(*connection),
            .head = std::move(incoming),
            .answered = answer_now,
        }
    );
}

task<void> serve_heads(tcp::stream client, http::handler heads, server_options options, const std::string& pre_read)
{
    if (pre_read.empty())
    {
        return serve_connection(std::move(client), std::move(heads), std::move(options));
    }
    return serve_connection(std::move(client), std::move(heads), std::move(options), as_bytes(pre_read));
}

#ifdef PACE_HAS_TLS
task<void> serve_heads(tls::stream client, http::handler heads, server_options options, const std::string&)
{
    return serve_connection(std::move(client), std::move(heads), std::move(options));
}
#endif

template <class Transport>
task<void> run_proxy(Transport client, proxy_handler handle, proxy_server_options options, std::string pre_read)
{
    validate(handle, options);
    std::optional<proxy_request> session;
    http::handler heads = [&session, &options](http::request incoming, http::body_reader&, http::body_writer& writer)
    { return take_session(std::move(incoming), writer, options, session); };
    auto serving = serve_heads(std::move(client), std::move(heads), options.server, pre_read);
    co_await std::move(serving);
    if (session)
    {
        auto running = handle(std::move(*session));
        session.reset();
        co_await std::move(running);
    }
}

// Reads `prefix` before the bytes of `connection`; everything else goes to the connection.
class replaying_stream
{
public:
    replaying_stream(std::string prefix, http::tunnel connection)
        : prefix_(std::move(prefix))
        , connection_(std::move(connection))
    {
    }

    task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        if (offset_ < prefix_.size() && !buffer.empty())
        {
            return replay(buffer);
        }
        return connection_.read_some(buffer);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return connection_.write_all(bytes);
    }

    task<void> shutdown_write()
    {
        return connection_.shutdown_write();
    }

    void close() noexcept
    {
        connection_.close();
    }

    [[nodiscard]] bool is_open() const noexcept
    {
        return connection_.is_open();
    }

    // An owned tunnel supports concurrent I/O, and replaying the prefix touches only this object's read side.
    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return true;
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return connection_.context();
    }

private:
    task<std::size_t> replay(std::span<std::byte> buffer)
    {
        if (!connection_.is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), "stream closed");
        }
        const auto count = std::min(buffer.size(), prefix_.size() - offset_);
        std::copy_n(reinterpret_cast<const std::byte*>(prefix_.data() + offset_), count, buffer.data());
        offset_ += count;
        if (offset_ == prefix_.size())
        {
            std::string{}.swap(prefix_);
            offset_ = 0;
        }
        co_return count;
    }

    std::string prefix_;
    std::size_t offset_ = 0;
    http::tunnel connection_;
};
} // namespace

task<void> proxy_request::answer(http::response reply)
{
    if (answered || !connection.is_open())
    {
        throw std::logic_error("forward-proxy request already answered or its connection gone");
    }
    if (reply.status < 200 || reply.status > 599)
    {
        throw std::invalid_argument("invalid forward-proxy answer status");
    }
    const bool opens = type == kind::connect && reply.status < 300;
    if (opens && (!reply.body.empty() || !reply.trailers.empty() || reply.chunked))
    {
        throw std::invalid_argument("a 2xx CONNECT answer has no body");
    }
    std::string encoded = "HTTP/1.1 " + std::to_string(reply.status) + " ";
    encoded.append(opens ? std::string_view("Connection Established") : reason(reply.status)).append("\r\n");
    bool typed = false;
    for (const auto& field : reply.headers)
    {
        const std::string_view name = field.name;
        if (!http::multiplex_fields::valid_token(name) || !header_scan::valid_value(field.value))
        {
            throw std::invalid_argument("invalid HTTP header");
        }
        if (iequals(name, "content-length") || iequals(name, "transfer-encoding") || iequals(name, "connection")
            || iequals(name, "trailer"))
        {
            throw std::invalid_argument("HTTP framing fields are managed by PACE");
        }
        typed = typed || iequals(name, "content-type");
        encoded.append(name).append(": ").append(field.value).append("\r\n");
    }
    if (!opens)
    {
        if (!typed && !reply.content_type.empty())
        {
            if (!header_scan::valid_value(reply.content_type))
            {
                throw std::invalid_argument("invalid HTTP header");
            }
            encoded.append("Content-Type: ").append(reply.content_type).append("\r\n");
        }
        encoded.append("Content-Length: ").append(std::to_string(reply.body.size())).append("\r\n");
        encoded.append("Connection: close\r\n");
    }
    encoded.append("\r\n");
    if (!opens)
    {
        encoded.append(reply.body);
    }
    answered = true;
    try
    {
        co_await connection.write_all(as_bytes(encoded));
        if (!opens)
        {
            co_await connection.shutdown_write();
            connection.close();
        }
    }
    catch (...)
    {
        connection.close();
        throw;
    }
}

any_stream proxy_request::into_stream()
{
    if (forwarded_head.empty())
    {
        return {std::move(connection)};
    }
    return {replaying_stream(std::exchange(forwarded_head, {}), std::move(connection))};
}

task<void> serve_proxy(tcp::stream client, proxy_handler handle, proxy_server_options options)
{
    return run_proxy(std::move(client), std::move(handle), std::move(options), std::string{});
}

task<void> serve_proxy(
    tcp::stream client,
    proxy_handler handle,
    proxy_server_options options,
    std::span<const std::byte> pre_read
)
{
    return run_proxy(std::move(client), std::move(handle), std::move(options), std::string(as_string_view(pre_read)));
}

#ifdef PACE_HAS_TLS
task<void> serve_proxy(tls::stream client, proxy_handler handle, proxy_server_options options)
{
    return run_proxy(std::move(client), std::move(handle), std::move(options), std::string{});
}
#endif
} // namespace pace::http1
