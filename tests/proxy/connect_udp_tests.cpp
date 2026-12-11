#include <pace/pace.hpp>
#include "http/datagram.hpp"
#include "http3/datagram.hpp"
#include "proxy/connect_udp.hpp"
#include "support/connect_udp.hpp"
#include "support/pace_test.hpp"

#include <limits>
#include <thread>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using namespace pace::test::connect_udp;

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

TEST_CASE("HTTP variable-length integers hold up to 2^62 - 1 and refuse larger values")
{
    for (const std::uint64_t value :
         {std::uint64_t{0},
          std::uint64_t{63},
          std::uint64_t{64},
          std::uint64_t{16383},
          std::uint64_t{16384},
          (std::uint64_t{1} << 30) - 1,
          std::uint64_t{1} << 30,
          http::max_varint})
    {
        std::string bytes;
        http::append_varint(bytes, value);
        CHECK(bytes.size() == http::varint_size(value));
        std::string_view rest = bytes;
        CHECK(http::take_varint(rest) == value);
        CHECK(rest.empty());
    }
    // The length marker would overwrite the top two bits: 2^62 would read back as 0, 2^62 + 1 as 1.
    for (const std::uint64_t value :
         {http::max_varint + 1, http::max_varint + 2, std::numeric_limits<std::uint64_t>::max()})
    {
        std::string bytes = "x";
        CHECK_THROWS_AS(http::append_varint(bytes, value), std::invalid_argument);
        CHECK(bytes == "x");
    }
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
    CHECK_THROWS_AS(proxy::connect_udp_template("/relay?h={target_host}{target_port}"), std::invalid_argument);
    CHECK_THROWS_AS(proxy::connect_udp_template("/relay/{target_host}-{target_port}/"), std::invalid_argument);
    CHECK_THROWS_AS(proxy::connect_udp_template("/relay/{target_host}%2F{target_port}/"), std::invalid_argument);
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
        test::require(std::string_view(error.what()).starts_with(expected), error.what());
    }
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
                {.deadline = deadline::after(3s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http1::serve(listener, router); });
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
                }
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
                {.deadline = deadline::after(3s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]
                        { return http2::serve(listener, expiring_tunnel(), {.bounds = {.max_concurrent_streams = 1}}); }
                    );
                    auto transport = co_await tcp::connect(listener.local_endpoint());
                    http2::connection connection(std::move(transport), "localhost");
                    co_await check_idle_stream_slot(connection);
                    group.cancel();
                }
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
                {.deadline = deadline::after(3s)},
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
                }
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
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"http/1.1"};
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            proxy::chain route({"https://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.trust = &trust;
            auto options = loopback_policy();
            options.uri = proxy::connect_udp_template{};
            auto router = loopback_routes("/.well-known/masque/udp", std::move(options));
#ifdef PACE_HAS_HTTP3
            quic_configs config;
            quic::listener origin(io, {"127.0.0.1", 0}, config.server);
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http1::serve(listener, security, router); });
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
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h2"};
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            proxy::chain route({"https://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.connect_udp_path = "/udp/{target_port}/{target_host}/";
            route.trust = &trust;
            auto router = loopback_routes();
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
                {.deadline = deadline::after(3s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]
                        { return http3::serve(listener, expiring_tunnel(), {.bounds = {.max_concurrent_streams = 1}}); }
                    );
                    auto transport = co_await quic::connect(io, config.client, listener.local_endpoint(), "localhost");
                    http3::connection connection(std::move(transport), "localhost");
                    co_await check_idle_stream_slot(connection);
                    group.cancel();
                }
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
                {.deadline = deadline::after(3s)},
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
            // HTTP/3 offers HTTP Datagrams exactly when QUIC negotiates DATAGRAM frames.
            quic::listener listener(
                io,
                {"127.0.0.1", 0},
                config.server,
                {.max_datagram_frame_size = enabled ? quic::transport_options{}.max_datagram_frame_size : 0}
            );
            quic::listener origin(io, {"127.0.0.1", 0}, config.server);
            proxy::chain route({"masque://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.connect_udp_path = "/udp/{target_port}/{target_host}/";
            route.quic_trust = &config.client;
            auto router = loopback_routes();
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, router); });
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
            transport.max_datagram_frame_size = 1200;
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
                            http3::async_get(io, config.client, "https://127.0.0.1:9/", {}, {.proxy = &route})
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
// Holds the client's packets and passes them to the proxy together once the client has paused for `pause`, so that
// the proxy reads each burst in one go. Replies pass at once and do not delay the burst.
task<void> forward_bursts(udp::socket& socket, udp::endpoint proxy, std::chrono::milliseconds pause)
{
    std::optional<udp::endpoint> client;
    std::vector<std::vector<std::byte>> held;
    auto flush_at = std::chrono::steady_clock::time_point::max();
    for (;;)
    {
        std::optional<udp::packet> packet;
        // Not a conditional expression with co_await in both branches: GCC and Clang on Linux then leave the
        // deadline's receive pending past its expiry.
        if (held.empty())
        {
            packet = co_await socket.receive();
        }
        else
        {
            try
            {
                packet = co_await with_deadline(deadline(flush_at), socket.receive());
            }
            catch (const std::system_error& error)
            {
                if (error.code() != std::errc::timed_out)
                {
                    throw;
                }
            }
        }
        if (!packet)
        {
            for (auto& bytes : held)
            {
                co_await socket.send(std::move(bytes), proxy);
            }
            held.clear();
        }
        else if (packet->sender.port == proxy.port)
        {
            if (client)
            {
                co_await socket.send(std::move(packet->data), *client);
            }
        }
        else
        {
            client = packet->sender;
            held.push_back(std::move(packet->data));
            flush_at = std::chrono::steady_clock::now() + pause;
        }
    }
}

