#include <pace/http1/forward_proxy.hpp>
#include <pace/net/relay.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include "http/multiplex_fields.hpp"
#include "http/url.hpp"
#include "http1/header_scan.hpp"
#include "http1/reason_phrase.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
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
std::vector<std::string_view> connection_options(const http::header_map& fields)
{
    std::vector<std::string_view> tokens;
    for (const auto& field : fields)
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
    const auto nominated = connection_options(head.headers);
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

// Whether a request asks to switch protocols: an Upgrade field that Connection names.
bool requests_upgrade(const http::request& head)
{
    return !head.header("Upgrade").empty()
           && std::ranges::any_of(
               connection_options(head.headers),
               [](std::string_view token) { return iequals(token, "upgrade"); }
           );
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
        head = forwarded_head(incoming, requests_upgrade(incoming));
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

[[noreturn]] void malformed(const char* what)
{
    throw http::protocol_error(what);
}

// Finds the end of a chunked request body (RFC 9112 section 7.1) in the bytes that pass through, without changing
// them: chunk-size lines with extensions, chunk data, and the trailer section.
class chunk_boundary
{
public:
    explicit chunk_boundary(const limits& bounds)
        : max_line_(bounds.max_chunk_line_bytes)
        , max_trailer_(bounds.max_trailer_bytes)
    {
    }

    [[nodiscard]] bool done() const noexcept
    {
        return state_ == state::done;
    }

    // The number of leading bytes of `bytes` that belong to the body; the rest follows it. Throws
    // http::protocol_error for malformed framing.
    std::size_t feed(std::span<const std::byte> bytes)
    {
        std::size_t used = 0;
        while (used < bytes.size() && state_ != state::done)
        {
            if (state_ == state::data)
            {
                const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, bytes.size() - used));
                remaining_ -= count;
                used += count;
                if (remaining_ == 0)
                {
                    state_ = state::data_cr;
                }
                continue;
            }
            step(static_cast<unsigned char>(bytes[used++]));
        }
        return used;
    }

private:
    enum class state
    {
        size,
        extension,
        size_lf,
        data,
        data_cr,
        data_lf,
        trailer_start,
        trailer_line,
        trailer_lf,
        final_lf,
        done
    };

    void line_byte()
    {
        if (++line_ > max_line_)
        {
            malformed("chunk-size line over the limit");
        }
    }

    void trailer_byte()
    {
        if (++trailer_ > max_trailer_)
        {
            malformed("request trailers over the limit");
        }
    }

    void expect(unsigned char c, char wanted, state next, const char* what)
    {
        if (c != static_cast<unsigned char>(wanted))
        {
            malformed(what);
        }
        state_ = next;
    }

    static bool hex_digit(unsigned char c) noexcept
    {
        return (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f');
    }

    void step(unsigned char c)
    {
        switch (state_)
        {
            case state::size:
                line_byte();
                if (hex_digit(c))
                {
                    if (digits_++ == 16)
                    {
                        malformed("chunk size too large");
                    }
                    const auto value = c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
                    size_ = size_ * 16 + static_cast<std::uint64_t>(value);
                }
                else if (digits_ != 0 && (c == ';' || c == ' ' || c == '\t'))
                {
                    state_ = state::extension;
                }
                else if (digits_ != 0 && c == '\r')
                {
                    state_ = state::size_lf;
                }
                else
                {
                    malformed("invalid chunk size");
                }
                break;
            case state::extension:
                line_byte();
                if (c == '\r')
                {
                    state_ = state::size_lf;
                }
                else if (c != '\t' && (c < 0x20 || c == 0x7f))
                {
                    malformed("invalid chunk extension");
                }
                break;
            case state::size_lf:
                if (c != '\n')
                {
                    malformed("invalid chunk-size line");
                }
                remaining_ = size_;
                state_ = size_ == 0 ? state::trailer_start : state::data;
                size_ = 0;
                digits_ = 0;
                line_ = 0;
                break;
            case state::data_cr:
                expect(c, '\r', state::data_lf, "chunk data without CRLF");
                break;
            case state::data_lf:
                expect(c, '\n', state::size, "chunk data without CRLF");
                break;
            case state::trailer_start:
            case state::trailer_line:
                trailer_byte();
                if (c == '\r')
                {
                    state_ = state_ == state::trailer_start ? state::final_lf : state::trailer_lf;
                }
                else if (c != '\t' && (c < 0x20 || c == 0x7f))
                {
                    malformed("invalid trailer field");
                }
                else
                {
                    state_ = state::trailer_line;
                }
                break;
            case state::trailer_lf:
                trailer_byte();
                expect(c, '\n', state::trailer_start, "invalid trailer field");
                break;
            case state::final_lf:
                expect(c, '\n', state::done, "invalid end of chunked body");
                break;
            case state::data:
            case state::done:
                break;
        }
    }

    std::size_t max_line_;
    std::size_t max_trailer_;
    state state_ = state::size;
    std::uint64_t size_ = 0;
    std::uint64_t remaining_ = 0;
    std::size_t digits_ = 0;
    std::size_t line_ = 0;
    std::size_t trailer_ = 0;
};

// Pipelined bytes a client may send after its forwarded request before the session ends.
constexpr std::size_t max_discarded = std::size_t{64} * 1024;

// The client side of a forward session. Reads deliver the forwarded head, then exactly the request body, and then
// only the client's end of stream: bytes the client sends after its request (a pipelined or keep-alive request) are
// discarded and never reach the origin. Writes take the origin's answer: interim 1xx heads pass unchanged, the final
// head loses Connection, the fields it names, Keep-Alive, Proxy-Connection and Upgrade and gets Connection: close,
// and the rest passes unchanged. A 101 to an upgrade request passes unchanged and opens both directions as a tunnel.
class forward_stream
{
public:
    forward_stream(std::string head, http::tunnel connection, const http::request& request, const limits& bounds)
        : head_(std::move(head))
        , connection_(std::move(connection))
        , bounds_(bounds)
        , chunks_(bounds)
        , chunked_(request.chunked)
        , upgrade_(requests_upgrade(request))
        , decided_(connection_.context(), 1)
    {
        if (!chunked_)
        {
            const auto length = request.header("Content-Length");
            if (!length.empty())
            {
                const auto [end, error] = std::from_chars(length.data(), length.data() + length.size(), remaining_);
                if (error != std::errc{} || end != length.data() + length.size())
                {
                    throw std::invalid_argument("invalid Content-Length in the forwarded request");
                }
            }
        }
    }

    forward_stream(forward_stream&&) noexcept = default;
    forward_stream& operator=(forward_stream&&) = delete;
    forward_stream(const forward_stream&) = delete;
    forward_stream& operator=(const forward_stream&) = delete;
    ~forward_stream() = default;

    task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        if (buffer.empty())
        {
            co_return 0;
        }
        if (offset_ < head_.size())
        {
            const auto count = std::min(buffer.size(), head_.size() - offset_);
            std::copy_n(reinterpret_cast<const std::byte*>(head_.data() + offset_), count, buffer.data());
            offset_ += count;
            if (offset_ == head_.size())
            {
                std::string{}.swap(head_);
                offset_ = 0;
            }
            co_return count;
        }
        if (chunked_ && !chunks_.done())
        {
            const auto count = co_await connection_.read_some(buffer);
            if (count == 0)
            {
                co_return 0;
            }
            std::size_t body = 0;
            try
            {
                body = chunks_.feed(buffer.first(count));
            }
            catch (const http::protocol_error&)
            {
                close();
                throw;
            }
            discard(count - body);
            if (body != 0)
            {
                co_return body;
            }
        }
        else if (!chunked_ && remaining_ != 0)
        {
            const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, buffer.size()));
            const auto count = co_await connection_.read_some(buffer.first(wanted));
            remaining_ -= count;
            co_return count;
        }
        if (upgrade_)
        {
            if (!switched_)
            {
                auto decision = co_await decided_.receive();
                if (!decision)
                {
                    co_return 0;
                }
                switched_ = *decision;
                upgrade_ = *decision;
            }
            if (switched_)
            {
                co_return co_await connection_.read_some(buffer);
            }
        }
        // The request is complete: wait for the client's end of stream, discarding what it sends meanwhile.
        for (;;)
        {
            const auto count = co_await connection_.read_some(buffer);
            if (count == 0)
            {
                co_return 0;
            }
            discard(count);
        }
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        if (answered_)
        {
            co_await connection_.write_all(bytes);
            co_return;
        }
        response_.append(as_string_view(bytes));
        std::string out;
        try
        {
            while (!answered_)
            {
                const auto end = response_.find("\r\n\r\n");
                if (end == std::string::npos)
                {
                    if (response_.size() >= bounds_.max_header_bytes)
                    {
                        malformed("origin response head over the limit");
                    }
                    break;
                }
                if (end + 4 > bounds_.max_header_bytes)
                {
                    malformed("origin response head over the limit");
                }
                out.append(answer_head(std::string_view(response_).substr(0, end + 4)));
                response_.erase(0, end + 4);
            }
        }
        catch (const http::protocol_error&)
        {
            close();
            throw;
        }
        if (answered_)
        {
            out.append(response_);
            std::string{}.swap(response_);
        }
        if (!out.empty())
        {
            co_await connection_.write_all(as_bytes(out));
        }
    }

    task<void> shutdown_write()
    {
        if (!answered_)
        {
            close();
            throw http::protocol_error("the origin ended without a complete response head");
        }
        co_await connection_.shutdown_write();
    }

    void close() noexcept
    {
        decided_.close();
        connection_.close();
    }

    [[nodiscard]] bool is_open() const noexcept
    {
        return connection_.is_open();
    }

    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return true;
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return connection_.context();
    }

