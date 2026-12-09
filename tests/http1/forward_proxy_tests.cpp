// The HTTP/1 server's forward-proxy building blocks: the request-target form, owned tunnels and Basic credentials.
#include <pace/http.hpp>
#include <pace/http1.hpp>
#ifdef PACE_HAS_PROXY
#include <pace/proxy.hpp>
#endif
#include <pace/runtime.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls.hpp>
#endif
#include "support/pace_test.hpp"

#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace pace;
using test::require;
namespace h = pace::http;
namespace h1 = pace::http1;

std::string_view form_name(h::target_form form)
{
    switch (form)
    {
        case h::target_form::origin:
            return "origin";
        case h::target_form::absolute:
            return "absolute";
        case h::target_form::authority:
            return "authority";
        case h::target_form::asterisk:
            return "asterisk";
    }
    return "?";
}

// What a handler saw of a request's target.
std::string describe(const h::request& incoming)
{
    return std::string(form_name(incoming.form)) + " " + incoming.target_scheme + " " + incoming.target_authority + " "
           + incoming.target + " " + std::string(incoming.header("Host"));
}

template <class Stream>
task<std::string> read_head(Stream& socket)
{
    std::string head;
    while (!head.ends_with("\r\n\r\n"))
    {
        require(head.size() < 4096, "test HTTP response head limit");
        head += as_string_view(co_await read_exact(socket, 1));
    }
    co_return head;
}

template <class Stream>
task<std::string> read_to_end(Stream& socket)
{
    std::string text;
    std::array<std::byte, 1024> buffer{};
    for (;;)
    {
        const auto count = co_await socket.read_some(buffer);
        if (!count)
        {
            co_return text;
        }
        text += as_string_view(std::span(buffer).first(count));
    }
}

// Sends one request on a new connection and returns the body of the answer, which closes it.
task<std::string> probe_target(const tcp::listener& listener, std::string wire)
{
    auto client = co_await tcp::connect(listener.local_endpoint());
    co_await write(client, std::move(wire));
    const auto reply = co_await read_to_end(client);
    const auto end = reply.find("\r\n\r\n");
    require(reply.starts_with("HTTP/1.1 200") && end != std::string::npos, "request-target probe failed: " + reply);
    co_return reply.substr(end + 4);
}

TEST_CASE("HTTP/1 server reports the form of the request-target")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            std::vector<h::target_form> admitted;
            h1::server_options options;
            options.admit = [&](const h1::request_head& head)
            {
                admitted.push_back(head.form);
                return h1::admission::accept();
            };
            // One streaming handler for every method, CONNECT included, answers with what it saw.
            h::handler probe = [](h::request incoming, h::body_reader&, h::body_writer& writer) -> task<void>
            {
                const auto body = describe(incoming);
                co_await writer.start({.status = 200, .close = true}, body.size());
                co_await writer.write(body);
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(listener, probe, options));
                    const std::string close = "Connection: close\r\n\r\n";
                    // A forward-proxy request: the absolute form wins over a Host field.
                    require(
                        co_await probe_target(
                            listener,
                            "GET http://example.com:8080/p?q HTTP/1.1\r\nHost: other.example\r\n" + close
                        ) == "absolute http example.com:8080 /p?q example.com:8080",
                        "absolute-form target"
                    );
                    // The same resource in origin form is told apart.
                    require(
                        co_await probe_target(listener, "GET /p?q HTTP/1.1\r\nHost: example.com:8080\r\n" + close)
                            == "origin   /p?q example.com:8080",
                        "origin-form target"
                    );
                    require(
                        co_await probe_target(listener, "GET HTTPS://Example.COM/ HTTP/1.1\r\nHost: x\r\n" + close)
                            == "absolute https Example.COM / Example.COM",
                        "absolute-form https target keeps the authority as received"
                    );
                    require(
                        co_await probe_target(listener, "OPTIONS * HTTP/1.1\r\nHost: example.com\r\n" + close)
                            == "asterisk   * example.com",
                        "asterisk-form target"
                    );
                    require(
                        co_await probe_target(listener, "CONNECT [2001:db8::1]:443 HTTP/1.1\r\nHost: x\r\n" + close)
                            == "authority   [2001:db8::1]:443 x",
                        "authority-form target"
                    );
                    // A server-wide OPTIONS in absolute form keeps "*"; the authority keeps its explicit port.
                    require(
                        co_await probe_target(listener, "OPTIONS http://Example.com:80 HTTP/1.1\r\nHost: x\r\n" + close)
                            == "absolute http Example.com:80 * Example.com:80",
                        "absolute-form server-wide OPTIONS"
                    );
                    require(
                        co_await probe_target(listener, "OPTIONS http://example.com/ HTTP/1.1\r\nHost: x\r\n" + close)
                            == "absolute http example.com / example.com",
                        "absolute-form OPTIONS of a resource"
                    );
                    // Refused before admission: "*" without OPTIONS, userinfo and IPv6 zone identifiers.
                    const std::array<std::string, 3> refused{
                        "GET * HTTP/1.1\r\nHost: example.com\r\n" + close,
                        "GET http://user:pass@example.com/ HTTP/1.1\r\nHost: x\r\n" + close,
                        "GET http://[fe80::1%25eth0]/ HTTP/1.1\r\nHost: x\r\n" + close,
                    };
                    for (const auto& wire : refused)
                    {
                        auto client = co_await tcp::connect(listener.local_endpoint());
                        co_await write(client, wire);
                        const auto reply = co_await read_to_end(client);
                        require(reply.starts_with("HTTP/1.1 400"), wire);
                    }
                    group.cancel();
                }
            );
            const std::vector<h::target_form> expected{
                h::target_form::absolute,
                h::target_form::origin,
                h::target_form::absolute,
                h::target_form::asterisk,
                h::target_form::authority,
                h::target_form::absolute,
                h::target_form::absolute,
            };
            require(admitted == expected, "admission saw the target forms");
        }
    );
}

// Serves the head the client sent on `server` until the handler returns, keeping the tunnel it takes.
template <class Stream>
task<h::tunnel> serve_and_keep(Stream server, h::tunnel_ownership ownership, std::string* target = nullptr)
{
    std::optional<h::tunnel> kept;
    h::handler handle = [&](h::request incoming, h::body_reader&, h::body_writer& writer) -> task<void>
    {
        if (target)
        {
            *target = describe(incoming);
        }
        if (incoming.method == "CONNECT")
        {
            kept.emplace(co_await writer.accept_tunnel({.status = 200}, ownership));
        }
        else
        {
            kept.emplace(co_await writer.takeover(ownership));
        }
    };
    // Returns once the handler has: the server lets go of the connection.
    co_await h1::serve_connection(std::move(server), std::move(handle));
    require(kept.has_value(), "the handler kept no tunnel");
    co_return std::move(*kept);
}

