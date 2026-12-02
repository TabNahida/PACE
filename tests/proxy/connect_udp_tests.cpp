#include <pace/pace.hpp>
#include "http/datagram.hpp"
#include "http3/datagram.hpp"
#include "proxy/connect_udp.hpp"
#include "support/pace_test.hpp"

namespace
{
using namespace pace;
using namespace std::chrono_literals;

TEST_CASE("Capsules preserve empty datagrams, skip unknown capsules and reject truncated or oversized values")
{
    std::string wire;
    http::append_varint(wire, 0x410);
    http::append_varint(wire, 65536);
    wire.append(65536, 'x');
    http::append_varint(wire, 0);
    http::append_varint(wire, 0);
    http::append_varint(wire, 0);
    http::append_varint(wire, 3);
    wire += "udp";
    http::capsule_parser parser;
    std::vector<std::string> received;
    auto dispatch = [&](std::uint64_t, std::string packet) { received.push_back(std::move(packet)); };
    for (char byte : wire)
    {
        parser.feed(std::string_view(&byte, 1), dispatch);
    }
    parser.finish();
    REQUIRE(received.size() == 2);
    CHECK(received[0].empty());
    CHECK(received[1] == "udp");

    http::capsule_parser truncated;
    truncated.feed(std::string_view(wire).substr(0, wire.size() - 1), dispatch);
    CHECK_THROWS_AS(truncated.finish(), http::protocol_error);

    std::string too_large;
    http::append_varint(too_large, 0);
    http::append_varint(too_large, 1ULL << 32);
    CHECK_THROWS_AS(parser.feed(too_large, dispatch), http::protocol_error);

    std::string huge_unknown;
    http::append_varint(huge_unknown, 77);
    http::append_varint(huge_unknown, 1ULL << 32);
    http::capsule_parser skipping;
    skipping.feed(huge_unknown, dispatch);
    CHECK_THROWS_AS(skipping.finish(), http::protocol_error);
}

TEST_CASE("Capsule Protocol recognizes a Boolean item and ignores unknown parameters")
{
    http::response response{};
    response.headers.push_back(
        {"Capsule-Protocol", "?1; new=\"one,two;three\";flag;bool=?0;n=-12.3;t=app/json;b=:YQ==:"}
    );
    CHECK_NOTHROW(http::datagram_access::validate(response, true));
    response.headers.push_back({"capsule-protocol", "?1"});
    CHECK_THROWS_AS(http::datagram_access::validate(response, true), http::protocol_error);
    response.headers.clear();
    response.headers.push_back({"Capsule-Protocol", "?0"});
    CHECK_THROWS_AS(http::datagram_access::validate(response, true), http::protocol_error);
    for (const auto* invalid :
         {"?1;=x",
          "?1;;a",
          "?1;A=?0",
          "?1;n=1.",
          "?1;n=1234567890123456",
          "?1;b=:A:",
          "?1;v=?2",
          "?1;v=(x)",
          "?1;v=\"bad\\q\"",
          "?1;v=x, ?0"})
    {
        response.headers.clear();
        response.headers.push_back({"Capsule-Protocol", invalid});
        CHECK_THROWS_AS(http::datagram_access::validate(response, true), http::protocol_error);
    }
    CHECK_NOTHROW(http::datagram_access::validate(response));
}

TEST_CASE("CONNECT-UDP accepts context zero and skips unknown contexts")
{
    CHECK(proxy::udp_payload(std::string_view("\0", 1)) == "");
    CHECK(proxy::udp_payload(std::string_view("\x40\0data", 6)) == "data");
    CHECK_FALSE(
        proxy::udp_payload(
            std::string_view(
                "\x01"
                "data",
                5
            )
        )
    );
    CHECK_THROWS_AS(proxy::udp_payload({}), http::protocol_error);
    CHECK_THROWS_AS(proxy::udp_payload(std::string_view("\x40", 1)), http::protocol_error);
}

TEST_CASE("HTTP/3 Datagram framing accepts the largest Quarter Stream ID and rejects invalid prefixes")
{
    std::string packet;
    http::append_varint(packet, (1ULL << 60) - 1);
    packet.append("test");
    const auto decoded = http3::wire::parse_datagram(packet);
    REQUIRE(decoded);
    CHECK(decoded->stream == ((1LL << 62) - 4));
    CHECK(decoded->payload == "test");
    CHECK_FALSE(http3::wire::parse_datagram(std::string_view(packet).substr(0, 7)));
    packet.clear();
    http::append_varint(packet, 1ULL << 60);
    CHECK_FALSE(http3::wire::parse_datagram(packet));
}

TEST_CASE("CONNECT-UDP expands and parses level-1 templates")
{
    const proxy::address ip{"2001:db8::1", 65535};
    const proxy::connect_udp_template standard;
    CHECK(standard.expand(ip) == "/.well-known/masque/udp/2001%3Adb8%3A%3A1/65535/");
    CHECK(standard.parse(standard.expand(ip)) == ip);
    CHECK_FALSE(standard.parse("/.well-known/masque/udp/2001:db8::1/65535/"));
    CHECK_FALSE(standard.parse("/.well-known/masque/udp/example.org/0/"));
    CHECK_FALSE(standard.parse("/.well-known/masque/udp/test%2Fname/53/"));
    const proxy::connect_udp_template custom("/relay?port={target_port}&host={target_host}");
    CHECK(custom.parse("/relay?port=53&host=localhost") == proxy::address{"localhost", 53});
    const proxy::connect_udp_template joined("/relay/{target_host,target_port}");
    CHECK(joined.expand(ip) == "/relay/2001%3Adb8%3A%3A1,65535");
    CHECK(joined.parse("/relay/localhost,000053") == proxy::address{"localhost", 53});
    CHECK_FALSE(joined.parse("/relay/localhost,00065536"));
    const proxy::connect_udp_template reversed("/relay/{target_port,target_host}");
    CHECK(reversed.parse("/relay/000053,localhost") == proxy::address{"localhost", 53});
    CHECK_THROWS_AS(proxy::connect_udp_template("/relay/{+target_host}/{target_port}/"), std::invalid_argument);
}

std::string dns_reply(std::string query)
{
    std::size_t end = 12;
    while (query.at(end) != '\0')
    {
        end += 1 + static_cast<unsigned char>(query.at(end));
    }
    query.resize(end + 5);
    query[2] = static_cast<char>(0x81);
    query[3] = static_cast<char>(0x80);
    query[7] = 1;
    query[11] = 0;
    query.append("\xc0\x0c\0\x01\0\x01\0\0\0\x3c\0\x04\xc0\0\x02\x15", 16);
    return query;
}

task<void> udp_echo(udp::socket& socket)
{
    for (;;)
    {
        auto packet = co_await socket.receive();
        co_await socket.send(std::move(packet.data), packet.sender);
    }
}

task<void> answer_dns(udp::socket& socket)
{
    for (;;)
    {
        auto packet = co_await socket.receive();
        co_await socket.send(dns_reply(std::move(packet.data)), packet.sender);
    }
}

proxy::connect_udp_options loopback_policy(bool missing_source_allowed = false)
{
    proxy::connect_udp_options options;
    options.idle_timeout = 200ms;
    options.max_sessions = 1;
    options.uri = proxy::connect_udp_template("/udp/{target_port}/{target_host}/");
    options.authenticate = [](const http::request& req) -> std::optional<std::string>
    {
        if (req.header("Proxy-Authorization") == "Basic dTpw")
        {
            return "alice";
        }
        return {};
    };
    options.authorize = [missing_source_allowed](const proxy::access_request& req)
    {
        const bool allowed_target =
            req.target.host == "127.0.0.1" || req.target.host == "blocked.localhost" || req.target.host == "test.onion";
        const bool allowed_source =
            req.source.address == "127.0.0.1" || (missing_source_allowed && req.source.address.empty());
        const bool allowed_endpoint = req.target.port != 9 || req.target.host != "127.0.0.1";
        return proxy::access_decision{
            .allow = req.user == "alice" && allowed_target && allowed_source && allowed_endpoint
        };
    };
    return options;
}

task<void> expect_rejection(proxy::chain& route, const proxy::address& target, std::string_view status)
{
    try
    {
        (void)co_await route.associate(target);
        throw test::failure("CONNECT-UDP succeeded instead of returning " + std::string(status));
    }
    catch (const std::system_error& error)
    {
        test::require(error.code() == std::errc::permission_denied, error.what());
        test::require(std::string_view(error.what()).find(status) != std::string_view::npos, error.what());
    }
}

task<void> exercise_udp(proxy::chain& route, bool native)
{
    auto& io = this_context();
    auto echo = udp::bind(io, {"127.0.0.1", 0});
    auto dns = udp::bind(io, {"127.0.0.1", 0});
    const proxy::address target{"127.0.0.1", echo.local_endpoint().port};
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            // Create child tasks inside the factories for MSVC x86 coroutine unwinding.
            (void)group.spawn([&] { return udp_echo(echo); });
            (void)group.spawn([&] { return answer_dns(dns); });
            const proxy::address denied{"192.0.2.2", 9};
            const proxy::address unresolvable{"test.onion", 9};
            const proxy::address blocked_name{"blocked.localhost", 9};
            co_await expect_rejection(route, denied, "403");
            co_await expect_rejection(route, blocked_name, "403");
            co_await expect_rejection(route, unresolvable, "502");

            {
                const proxy::address mapped{"::ffff:127.0.0.1", target.port};
                auto session = co_await route.associate(mapped);
                test::require(session.uses_quic_datagrams() == native, "incorrect HTTP datagram transport");
                std::string data("echo\0", 5);
                test::require(co_await session.send_to(as_bytes(data), mapped) == data.size(), "send echo");
                const auto reply = co_await session.receive_from();
                test::require(reply.target == mapped && reply.data == data, "receive echo");
                try
                {
                    std::string oversized(session.max_payload_size() + 1, 'x');
                    (void)co_await session.send_to(as_bytes(oversized), mapped);
                    throw test::failure("oversized datagram was accepted");
                }
                catch (const std::length_error&)
                {
                    test::require(true, "oversized datagram failed");
                }
                const auto start = std::chrono::steady_clock::now();
                co_await expect_rejection(route, target, "503");
                bool ended = false;
                try
                {
                    (void)co_await session.receive_from();
                }
                catch (const http::protocol_error&)
                {
                    ended = true;
                }
                catch (const std::system_error& e)
                {
                    ended = e.code() != std::errc::timed_out;
                }
                test::require(
                    ended && std::chrono::steady_clock::now() - start >= 100ms,
                    "idle session did not expire"
                );
            }

            dns::options settings;
            settings.servers = "127.0.0.1:" + std::to_string(dns.local_endpoint().port);
            settings.upstream = proxy::udp_dns_transport(route);
            settings.randomize_case = true;
            const auto answer = co_await dns::resolve("masque.test.", dns::family::ipv4, std::move(settings));
            test::require(answer.addresses.size() == 1 && answer.addresses.front().text == "192.0.2.21", "proxied DNS");
            group.cancel();
        },
        {.deadline = deadline::after(5s)}
    );
}

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
http::router expiring_tunnel()
{
    auto policy = loopback_policy(true);
    policy.idle_timeout = 25ms;
    http::router router;
    router.mount("/udp", proxy::connect_udp(std::move(policy)));
    router.get("/health", [] { return http::text("ok"); });
    return router;
}