private:
    friend struct pace::relay_access;
    using relay_socket_opt_in = relay_access::socket_opt_in;

    // Splicing bypasses this object, so it starts only where the bytes pass unchanged: reads once an upgrade has
    // switched protocols, writes once the final response head is out.
    tcp::stream* relay_socket(bool reading) noexcept
    {
        if (reading ? switched_ && offset_ == head_.size() : answered_ && response_.empty())
        {
            return relay_access::forwarded_socket(connection_, reading);
        }
        return nullptr;
    }

    void discard(std::size_t count)
    {
        discarded_ += count;
        if (discarded_ > max_discarded)
        {
            close();
            malformed("the client kept sending after its forwarded request");
        }
    }

    // The head to send for one complete origin response head; sets answered_ for a final one.
    std::string answer_head(std::string_view head)
    {
        const auto line_end = head.find("\r\n");
        const auto line = head.substr(0, line_end);
        if ((!line.starts_with("HTTP/1.1 ") && !line.starts_with("HTTP/1.0 ")) || line.size() < 12
            || !std::all_of(line.begin() + 9, line.begin() + 12, [](unsigned char c) { return c >= '0' && c <= '9'; })
            || (line.size() > 12 && line[12] != ' ') || line[9] == '0')
        {
            malformed("invalid origin status line");
        }
        const auto status = static_cast<unsigned>(((line[9] - '0') * 100) + ((line[10] - '0') * 10) + (line[11] - '0'));
        http::header_map fields;
        const auto fields_end = head.size() - 2; // The fields keep their CRLF; the empty line does not belong to them.
        header_scan::parse_fields(
            fields,
            head.substr(line_end + 2, fields_end - line_end - 2),
            bounds_.max_header_fields
        );
        if (status == 101)
        {
            if (!upgrade_)
            {
                malformed("101 from the origin without an upgrade request");
            }
            switched_ = true;
            answered_ = true;
            (void)decided_.try_send(true);
            return std::string(head);
        }
        if (status < 200)
        {
            if (++informational_ > bounds_.max_informational_responses)
            {
                malformed("too many informational responses from the origin");
            }
            return std::string(head);
        }
        const auto nominated = connection_options(fields);
        std::string result(line);
        result.append("\r\n");
        for (const auto& field : fields)
        {
            const std::string_view name = field.name;
            if (iequals(name, "connection") || iequals(name, "keep-alive") || iequals(name, "proxy-connection")
                || iequals(name, "upgrade"))
            {
                continue;
            }
            if (std::ranges::any_of(nominated, [&](std::string_view token) { return iequals(token, name); }))
            {
                if (iequals(name, "content-length") || iequals(name, "transfer-encoding"))
                {
                    malformed("Connection names a framing field");
                }
                continue;
            }
            result.append(name).append(": ").append(field.value).append("\r\n");
        }
        result.append("Connection: close\r\n\r\n");
        answered_ = true;
        if (upgrade_)
        {
            (void)decided_.try_send(false);
        }
        return result;
    }

    std::string head_;
    std::size_t offset_ = 0;
    http::tunnel connection_;
    limits bounds_;
    chunk_boundary chunks_;
    bool chunked_;
    std::uint64_t remaining_ = 0;
    std::size_t discarded_ = 0;
    // The request asks to upgrade, and until the answer is known also: the read side waits for it.
    bool upgrade_;
    bool switched_ = false;
    channel<bool> decided_;
    std::string response_;
    bool answered_ = false;
    std::size_t informational_ = 0;
};