// Data crosses a tunnel both ways after the server's connection task has ended.
template <class Stream, class Tunnel>
task<void> exercise(Stream& client, Tunnel& tunnel, std::string_view early)
{
    require(tunnel.is_open(), "owned tunnel closed with the handler");
    require(as_string_view(co_await read_exact(tunnel, early.size())) == early, "buffered bytes reached the tunnel");
    co_await write(client, "ping");
    require(as_string_view(co_await read_exact(tunnel, 4)) == "ping", "client to tunnel");
    co_await write(tunnel, "pong");
    require(as_string_view(co_await read_exact(client, 4)) == "pong", "tunnel to client");
    co_await tunnel.shutdown_write();
    std::array<std::byte, 1> byte{};
    require(co_await client.read_some(byte) == 0, "tunnel shutdown reached the client");
    tunnel.close();
}

TEST_CASE("HTTP/1 owned CONNECT tunnels outlive the handler")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const std::array<std::string, 2> authorities{"example.com:443", "[2001:db8::1]:443"};
            for (const auto& authority : authorities)
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                // The client sends data right behind the head, before the 200: the tunnel owns those bytes.
                auto head = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n\r\nearly";
                co_await write(client, std::move(head));
                std::string target;
                auto tunnel = co_await serve_and_keep(std::move(server), h::tunnel_ownership::owned, &target);
                require(target == "authority   " + authority + " " + authority, "CONNECT target as sent");
                require(
                    co_await read_head(client) == "HTTP/1.1 200 Connection Established\r\n\r\n",
                    "CONNECT answered with 200"
                );
                co_await exercise(client, tunnel, "early");
            }
        }
    );
}

TEST_CASE("HTTP/1 owned takeover hands over a forward-proxy request's body")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            co_await write(
                client,
                "POST http://example.com:8080/p?q HTTP/1.1\r\nHost: example.com:8080\r\nProxy-Connection: "
                "keep-alive\r\nContent-Length: 4\r\n\r\nbody"
            );
            std::string target;
            auto tunnel = co_await serve_and_keep(std::move(server), h::tunnel_ownership::owned, &target);
            require(target == "absolute http example.com:8080 /p?q example.com:8080", "forward-proxy target");
            co_await exercise(client, tunnel, "body");
        }
    );
}

TEST_CASE("HTTP/1 owned tunnels survive the end of serve")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            channel<h::tunnel> handed(io, 1);
            h::router routes;
            routes.add(
                "CONNECT",
                "/",
                [&](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    auto tunnel = co_await writer.accept_tunnel({.status = 200}, h::tunnel_ownership::owned);
                    // A later write fails: the server no longer owns the connection.
                    bool refused = false;
                    try
                    {
                        co_await writer.start({.status = 500});
                    }
                    catch (const std::logic_error&)
                    {
                        refused = true;
                    }
                    require(refused, "response after an owned tunnel");
                    (void)handed.try_send(std::move(tunnel));
                }
            );
            auto client = co_await tcp::connect(listener.local_endpoint());
            std::optional<h::tunnel> tunnel;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(listener, routes));
                    co_await write(client, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
                    tunnel = co_await handed.receive();
                    require(
                        co_await read_head(client) == "HTTP/1.1 200 Connection Established\r\n\r\n",
                        "CONNECT answered with 200"
                    );
                    // Stopping the server cancels and joins its connections; this one is no longer among them.
                    group.cancel();
                }
            );
            require(tunnel.has_value(), "no tunnel handed over");
            co_await exercise(client, *tunnel, "");
        }
    );
}

TEST_CASE("Owned tunnels need an HTTP/1 connection and an untouched exchange")
{
    run(
        [](io_context& io) -> task<void>
        {
            // A streaming handler called directly has no connection to hand over.
            h::handler direct = [](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
            {
                bool refused = false;
                try
                {
                    (void)co_await writer.takeover(h::tunnel_ownership::owned);
                }
                catch (const std::logic_error&)
                {
                    refused = true;
                }
                require(refused, "owned takeover without a connection");
                co_await writer.start({.status = 204});
            };
            const auto answer = co_await direct(h::request{.method = "GET", .target = "/"});
            require(answer.status == 204, "direct handler answer");

            // A takeover after reading the body is refused, and the request is answered instead.
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            co_await write(client, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\nConnection: close\r\n\r\nhi");
            h::handler late = [](h::request, h::body_reader& reader, h::body_writer& writer) -> task<void>
            {
                (void)co_await reader.read();
                bool refused = false;
                try
                {
                    (void)co_await writer.takeover(h::tunnel_ownership::owned);
                }
                catch (const std::logic_error&)
                {
                    refused = true;
                }
                require(refused, "owned takeover after the body");
                co_await writer.start({.status = 204});
            };
            co_await h1::serve_connection(std::move(server), std::move(late));
            require((co_await read_to_end(client)).starts_with("HTTP/1.1 204"), "refused takeover answered");
        }
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/1 owned CONNECT tunnels over TLS outlive the handler")
{
    run(
        [](io_context& io) -> task<void>
        {
            const auto certificates = test::certificates();
            tls::config server_config;
            tls::use_certificate_chain(
                server_config,
                (certificates / "localhost.pem").string(),
                (certificates / "localhost-key.pem").string()
            );
            server_config.alpn = {"http/1.1"};
            tls::config client_config;
            tls::load_verify_file(client_config, (certificates / "ca.pem").string());
            client_config.alpn = {"http/1.1"};
            tcp::listener listener(io, {"127.0.0.1", 0});
            std::optional<tls::stream> server;
            tls::stream client(io, client_config);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            server.emplace(co_await listener.accept(), server_config);
                            co_await server->handshake();
                        }
                    );
                    co_await client.connect(listener.local_endpoint(), "localhost");
                }
            );
            co_await write(client, "CONNECT [2001:db8::1]:443 HTTP/1.1\r\nHost: [2001:db8::1]:443\r\n\r\nearly");
            auto tunnel = co_await serve_and_keep(std::move(*server), h::tunnel_ownership::owned);
            server.reset();
            require(
                co_await read_head(client) == "HTTP/1.1 200 Connection Established\r\n\r\n",
                "CONNECT over TLS answered with 200"
            );
            co_await exercise(client, tunnel, "early");
        }
    );
}
#endif
} // namespace

