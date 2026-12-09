// The HTTP/1 server's forward-proxy building blocks: the request-target form, owned tunnels and Basic credentials.
#include <pace/http.hpp>
#include <pace/http1.hpp>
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
template <class Stream>
task<void> exercise(Stream& client, h::tunnel& tunnel, std::string_view early)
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