template <class Connection>
task<void> check_idle_stream_slot(Connection& connection)
{
    http::request request{
        .method = "CONNECT",
        .target = "/udp/53/127.0.0.1/",
        .version = {},
        .headers = {{"Proxy-Authorization", "Basic dTpw"}},
        .body = {},
        .connect_protocol = "connect-udp"
    };
    auto tunnel = co_await connection.open_datagrams(std::move(request));
    co_await this_context().sleep_for(100ms);
    // The first tunnel stays alive with its request side open. The server must release the slot.
    const auto reply = co_await connection.request({.method = "GET", .target = "/health", .version = {}, .body = {}});
    test::require(reply.body == "ok", "idle tunnel retained the only stream slot");
}

http::router malformed_capsule_response(std::string_view capsule)
{
    http::router router;
    router.add(
        "CONNECT",
        "/capsule",
        [capsule](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            http::response response{.body = {}, .content_type = {}};
            auto tunnel = co_await writer.accept_tunnel(std::move(response));
            co_await tunnel.write_all(as_bytes(capsule));
            co_await tunnel.shutdown_write();
        }
    );
    return router;
}

template <class Connection>
task<void> check_malformed_capsule(Connection& connection, std::string_view expected)
{
    auto tunnel = co_await connection.open_datagrams(
        {.method = "CONNECT", .target = "/capsule", .version = {}, .body = {}, .connect_protocol = "connect-udp"}
    );
    try
    {
        (void)co_await tunnel.receive();
        throw test::failure("malformed capsule was treated as clean EOF");
    }
    catch (const http::protocol_error& error)
    {
        test::require(std::string_view(error.what()) == expected, error.what());
    }
}
#endif