// Basic credentials: parsing what a client sends and building what a client sends.
TEST_CASE("Basic credentials parse and build Authorization values")
{
    namespace h = pace::http;
    const auto parsed = h::parse_basic_authorization("Basic dXNlcjpwYXNz");
    REQUIRE(parsed);
    CHECK(parsed->username == "user");
    CHECK(parsed->password == "pass");
    // The scheme is case-insensitive; the password may hold colons; spaces around the value are ignored.
    const auto colons = h::parse_basic_authorization(" bAsIc   YTpiOmM= \t");
    REQUIRE(colons);
    CHECK(colons->username == "a");
    CHECK(colons->password == "b:c");
    // Empty user name and password, and UTF-8.
    CHECK(h::parse_basic_authorization("Basic Og==").value().username.empty());
    CHECK(
        h::parse_basic_authorization(h::basic_authorization("\xc3\xa9", "p\xc3\xa4ss")).value().password
        == "p\xc3\xa4ss"
    );
    // Unpadded base64 is accepted.
    CHECK(h::parse_basic_authorization("Basic YTpiOmM").value().password == "b:c");

    for (const std::string_view malformed : {
             "",
             "Basic",
             "Basic ",
             "Basicdxnlcjpwyxnz",
             "Bearer dXNlcjpwYXNz",
             "Basic dXNlcnBhc3M=",      // "userpass": no colon
             "Basic dXNlcjpwYXNz!",     // outside the alphabet
             "Basic dXNlcjpwYXNz===",   // too much padding
             "Basic dXNlcjpwYXN=",      // unused bits set
             "Basic dXNl cjpwYXNz",     // two tokens
             "Basic dXNlcjpwYXNz, x=y", // parameters
             "Basic dXNlcjpwYXNz\r",    // a control character after the token
             "Basic dXNlcjpwYQpzcw==",  // "user:pa\nss"
             "Basic AGE6Yg==",          // "\0a:b"
             "Basic dXNlcjpwYXNz_-",    // the URL alphabet
         })
    {
        CHECK_MESSAGE(!h::parse_basic_authorization(malformed), malformed);
    }

    // matches() compares both fields.
    CHECK(parsed->matches("user", "pass"));
    CHECK_FALSE(parsed->matches("user", "pas"));
    CHECK_FALSE(parsed->matches("user", "passs"));
    CHECK_FALSE(parsed->matches("usr", "pass"));
    CHECK_FALSE(parsed->matches("user", "PASS"));
    CHECK_FALSE(parsed->matches("", ""));
    CHECK(h::parse_basic_authorization("Basic Og==")->matches("", ""));
    CHECK_FALSE(h::parse_basic_authorization("Basic Og==")->matches("user", "pass"));

    CHECK(h::basic_authorization("user", "pass") == "Basic dXNlcjpwYXNz");
    CHECK(h::basic_authorization("Aladdin", "open sesame") == "Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==");
    CHECK(h::basic_authorization("", "") == "Basic Og==");
    CHECK_THROWS_AS((void)h::basic_authorization("us:er", "pass"), std::invalid_argument);
    CHECK_THROWS_AS((void)h::basic_authorization("user", "pa\nss"), std::invalid_argument);
    CHECK_THROWS_AS((void)h::basic_authorization(std::string_view("u\0", 2), "p"), std::invalid_argument);
}

TEST_CASE("A forward proxy answers 407 to missing or wrong Proxy-Authorization")
{
    namespace h = pace::http;
    namespace h1 = pace::http1;
    using pace::test::require;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            h1::server_options options;
            options.admit = [](const h1::request_head& head)
            {
                const auto login = h::parse_basic_authorization(head.header("Proxy-Authorization"));
                if (login && login->matches("user", "pass"))
                {
                    return h1::admission::accept();
                }
                h::response challenge{.status = 407, .body = {}, .content_type = {}};
                challenge.headers.push_back({"Proxy-Authenticate", "Basic realm=\"proxy\""});
                return h1::admission::reject(std::move(challenge));
            };
            h::router routes;
            routes.add("GET", "/", [] { return h::text("forwarded"); });
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(h1::serve(listener, routes, options));
                    const std::vector<std::string> fields{
                        std::string{},
                        "Proxy-Authorization: Basic dXNlcjp3cm9uZw==\r\n",
                        "Proxy-Authorization: Basic !!\r\n",
                        "Proxy-Authorization: " + h::basic_authorization("user", "pass") + "\r\n",
                    };
                    for (const auto& field : fields)
                    {
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        auto head = "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n" + field
                                    + "Connection: close\r\n\r\n";
                        co_await pace::write(client, std::move(head));
                        const auto reply = co_await read_to_end(client);
                        if (field.find("dXNlcjpwYXNz") != std::string::npos)
                        {
                            require(reply.starts_with("HTTP/1.1 200"), "valid credentials were refused");
                        }
                        else
                        {
                            require(
                                reply.starts_with("HTTP/1.1 407")
                                    && reply.find("Proxy-Authenticate: Basic realm=\"proxy\"\r\n") != std::string::npos,
                                "bad credentials were not challenged: " + reply
                            );
                        }
                    }
                    group.cancel();
                }
            );
        }
    );
}

// http1::serve_proxy: the forward-proxy server that hands each session to the application.
namespace
{
using namespace pace;
using test::require;
namespace h = pace::http;
namespace h1 = pace::http1;

// Reads one response whose body has a Content-Length (or none), and returns head and body.
template <class Stream>
task<std::string> read_response(Stream& socket)
{
    auto text = co_await read_head(socket);
    const auto field = text.find("Content-Length: ");
    if (field != std::string::npos)
    {
        const auto length = std::stoul(text.substr(field + 16, text.find("\r\n", field) - field - 16));
        text += as_string_view(co_await read_exact(socket, length));
    }
    co_return text;
}

// Serves the next connection on `listener` with serve_proxy while `exchange` talks on `client`, and returns the
// session the handler kept. The handler only stores the session and returns.
template <class Exchange>
task<std::optional<h1::proxy_request>> converse(
    tcp::listener& listener,
    tcp::stream& client,
    h1::proxy_server_options options,
    Exchange exchange,
    std::string pre_read = {}
)
{
    auto server = co_await listener.accept();
    std::optional<h1::proxy_request> session;
    h1::proxy_handler keep = [&session](h1::proxy_request incoming) -> task<void>
    {
        session.emplace(std::move(incoming));
        co_return;
    };
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            auto serving =
                pre_read.empty()
                    ? h1::serve_proxy(std::move(server), std::move(keep), std::move(options))
                    : h1::serve_proxy(std::move(server), std::move(keep), std::move(options), as_bytes(pre_read));
            (void)group.spawn(std::move(serving));
            co_await exchange(client);
        }
    );
    co_return session;
}

// Sends `wire` and lets the proxy hand the session over.
task<std::optional<h1::proxy_request>> proxy_once(
    tcp::listener& listener,
    tcp::stream& client,
    std::string wire,
    h1::proxy_server_options options = {}
)
{
    auto sending = [&wire](tcp::stream& socket) { return write(socket, wire); };
    co_return co_await converse(listener, client, std::move(options), sending);
}

TEST_CASE("serve_proxy hands over CONNECT sessions with the target as sent")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const std::array<std::pair<std::string, h1::proxy_target>, 3> cases{{
                {"example.com:443", {"example.com", 443}},
                {"[2001:db8::1]:443", {"2001:db8::1", 443}},
                {"192.0.2.1:8443", {"192.0.2.1", 8443}},
            }};
            for (const auto& [authority, expected] : cases)
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                // The client's first tunnel bytes follow the head before the 200: they belong to the session.
                auto wire = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n\r\nearly";
                auto session = co_await proxy_once(listener, client, std::move(wire));
                require(session.has_value(), "no CONNECT session");
                require(session->type == h1::proxy_request::kind::connect, "CONNECT kind");
                require(session->target == expected, "CONNECT target as sent: " + authority);
                require(session->answered() && session->forwarded_head.empty() && session->user.empty(), "CONNECT");
                require(
                    session->head.method == "CONNECT" && session->head.form == h::target_form::authority
                        && session->head.target == authority && session->head.connection,
                    "CONNECT head"
                );
                require(
                    co_await read_head(client) == "HTTP/1.1 200 Connection Established\r\n\r\n",
                    "CONNECT answered with 200"
                );
                // serve_proxy and the handler have returned; the session is still usable.
                auto stream = session->into_stream();
                require(!session->is_open(), "into_stream takes the connection");
                co_await exercise(client, stream, "early");
            }
        }
    );
}