// Reads and discards what a client still sends after the proxy's answer, briefly, so that closing does not reset
// the connection before the client has read the answer.
task<void> drain(http::tunnel& connection)
{
    std::array<std::byte, 4096> discarded{};
    for (std::size_t total = 0; total < max_discarded;)
    {
        const auto count = co_await connection.read_some(discarded);
        if (count == 0)
        {
            co_return;
        }
        total += count;
    }
}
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
    if (reply.chunked || !reply.trailers.empty())
    {
        throw std::invalid_argument("a forward-proxy answer has no chunked body or trailers");
    }
    const bool opens = type == kind::connect && reply.status < 300;
    const bool bodyless = opens || reply.status == 204 || reply.status == 304;
    if (bodyless && !reply.body.empty())
    {
        throw std::invalid_argument("this forward-proxy answer has no body");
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
        if (!typed && !bodyless && !reply.content_type.empty())
        {
            if (!header_scan::valid_value(reply.content_type))
            {
                throw std::invalid_argument("invalid HTTP header");
            }
            encoded.append("Content-Type: ").append(reply.content_type).append("\r\n");
        }
        if (reply.status != 204)
        {
            encoded.append("Content-Length: ").append(std::to_string(reply.body.size())).append("\r\n");
        }
        encoded.append("Connection: close\r\n");
    }
    encoded.append("\r\n");
    if (head.method != "HEAD")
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
            // Closing with unread input would reset the connection and could discard the answer at the client.
            try
            {
                auto draining = with_deadline(deadline::after(std::chrono::milliseconds(100)), drain(connection));
                co_await std::move(draining);
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::operation_canceled)
                {
                    throw;
                }
            }
            connection.close();
        }
    }
    catch (...)
    {
        connection.close();
        throw;
    }
}

any_stream proxy_request::into_stream(limits bounds)
{
    if (!connection.is_open() || (type == kind::connect && !answered))
    {
        throw std::logic_error("forward-proxy session without an open, answered connection");
    }
    if (type == kind::connect)
    {
        return {std::move(connection)};
    }
    return {forward_stream(std::exchange(forwarded_head, {}), std::move(connection), head, bounds)};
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