#ifdef PACE_HAS_HTTP3
struct quic_configs
{
    tls::config server, client;

    quic_configs()
    {
        const auto certs = test::certificates();
        server.identity = pace::crypto::credentials::from_pem_files(
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        server.alpn = {"h3"};
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
        client.alpn = {"h3"};
    }
};

task<void> exercise_inner_quic(task_group& group, quic::listener& origin, const tls::config& trust, proxy::chain& route)
{
    (void)group.spawn([&]
                      { return http3::serve(origin, http::make_handler([] { return http::text("tunneled QUIC"); })); });
    const auto url = "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port) + "/";
    const auto response =
        co_await with_deadline(deadline::after(5s), http3::async_get(this_context(), trust, url, {.proxy = &route}));
    test::require(response.status == 200 && response.body == "tunneled QUIC", "inner HTTP/3 response");
}
#endif

#ifdef PACE_HAS_HTTP1
TEST_CASE("HTTP/1.1 routes absolute targets by URI authority and path")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            http::router service, other, router;
            service.get("/health", [](http::request req) { return http::text(req.target); });
            other.get("/health", [] { return http::text("wrong host"); });
            router.host("proxy.example:443", std::move(service));
            router.host("other.example", std::move(other));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http::serve(listener, router); });
                    auto client = co_await tcp::connect(listener.local_endpoint());
                    co_await write(
                        client,
                        "GET https://proxy.example/health?check=1 HTTP/1.1\r\n"
                        "Host: other.example\r\nConnection: close\r\n\r\n"
                    );
                    std::string reply;
                    std::array<std::byte, 512> buffer{};
                    while (const auto size = co_await client.read_some(buffer))
                    {
                        reply.append(reinterpret_cast<const char*>(buffer.data()), size);
                    }
                    test::require(reply.starts_with("HTTP/1.1 200") && reply.ends_with("/health?check=1"), reply);
                    group.cancel();
                },
                {.deadline = deadline::after(3s)}
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP2
TEST_CASE("HTTP/2 idle CONNECT-UDP releases the only stream slot")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&] { return http2::serve(listener, expiring_tunnel(), {.max_concurrent_streams = 1}); }
                    );
                    auto transport = co_await tcp::connect(listener.local_endpoint());
                    http2::connection connection(std::move(transport), "localhost");
                    co_await check_idle_stream_slot(connection);
                    group.cancel();
                },
                {.deadline = deadline::after(3s)}
            );
        }
    );
}