// Expects the next read of a forward session to fail with http::protocol_error.
task<bool> read_fails(any_stream& stream)
{
    std::array<std::byte, 64> buffer{};
    try
    {
        (void)co_await stream.read_some(buffer);
    }
    catch (const h::protocol_error&)
    {
        co_return true;
    }
    co_return false;
}

// Expects a write of `text` to a forward session to fail with http::protocol_error.
task<bool> write_fails(any_stream& stream, std::string text)
{
    try
    {
        co_await stream.write_all(as_bytes(text));
    }
    catch (const h::protocol_error&)
    {
        co_return true;
    }
    co_return false;
}

TEST_CASE("serve_proxy forwards an absolute-form request in origin form without hop-by-hop fields")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto client = co_await tcp::connect(listener.local_endpoint());
            // A keep-alive client pipelines a second request, for another host, right behind the first.
            auto session = co_await proxy_once(
                listener,
                client,
                "GET http://example.com:8080/p?q HTTP/1.1\r\nHost: other.example\r\nProxy-Connection: keep-alive\r\n"
                "Connection: keep-alive, X-Hop\r\nX-Hop: 1\r\nKeep-Alive: timeout=5\r\nTE: trailers\r\n"
                "Proxy-Authorization: Basic dXNlcjpwYXNz\r\nAccept: */*\r\nUpgrade: h2c\r\nx-hop: 2\r\n"
                "Cookie: a=b\r\nCookie: c=d\r\n\r\n"
                "GET http://victim.example/ HTTP/1.1\r\nHost: victim.example\r\nCookie: secret=1\r\n"
                "Proxy-Authorization: Basic dXNlcjpwYXNz\r\n\r\n"
            );
            require(session.has_value(), "no forward session");
            require(session->type == h1::proxy_request::kind::forward, "forward kind");
            require(session->target == h1::proxy_target{"example.com", 8080}, "forward target");
            require(!session->answered(), "a forward request is answered by its origin");
            require(
                session->head.form == h::target_form::absolute && session->head.target_scheme == "http"
                    && session->head.target_authority == "example.com:8080",
                "the target form is reported as absolute"
            );
            // An Upgrade that Connection does not name is dropped like any hop-by-hop field.
            const std::string head =
                "GET /p?q HTTP/1.1\r\nHost: example.com:8080\r\nAccept: */*\r\nCookie: a=b\r\nCookie: c=d\r\n"
                "Connection: close\r\n\r\n";
            require(session->forwarded_head == head, "forwarded head: " + session->forwarded_head);
            auto stream = session->into_stream();
            require(session->forwarded_head.empty(), "into_stream moves the head out");
            require(as_string_view(co_await read_exact(stream, head.size())) == head, "replayed head");
            // The origin keeps its connection alive; the client is told to close it.
            co_await write(
                stream,
                "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive, X-Origin-Hop\r\nX-Origin-Hop: 1\r\n"
                "Keep-Alive: timeout=5\r\nProxy-Connection: keep-alive\r\nUpgrade: h2c\r\nSet-Cookie: s=1\r\n\r\nok"
            );
            co_await stream.shutdown_write();
            require(
                co_await read_to_end(client)
                    == "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nSet-Cookie: s=1\r\nConnection: close\r\n\r\nok",
                "the final response head is rewritten for one request on the connection"
            );
            // The pipelined request never reaches the origin: after the client closes, the stream ends.
            client.close();
            std::array<std::byte, 256> rest{};
            require(co_await stream.read_some(rest) == 0, "pipelined bytes reached the origin");
        }
    );
}

TEST_CASE("serve_proxy forwards exactly one request body as received")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            struct body_case
            {
                std::string fields;
                std::string body;
                std::string forwarded_fields;
            };
            const std::array<body_case, 4> cases{{
                {"Content-Length: 4\r\n", "body", "Content-Length: 4\r\n"},
                {"Transfer-Encoding: chunked\r\nTrailer: X-Sum\r\n",
                 "4\r\nbody\r\n2;x=y\r\n!!\r\n0\r\nX-Sum: 6\r\n\r\n",
                 "Transfer-Encoding: chunked\r\nTrailer: X-Sum\r\n"},
                {"Transfer-Encoding: chunked\r\n", "A\r\n0123456789\r\n0\r\n\r\n", "Transfer-Encoding: chunked\r\n"},
                // HTTP/1.0 keeps its version, so the origin answers without chunked coding.
                {"Content-Length: 2\r\nExpect: 100-continue\r\n",
                 "hi",
                 "Content-Length: 2\r\nExpect: 100-continue\r\n"},
            }};
            for (const auto& item : cases)
            {
                const bool http10 = item.fields.find("Expect") != std::string::npos;
                const std::string version = http10 ? "HTTP/1.0" : "HTTP/1.1";
                auto client = co_await tcp::connect(listener.local_endpoint());
                // A pipelined request follows the body in the same packet.
                auto wire = "POST http://example.com/upload " + version + "\r\nHost: example.com\r\n" + item.fields
                            + "\r\n" + item.body
                            + "GET http://victim.example/ HTTP/1.1\r\nHost: victim.example\r\n\r\n";
                auto session = co_await proxy_once(listener, client, std::move(wire));
                require(session.has_value(), "no forward session");
                require(session->target == h1::proxy_target{"example.com", 80}, "default port 80");
                const auto expected = "POST /upload " + version + "\r\nHost: example.com\r\n" + item.forwarded_fields
                                      + "Connection: close\r\n\r\n";
                require(session->forwarded_head == expected, "forwarded head: " + session->forwarded_head);
                auto stream = session->into_stream();
                std::string received;
                std::array<std::byte, 7> piece{};
                // Small reads cross every boundary of the chunked framing.
                while (received.size() < expected.size() + item.body.size())
                {
                    const auto count = co_await stream.read_some(piece);
                    require(count != 0, "the body ended early");
                    received += as_string_view(std::span(piece).first(count));
                }
                require(received == expected + item.body, "the body follows unchanged: " + received);
                client.close();
                require(co_await stream.read_some(piece) == 0, "bytes after the body reached the origin");
            }
        }
    );
}

