#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>

namespace
{
using namespace pace;
using namespace pace::proxy;
using namespace std::chrono_literals;

address proxy_address(const tcp::endpoint& ep)
{
    return {ep.address, ep.port};
}

std::string proxy_url(const tcp::endpoint& ep)
{
    return "socks5h://" + ep.address + ":" + std::to_string(ep.port);
}

TEST_CASE("all SOCKS5 replies survive wire and error-category conversion")
{
    CHECK(to_reply({1, dns::error_category()}) == reply::host_unreachable);
    constexpr std::array errors{
        std::errc{},
        std::errc::io_error,
        std::errc::permission_denied,
        std::errc::network_unreachable,
        std::errc::host_unreachable,
        std::errc::connection_refused,
        std::errc::timed_out,
        std::errc::operation_not_supported,
        std::errc::address_family_not_supported
    };
    for (std::size_t i = 0; i < errors.size(); ++i)
    {
        auto value = static_cast<reply>(i);
        CHECK(make_error_code(value) == errors[i]);
        CHECK(to_reply(std::make_error_code(errors[i])) == value);
        auto frame = encode_reply(value, {"2001:db8::1", 443});
        auto decoded = decode_reply(frame);
        CHECK(decoded.status == value);
        CHECK(decoded.bound.host == "2001:db8::1");
        CHECK(decoded.bound.port == 443);
    }
    CHECK(to_reply(std::make_error_code(std::errc::broken_pipe)) == reply::failure);
}

TEST_CASE("SOCKS5 framing rejects truncated and malformed fields")
{
    CHECK(select_method(greeting(std::string{0, 2}), std::string{2, 0}) == 2);
    CHECK(select_method(greeting(std::string{0}), std::string{2}) == 255);
    CHECK_THROWS_AS(decode_credentials(std::string{1, 1, 'u', 0}), std::system_error);
    CHECK_THROWS_AS(decode_request(std::string{5, 1, 0, 3, 1, 0, 0, 0}), std::system_error);
    CHECK_THROWS_AS(decode_request(std::string{5, 4, 0, 1}), std::system_error);
    for (auto host : {"192.0.2.1", "2001:db8::2", "proxy.example"})
    {
        auto encoded = encode_request(command::bind, {host, 8080});
        for (std::size_t i = 0; i < encoded.size(); ++i)
        {
            auto prefix = std::string_view(encoded).substr(0, i);
            CHECK(frame_size(phase::request, prefix) > i);
            CHECK_THROWS_AS(decode_request(prefix), std::system_error);
        }
        auto result = decode_request(encoded);
        CHECK(result.target.host == host);
        CHECK(result.target.port == 8080);
        CHECK(result.cmd == command::bind);
    }
}

TEST_CASE("UDP fragment queues enforce the five second deadline, sequence, destination and limit")
{
    address peer{"127.0.0.1", 53};
    auto now = reassembler::clock::now();
    auto frames = encode_udp(peer, "abcdef", 12);
    REQUIRE(frames.size() == 3);
    reassembler queue(6);
    auto push = [&](std::size_t i, auto time) { return queue.push(decode_udp(frames[i]), time); };
    CHECK_FALSE(push(0, now));
    CHECK_FALSE(push(1, now + 1s));
    CHECK_FALSE(push(2, now + 5s));
    CHECK_FALSE(push(0, now));
    CHECK_FALSE(push(2, now));
    CHECK_FALSE(push(1, now));
    CHECK_FALSE(push(0, now));
    CHECK_FALSE(push(1, now));
    auto complete = push(2, now + 4999ms);
    REQUIRE(complete);
    CHECK(complete->data == "abcdef");
    CHECK_FALSE(queue.push({peer, 1, "12345"}, now));
    CHECK_FALSE(queue.push({peer, 130, "67"}, now));
    CHECK_FALSE(queue.push({peer, 1, "1"}, now));
    CHECK_FALSE(queue.push({{"::1", 53}, 130, "2"}, now));
    CHECK_THROWS_AS(decode_udp(std::string{0, 0, static_cast<char>(128), 1, 0, 0, 0, 0, 0, 0}), std::system_error);
}

TEST_CASE("two SOCKS hops forward CONNECT and BIND checks the incoming peer")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener));
                    chain path({proxy_url(listener.local_endpoint()), proxy_url(listener.local_endpoint())});
                    auto client = co_await path.connect(proxy_address(origin.local_endpoint()));
                    auto server = co_await origin.accept();
                    co_await pace::write(client, "request");
                    CHECK(co_await server.read_exact(7) == "request");
                    co_await server.shutdown_write();
                    std::array<std::byte, 1> eof{};
                    CHECK(co_await client.read_some(eof) == 0);
                    auto bound = co_await open(proxy, command::bind, {"127.0.0.1", 0});
                    auto peer = co_await dial(bound.bound);
                    auto accepted = co_await receive_reply(bound.transport);
                    CHECK(accepted.port == peer.local_endpoint().port);
                    co_await pace::write(peer, "bind");
                    CHECK(co_await pace::read_exact(bound.transport, 4) == "bind");
                    auto reject = co_await open(proxy, command::bind, {"127.0.0.2", 0});
                    auto unexpected = co_await dial(reject.bound);
                    std::error_code code;
                    try
                    {
                        (void)co_await receive_reply(reject.transport);
                    }
                    catch (const std::system_error& e)
                    {
                        code = e.code();
                    }
                    CHECK(code == std::errc::permission_denied);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("UDP associations relay fragments and release their port on control EOF")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket peer(io, {"127.0.0.1", 0});
            bool released = false;
            server_options opts;
            opts.report = [&](const access_request& req, relay_result, std::error_code)
            {
                if (req.cmd == command::udp_associate)
                {
                    released = true;
                }
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, opts));
                    auto binding = co_await open(proxy_address(listener.local_endpoint()), command::udp_associate, {});
                    auto endpoint = binding.bound;
                    auto association = co_await udp_association::attach(std::move(binding));
                    const std::string payload = "fragmented datagram";
                    CHECK(
                        co_await association
                            .send_to(as_bytes(payload), {peer.local_endpoint().address, peer.local_endpoint().port}, 13)
                        == payload.size()
                    );
                    auto incoming = co_await peer.receive();
                    CHECK(incoming.data == payload);
                    co_await peer.send("response", incoming.sender);
                    auto response = co_await association.receive_from();
                    CHECK(response.data == "response");
                    CHECK(response.target.port == peer.local_endpoint().port);
                    association.close();
                    while (!released)
                    {
                        co_await io.yield();
                    }
                    udp::socket again(io, {endpoint.host, endpoint.port});
                    CHECK(again.local_endpoint().port == endpoint.port);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("CIDR access rules match complete and partial bytes in both families")
{
    CHECK(in_subnet("127.0.0.1", "127.0.0.0/8"));
    CHECK_FALSE(in_subnet("192.0.2.128", "192.0.2.0/25"));
    CHECK(in_subnet("2001:db8::f", "2001:db8::/124"));
    CHECK_FALSE(in_subnet("2001:db8::10", "2001:db8::/124"));
    CHECK_FALSE(in_subnet("127.0.0.1", "::/0"));
    CHECK_THROWS_AS(in_subnet("::1", "::/129"), std::invalid_argument);
}