TEST_CASE("HTTP/2 datagram receive reports truncated capsules")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]
                        { return http2::serve(listener, malformed_capsule_response(std::string_view("\0\x02x", 3))); }
                    );
                    auto transport = co_await tcp::connect(listener.local_endpoint());
                    http2::connection connection(std::move(transport), "localhost");
                    co_await check_malformed_capsule(connection, "truncated HTTP capsule");
                    group.cancel();
                },
                {.deadline = deadline::after(3s)}
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_TLS)
TEST_CASE("CONNECT-UDP over HTTP/1.1 relays UDP, DNS and QUIC with capsule framing")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto certs = test::certificates();
            tls::context security(tls::role::server), trust(tls::role::client, tls::trust_source::application);
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            security.set_alpn_protocols({"http/1.1"});
            trust.load_verify_file((certs / "ca.pem").string());
            proxy::chain route({"https://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.trust = &trust;
            http::router router;
            auto options = loopback_policy();
            options.uri = proxy::connect_udp_template{};
            router.mount("/.well-known/masque/udp", proxy::connect_udp(std::move(options)));
#ifdef PACE_HAS_HTTP3
            quic_configs config;
            quic::listener origin(io, {"127.0.0.1", 0}, config.server);
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http::serve(listener, security, router); });
                    co_await exercise_udp(route, false);
#ifdef PACE_HAS_HTTP3
                    co_await exercise_inner_quic(group, origin, config.client, route);