TEST_CASE("serve_proxy refuses a malformed chunked body and origin answer")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const std::array<std::string, 11> bodies{
                "4\r\nbody\n0\r\n\r\n",
                "x\r\n",
                "4\nbody\r\n",
                "11111111111111111\r\n",
                "5 junk\r\n",
                "5 \r\n",
                "5;\r\n",
                "5;a=\"open\r\n",
                "0\r\nX: a\r\n b\r\n\r\n",
                "0\r\nno colon\r\n\r\n",
                "0\r\nX: a\rb\r\n\r\n",
            };
            for (const auto& body : bodies)
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                auto wire =
                    "POST http://example.com/ HTTP/1.1\r\nHost: example.com\r\nTransfer-Encoding: chunked\r\n\r\n"
                    + body;
                auto session = co_await proxy_once(listener, client, std::move(wire));
                auto stream = session->into_stream();
                (void)co_await read_exact(stream, session->head.method.size() + 1); // Start reading the head.
                std::array<std::byte, 512> rest{};
                (void)co_await stream.read_some(rest); // The rest of the head.
                require(co_await read_fails(stream), "malformed chunked body: " + body);
                require(!stream.is_open(), "the session closed");
            }
            const std::array<std::string, 12> answers{
                "HTTP/1.1 2000 OK\r\n\r\n",
                "HTTP/2 200 OK\r\n\r\n",
                "HTTP/1.1 200 OK\r\nBad Field\r\n\r\n",
                "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n",
                // A response smuggled behind bare LFs in the reason phrase.
                "HTTP/1.1 200 X\nContent-Length: 0\nConnection: keep-alive\n\nHTTP/1.1 200 OK\r\nContent-Length: 4\r\n"
                "\r\nevil",
                "HTTP/1.1 200 X\rY\r\n\r\n",
                std::string("HTTP/1.1 200 X\0Y\r\n\r\n", 20),
                "HTTP/1.1 100 C\nX\r\n\r\n",
                "HTTP/1.1 200 OK\r\nX-A: a\r\n b\r\n\r\n",
                "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n",
                "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n",
                "HTTP/1.1 200 OK\r\nConnection: content-length\r\nContent-Length: 1\r\n\r\n",
            };
            for (const auto& answer : answers)
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                auto session =
                    co_await proxy_once(listener, client, "GET http://example.com/ HTTP/1.1\r\nHost: x\r\n\r\n");
                auto stream = session->into_stream();
                require(co_await write_fails(stream, answer), "malformed origin answer: " + answer);
                require(co_await read_to_end(client) == "", "nothing of a malformed answer reached the client");
            }
            // An origin that ends before its head is complete, or whose head is too large.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await proxy_once(listener, client, "GET http://example.com/ HTTP/1.1\r\nHost: x\r\n\r\n");
            auto stream = session->into_stream();
            co_await write(stream, "HTTP/1.1 200 OK\r\nContent-");
            bool ended = false;
            try
            {
                co_await stream.shutdown_write();
            }
            catch (const h::protocol_error&)
            {
                ended = true;
            }
            require(ended, "an origin ending inside its head");
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, "GET http://example.com/ HTTP/1.1\r\nHost: x\r\n\r\n");
            h1::limits small;
            small.max_header_bytes = 64;
            stream = session->into_stream(small);
            require(
                co_await write_fails(stream, "HTTP/1.1 200 OK\r\nX-Fill: " + std::string(64, 'x')),
                "an origin head over the limit"
            );
        }
    );
}

TEST_CASE("serve_proxy passes one framed answer from the origin and nothing after it")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            struct answer_case
            {
                std::string method;
                std::string origin;
                std::string client;
            };
            const std::array<answer_case, 6> cases{{
                // Content-Length: what follows the body is the origin's, not the client's.
                {"GET",
                 "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokHTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil",
                 "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"},
                // Chunked, with extensions and trailers; Transfer-Encoding wins over Content-Length.
                {"GET",
                 "HTTP/1.1 200 OK\r\nContent-Length: 9\r\nTransfer-Encoding: chunked\r\n\r\n2;a=b\r\nok\r\n0\r\nX: "
                 "1\r\n\r\n"
                 "evil",
                 "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2;a=b\r\nok\r\n0\r\nX: "
                 "1\r\n"
                 "\r\n"},
                // A HEAD answer has no body, whatever the origin sends.
                {"HEAD",
                 "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil",
                 "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\n"},
                {"GET",
                 "HTTP/1.1 304 Not Modified\r\n\r\nevil",
                 "HTTP/1.1 304 Not Modified\r\nConnection: close\r\n\r\n"},
                // The origin cannot ask the client for proxy credentials; the reason phrase is rebuilt.
                {"GET",
                 "HTTP/1.0 407 Who\tare you\r\nProxy-Authenticate: Basic realm=\"x\"\r\nProxy-Authentication-Info: "
                 "a\r\n"
                 "Content-Length: 0\r\n\r\n",
                 "HTTP/1.1 407 Who\tare you\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"},
                // Without length or chunked coding, the body ends with the origin's connection.
                {"GET", "HTTP/1.0 200\r\n\r\nall of it", "HTTP/1.1 200 \r\nConnection: close\r\n\r\nall of it"},
            }};
            for (const auto& item : cases)
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                auto wire = item.method + " http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n";
                auto session = co_await proxy_once(listener, client, std::move(wire));
                auto stream = session->into_stream();
                (void)co_await read_head(stream);
                // The answer arrives in two pieces that split its head.
                co_await write(stream, item.origin.substr(0, 10));
                co_await write(stream, item.origin.substr(10));
                co_await stream.shutdown_write();
                require(co_await read_to_end(client) == item.client, "origin answer: " + item.origin);
            }

            // An HTTP/1.0 client gets no interim answers, and the request's framing is the one taken over.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await proxy_once(
                listener,
                client,
                "POST http://example.com/ HTTP/1.0\r\nContent-Length: 2\r\nExpect: 100-continue\r\n\r\nhiGET / "
                "HTTP/1.0\r\n\r\n"
            );
            session->head.headers.erase_if([](const auto&) { return true; });
            session->head.chunked = true;
            session->head.method = "HEAD";
            auto stream = session->into_stream();
            const auto head = co_await read_head(stream);
            require(as_string_view(co_await read_exact(stream, 2)) == "hi", "the body framed as taken over");
            co_await write(stream, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
            require(
                co_await read_to_end(client) == "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok",
                "an HTTP/1.0 client's answer"
            );
            client.close();
            std::array<std::byte, 64> rest{};
            require(co_await stream.read_some(rest) == 0 && !head.empty(), "the pipelined request was dropped");

            // Chunk extensions with spaces and quoted strings are accepted.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(
                listener,
                client,
                "POST http://example.com/ HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                "2 ; a = b ;c=\"q\\\"x y\"\r\nhi\r\n0\r\n\r\n"
            );
            stream = session->into_stream();
            (void)co_await read_head(stream);
            const std::string body = "2 ; a = b ;c=\"q\\\"x y\"\r\nhi\r\n0\r\n\r\n";
            require(as_string_view(co_await read_exact(stream, body.size())) == body, "chunk extensions");
        }
    );
}

