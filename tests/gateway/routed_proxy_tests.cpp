#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <utility>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using test::require;
namespace g = pace::gateway;

struct counters
{
    std::size_t in = 0, out = 0, dials = 0, decisions = 0;
};

struct counted_stream
{
    tcp::stream stream;
    std::shared_ptr<counters> traffic;

    io_context& context() const noexcept
    {
        return stream.context();
    }

    void close() noexcept
    {
        stream.close();
    }

    task<void> shutdown_write()
    {
        return stream.shutdown_write();
    }

    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        const auto size = co_await stream.read_some(bytes);
        traffic->in += size;
        co_return size;
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        co_await stream.write_all(bytes);
        traffic->out += bytes.size();
    }
};

http::request incoming(std::string name = "one.test", std::string path = "/")
{
    http::request req{.method = "GET", .target = std::move(path), .version = {}, .body = {}};
    req.headers.push_back({"Host", std::move(name)});
    return req;
}

task<any_stream> dial(tcp::endpoint peer, std::shared_ptr<counters> traffic)
{
    ++traffic->dials;
    auto stream = co_await tcp::connect(peer);
    co_return any_stream(counted_stream{std::move(stream), std::move(traffic)});
}

task<void> exercise_scopes(io_context& io, g::upstream_protocol protocol)
{
    tcp::listener edge(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
    const auto traffic = std::make_shared<counters>();
    bool deny = false, reuse = true;
    std::string generation = "1";
    g::reverse_proxy_options options;
    options.route = [&](const http::request& req) -> task<g::upstream_route>
    {
        ++traffic->decisions;
        co_await io.yield();
        g::upstream_route policy;
        if (deny)
        {
            policy.rejection = http::text("not allowed", 403);
            co_return policy;
        }
        if (reuse)
        {
            policy.reuse_scope = std::string(req.header("Host")) + '\0' + generation;
        }
        policy.connect = [&](const g::upstream_target& target) -> task<any_stream>
        {
            require(
                target.protocol == protocol && target.host == "routed.invalid" && target.port == 8080 && !target.secure
                    && target.authority == "routed.invalid:8080",
                "selected upstream metadata"
            );
            co_return co_await dial(origin.local_endpoint(), traffic);
        };
        policy.response_headers = [](unsigned status, http::header_map& fields)
        {
            if (status == 200)
            {
                fields.erase_if([](const auto& f) { return f.name == "alt-svc"; });
                fields.push_back({"Alt-Svc", "clear"});
            }
        };
        policy.max_request_bytes = 4;
        policy.max_response_bytes = req.target == "/large" ? 2 : 10;
        co_return policy;
    };
    const bool h2 = protocol == g::upstream_protocol::http2;
    const auto url = std::string(h2 ? "h2c" : "http") + "://routed.invalid:8080";
    g::reverse_proxy proxy("/", {url}, std::move(options));
    http::handler backend = [](http::request req) -> task<http::response>
    {
        auto result = http::text(req.body.empty() ? "served" : req.body);
        result.headers.push_back({"alt-svc", "untrusted"});
        co_return result;
    };
    co_await with_task_group(
        {.deadline = deadline::after(10s)},
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(
                [&]()
                {
#ifdef PACE_HAS_HTTP2
                    if (h2)
                    {
                        return http2::serve(origin, backend);
                    }
#endif
                    return http1::serve(origin, backend);
                }
            );
            (void)group.spawn([&] { return http1::serve(edge, proxy.as_handler()); });
            http1::connection client(co_await tcp::connect(edge.local_endpoint()));
            const auto first = co_await client.request(incoming());
            require(first.body == "served" && first.header("Alt-Svc") == "clear", "response policy");
            (void)co_await client.request(incoming("two.test"));
            (void)co_await client.request(incoming());
            require(traffic->dials == 2 && traffic->decisions == 3, "cross-scope reuse or missed reuse");
            deny = true;
            const auto denied = co_await client.request(incoming());
            require(
                denied.status == 403 && denied.body == "not allowed" && traffic->dials == 2,
                "recheck before reuse"
            );
            deny = false;
            generation = "2";
            (void)co_await client.request(incoming());
            require(traffic->dials == 3, "route generation isolates binary scopes");
            reuse = false;
            (void)co_await client.request(incoming());
            (void)co_await client.request(incoming());
            require(traffic->dials == 5 && traffic->decisions == 7, "unscoped dial must be fresh");
            require(traffic->in && traffic->out, "traffic not metered");
            auto upload = incoming();
            upload.method = "POST";
            upload.body = "body";
            const auto posted = co_await client.request(std::move(upload));
            require(posted.body == "body" && posted.header("Alt-Svc") == "clear", "stream upload and response policy");
            const auto over_response = co_await client.request(incoming("one.test", "/large"));
            require(over_response.status == 502, "declared response limit before committing headers");
            auto oversized = incoming();
            oversized.method = "POST";
            oversized.body = "extra";
            const auto too_large = co_await client.request(std::move(oversized));
            require(too_large.status == 413 && traffic->dials == 7, "known oversize must not contact the origin");
            const auto limited = co_await proxy(incoming("one.test", "/large"));
            require(limited.status == 502, "buffered response limit");
            auto chunked = incoming();
            chunked.method = "POST";
            chunked.chunked = true;
            chunked.body = "extra";
            http1::connection fresh(co_await tcp::connect(edge.local_endpoint()));
            const auto streamed = co_await fresh.request(std::move(chunked));
            require(streamed.status == 413, "chunked request exceeded the per-request limit");
            group.cancel();
        }
    );
}