#endif
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
TEST_CASE("CONNECT-UDP over HTTP/2 relays UDP, DNS and QUIC with capsule framing")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto certs = test::certificates();
            tls::context security(tls::role::server), trust(tls::role::client, tls::trust_source::application);
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            security.set_alpn_protocols({"h2"});
            trust.load_verify_file((certs / "ca.pem").string());
            proxy::chain route({"https://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.connect_udp_path = "/udp/{target_port}/{target_host}/";
            route.trust = &trust;
            http::router router;
            router.mount("/udp", proxy::connect_udp(loopback_policy()));
#ifdef PACE_HAS_HTTP3
            quic_configs config;
            quic::listener origin(io, {"127.0.0.1", 0}, config.server);
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http2::serve(listener, security, router); });
                    co_await exercise_udp(route, false);
#ifdef PACE_HAS_HTTP3
                    co_await exercise_inner_quic(group, origin, config.client, route);
#endif
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("HTTP/3 idle CONNECT-UDP releases the only stream slot")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            auto listener = quic::listen(io, {"127.0.0.1", 0}, config.server);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&] { return http3::serve(listener, expiring_tunnel(), {.max_concurrent_streams = 1}); }
                    );
                    auto transport = co_await quic::connect(io, config.client, listener.local_endpoint(), "localhost");
                    http3::connection connection(std::move(transport), "localhost");
                    co_await check_idle_stream_slot(connection);
                    group.cancel();
                },
                {.deadline = deadline::after(3s)}
            );
        }
    );
}