TEST_CASE("serve_proxy passes interim answers and keeps bodiless answers whole")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            // 100-continue: the interim answer passes unchanged and lets the body through.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await proxy_once(
                listener,
                client,
                "PUT http://example.com/f HTTP/1.1\r\nHost: example.com\r\nContent-Length: 2\r\nExpect: "
                "100-continue\r\n\r\n"
            );
            auto stream = session->into_stream();
            const auto head = co_await read_head(stream);
            require(head.find("Expect: 100-continue\r\n") != std::string::npos, "Expect is forwarded");
            co_await write(stream, "HTTP/1.1 100 Continue\r\nX-Interim: 1\r\n\r\nHTTP/1.1 102 Processing\r\n\r\n");
            require(
                co_await read_head(client) == "HTTP/1.1 100 Continue\r\nX-Interim: 1\r\n\r\n"
                    && co_await read_head(client) == "HTTP/1.1 102 Processing\r\n\r\n",
                "interim answers pass unchanged"
            );
            co_await write(client, "hi");
            require(as_string_view(co_await read_exact(stream, 2)) == "hi", "the body after 100");
            // The final head may arrive in pieces.
            co_await write(stream, "HTTP/1.1 204 No Content\r\nConnection: keep-alive\r\n");
            co_await write(stream, "Keep-Alive: timeout=5\r\n\r\n");
            co_await stream.shutdown_write();
            require(
                co_await read_to_end(client) == "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n",
                "204 answer"
            );

            // HEAD and 304: a head with a length and no body.
            const std::array<std::pair<std::string, std::string>, 2> cases{{
                {"HEAD", "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n"},
                {"GET", "HTTP/1.1 304 Not Modified\r\nETag: \"a\"\r\nContent-Length: 10\r\n\r\n"},
            }};
            for (const auto& [method, answer] : cases)
            {
                client = co_await tcp::connect(listener.local_endpoint());
                auto wire = method + " http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n";
                session = co_await proxy_once(listener, client, std::move(wire));
                stream = session->into_stream();
                (void)co_await read_head(stream);
                co_await write(stream, answer);
                co_await stream.shutdown_write();
                const auto expected = answer.substr(0, answer.size() - 2) + "Connection: close\r\n\r\n";
                require(co_await read_to_end(client) == expected, method + " answer");
            }
        }
    );
}

TEST_CASE("serve_proxy opens an upgrade only after the origin switches protocols")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const std::string wire =
                "GET http://example.com/ws HTTP/1.1\r\nHost: example.com\r\nConnection: keep-alive, Upgrade\r\n"
                "Upgrade: websocket\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: "
                "13\r\n\r\n";
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await proxy_once(listener, client, wire);
            require(session.has_value(), "no upgrade session");
            require(
                session->forwarded_head
                    == "GET /ws HTTP/1.1\r\nHost: example.com\r\nUpgrade: websocket\r\nSec-WebSocket-Key: "
                       "dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\nConnection: Upgrade\r\n\r\n",
                "forwarded upgrade head: " + session->forwarded_head
            );
            auto stream = session->into_stream();
            (void)co_await read_head(stream);
            const std::string switching =
                "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n";
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    // The client side waits for the origin's answer before it carries anything more.
                    (void)group.spawn(
                        [&]() -> task<void>
                        { require(as_string_view(co_await read_exact(stream, 5)) == "frame", "client to origin"); }
                    );
                    co_await io.sleep_for(std::chrono::milliseconds(10));
                    co_await write(stream, switching + "hello");
                    require(co_await read_head(client) == switching, "101 passes unchanged");
                    require(as_string_view(co_await read_exact(client, 5)) == "hello", "origin to client");
                    co_await write(client, "frame");
                }
            );

            // Declined: the answer is an ordinary final response, and the connection stays one request long.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, wire);
            stream = session->into_stream();
            (void)co_await read_head(stream);
            co_await write(
                stream,
                "HTTP/1.1 200 OK\r\nUpgrade: websocket\r\nConnection: upgrade\r\nContent-Length: 0\r\n\r\n"
            );
            co_await stream.shutdown_write();
            require(
                co_await read_to_end(client) == "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                "declined upgrade"
            );
            co_await write(client, "frame");
            client.close();
            std::array<std::byte, 16> rest{};
            require(co_await stream.read_some(rest) == 0, "a declined upgrade opened the tunnel");
        }
    );
}

TEST_CASE("serve_proxy refuses requests that are not proxy requests")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            // Refusals keep the connection, so one connection carries them all and then a proxy request.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await converse(
                listener,
                client,
                {},
                [](tcp::stream& socket) -> task<void>
                {
                    const std::array<std::string, 3> refused{
                        "GET /p HTTP/1.1\r\nHost: example.com\r\n\r\n",
                        "OPTIONS * HTTP/1.1\r\nHost: example.com\r\n\r\n",
                        "GET https://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n",
                    };
                    for (const auto& wire : refused)
                    {
                        co_await write(socket, wire);
                        const auto reply = co_await read_response(socket);
                        require(reply.starts_with("HTTP/1.1 400 Bad Request\r\n"), wire + reply);
                        require(reply.find("Connection: close") == std::string::npos, "refusal kept the connection");
                    }
                    co_await write(socket, "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\n\r\n");
                }
            );
            require(session && session->head.form == h::target_form::absolute, "the proxy request after refusals");

            // Opted in: origin form goes to its Host (port from the connection), https:// targets to port 443.
            h1::proxy_server_options open;
            open.forward_origin_form = true;
            open.forward_https = true;
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, "GET /p HTTP/1.1\r\nHost: Example.com\r\n\r\n", open);
            require(
                session && session->type == h1::proxy_request::kind::forward
                    && session->head.form == h::target_form::origin
                    && session->target == h1::proxy_target{"Example.com", 80}
                    && session->forwarded_head == "GET /p HTTP/1.1\r\nHost: Example.com\r\nConnection: close\r\n\r\n",
                "origin-form request forwarded to its Host"
            );
            client = co_await tcp::connect(listener.local_endpoint());
            session =
                co_await proxy_once(listener, client, "GET https://example.com/ HTTP/1.1\r\nHost: x\r\n\r\n", open);
            require(
                session && session->target == h1::proxy_target{"example.com", 443}
                    && session->head.target_scheme == "https",
                "https:// target forwarded with port 443"
            );
            client = co_await tcp::connect(listener.local_endpoint());
            session =
                co_await proxy_once(listener, client, "OPTIONS * HTTP/1.1\r\nHost: [2001:db8::2]:81\r\n\r\n", open);
            require(
                session && session->target == h1::proxy_target{"2001:db8::2", 81}
                    && session->forwarded_head.starts_with("OPTIONS * HTTP/1.1\r\nHost: [2001:db8::2]:81\r\n"),
                "asterisk-form request forwarded to its Host"
            );
            // The server's own validation still applies: a malformed request ends the connection.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await converse(
                listener,
                client,
                open,
                [](tcp::stream& socket) -> task<void>
                {
                    co_await write(socket, "GET http://user@example.com/ HTTP/1.1\r\nHost: x\r\n\r\n");
                    require((co_await read_to_end(socket)).starts_with("HTTP/1.1 400"), "userinfo refused");
                }
            );
            require(!session, "a malformed request was handed over");
        }
    );
}