struct private_method
{
    static constexpr std::uint8_t id = 128;

    task<std::string> authenticate(stream&, side, std::size_t) const
    {
        co_return "private";
    }
};

TEST_CASE("authenticated access can deny or rewrite a destination and charge the authenticated user")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            password_method password{
                {},
                [&](const credentials& login) -> task<bool>
                {
                    co_await io.yield();
                    co_return login.username == "member" && login.password == "secret";
                }
            };
            server_options options;
            options.bytes_per_second = 1000;
            options.authorize = [&](const access_request& req)
            {
                CHECK(in_subnet(req.source.address, "127.0.0.0/8"));
                return access_decision{.allow = req.user == "member", .target = proxy_address(origin.local_endpoint())};
            };
            std::size_t bytes = 0;
            options.before_write = [&](std::string_view user, relay_direction dir, std::size_t count) -> task<void>
            {
                CHECK(user == "member");
                CHECK(dir == relay_direction::a_to_b);
                bytes += count;
                co_return;
            };
            auto peer = proxy_address(listener.local_endpoint());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, options, authentication{private_method{}, password}));
                    auto control = co_await dial(peer);
                    authentication methods{password_method{{"member", "secret"}, {}}, private_method{}};
                    CHECK(co_await methods.negotiate(control, side::client) == "private");
                    auto denied = co_await as_result(request_command(control, command::connect, {"denied.invalid", 1}));
                    CHECK(denied.error() == std::errc::permission_denied);
                    auto bad = co_await as_result(open(
                        peer,
                        command::connect,
                        {"ignored.invalid", 1},
                        authentication{password_method{{"member", "wrong"}, {}}}
                    ));
                    CHECK(bad.error() == std::errc::permission_denied);
                    chain route({"socks5h://member:s%65cret@127.0.0.1:" + std::to_string(peer.port)});
                    auto tunnel = co_await route.connect({"rewrite.invalid", 1});
                    auto dest = co_await origin.accept();
                    auto start = std::chrono::steady_clock::now();
                    co_await pace::write(tunnel, std::string(50, 'a'));
                    CHECK((co_await dest.read_exact(50)).size() == 50);
                    CHECK(bytes == 50);
                    CHECK(std::chrono::steady_clock::now() - start >= 45ms);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("BIND and handshake deadlines release a limited listener slot")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto peer = proxy_address(listener.local_endpoint());
            server_options options;
            options.max_connections = 1;
            options.handshake_timeout = 80ms;
            options.bind_timeout = 30ms;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, options));
                    auto waiting = co_await dial(peer);
                    auto extra = co_await dial(peer);
                    std::array<std::byte, 1> byte{};
                    CHECK(co_await extra.read_some(byte) == 0);
                    CHECK(co_await waiting.read_some(byte) == 0);
                    auto bound = co_await open(peer, command::bind, {});
                    auto expired = co_await as_result(receive_reply(bound.transport));
                    CHECK(expired.error() == std::errc::timed_out);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("UDP source filtering and idle expiry isolate simultaneous associations")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            udp::socket legitimate(io, {"127.0.0.1", 0}), other(io, {"127.0.0.1", 0}), echo(io, {"127.0.0.1", 0});
            server_options opts;
            opts.udp_idle_timeout = 120ms;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, opts));
                    auto a = co_await open(
                        proxy_address(listener.local_endpoint()),
                        command::udp_associate,
                        {"127.0.0.1", legitimate.local_endpoint().port}
                    );
                    auto b = co_await open(proxy_address(listener.local_endpoint()), command::udp_associate, {});
                    CHECK(a.bound.port != b.bound.port);
                    auto target = address{"127.0.0.1", echo.local_endpoint().port};
                    co_await other.send(encode_udp(target, "bad").front(), {a.bound.host, a.bound.port});
                    co_await legitimate.send(encode_udp(target, "allowed").front(), {a.bound.host, a.bound.port});
                    auto data = co_await echo.receive();
                    CHECK(data.data == "allowed");
                    auto association = co_await udp_association::attach(std::move(b));
                    auto finished = co_await as_result(association.receive_from());
                    CHECK_FALSE(finished);
                    group.cancel();
                }
            );
        }
    );
}
#ifdef PACE_HAS_HTTP1
TEST_CASE("HTTP and SOCKS5 share a listener and both hostname modes reach HTTP")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            std::string requested;
            server_options options;
            options.authorize = [&](const access_request& req)
            {
                requested = req.target.host;
                return access_decision{.target = address{"127.0.0.1", req.target.port}};
            };
            options.handoff = [](tcp::stream socket, std::string prefix)
            {
                return http::serve_connection(
                    std::move(socket),
                    [](http::request request) -> task<http::server_response> { co_return http::text(request.target); },
                    {},
                    std::move(prefix)
                );
            };
            auto port = std::to_string(listener.local_endpoint().port);
            auto url = "http://localhost:" + port + "/shared";
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener, options));
                    CHECK((co_await http::async_get(io, url)).body == "/shared");
                    chain remote({"socks5h://127.0.0.1:" + port});
                    CHECK((co_await http::async_get(io, url, {}, {.proxy = &remote})).body == "/shared");
                    CHECK(requested == "localhost");
                    chain local;
                    local.append("socks5://127.0.0.1:" + port, authentication{no_auth{}});
                    CHECK((co_await http::async_get(io, url, {}, {.proxy = &local})).body == "/shared");
                    CHECK((requested == "::1" || requested == "127.0.0.1"));
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_TLS
TEST_CASE("HTTPS CONNECT over a SOCKS hop verifies proxy identity and preserves tunnel read-ahead")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto socks = tcp::listen(io, {"127.0.0.1", 0});
            auto https = tcp::listen(io, {"127.0.0.1", 0});
            auto certs = pace::test::certificates();
            tls::context security(tls::role::server), trust(tls::role::client, tls::trust_source::application);
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            trust.load_verify_file((certs / "ca.pem").string());
            chain path(
                {proxy_url(socks.local_endpoint()),
                 "https://a:b@localhost:" + std::to_string(https.local_endpoint().port)}
            );
            path.trust = &trust;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(socks));
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto secure = co_await tls::accept(co_await https.accept(), security);
                            std::string head;
                            while (!head.ends_with("\r\n\r\n"))
                            {
                                head += co_await pace::read_exact(secure, 1);
                            }
                            CHECK(head.starts_with("CONNECT [2001:db8::1]:443 HTTP/1.1\r\n"));
                            CHECK(head.find("Proxy-Authorization: Basic YTpi\r\n") != std::string::npos);
                            co_await pace::write(secure, "HTTP/1.1 200 OK\r\n\r\nhello");
                        }
                    );
                    auto socket = co_await tcp::connect("2001:db8::1", 443, {.proxy = path});
                    CHECK(co_await pace::read_exact(socket, 5) == "hello");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("origin TLS verifies its own identity over HTTP CONNECT")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            chain route({"http://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            auto certs = pace::test::certificates();
            tls::context security(tls::role::server), trust(tls::role::client, tls::trust_source::application);
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            trust.load_verify_file((certs / "ca.pem").string());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto socket = co_await listener.accept();
                            std::string head;
                            while (!head.ends_with("\r\n\r\n"))
                            {
                                head += co_await socket.read_exact(1);
                            }
                            CHECK(head.starts_with("CONNECT localhost:443 HTTP/1.1\r\n"));
                            co_await pace::write(socket, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n\r\n");
                            auto server = co_await tls::accept(std::move(socket), security);
                            co_await pace::write(server, "origin");
                        }
                    );
                    auto client = co_await tls::connect(
                        {"localhost", 443},
                        "localhost",
                        {.proxy = route, .client = {.tls = &trust}}
                    );
                    CHECK(co_await pace::read_exact(client, 6) == "origin");
                }
            );
        }
    );
}