TEST_CASE("HTTP/3 datagram receive reports malformed capsules")
{
    bool truncated = true;
    SUBCASE("truncated value at FIN")
    {
    }
    SUBCASE("oversized DATAGRAM capsule")
    {
        truncated = false;
    }
    pace::run(
        [truncated](io_context& io) -> task<void>
        {
            quic_configs config;
            auto listener = quic::listen(io, {"127.0.0.1", 0}, config.server);
            std::string capsule(1, '\0');
            http::append_varint(capsule, truncated ? 4 : http::capsule_payload_limit + 1);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, malformed_capsule_response(capsule)); });
                    auto transport = co_await quic::connect(io, config.client, listener.local_endpoint(), "localhost");
                    http3::connection connection(std::move(transport), "localhost");
                    co_await check_malformed_capsule(
                        connection,
                        truncated ? "truncated HTTP capsule" : "HTTP capsule exceeds the payload limit"
                    );
                    group.cancel();
                },
                {.deadline = deadline::after(3s)}
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("CONNECT-UDP over HTTP/3 relays UDP, DNS and QUIC")
{
    bool enabled = true;
    SUBCASE("DATAGRAM enabled")
    {
    }
    SUBCASE("HTTP/3 DATAGRAM disabled on the server")
    {
        enabled = false;
    }
    pace::run(
        [enabled](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            quic::listener origin(io, {"127.0.0.1", 0}, config.server);
            proxy::chain route({"masque://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.connect_udp_path = "/udp/{target_port}/{target_host}/";
            route.quic_trust = &config.client;
            auto options = loopback_policy();
            http::router router;
            router.mount("/udp", proxy::connect_udp(std::move(options)));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&, enabled]
                        {
                            http3::limits limits;
                            limits.enable_datagrams = enabled;
                            return http3::serve(listener, router, limits);
                        }
                    );
                    co_await exercise_udp(route, enabled);
                    co_await exercise_inner_quic(group, origin, config.client, route);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("HTTP/3 through CONNECT-UDP fails if DATAGRAM overhead leaves less than 1200 bytes for inner QUIC")
{
    bool reverse = false;
    SUBCASE("proxy receive ceiling")
    {
    }
    SUBCASE("client receive ceiling")
    {
        reverse = true;
    }
    pace::run(
        [reverse](pace::io_context& io) -> pace::task<void>
        {
            quic_configs config;
            quic::transport_options transport;
            transport.set_max_datagram_frame_size(1200);
            auto listener =
                quic::listen(io, {"127.0.0.1", 0}, config.server, reverse ? quic::transport_options{} : transport);
            proxy::chain route({"masque://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            if (reverse)
            {
                route.quic_transport = transport;
            }
            proxy::connect_udp_options options;
            options.authorize = [](const proxy::access_request& req)
            { return proxy::access_decision{.allow = req.target.host == "127.0.0.1"}; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, proxy::connect_udp(std::move(options))); });
                    try
                    {
                        (void)co_await with_deadline(
                            deadline::after(3s),
                            http3::async_get(io, config.client, "https://127.0.0.1:9/", {.proxy = &route})
                        );
                        throw test::failure("inner QUIC accepted an undersized tunnel");
                    }
                    catch (const std::system_error& error)
                    {
                        test::require(error.code() == std::errc::message_size, error.what());
                    }
                    group.cancel();
                }
            );
        }
    );
}
#endif
#ifdef PACE_HAS_HTTP3
task<void> limit_path(udp::socket& socket, const udp::endpoint& proxy, bool& dropped_probe, bool& dropped_oversize)
{
    std::optional<udp::endpoint> client;
    for (;;)
    {
        auto packet = co_await socket.receive();
        if (packet.data.size() > 1252)
        {
            dropped_oversize = true;
            continue;
        }
        if (packet.sender.port == proxy.port)
        {
            if (client)
            {
                co_await socket.send(std::move(packet.data), *client);
            }
        }
        else
        {
            client = packet.sender;
            if (!dropped_probe && packet.data.size() == 1252
                && (static_cast<unsigned char>(packet.data.front()) & 0x80) == 0)
            {
                dropped_probe = true;
                continue;
            }
            co_await socket.send(std::move(packet.data), proxy);
        }
    }
}

TEST_CASE("HTTP/3 through IPv4 and IPv6 MASQUE waits for a lost first MTU probe")
{
    bool ipv6 = false;
    SUBCASE("1280-byte IPv4 path")
    {
    }
    SUBCASE("1300-byte IPv6 path")
    {
        ipv6 = true;
    }
    pace::run(
        [ipv6](io_context& io) -> task<void>
        {
            quic_configs config;
            const auto* local = ipv6 ? "::1" : "127.0.0.1";
            const auto* authority = ipv6 ? "[::1]" : "127.0.0.1";
            auto proxy_security = config.server;
            auto proxy_trust = config.client;
            if (ipv6)
            {
                const auto certs = test::certificates();
                proxy_security.identity = crypto::credentials::from_pem_files(
                    (certs / "a.example.pem").string(),
                    (certs / "a.example-key.pem").string()
                );
                proxy_trust.trust = proxy_trust.trust->with_roots_from_pem_file((certs / "sni-ca.pem").string());
            }
            auto proxy_listener = quic::listen(io, {local, 0}, proxy_security);
            auto origin = quic::listen(io, {"127.0.0.1", 0}, config.server);
            auto link = udp::bind(io, {local, 0});
            const auto proxy_endpoint = proxy_listener.local_endpoint();
            proxy::chain route(
                {std::string("masque://") + authority + ":" + std::to_string(link.local_endpoint().port)}
            );
            route.quic_trust = &proxy_trust;
            route.quic_transport.set_versions({1});
            quic::transport_options origin_transport;
            constexpr std::uint32_t v2 = 0x6b3343cf;
            origin_transport.set_versions({v2});
            proxy::connect_udp_options options;
            options.authorize = [](const proxy::access_request& req)
            { return proxy::access_decision{.allow = req.target.host == "127.0.0.1"}; };
            bool dropped_probe = false, dropped_oversize = false;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&]
                                      { return http3::serve(proxy_listener, proxy::connect_udp(std::move(options))); });
                    (void)group.spawn([&]
                                      { return limit_path(link, proxy_endpoint, dropped_probe, dropped_oversize); });
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            for (;;)
                            {
                                auto peer = co_await origin.accept();
                                CHECK(peer.negotiated_version() == v2);
                                (void)group.spawn(
                                    http3::serve_connection(
                                        std::move(peer),
                                        http::make_handler([] { return http::text("tunneled QUIC"); })
                                    )
                                );
                            }
                        }
                    );
                    const auto url = "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port) + "/";
                    const auto response = co_await http3::async_get(
                        io,
                        config.client,
                        url,
                        {.proxy = &route, .quic_transport = &origin_transport}
                    );
                    CHECK(response.body == "tunneled QUIC");
                    CHECK(dropped_probe);
                    CHECK(dropped_oversize);
#ifdef PACE_HAS_HTTP_CLIENT
                    http::pool_options pool_settings;
                    pool_settings.version = http::protocol::http3;
                    pool_settings.http3_tls = config.client;
                    pool_settings.http3_transport = origin_transport;
                    pool_settings.proxy = route;
                    http::client pool(io, std::move(pool_settings));
                    const auto pooled = co_await pool.get(url);
                    CHECK(pooled.body == "tunneled QUIC");
#endif
                    group.cancel();
                },
                {.deadline = deadline::after(5s)}
            );
        }
    );
}
#endif
} // namespace
