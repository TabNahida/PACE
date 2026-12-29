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
// The request's framing, as the HTTP/1 server validated it when the proxy took the connection over.
struct proxy_framing
{
    bool answered = false;
    bool chunked = false;
    bool upgrade = false;
    bool head_request = false;
    bool http10 = false;
    std::uint64_t content_length = 0;
};
} // namespace

namespace detail
{
// Builds sessions and reads their private state.
struct proxy_request_access
{
    static proxy_request make(http::tunnel connection, const proxy_framing& framing)
    {
        proxy_request result(std::move(connection));
        result.answered_ = framing.answered;
        result.chunked_ = framing.chunked;
        result.upgrade_ = framing.upgrade;
        result.head_request_ = framing.head_request;
        result.http10_ = framing.http10;
        result.content_length_ = framing.content_length;
        return result;
    }

    static proxy_framing framing(const proxy_request& session)
    {
        return {
            .answered = session.answered_,
            .chunked = session.chunked_,
            .upgrade = session.upgrade_,
            .head_request = session.head_request_,
            .http10 = session.http10_,
            .content_length = session.content_length_,
        };
    }
};
} // namespace detail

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

// Appends the elements of a comma-separated list, trimmed and without empty ones.
void list_tokens(std::string_view value, std::vector<std::string_view>& tokens)
{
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

// The connection options of every Connection field.
std::vector<std::string_view> connection_options(const http::header_map& fields)
{
    std::vector<std::string_view> tokens;
    for (const auto& field : fields)
    {
        if (iequals(field.name, "connection"))
        {
            list_tokens(field.value, tokens);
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
    const auto body = reply.take_body();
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
    // The framing of the session comes from the request as the server validated it, whatever the handler later
    // does to `head`.
    proxy_framing framing{
        .answered = answer_now,
        .chunked = incoming.chunked,
        .upgrade = type == proxy_request::kind::forward && requests_upgrade(incoming),
        .head_request = incoming.method == "HEAD",
        .http10 = incoming.version == "HTTP/1.0",
        .content_length = 0,
    };
    const auto length = incoming.header("Content-Length");
    if (!incoming.chunked && !length.empty())
    {
        (void)std::from_chars(length.data(), length.data() + length.size(), framing.content_length);
    }
    auto made = detail::proxy_request_access::make(std::move(*connection), framing);
    made.type = type;
    made.target = std::move(target);
    made.user = std::move(user);
    made.forwarded_head = std::move(head);
    made.head = std::move(incoming);
    session.emplace(std::move(made));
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

bool token_char(char c) noexcept
{
    return http::multiplex_fields::token_characters[static_cast<unsigned char>(c)];
}

// HTAB, SP, VCHAR and obs-text: what a reason phrase or a quoted string may hold (RFC 9110 section 5.6.4).
bool text_char(char c) noexcept
{
    const auto byte = static_cast<unsigned char>(c);
    return byte == '\t' || (byte >= 0x20 && byte != 0x7f);
}

// The size of a chunk-size line without its CRLF: hex digits, then chunk extensions
// `*( BWS ";" BWS ext-name [ BWS "=" BWS ( token / quoted-string ) ] )` (RFC 9112 section 7.1.1).
std::uint64_t chunk_size(std::string_view line)
{
    std::uint64_t size = 0;
    std::size_t at = 0;
    for (; at < line.size(); ++at)
    {
        const auto c = static_cast<unsigned char>(line[at]);
        const auto lower = c | 0x20U;
        unsigned digit = 0;
        if (c >= '0' && c <= '9')
        {
            digit = c - '0';
        }
        else if (lower >= 'a' && lower <= 'f')
        {
            digit = lower - 'a' + 10;
        }
        else
        {
            break;
        }
        if (at == 16)
        {
            malformed("chunk size too large");
        }
        size = (size * 16) + digit;
    }
    if (at == 0)
    {
        malformed("invalid chunk size");
    }
    const auto skip_space = [&]
    {
        while (at < line.size() && (line[at] == ' ' || line[at] == '\t'))
        {
            ++at;
        }
    };
    const auto token = [&]
    {
        const auto start = at;
        while (at < line.size() && token_char(line[at]))
        {
            ++at;
        }
        if (at == start)
        {
            malformed("invalid chunk extension");
        }
    };
    while (at < line.size())
    {
        skip_space();
        if (at == line.size() || line[at] != ';')
        {
            malformed("invalid chunk extension");
        }
        ++at;
        skip_space();
        token();
        const auto name_end = at;
        skip_space();
        if (at == line.size() || line[at] != '=')
        {
            at = name_end;
            continue;
        }
        ++at;
        skip_space();
        if (at < line.size() && line[at] == '"')
        {
            for (++at;; ++at)
            {
                if (at == line.size() || !text_char(line[at]))
                {
                    malformed("invalid chunk extension");
                }
                if (line[at] == '"')
                {
                    ++at;
                    break;
                }
                if (line[at] == '\\')
                {
                    ++at;
                    if (at == line.size() || !text_char(line[at]))
                    {
                        malformed("invalid chunk extension");
                    }
                }
            }
        }
        else
        {
            token();
        }
    }
    return size;
}

// Finds the end of a chunked body (RFC 9112 section 7.1) in bytes that pass through unchanged: chunk-size lines
// with extensions, chunk data, and trailer fields checked like the HTTP/1 server's header fields.
class chunk_boundary
{
public:
    explicit chunk_boundary(const limits& bounds)
        : bounds_(bounds)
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
            step(static_cast<char>(bytes[used++]));
        }
        return used;
    }

private:
    enum class state
    {
        size_line,
        size_lf,
        data,
        data_cr,
        data_lf,
        trailer_line,
        trailer_lf,
        done
    };

    void expect(char c, char wanted, state next, const char* what)
    {
        if (c != wanted)
        {
            malformed(what);
        }
        state_ = next;
    }

    void step(char c)
    {
        switch (state_)
        {
            case state::size_line:
            case state::trailer_line:
                if (c == '\r')
                {
                    state_ = state_ == state::size_line ? state::size_lf : state::trailer_lf;
                    break;
                }
                if (c == '\n')
                {
                    malformed("bare LF in chunked framing");
                }
                line_.push_back(c);
                if (state_ == state::size_line ? line_.size() + 2 > bounds_.max_chunk_line_bytes
                                               : trailer_bytes_ + line_.size() + 2 > bounds_.max_trailer_bytes)
                {
                    malformed("chunked framing line over the limit");
                }
                break;
            case state::size_lf:
                expect(c, '\n', state::data, "bare CR in a chunk-size line");
                remaining_ = chunk_size(line_);
                line_.clear();
                if (remaining_ == 0)
                {
                    state_ = state::trailer_line;
                }
                break;
            case state::data_cr:
                expect(c, '\r', state::data_lf, "chunk data without CRLF");
                break;
            case state::data_lf:
                expect(c, '\n', state::size_line, "chunk data without CRLF");
                break;
            case state::trailer_lf:
                expect(c, '\n', state::trailer_line, "bare CR in a trailer field");
                if (line_.empty())
                {
                    state_ = state::done;
                    break;
                }
                if (++trailer_fields_ > bounds_.max_trailer_fields)
                {
                    malformed("too many trailer fields");
                }
                trailer_bytes_ += line_.size() + 2;
                line_.append("\r\n");
                {
                    http::header_map field;
                    header_scan::parse_fields(field, line_, 1);
                }
                line_.clear();
                break;
            case state::data:
            case state::done:
                break;
        }
    }

    limits bounds_;
    state state_ = state::size_line;
    std::string line_;
    std::uint64_t remaining_ = 0;
    std::size_t trailer_bytes_ = 0;
    std::size_t trailer_fields_ = 0;
};

// Pipelined bytes a client may send after its forwarded request before the session ends.
constexpr std::size_t max_discarded = std::size_t{64} * 1024;

// The status code of an origin's status line, after checking it as a whole: HTTP/1.0 or HTTP/1.1, three digits,
// and a reason phrase of HTAB, SP, VCHAR and obs-text only.
unsigned status_code(std::string_view line)
{
    if ((!line.starts_with("HTTP/1.1 ") && !line.starts_with("HTTP/1.0 ")) || line.size() < 12 || line[9] == '0'
        || !std::all_of(line.begin() + 9, line.begin() + 12, [](char c) { return c >= '0' && c <= '9'; })
        || (line.size() > 12 && line[12] != ' ') || !std::all_of(line.begin() + 12, line.end(), text_char))
    {
        malformed("invalid origin status line");
    }
    return static_cast<unsigned>(((line[9] - '0') * 100) + ((line[10] - '0') * 10) + (line[11] - '0'));
}

// The client side of a forward session; see proxy_request::into_stream.
class forward_stream
{
public:
    forward_stream(std::string head, http::tunnel connection, const proxy_framing& framing, const limits& bounds)
        : head_(std::move(head))
        , connection_(std::move(connection))
        , bounds_(bounds)
        , request_chunks_(bounds)
        , response_chunks_(bounds)
        , chunked_(framing.chunked)
        , remaining_(framing.content_length)
        , upgrade_(framing.upgrade)
        , head_request_(framing.head_request)
        , http10_(framing.http10)
        , decided_(connection_.context(), 1)
    {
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
        if (chunked_ && !request_chunks_.done())
        {
            const auto count = co_await connection_.read_some(buffer);
            if (count == 0)
            {
                co_return 0;
            }
            std::size_t body = 0;
            try
            {
                body = request_chunks_.feed(buffer.first(count));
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
        if (body_ == body::close_delimited || body_ == body::tunnel)
        {
            co_await connection_.write_all(bytes);
            co_return;
        }
        if (body_ == body::complete)
        {
            co_return; // The answer is complete; the origin's further bytes are not the client's.
        }
        std::string out;
        std::string tail;
        auto input = as_string_view(bytes);
        try
        {
            if (body_ == body::head)
            {
                response_.append(input);
                input = {};
                out = answer_heads();
                if (body_ != body::head)
                {
                    tail = std::exchange(response_, {});
                    input = tail;
                }
            }
            if (body_ != body::head)
            {
                const auto passed = body_bytes(input);
                if (out.empty() && tail.empty())
                {
                    // Nothing was rebuilt: pass the body straight from the caller's bytes.
                    co_await connection_.write_all(bytes.first(passed));
                }
                else
                {
                    out.append(input.substr(0, passed));
                }
            }
        }
        catch (const http::protocol_error&)
        {
            close();
            throw;
        }
        if (!out.empty())
        {
            co_await connection_.write_all(as_bytes(out));
        }
        if (body_ == body::complete && !ended_)
        {
            ended_ = true;
            co_await connection_.shutdown_write();
        }
    }

    task<void> shutdown_write()
    {
        if (body_ == body::head)
        {
            close();
            throw http::protocol_error("the origin ended without a complete response head");
        }
        if (!std::exchange(ended_, true))
        {
            co_await connection_.shutdown_write();
        }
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

    // What follows the origin's heads.
    enum class body
    {
        head,
        length,
        chunked,
        close_delimited,
        tunnel,
        complete
    };

    // Splicing bypasses this object, so it runs only where bytes pass unchanged and uncounted: reads once an upgrade
    // has switched protocols, writes after a 101 or within a body that the origin's close ends.
    tcp::stream* relay_socket(bool reading) noexcept
    {
        if (reading ? switched_ && offset_ == head_.size() : body_ == body::tunnel || body_ == body::close_delimited)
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

    // The leading bytes of `input` that belong to the answer's body.
    std::size_t body_bytes(std::string_view input)
    {
        std::size_t passed = 0;
        switch (body_)
        {
            case body::length:
                passed = static_cast<std::size_t>(std::min<std::uint64_t>(response_remaining_, input.size()));
                response_remaining_ -= passed;
                if (response_remaining_ == 0)
                {
                    body_ = body::complete;
                }
                break;
            case body::chunked:
                passed = response_chunks_.feed(as_bytes(input));
                if (response_chunks_.done())
                {
                    body_ = body::complete;
                }
                break;
            case body::close_delimited:
            case body::tunnel:
                passed = input.size();
                break;
            case body::head:
            case body::complete:
                break;
        }
        return passed;
    }

    // Rebuilds every complete head in response_ up to the final one, which sets body_.
    std::string answer_heads()
    {
        std::string out;
        while (body_ == body::head)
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
            out.append(answer_head(std::string_view(response_).substr(0, end + 2)));
            response_.erase(0, end + 4);
        }
        return out;
    }

    // The head to send for one origin head (`head` ends with the CRLF of its last line). Only checked parts are
    // copied: the status line is rebuilt from its code and reason, and the fields from the parsed fields.
    std::string answer_head(std::string_view head)
    {
        const auto line_end = head.find("\r\n");
        const auto line = head.substr(0, line_end);
        const auto status = status_code(line);
        http::header_map fields;
        header_scan::parse_fields(fields, head.substr(line_end + 2), bounds_.max_header_fields);
        std::string result = "HTTP/1.1 ";
        result.append(line.substr(9, 3)).append(" ").append(line.size() > 13 ? line.substr(13) : "").append("\r\n");
        const auto finish = [&]
        {
            for (const auto& field : fields)
            {
                result.append(field.name).append(": ").append(field.value).append("\r\n");
            }
            result.append("\r\n");
        };
        if (status == 101)
        {
            if (!upgrade_)
            {
                malformed("101 from the origin without an upgrade request");
            }
            finish();
            switched_ = true;
            body_ = body::tunnel;
            (void)decided_.try_send(true);
            return result;
        }
        if (status < 200)
        {
            if (++informational_ > bounds_.max_informational_responses)
            {
                malformed("too many informational responses from the origin");
            }
            if (http10_)
            {
                return {}; // An HTTP/1.0 client knows no interim answers.
            }
            finish();
            return result;
        }
        const auto nominated = connection_options(fields);
        std::optional<std::uint64_t> length;
        bool transfer = false;
        bool chunked = false;
        for (const auto& field : fields)
        {
            const std::string_view name = field.name;
            if (iequals(name, "content-length"))
            {
                std::uint64_t value = 0;
                const std::string_view text = field.value;
                const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
                if (length || text.empty() || error != std::errc{} || end != text.data() + text.size())
                {
                    malformed("invalid Content-Length from the origin");
                }
                length = value;
            }
            else if (iequals(name, "transfer-encoding"))
            {
                transfer = true;
                std::vector<std::string_view> codings;
                list_tokens(field.value, codings);
                chunked = !codings.empty() && iequals(codings.back(), "chunked");
            }
        }
        for (const auto& field : fields)
        {
            const std::string_view name = field.name;
            const bool framing = iequals(name, "content-length") || iequals(name, "transfer-encoding");
            if (std::ranges::any_of(nominated, [&](std::string_view token) { return iequals(token, name); }))
            {
                if (framing)
                {
                    malformed("Connection names a framing field");
                }
                continue;
            }
            // Transfer-Encoding overrides Content-Length (RFC 9112 section 6.3), so the client sees only the former.
            if (iequals(name, "connection") || iequals(name, "keep-alive") || iequals(name, "proxy-connection")
                || iequals(name, "upgrade") || iequals(name, "proxy-authenticate")
                || iequals(name, "proxy-authentication-info") || (transfer && iequals(name, "content-length")))
            {
                continue;
            }
            result.append(name).append(": ").append(field.value).append("\r\n");
        }
        result.append("Connection: close\r\n\r\n");
        if (head_request_ || status == 204 || status == 304)
        {
            body_ = body::complete;
        }
        else if (transfer)
        {
            body_ = chunked ? body::chunked : body::close_delimited;
        }
        else if (length)
        {
            response_remaining_ = *length;
            body_ = *length == 0 ? body::complete : body::length;
        }
        else
        {
            body_ = body::close_delimited;
        }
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
    chunk_boundary request_chunks_;
    chunk_boundary response_chunks_;
    bool chunked_;
    std::uint64_t remaining_;
    std::size_t discarded_ = 0;
    // The request asks to upgrade, and until the answer is known also: the read side waits for it.
    bool upgrade_;
    bool head_request_;
    bool http10_;
    bool switched_ = false;
    channel<bool> decided_;
    std::string response_;
    body body_ = body::head;
    std::uint64_t response_remaining_ = 0;
    std::size_t informational_ = 0;
    bool ended_ = false;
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
    if (answered_ || !connection_.is_open())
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
    if (bodyless && !reply.body_view().empty())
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
        if (reply.status != 204 && reply.status != 304)
        {
            encoded.append("Content-Length: ").append(std::to_string(reply.body_view().size())).append("\r\n");
        }
        encoded.append("Connection: close\r\n");
    }
    encoded.append("\r\n");
    if (!head_request_)
    {
        encoded.append(reply.body_view());
    }
    answered_ = true;
    try
    {
        co_await connection_.write_all(as_bytes(encoded));
        if (!opens)
        {
            co_await connection_.shutdown_write();
            // Closing with unread input would reset the connection and could discard the answer at the client.
            try
            {
                auto draining = with_deadline(deadline::after(std::chrono::milliseconds(100)), drain(connection_));
                co_await std::move(draining);
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::operation_canceled)
                {
                    throw;
                }
            }
            connection_.close();
        }
    }
    catch (...)
    {
        connection_.close();
        throw;
    }
}

any_stream proxy_request::into_stream(limits bounds)
{
    if (!connection_.is_open() || (type == kind::connect && !answered_))
    {
        throw std::logic_error("forward-proxy session without an open, answered connection");
    }
    if (type == kind::connect)
    {
        return {std::move(connection_)};
    }
    return {forward_stream(
        std::exchange(forwarded_head, {}),
        std::move(connection_),
        detail::proxy_request_access::framing(*this),
        bounds
    )};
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