TEST_CASE("serve_proxy answers 407 until the account check accepts")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            std::vector<std::string> checked;
            h1::proxy_server_options options;
            options.realm = "edge";
            options.verify = [&checked](const h1::proxy_login& login)
            {
                checked.push_back(login.credentials.username);
                require(login.connection && login.connection->peer, "the check sees the client");
                return login.credentials.matches("user", "pass");
            };
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await converse(
                listener,
                client,
                options,
                [](tcp::stream& socket) -> task<void>
                {
                    const std::array<std::string, 4> fields{
                        "",
                        "Proxy-Authorization: Basic dXNlcjp3cm9uZw==\r\n",
                        "Proxy-Authorization: Basic !!\r\n",
                        "Proxy-Authorization: Bearer dXNlcjpwYXNz\r\n",
                    };
                    for (const auto& field : fields)
                    {
                        auto wire = "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n" + field + "\r\n";
                        co_await write(socket, std::move(wire));
                        const auto reply = co_await read_response(socket);
                        require(
                            reply.starts_with("HTTP/1.1 407 Proxy Authentication Required\r\n")
                                && reply.find("Proxy-Authenticate: Basic realm=\"edge\"\r\n") != std::string::npos,
                            "not challenged: " + reply
                        );
                    }
                    // The client retries on the same connection.
                    auto wire = "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\nProxy-Authorization: "
                                + h::basic_authorization("user", "pass") + "\r\n\r\n";
                    co_await write(socket, std::move(wire));
                }
            );
            require(session && session->user == "user", "authenticated session");
            // Only well-formed Basic credentials reach the check.
            require(checked == std::vector<std::string>{"user", "user"}, "account checks");

            // A coroutine check; a refused request with a body closes the connection after the 407.
            options.verify = [](const h1::proxy_login& login) -> task<bool>
            {
                co_await this_context().sleep_for(std::chrono::milliseconds(1));
                co_return login.credentials.matches("admin", "secret");
            };
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await converse(
                listener,
                client,
                options,
                [](tcp::stream& socket) -> task<void>
                {
                    auto wire = "POST http://example.com/ HTTP/1.1\r\nHost: example.com\r\nProxy-Authorization: "
                                + h::basic_authorization("admin", "wrong") + "\r\nContent-Length: 3\r\n\r\nabc";
                    co_await write(socket, std::move(wire));
                    require((co_await read_to_end(socket)).starts_with("HTTP/1.1 407"), "refused upload");
                }
            );
            require(!session, "refused upload handed over");
            client = co_await tcp::connect(listener.local_endpoint());
            auto wire = "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\nProxy-Authorization: "
                        + h::basic_authorization("admin", "secret") + "\r\n\r\n";
            session = co_await proxy_once(listener, client, std::move(wire), options);
            require(session && session->user == "admin", "coroutine check accepted");
            require(
                session->forwarded_head.find("Proxy-Authorization") == std::string::npos
                    && !session->head.header("Proxy-Authorization").empty(),
                "credentials are not forwarded"
            );
        }
    );
}

TEST_CASE("serve_proxy defers the CONNECT answer to the application")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            h1::proxy_server_options deferred;
            deferred.defer_connect_answer = true;
            const std::string wire = "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n";

            // The outbound failed: 502 reaches the client, and the connection ends.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await proxy_once(listener, client, wire, deferred);
            require(session && !session->answered(), "a deferred CONNECT is not answered");
            h::response failed{.status = 502, .body = "upstream refused\n"};
            failed.headers.push_back({"Proxy-Status", "edge; error=connection_refused"});
            co_await session->answer(std::move(failed));
            require(session->answered() && !session->is_open(), "a failure answer ends the session");
            require(
                co_await read_to_end(client)
                    == "HTTP/1.1 502 Bad Gateway\r\nProxy-Status: edge; error=connection_refused\r\nContent-Type: "
                       "text/plain; charset=utf-8\r\nContent-Length: 17\r\nConnection: close\r\n\r\nupstream refused\n",
                "502 answer"
            );
            bool refused = false;
            try
            {
                co_await session->answer({.status = 504});
            }
            catch (const std::logic_error&)
            {
                refused = true;
            }
            require(refused, "a second answer");

            // The outbound connected: 200, then the tunnel.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, wire, deferred);
            require(session && !session->answered(), "a deferred CONNECT is not answered");
            refused = false;
            try
            {
                (void)session->into_stream();
            }
            catch (const std::logic_error&)
            {
                refused = true;
            }
            require(refused && session->is_open(), "the stream of an unanswered CONNECT");
            for (const auto status : {199U, 600U})
            {
                refused = false;
                try
                {
                    co_await session->answer({.status = status});
                }
                catch (const std::invalid_argument&)
                {
                    refused = true;
                }
                require(refused, "an answer status outside 200 to 599");
            }
            refused = false;
            try
            {
                co_await session->answer({.status = 200, .body = "x"});
            }
            catch (const std::invalid_argument&)
            {
                refused = true;
            }
            require(refused && !session->answered(), "a 2xx CONNECT answer with a body");
            co_await session->answer({.status = 200});
            require(session->answered(), "answered");
            require(co_await read_head(client) == "HTTP/1.1 200 Connection Established\r\n\r\n", "deferred 200 answer");
            auto stream = session->into_stream();
            co_await write(client, "ping");
            require(as_string_view(co_await read_exact(stream, 4)) == "ping", "client to tunnel");
            co_await write(stream, "pong");
            require(as_string_view(co_await read_exact(client, 4)) == "pong", "tunnel to client");

            // An immediate answer cannot be repeated; a forward request can be answered by the proxy instead.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, wire);
            refused = false;
            try
            {
                co_await session->answer({.status = 200});
            }
            catch (const std::logic_error&)
            {
                refused = true;
            }
            require(refused, "an answer after the immediate 200");
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, "GET http://blocked.example/ HTTP/1.1\r\nHost: x\r\n\r\n");
            h::response blocked{.status = 403, .body = "blocked\n", .content_type = "text/html"};
            co_await session->answer(std::move(blocked));
            const auto reply = co_await read_to_end(client);
            require(
                reply.starts_with("HTTP/1.1 403 Forbidden\r\nContent-Type: text/html\r\n")
                    && reply.ends_with("Connection: close\r\n\r\nblocked\n"),
                "forward request answered by the proxy: " + reply
            );

            // A HEAD request gets the answer's head only; a 204 has no body.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, "HEAD http://blocked.example/ HTTP/1.1\r\nHost: x\r\n\r\n");
            refused = false;
            try
            {
                h::response empty{.status = 204, .body = "x"};
                co_await session->answer(std::move(empty));
            }
            catch (const std::invalid_argument&)
            {
                refused = true;
            }
            require(refused && !session->answered(), "a 204 answer with a body");
            refused = false;
            try
            {
                h::response chunked{.status = 403, .chunked = true};
                co_await session->answer(std::move(chunked));
            }
            catch (const std::invalid_argument&)
            {
                refused = true;
            }
            require(refused && !session->answered(), "a chunked answer");
            h::response head_blocked{.status = 403, .body = "blocked\n", .content_type = {}};
            co_await session->answer(std::move(head_blocked));
            require(
                co_await read_to_end(client)
                    == "HTTP/1.1 403 Forbidden\r\nContent-Length: 8\r\nConnection: close\r\n\r\n",
                "HEAD answer without its body"
            );
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await proxy_once(listener, client, "GET http://cached.example/ HTTP/1.1\r\nHost: x\r\n\r\n");
            h::response not_modified{.status = 304};
            co_await session->answer(std::move(not_modified));
            require(
                co_await read_to_end(client) == "HTTP/1.1 304 Not Modified\r\nConnection: close\r\n\r\n",
                "304 answer without Content-Length"
            );
        }
    );
}