TEST_CASE("Routed reverse proxy checks policy on every HTTP/1 head and partitions idle connections")
{
    run([](io_context& io) { return exercise_scopes(io, g::upstream_protocol::http1); });
}

#ifdef PACE_HAS_HTTP2
TEST_CASE("Routed reverse proxy isolates HTTP/2 sessions and reuses equal scopes")
{
    run([](io_context& io) { return exercise_scopes(io, g::upstream_protocol::http2); });
}
#endif

TEST_CASE("Routed reverse proxy never dials a reachable origin after factory failure")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            const auto url = "http://127.0.0.1:" + std::to_string(origin.local_endpoint().port);
            int calls = 0;
            http::handler backend = [&](http::request) -> task<http::response>
            {
                ++calls;
                co_return http::text("direct");
            };
            g::reverse_proxy_options options;
            options.timeout = 100ms;
            options.route = [&](const http::request& req) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                if (req.target == "/timeout")
                {
                    policy.connect = [&](const g::upstream_target&) -> task<any_stream>
                    {
                        co_await io.sleep_for(5s);
                        throw std::runtime_error("unreachable");
                    };
                }
                else if (req.target == "/failure")
                {
                    policy.connect = [](const g::upstream_target&) -> task<any_stream>
                    {
                        co_await this_context().yield();
                        throw std::runtime_error("routed dial failed");
                    };
                }
                co_return policy;
            };
            g::reverse_proxy proxy("/", {url}, options);
            co_await with_task_group(
                {.deadline = deadline::after(3s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http1::serve(origin, backend); });
                    const auto missing = co_await proxy(incoming());
                    const auto failed = co_await proxy(incoming("one.test", "/failure"));
                    bool cancelled = false;
                    try
                    {
                        (void)co_await with_deadline(deadline::after(20ms), proxy(incoming("one.test", "/timeout")));
                    }
                    catch (const std::system_error& error)
                    {
                        cancelled = error.code() == std::errc::timed_out;
                    }
                    require(cancelled, "outer deadline must propagate");
                    const auto timeout = co_await proxy(incoming("one.test", "/timeout"));
                    require(
                        missing.status == 502 && failed.status == 502 && timeout.status == 504 && !calls,
                        "no direct fallback"
                    );
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("Routed WebSocket Upgrade keeps metering the tunnel")
{
    run(
        [](io_context& io) -> task<void>
        {
            namespace ws = pace::websocket;
            tcp::listener edge(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            auto traffic = std::make_shared<counters>();
            g::reverse_proxy_options options;
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.connect = [&](const g::upstream_target& target) -> task<any_stream>
                {
                    require(target.protocol == g::upstream_protocol::http1, "expected Upgrade over HTTP/1");
                    co_return co_await dial(origin.local_endpoint(), traffic);
                };
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, std::move(options));
            http::router backend;
            auto echo = [](auto& socket) -> task<void>
            {
                auto message = co_await socket.receive();
                require(message.has_value(), "missing WebSocket message");
                co_await socket.send_text(std::get<std::string>(message->payload));
                (void)co_await socket.receive();
            };
            backend.get("/", ws::accept_handler(echo, {"chat"}));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http1::serve(origin, backend); });
                    (void)group.spawn([&] { return http1::serve(edge, proxy.as_handler()); });
                    const std::vector<std::string> protocols{"chat"};
                    auto peer = co_await tcp::connect(edge.local_endpoint());
                    auto socket = co_await ws::upgrade(std::move(peer), "localhost", "/", protocols);
                    const auto before = *traffic;
                    co_await socket.send_text("meter");
                    auto result = co_await socket.receive();
                    require(
                        result && std::get<std::string>(result->payload) == "meter"
                            && socket.selected_protocol() == "chat",
                        "WebSocket echo"
                    );
                    require(
                        traffic->dials == 1 && traffic->in > before.in && traffic->out > before.out,
                        "unmetered Upgrade"
                    );
                    (void)co_await socket.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("Routed HTTP/3 pools application QUIC connections by scope")
{
    run(
        [](io_context& io) -> task<void>
        {
            tls::config server, client;
            const auto certs = test::certificates();
            server.identity = crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            server.alpn = {"h3"};
            client.trust = crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            client.alpn = {"h3"};
            quic::listener origin(io, {"127.0.0.1", 0}, server);
            int dials = 0;
            g::reverse_proxy_options options;
            options.route = [&](const http::request& req) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.reuse_scope = std::string(req.header("Host"));
                policy.connect_quic = [&](const g::upstream_target& target) -> task<quic::connection_base>
                {
                    require(target.protocol == g::upstream_protocol::http3 && target.secure, "expected HTTP/3");
                    ++dials;
                    auto transport = co_await quic::connect(io, client, origin.local_endpoint(), "localhost");
                    co_return std::move(transport);
                };
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"h3://routed.invalid"}, std::move(options));
            http::handler backend = [](http::request) -> task<http::response> { co_return http::text("h3"); };
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(origin, backend); });
                    for (const char* host : {"a.test", "b.test", "a.test"})
                    {
                        const auto reply = co_await proxy(incoming(host));
                        require(reply.body == "h3", "routed HTTP/3 request");
                    }
                    require(dials == 2, "QUIC session isolation");
                    group.cancel();
                }
            );
        }
    );
}
#endif

} // namespace
