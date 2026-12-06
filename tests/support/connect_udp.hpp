#pragma once

#include <pace/pace.hpp>
#include "support/pace_test.hpp"

namespace pace::test::connect_udp
{
using namespace std::chrono_literals;

inline std::string dns_reply(std::string query)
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

inline task<void> udp_echo(udp::socket& socket)
{
    for (;;)
    {
        auto packet = co_await socket.receive();
        co_await socket.send(packet.data, packet.sender);
    }
}

inline task<void> answer_dns(udp::socket& socket)
{
    for (;;)
    {
        auto packet = co_await socket.receive();
        co_await socket.send(as_bytes(dns_reply(std::string(as_string_view(packet.data)))), packet.sender);
    }
}

inline proxy::connect_udp_options loopback_policy(bool missing_source_allowed = false)
{
    proxy::connect_udp_options options;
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

inline constexpr std::string_view idle_path = "/idle/{target_port}/{target_host}/";

inline http::router loopback_routes(std::string prefix = "/udp", proxy::connect_udp_options options = loopback_policy())
{
    http::router routes;
    routes.mount(std::move(prefix), proxy::connect_udp(std::move(options)));
    // Keep the short idle deadline local to the expiry check. In particular, the
    // outer QUIC path can spend a PTO discovering an MTU large enough for the first inner packet.
    auto idle = loopback_policy();
    idle.uri = proxy::connect_udp_template(idle_path);
    idle.idle_timeout = 200ms;
    routes.mount("/idle", proxy::connect_udp(std::move(idle)));
    return routes;
}

inline task<void> expect_rejection(proxy::chain& route, const proxy::address& target, std::string_view status)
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

inline task<void> exercise_udp(proxy::chain& route, bool native)
{
    auto& io = this_context();
    auto echo = udp::bind(io, {"127.0.0.1", 0});
    auto dns = udp::bind(io, {"127.0.0.1", 0});
    const proxy::address target{"127.0.0.1", echo.local_endpoint().port};
    co_await with_task_group(
        {.deadline = deadline::after(5s)},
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
                test::require(reply.target == mapped && as_string_view(reply.data) == data, "receive echo");
                try
                {
                    std::string oversized(session.max_payload_size() + 1, 'x');
                    (void)co_await session.send_to(as_bytes(oversized), mapped);
                    throw test::failure("oversized datagram was accepted");
                }
                catch (const std::system_error& error)
                {
                    test::require(error.code() == std::errc::message_size, "oversized datagram failed");
                }
                co_await expect_rejection(route, target, "503");
            }

            auto limited = route;
            limited.connect_udp_path = idle_path;
            {
                auto session = co_await limited.associate(target);
                const auto start = std::chrono::steady_clock::now();
                co_await session.send_to(as_bytes("active"), target);
                const auto reply = co_await session.receive_from();
                test::require(as_string_view(reply.data) == "active", "idle test echo failed");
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
                // Keep the expired association alive while claiming its slot again.
                (void)co_await limited.associate(target);
            }

            dns::resolver_options settings;
            settings.servers = {"127.0.0.1:" + std::to_string(dns.local_endpoint().port)};
            settings.upstream = proxy::udp_dns_transport(route);
            settings.randomize_case = true;
            const auto answer = co_await dns::async_resolve("masque.test.", dns::family::ipv4, std::move(settings));
            test::require(answer.addresses.size() == 1 && answer.addresses.front().text == "192.0.2.21", "proxied DNS");
            group.cancel();
        }
    );
}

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

inline task<void> exercise_inner_quic(
    task_group& group,
    quic::listener& origin,
    const tls::config& trust,
    proxy::chain& route,
    std::chrono::milliseconds response_delay = 0ms
)
{
    auto handler = http::make_handler(
        [response_delay]() -> task<http::response>
        {
            if (response_delay > 0ms)
            {
                co_await this_context().sleep_for(response_delay);
            }
            co_return http::text("tunneled QUIC");
        }
    );
    (void)group.spawn([&origin, handler = std::move(handler)] { return http3::serve(origin, handler); });
    const auto url = "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port) + "/";
    const auto response = co_await with_deadline(
        deadline::after(5s),
        http3::async_get(this_context(), trust, url, {}, {.proxy = &route})
    );
    test::require(response.status == 200 && response.body == "tunneled QUIC", "inner HTTP/3 response");
}
#endif
} // namespace pace::test::connect_udp