TEST_CASE("serve_proxy replays pre-read bytes and checks its options")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            // A mixed port peeked the first byte.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await converse(
                listener,
                client,
                {},
                [](tcp::stream& socket) { return write(socket, "ONNECT example.com:443 HTTP/1.1\r\nHost: x\r\n\r\n"); },
                "C"
            );
            require(session && session->target == h1::proxy_target{"example.com", 443}, "pre-read CONNECT");

            // Invalid options fail the task before anything is read.
            const std::array<std::string, 3> realms{"a\"b", "a\\b", "a\nb"};
            for (const auto& realm : realms)
            {
                client = co_await tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                h1::proxy_server_options options;
                options.realm = realm;
                auto serving = h1::serve_proxy(
                    std::move(server),
                    [](h1::proxy_request) -> task<void> { co_return; },
                    std::move(options)
                );
                bool refused = false;
                try
                {
                    co_await std::move(serving);
                }
                catch (const std::invalid_argument&)
                {
                    refused = true;
                }
                require(refused, "invalid realm");
            }
            client = co_await tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            auto serving = h1::serve_proxy(std::move(server), h1::proxy_handler{});
            bool refused = false;
            try
            {
                co_await std::move(serving);
            }
            catch (const std::invalid_argument&)
            {
                refused = true;
            }
            require(refused, "empty handler");
        }
    );
}

TEST_CASE("serve_proxy ends quietly when the client leaves before a request")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await converse(
                listener,
                client,
                {},
                [](tcp::stream& socket) -> task<void>
                {
                    socket.close();
                    co_return;
                }
            );
            require(!session, "a session without a request");
        }
    );
}

TEST_CASE("serve_proxy reads heads within the HTTP/1 server's limits and timeouts")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            h1::proxy_server_options options;
            options.server.header_timeout = std::chrono::milliseconds(50);
            options.server.bounds.max_header_bytes = 256;
            // An idle connection closes when header_timeout passes.
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto session = co_await converse(
                listener,
                client,
                options,
                [](tcp::stream& socket) -> task<void>
                { require(co_await read_to_end(socket) == "", "idle connection closed"); }
            );
            require(!session, "a session from an idle connection");
            // A head over max_header_bytes gets 431.
            client = co_await tcp::connect(listener.local_endpoint());
            session = co_await converse(
                listener,
                client,
                options,
                [](tcp::stream& socket) -> task<void>
                {
                    auto wire = "GET http://example.com/ HTTP/1.1\r\nHost: example.com\r\nX-Fill: "
                                + std::string(300, 'x') + "\r\n\r\n";
                    co_await write(socket, std::move(wire));
                    require((co_await read_to_end(socket)).starts_with("HTTP/1.1 431"), "oversized head");
                }
            );
            require(!session, "a session from an oversized head");
            // A head that stops halfway fails the call with timed_out.
            client = co_await tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            co_await write(client, "CONNECT example.com:443 HTTP/1.1\r\n");
            auto serving =
                h1::serve_proxy(std::move(server), [](h1::proxy_request) -> task<void> { co_return; }, options);
            bool expired = false;
            try
            {
                co_await std::move(serving);
            }
            catch (const std::system_error& error)
            {
                expired = error.code() == std::errc::timed_out;
            }
            require(expired, "a partial head times out");
        }
    );
}

#ifdef PACE_HAS_PROXY
task<void> relay_session(any_stream client, tcp::stream upstream)
{
    (void)co_await relay(client, upstream);
}

TEST_CASE("PACE's proxy chain and HTTP/1 client reach an origin through serve_proxy")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin_listener(io, {"127.0.0.1", 0});
            tcp::listener proxy_listener(io, {"127.0.0.1", 0});
            const auto origin_port = origin_listener.local_endpoint().port;
            const auto origin = "127.0.0.1:" + std::to_string(origin_port);
            h::router routes;
            routes.add("GET", "/hello", [](h::request incoming) { return h::text("hello " + incoming.target); });
            routes.add("POST", "/echo", [](h::request incoming) { return h::text(incoming.body); });
            h1::proxy_server_options options;
            options.verify = [](const h1::proxy_login& login) { return login.credentials.matches("user", "p@ss"); };
            std::vector<std::string> sessions;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin_listener, routes));
                    // The application's router: it connects the target itself and relays in a task of its own.
                    h1::proxy_handler route = [&group, &sessions](h1::proxy_request session) -> task<void>
                    {
                        const bool connect = session.type == h1::proxy_request::kind::connect;
                        sessions.push_back(
                            std::string(connect ? "connect " : "forward ") + session.target.host + ":"
                            + std::to_string(session.target.port) + " " + session.user
                        );
                        const tcp::endpoint target{session.target.host, session.target.port};
                        auto upstream = co_await tcp::connect(target);
                        (void)group.spawn(relay_session(session.into_stream(), std::move(upstream)));
                    };
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            for (;;)
                            {
                                auto socket = co_await proxy_listener.accept();
                                (void)group.spawn(h1::serve_proxy(std::move(socket), route, options));
                            }
                        }
                    );
                    const auto proxy = "127.0.0.1:" + std::to_string(proxy_listener.local_endpoint().port);
                    const proxy::chain via({"http://user:p%40ss@" + proxy});

                    // CONNECT through the chain, then HTTP/1 over the tunnel.
                    const proxy::address destination{"127.0.0.1", origin_port};
                    auto tunnel = co_await via.connect(destination);
                    h1::basic_connection<proxy::stream> connection(std::move(tunnel));
                    h::request hello{.method = "GET", .target = "/hello"};
                    hello.headers.push_back({"Host", origin});
                    auto answer = co_await connection.request(std::move(hello));
                    require(answer.status == 200 && answer.body == "hello /hello", "GET through CONNECT");
                    connection.close();

                    // The HTTP/1 client forwards an absolute-form request through the same chain.
                    h::request echo{.method = "POST", .body = "ping"};
                    auto url = "http://" + origin + "/echo";
                    answer = co_await h1::async_fetch(io, url, std::move(echo), {}, {.proxy = &via});
                    require(answer.status == 200 && answer.body == "ping", "POST forwarded");

                    // Wrong credentials: CONNECT fails, and a forwarded request gets the proxy's 407.
                    const proxy::chain wrong({"http://user:nope@" + proxy});
                    bool refused = false;
                    try
                    {
                        (void)co_await wrong.connect(destination);
                    }
                    catch (const std::system_error&)
                    {
                        refused = true;
                    }
                    require(refused, "CONNECT with wrong credentials");
                    url = "http://" + origin + "/hello";
                    answer = co_await h1::async_get(io, url, {}, {.proxy = &wrong});
                    require(answer.status == 407, "forward request with wrong credentials");
                    group.cancel();
                }
            );
            const std::vector<std::string> expected{
                "connect 127.0.0.1:" + std::to_string(origin_port) + " user",
                "forward 127.0.0.1:" + std::to_string(origin_port) + " user",
            };
            require(sessions == expected, "sessions handed over");
        }
    );
}
#endif
} // namespace