TEST_CASE("a one-shot HTTP/3 GET through MASQUE closes both connections before its pace::run entry returns")
{
    // The client's context stops as soon as its entry returns. Its CONNECTION_CLOSEs, to the origin through the
    // tunnel and to the proxy, must have left by then, or each server waits for its QUIC idle timeout.
    std::optional<std::chrono::milliseconds> bursts;
    SUBCASE("direct path")
    {
    }
    SUBCASE("client packets in bursts")
    {
        // The datagram that carries the inner CONNECTION_CLOSE then reaches the proxy in the same read as the reset
        // of its CONNECT-UDP stream, which cancels the relay: the proxy must still forward it to the origin.
        bursts = 20ms;
    }
    SUBCASE("a proxy round trip longer than the close linger")
    {
        // The proxy connection cannot drain within the client's 100 ms linger: the client closes it at once instead,
        // and that CONNECTION_CLOSE must still leave before the call completes.
        bursts = 250ms;
    }
    quic_configs config;
    io_context io;
    quic::listener proxy_listener(io, {"127.0.0.1", 0}, config.server);
    quic::listener origin(io, {"127.0.0.1", 0}, config.server);
    udp::socket link(io, {"127.0.0.1", 0});
    const auto proxy_port = bursts ? link.local_endpoint().port : proxy_listener.local_endpoint().port;
    proxy::chain route({"masque://127.0.0.1:" + std::to_string(proxy_port)});
    route.quic_trust = &config.client;
    const auto url = "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port) + "/";
    proxy::connect_udp_options options;
    options.authorize = [](const proxy::access_request& req)
    { return proxy::access_decision{.allow = req.target.host == "127.0.0.1"}; };
    const auto unset = std::chrono::steady_clock::time_point::max();
    auto origin_done = unset;
    auto proxy_done = unset;
    auto serve_one =
        [](quic::listener& listener, http::handler handle, std::chrono::steady_clock::time_point& done) -> task<void>
    {
        try
        {
            co_await with_deadline(
                deadline::after(5s),
                http3::serve_connection(co_await listener.accept(), std::move(handle))
            );
            done = std::chrono::steady_clock::now();
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): `done` stays unset and the check fails
        {
        }
    };
    auto servers = [&]() -> task<void>
    {
        co_await with_task_group(
            [&](task_group& path) -> task<void>
            {
                if (bursts)
                {
                    (void)path.spawn(forward_bursts(link, proxy_listener.local_endpoint(), *bursts));
                }
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        (void)group.spawn(
                            serve_one(proxy_listener, proxy::connect_udp(std::move(options)), proxy_done)
                        );
                        (void)group.spawn(serve_one(
                            origin,
                            http::make_handler([] { return http::text("tunneled QUIC"); }),
                            origin_done
                        ));
                        co_return;
                    }
                );
                path.cancel();
            }
        );
        io.stop();
    };
    io.spawn(servers());
    std::thread server([&] { io.run(); });
    std::string body;
    try
    {
        body = pace::run(
                   [&]() -> task<http::response>
                   { co_return co_await http3::async_get(this_context(), config.client, url, {}, {.proxy = &route}); }
        ).body;
    }
    catch (...)
    {
        io.stop();
        server.join();
        throw;
    }
    const auto returned = std::chrono::steady_clock::now();
    server.join();
    CHECK(body == "tunneled QUIC");
    CHECK(origin_done != unset);
    CHECK(proxy_done != unset);
    CHECK(origin_done - returned < 1s);
    CHECK(proxy_done - returned < 1s);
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
            const bool long_header =
                !packet.data.empty() && (static_cast<unsigned char>(packet.data.front()) & 0x80) != 0;
            // Replies go to the client that last started a connection. The CONNECTION_CLOSE of the
            // previous connection can arrive after the Initial of the next one and must not take
            // the return path back.
            if (long_header || !client)
            {
                client = packet.sender;
            }
            if (!dropped_probe && packet.data.size() == 1252 && !long_header)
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
            route.quic_transport.versions = {pace::quic::version::v1};
            quic::transport_options origin_transport;
            constexpr auto v2 = pace::quic::version::v2;
            origin_transport.versions = {v2};
            proxy::connect_udp_options options;
            options.authorize = [](const proxy::access_request& req)
            { return proxy::access_decision{.allow = req.target.host == "127.0.0.1"}; };
            bool dropped_probe = false, dropped_oversize = false;
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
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
                        {},
                        {.transport = &origin_transport, .proxy = &route}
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
                }
            );
        }
    );
}
#endif
} // namespace
