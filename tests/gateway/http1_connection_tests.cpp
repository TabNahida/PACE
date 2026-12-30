#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using test::require;
namespace g = pace::gateway;
using policy = g::http1_connection_policy;

constexpr char ok[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok";
constexpr char upgrade[] = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: echo\r\n\r\nhi";
constexpr std::string_view offer = "Connection: x-SeCRet, Upgrade\r\nX-Secret: private\r\nUpgrade: echo\r\n\r\n";

http::request incoming()
{
    http::request req{.method = "GET", .target = "/", .version = "HTTP/1.1", .body = {}};
    req.headers.push_back({"Host", "site.test"});
    return req;
}

std::string url(const tcp::listener& origin, bool secure = false)
{
    return std::string(secure ? "https://" : "http://") + "127.0.0.1:" + std::to_string(origin.local_endpoint().port);
}

task<std::string> read_head(auto& peer)
{
    std::string head;
    while (!head.ends_with("\r\n\r\n"))
    {
        require(head.size() < 4096, "HTTP head limit");
        head += pace::as_string_view(co_await pace::read_exact(peer, 1));
    }
    co_return head;
}

void check_fields(std::string_view wire, std::string_view connection)
{
    constexpr std::string_view field = "\r\nConnection: ";
    const auto pos = wire.find(field);
    require(wire.find("private") == std::string_view::npos, "strip Connection-nominated fields");
    require(pos == wire.rfind(field), "at most one Connection");
    if (connection.empty())
    {
        require(pos == std::string_view::npos, "omit Connection");
    }
    else
    {
        require(
            pos != std::string_view::npos
                && wire.substr(pos + field.size()).starts_with(std::string(connection) + "\r\n"),
            "expected Connection"
        );
    }
    const bool switching = connection == "Upgrade";
    require((wire.find("\r\nUpgrade:") != std::string_view::npos) == switching, "upgrade only when permitted");
    if (switching)
    {
        require(wire.find("\r\nUpgrade: echo\r\n") != std::string_view::npos, "selected upgrade protocol");
    }
}

task<void> expect_eof(tcp::stream& peer)
{
    std::array<std::byte, 1> byte{};
    require(co_await peer.read_some(byte) == 0, "close even if origin offered reuse");
}

task<void> exercise_policy(io_context& io, policy mode, std::string_view ordinary, bool tunnel)
{
    tcp::listener edge(io, {"127.0.0.1", 0});
    tcp::listener origin(io, {"127.0.0.1", 0});
    g::reverse_proxy_options options;
    options.http1_connection = mode;
    options.relay_threshold = 1;
    options.max_tunnels = tunnel ? 1 : 0;
    options.request_headers = [](const http::request& req, http::header_map& fields)
    {
        require(
            !fields.contains("Upgrade") && !fields.contains("Connection") && !fields.contains("X-Secret"),
            "only end-to-end fields are editable"
        );
        if (req.target == "/echo")
        {
            require(req.header("Upgrade") == "echo", "hook sees the original offer");
        }
    };
    g::reverse_proxy proxy("/", {url(origin)}, std::move(options));
    co_await with_task_group(
        {.deadline = deadline::after(8s)},
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(http1::serve(edge, proxy.as_handler()));
            http1::connection client(co_await tcp::connect(edge.local_endpoint()));
            auto first = group.spawn(client.request(incoming()));
            auto peer = co_await origin.accept();
            check_fields(co_await read_head(peer), ordinary);
            co_await pace::write(peer, ok);
            require((co_await std::move(first)).body == "ok" && client.is_open(), "independent downstream relay");
            if (ordinary == "close")
            {
                co_await expect_eof(peer);
            }

            auto raw = co_await tcp::connect(edge.local_endpoint());
            co_await pace::write(raw, "GET /echo HTTP/1.1\r\nHost: site.test\r\n" + std::string(offer));
            if (tunnel || ordinary == "close")
            {
                peer = co_await origin.accept();
            }
            check_fields(co_await read_head(peer), tunnel ? "Upgrade" : ordinary);
            co_await pace::write(peer, tunnel ? upgrade : ok);
            const auto head = co_await read_head(raw);
            if (tunnel)
            {
                require(head.starts_with("HTTP/1.1 101 "), "confirmed tunnel");
                require(pace::as_string_view(co_await pace::read_exact(raw, 2)) == "hi", "origin tunnel bytes");
                co_await pace::write(raw, "yo");
                require(pace::as_string_view(co_await pace::read_exact(peer, 2)) == "yo", "client tunnel bytes");
            }
            else
            {
                require(head.starts_with("HTTP/1.1 200 "), "suppressed offer is an ordinary request");
                if (ordinary == "close")
                {
                    co_await expect_eof(peer);
                }
            }
            group.cancel();
        }
    );
}
} // namespace