#endif
#ifdef PACE_HAS_HTTP2
TEST_CASE("HTTP/2 URL clients use the selected SOCKS5 route")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            chain path({proxy_url(listener.local_endpoint())});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener));
                    (void)group.spawn(http2::serve(origin, http::make_handler([] { return http::text("h2"); })));
                    auto response = co_await http2::async_get(
                        io,
                        "http://localhost:" + std::to_string(origin.local_endpoint().port),
                        {.proxy = &path}
                    );
                    CHECK(response.body == "h2");
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_HTTP3
TEST_CASE("HTTP/3 verifies the origin over a multihop SOCKS5 UDP route")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            chain path({proxy_url(listener.local_endpoint()), proxy_url(listener.local_endpoint())});
            auto certs = pace::test::certificates();
            quic::context security(quic::role::server), trust;
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            security.set_alpn_protocols({"h3"});
            trust.load_verify_file((certs / "ca.pem").string());
            trust.set_alpn_protocols({"h3"});
            quic::listener origin(io, {"127.0.0.1", 0}, security);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener));
                    (void)group.spawn(http3::serve(origin, http::make_handler([] { return http::text("h3"); })));
                    auto response = co_await http3::async_get(
                        io,
                        trust,
                        "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port),
                        {.proxy = &path}
                    );
                    CHECK(response.body == "h3");
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("WebSocket upgrades and exchanges messages through a SOCKS5 chain")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            chain path({proxy_url(listener.local_endpoint())});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve(listener));
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            auto socket = co_await websocket::accept(co_await origin.accept());
                            co_await socket.send_text("hello");
                        }
                    );
                    auto client = co_await websocket::connect(origin.local_endpoint(), "localhost", {.proxy = path});
                    auto message = co_await client.receive();
                    REQUIRE(message);
                    CHECK(message->data == "hello");
                    group.cancel();
                }
            );
        }
    );
}
#endif
} // namespace
