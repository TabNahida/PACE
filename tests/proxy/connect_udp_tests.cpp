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
    http::append_varint(wire, 4);
    wire += "skip";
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
}

TEST_CASE("Capsule Protocol recognizes a Boolean item and ignores unknown parameters")
{
    http::response response{};
    response.headers.push_back({"Capsule-Protocol", "?1;new=\"one,two\""});
    CHECK_NOTHROW(http::datagram_access::validate(response, true));
    response.headers.push_back({"capsule-protocol", "?1"});
    CHECK_THROWS_AS(http::datagram_access::validate(response, true), http::protocol_error);
    response.headers.clear();
    response.headers.push_back({"Capsule-Protocol", "?0"});
    CHECK_THROWS_AS(http::datagram_access::validate(response, true), http::protocol_error);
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
    CHECK_FALSE(proxy::udp_payload(std::string_view("\x40", 1)));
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
        const bool allowed_target = req.target.host == "127.0.0.1" || req.target.host == "test.onion";
        const bool allowed_source =
            req.source.address == "127.0.0.1" || (missing_source_allowed && req.source.address.empty());
        return proxy::access_decision{.allow = req.user == "alice" && allowed_target && allowed_source};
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
    route.connect_udp_path = "/udp/{target_port}/{target_host}/";
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(udp_echo(echo));
            (void)group.spawn(answer_dns(dns));
            const proxy::address denied{"192.0.2.2", 9};
            const proxy::address unresolvable{"test.onion", 9};
            co_await expect_rejection(route, denied, "403");
            co_await expect_rejection(route, unresolvable, "502");

            {
                auto session = co_await route.associate(target);
                test::require(session.uses_quic_datagrams() == native, "incorrect HTTP datagram transport");
                std::string data("echo\0", 5);
                test::require(co_await session.send_to(as_bytes(data), target) == data.size(), "send echo");
                const auto reply = co_await session.receive_from();
                test::require(reply.target == target && reply.data == data, "receive echo");
                try
                {
                    std::string oversized(session.max_payload_size() + 1, 'x');
                    (void)co_await session.send_to(as_bytes(oversized), target);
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

#ifdef PACE_HAS_HTTP3
struct quic_configs
{
    quic::context server{quic::role::server}, client;

    quic_configs()
    {
        const auto certs = test::certificates();
        server.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
        server.set_alpn_protocols({"h3"});
        client.load_verify_file((certs / "ca.pem").string());
        client.set_alpn_protocols({"h3"});
    }
};

task<void> exercise_inner_quic(
    task_group& group,
    quic::listener& origin,
    const quic::context& trust,
    proxy::chain& route
)
{
    (void)group.spawn(http3::serve(origin, http::make_handler([] { return http::text("tunneled QUIC"); })));
    const auto url = "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port) + "/";
    const auto response =
        co_await with_deadline(deadline::after(5s), http3::async_get(this_context(), trust, url, {.proxy = &route}));
    test::require(response.status == 200 && response.body == "tunneled QUIC", "inner HTTP/3 response");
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
            router.mount("/udp", proxy::connect_udp(loopback_policy()));
#ifdef PACE_HAS_HTTP3
            quic_configs config;
            quic::listener origin(io, {"127.0.0.1", 0}, config.server);
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http::serve(listener, security, router));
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
                    (void)group.spawn(http2::serve(listener, security, router));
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
            route.quic_trust = &config.client;
#if defined(PACE_QUIC_NATIVE) || defined(PACE_QUIC_NGTCP2)
            auto options = loopback_policy();
#else
            // OpenSSL 3.5 does not expose the peer address.
            auto options = loopback_policy(true);
#endif
            http::router router;
            router.mount("/udp", proxy::connect_udp(std::move(options)));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    http3::limits limits;
                    limits.enable_datagrams = enabled;
                    (void)group.spawn(http3::serve(listener, router, limits));
#if defined(PACE_QUIC_NATIVE) || defined(PACE_QUIC_NGTCP2)
                    co_await exercise_udp(route, enabled);
#else
                    co_await exercise_udp(route, false);
#endif
                    co_await exercise_inner_quic(group, origin, config.client, route);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP3) && (defined(PACE_QUIC_NATIVE) || defined(PACE_QUIC_NGTCP2))
TEST_CASE("HTTP/3 through CONNECT-UDP fails if DATAGRAM overhead leaves less than 1200 bytes for inner QUIC")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            quic_configs config;
            config.server.set_max_datagram_frame_size(1200);
            auto listener = quic::listen(io, {"127.0.0.1", 0}, config.server);
            proxy::chain route({"masque://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            proxy::connect_udp_options options;
            options.authorize = [](const proxy::access_request& req)
            { return proxy::access_decision{.allow = req.target.host == "127.0.0.1"}; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http3::serve(listener, proxy::connect_udp(std::move(options))));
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
} // namespace