TEST_CASE("HTTP/1 origin connection policy controls direct relays and tunnel selection")
{
    CHECK(g::reverse_proxy_options{}.http1_connection == policy::automatic);
    run(
        [](io_context& io) -> task<void>
        {
            co_await exercise_policy(io, policy::automatic, "keep-alive", true);
            co_await exercise_policy(io, policy::omit, "", false);
            co_await exercise_policy(io, policy::close, "close", false);
            co_await exercise_policy(io, policy::upgrade_or_close, "close", true);
        }
    );
}

TEST_CASE("HTTP/1 origin connection policy applies per route, including stale retries and unsolicited 101")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            auto mode = policy::automatic;
            int decisions = 0;
            int dials = 0;
            g::reverse_proxy_options options;
            options.http1_connection = policy::close;
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                ++decisions;
                g::upstream_route route;
                route.reuse_scope = "tenant";
                route.http1_connection = mode;
                route.connect = [&](const g::upstream_target&) -> task<any_stream>
                {
                    ++dials;
                    co_return any_stream(co_await tcp::connect(origin.local_endpoint()));
                };
                co_return route;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, std::move(options));
            co_await with_task_group(
                {.deadline = deadline::after(8s)},
                [&](task_group& group) -> task<void>
                {
                    auto first = group.spawn(proxy(incoming()));
                    auto reusable = co_await origin.accept();
                    check_fields(co_await read_head(reusable), "keep-alive");
                    co_await pace::write(reusable, ok);
                    require((co_await std::move(first)).body == "ok", "prime pool");

                    mode = policy::close;
                    auto second = group.spawn(proxy(incoming()));
                    auto separate = co_await origin.accept();
                    check_fields(co_await read_head(separate), "close");
                    co_await pace::write(separate, ok);
                    require((co_await std::move(second)).body == "ok", "exclude close from pool");
                    co_await expect_eof(separate);

                    mode = policy::omit;
                    auto third = group.spawn(proxy(incoming()));
                    check_fields(co_await read_head(reusable), "");
                    reusable.close();
                    auto fresh = co_await origin.accept();
                    check_fields(co_await read_head(fresh), "");
                    co_await pace::write(fresh, ok);
                    require(
                        (co_await std::move(third)).body == "ok" && decisions == 3 && dials == 3,
                        "one decision per exchange"
                    );

                    auto req = incoming();
                    req.headers.append("Connection", "Upgrade");
                    req.headers.append("Upgrade", "echo");
                    auto bad = group.spawn(proxy(std::move(req)));
                    check_fields(co_await read_head(fresh), "");
                    co_await pace::write(fresh, upgrade);
                    require((co_await std::move(bad)).status == 502, "reject unsolicited upgrade");
                    mode = policy::automatic;
                    auto last = group.spawn(proxy(incoming()));
                    auto clean = co_await origin.accept();
                    check_fields(co_await read_head(clean), "keep-alive");
                    co_await pace::write(clean, ok);
                    require(
                        (co_await std::move(last)).body == "ok" && dials == 4,
                        "no tunnel bytes reach another exchange"
                    );

                    mode = static_cast<policy>(99);
                    require(
                        (co_await proxy(incoming())).status == 502 && dials == 4,
                        "reject invalid override before reuse"
                    );
                }
            );
        }
    );
}

namespace
{
task<void> complete_upload(auto& peer, tcp::stream& downstream)
{
    const auto wire = co_await read_head(peer);
    check_fields(wire, "");
    require(wire.find("\r\nContent-Length: 4\r\n") != std::string_view::npos, "preserve upload length");
    // A suppressed offer must not force an otherwise streamed upload to buffer at the gateway.
    co_await pace::write(downstream, "data");
    require(pace::as_string_view(co_await pace::read_exact(peer, 4)) == "data", "streamed origin body");
    co_await pace::write(peer, ok);
    const auto response = co_await read_head(downstream);
    require(response.starts_with("HTTP/1.1 200 "), "forwarded upload");
}

task<void> exercise_upload(io_context& io, bool secure, bool routed)
{
    tcp::listener edge(io, {"127.0.0.1", 0});
    tcp::listener origin(io, {"127.0.0.1", 0});
    g::reverse_proxy_options options;
    int decisions = 0;
    int dials = 0;
    if (routed)
    {
        options.route = [&](const http::request& req) -> task<g::upstream_route>
        {
            ++decisions;
            require(req.body.empty() && req.header("Upgrade") == "echo", "authorize offer from original head");
            g::upstream_route route;
            route.http1_connection = req.target == "/" ? policy::omit : policy::automatic;
            route.max_request_bytes = 4;
            route.connect = [&](const g::upstream_target&) -> task<any_stream>
            {
                ++dials;
                co_return any_stream(co_await tcp::connect(origin.local_endpoint()));
            };
            co_return route;
        };
    }
    else
    {
        options.http1_connection = policy::omit;
    }
#ifdef PACE_HAS_TLS
    tls::config server;
    if (secure)
    {
        const auto certs = test::certificates();
        tls::use_certificate_chain(server, (certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
        tls::load_verify_file(options.upstream_tls.emplace(), (certs / "ca.pem").string());
    }
#endif
    g::reverse_proxy proxy("/", {url(origin, secure)}, std::move(options));
    co_await with_task_group(
        {.deadline = deadline::after(8s)},
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(http1::serve(edge, proxy.as_handler()));
            auto client = co_await tcp::connect(edge.local_endpoint());
            co_await pace::write(
                client,
                "POST / HTTP/1.1\r\nHost: site.test\r\nContent-Length: 4\r\n" + std::string(offer)
            );
            auto peer = co_await origin.accept();
#ifdef PACE_HAS_TLS
            if (secure)
            {
                tls::stream tls_peer(std::move(peer), server);
                co_await tls_peer.handshake();
                co_await complete_upload(tls_peer, client);
            }
            else
#endif
            {
                co_await complete_upload(peer, client);
            }
            if (routed)
            {
                auto over = co_await tcp::connect(edge.local_endpoint());
                co_await pace::write(
                    over,
                    "POST /tunnel HTTP/1.1\r\nHost: site.test\r\nTransfer-Encoding: chunked\r\n" + std::string(offer)
                        + "5\r\nextra\r\n0\r\n\r\n"
                );
                const auto rejected_head = co_await read_head(over);
                require(rejected_head.starts_with("HTTP/1.1 413 "), "route bounds upgrade buffering");
                require(decisions == 2 && dials == 1, "one decision per head, no oversize dial");

                auto allowed = co_await tcp::connect(edge.local_endpoint());
                co_await pace::write(allowed, "GET /tunnel HTTP/1.1\r\nHost: site.test\r\n" + std::string(offer));
                auto candidate = co_await origin.accept();
                check_fields(co_await read_head(candidate), "Upgrade");
                co_await pace::write(candidate, upgrade);
                const auto accepted_head = co_await read_head(allowed);
                require(accepted_head.starts_with("HTTP/1.1 101 "), "route permits tunnel");
                require(decisions == 3 && dials == 2, "one decision for accepted upgrade");
            }
            group.cancel();
        }
    );
}
} // namespace

TEST_CASE("HTTP/1 origin connection policy suppresses Upgrade during streamed uploads")
{
    run(
        [](io_context& io) -> task<void>
        {
            co_await exercise_upload(io, false, false);
            co_await exercise_upload(io, false, true);
#ifdef PACE_HAS_TLS
            co_await exercise_upload(io, true, false);
#endif
        }
    );
}

TEST_CASE("HTTP/1 origin connection policy keeps header callbacks out of framing")
{
    g::reverse_proxy_options invalid;
    invalid.http1_connection = static_cast<policy>(99);
    bool rejected = false;
    try
    {
        (void)g::reverse_proxy("/", {"http://origin.invalid"}, invalid);
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    CHECK(rejected);
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            for (const std::string field : {"cOnNeCtiOn", "UpGrade", "x-sEcRet"})
            {
                g::reverse_proxy_options options;
                options.http1_connection = policy::omit;
                options.request_headers = [&](const http::request&, http::header_map& fields)
                { fields.append(field, "echo"); };
                auto req = incoming();
                req.headers.append("Connection", "X-Secret");
                g::reverse_proxy proxy("/", {url(origin)}, std::move(options));
                require((co_await proxy(std::move(req))).status == 500, "forbidden callback field");
                auto peer = co_await origin.accept();
                co_await expect_eof(peer);
            }
        }
    );
}
