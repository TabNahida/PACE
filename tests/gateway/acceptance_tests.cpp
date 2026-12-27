#include <pace/pace.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "support/pace_test.hpp"
#ifdef PACE_HAS_HTTP3
#include "quic/driver.hpp"
#endif
#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_HTTP3) && defined(PACE_HAS_TLS)
#include "support/connect_udp.hpp"
#endif

#include <array>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <random>
#include <system_error>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using test::require;
namespace g = pace::gateway;
namespace h = pace::http;
namespace h1 = pace::http1;

template <class Factory>
void start(task_group& group, Factory&& factory)
{
    (void)group.spawn(std::forward<Factory>(factory));
}

h::request get(std::string path = "/", std::string authority = {})
{
    h::request result{.method = "GET", .target = std::move(path), .version = {}, .body = {}};
    if (!authority.empty())
    {
        result.headers.push_back({"Host", std::move(authority)});
    }
    return result;
}

std::string authority(std::uint16_t port)
{
    return "127.0.0.1:" + std::to_string(port);
}

std::string origin_url(std::string_view scheme, std::uint16_t port)
{
    return std::string(scheme) + "://" + authority(port);
}

// Calls `first(port)`, which binds one protocol and returns the port it got, then `second(port)`, which binds the other
// protocol to that port. A TCP ephemeral port can fall in a whole range excluded for UDP on Windows, and the other
// protocol may already hold it, so after a collision both binds start over on independent unprivileged ports.
template <class First, class Second>
[[maybe_unused]] void bind_same_port(First first, Second second)
{
    std::uint16_t port = 0;
    for (unsigned attempt = 0;; ++attempt)
    {
        try
        {
            second(first(port));
            return;
        }
        catch (const std::system_error& error)
        {
            bool collision = error.code() == std::errc::address_in_use;
#ifdef _WIN32
            collision = collision
                        || (error.code().category() == std::system_category()
                            && (error.code().value() == WSAEADDRINUSE || error.code().value() == WSAEACCES));
#endif
            if (!collision || attempt == 63)
            {
                throw;
            }
            std::random_device random;
            port = static_cast<std::uint16_t>(std::uniform_int_distribution<unsigned>(1024, 65535)(random));
        }
    }
}

[[maybe_unused]] std::string ca_file()
{
    return (test::certificates() / "ca.pem").string();
}

// Reverse proxy options that also trust the test CA for https, h2 and h3 upstreams.
[[maybe_unused]] g::reverse_proxy_options trusting_ca(g::reverse_proxy_options options = {})
{
#ifdef PACE_HAS_TLS
    tls::config trust;
    tls::load_verify_file(trust, ca_file());
    options.upstream_tls = std::move(trust);
#endif
    return options;
}

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
tls::config edge_tls()
{
    tls::config result;
    const auto certs = test::certificates();
    pace::tls::use_certificate_chain(
        result,
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    return result;
}
#endif

#ifdef PACE_HAS_HTTP3
struct h3_tls
{
    tls::config server, client;

    h3_tls()
    {
        const auto certs = test::certificates();
        server.identity = pace::crypto::credentials::from_pem_files(
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        server.alpn = {"h3"};
        client.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(ca_file());
        client.alpn = {"h3"};
    }
};

task<http3::connection> h3_client(io_context& io, const h3_tls& settings, std::uint16_t port, std::string host)
{
    auto transport = co_await quic::detail::driver::dial(io, settings.client, {"127.0.0.1", port}, "127.0.0.1");
    co_return http3::connection(std::move(transport), std::move(host));
}
#endif

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
template <class Client>
task<void> exercise_live_streams(Client& client, h::router live, task_group& group, io_context& io)
{
    channel<bool> started(io, 1), release(io, 1);
    live.update(
        [&](h::router& r)
        {
            r.get(
                "/items/:id",
                [&](h::request req, h::body_reader&, h::body_writer& out) -> task<void>
                {
                    (void)started.try_send(true);
                    (void)co_await release.receive();
                    auto value = req.path_param("id");
                    co_await out.start({}, value.size());
                    co_await out.write(value);
                }
            );
        }
    );
    auto first = group.spawn(client.request(get("/items/old")));
    (void)co_await started.receive();
    live.update(
        [](h::router& r)
        {
            r.remove("GET", "/items/:id");
            r.get("/items/:id", [] { return h::text("replacement"); });
        }
    );
    const h::response replacement = co_await client.request(get("/items/new"));
    require(replacement.body == "replacement", "new stream uses new handler");
    (void)release.try_send(true);
    const h::response original = co_await std::move(first);
    require(original.body == "old", "suspended stream kept its handler and captures");
    live.publish({});
    const h::response missing = co_await client.request(get("/items/new"));
    require(missing.status == 404, "empty table on same connection");
}
#endif

#ifdef PACE_HAS_HTTP2
TEST_CASE("Dynamic router pins overlapping HTTP/2 streams independently")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            h::router live({.dynamic = true});
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http2::serve(edge, live); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "localhost");
                    co_await exercise_live_streams(client, live, group, io);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("Dynamic router pins overlapping HTTP/3 streams independently")
{
    run(
        [](io_context& io) -> task<void>
        {
            h3_tls settings;
            quic::listener edge(io, {"127.0.0.1", 0}, settings.server);
            h::router live({.dynamic = true});
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http3::serve(edge, live); });
                    auto client = co_await h3_client(io, settings, edge.local_endpoint().port, "localhost");
                    co_await exercise_live_streams(client, live, group, io);
                    group.cancel();
                }
            );
        }
    );
}
#endif

h::handler identify(std::string name, std::uint16_t port)
{
    return [name = std::move(name), expected = authority(port)](h::request req) -> task<h::response>
    {
        if (req.header("Host") != expected || !req.header("X-Private").empty())
        {
            co_return h::text("unexpected authority or connection field", 400);
        }
        co_return h::text(name + " " + req.version + " " + req.target);
    };
}

template <class Stream>
task<std::string> head_from(Stream& stream);
#ifdef PACE_HAS_HTTP2
std::string h2_frame(unsigned type, unsigned flags, unsigned id, std::string_view payload);
#endif

task<void> check_matrix_response(h::response reply, std::string expected)
{
    require(
        reply.status == 200 && reply.body == expected,
        "upstream matrix expected \"" + expected + "\" but got " + std::to_string(reply.status) + " " + reply.body
    );
    co_return;
}
} // namespace

TEST_CASE("Gateway acceptance routes two virtual hosts and crosses HTTP versions")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener h1(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP2
            tcp::listener h2(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
            tcp::listener h2_tls(io, {"127.0.0.1", 0});
            auto tls = edge_tls();
            tls.alpn = {"http/1.1", "h2"};
#endif
#endif
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
            std::optional<quic::listener> edge_quic_slot;
            std::optional<tcp::listener> edge_slot;
            bind_same_port(
                [&](std::uint16_t port)
                {
                    edge_quic_slot.emplace(io, udp::endpoint{"127.0.0.1", port}, settings.server);
                    return edge_quic_slot->local_endpoint().port;
                },
                [&](std::uint16_t port) { edge_slot.emplace(io, tcp::endpoint{"127.0.0.1", port}); }
            );
            auto& edge_quic = *edge_quic_slot;
            auto& edge = *edge_slot;
#else
            tcp::listener edge(io, {"127.0.0.1", 0});
#endif
            [[maybe_unused]] const auto options = trusting_ca();
            h::router first, second, gateway;
            first.mount("/", g::reverse_proxy("/", {origin_url("http", h1.local_endpoint().port)}));
#ifdef PACE_HAS_HTTP2
            second.mount("/clear", g::reverse_proxy("/clear", {origin_url("h2c", h2.local_endpoint().port)}, options));
#ifdef PACE_HAS_TLS
            second.mount("/tls", g::reverse_proxy("/tls", {origin_url("h2", h2_tls.local_endpoint().port)}, options));
#endif
#endif
#ifdef PACE_HAS_HTTP3
            second.mount("/quic", g::reverse_proxy("/quic", {origin_url("h3", h3.local_endpoint().port)}, options));
#endif
            second.get("/", [] { return h::text("second host"); });
            gateway.host("one.example", first).host("two.example", second);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h1::serve(h1, identify("one", h1.local_endpoint().port)); });
#ifdef PACE_HAS_HTTP2
                    start(group, [&] { return http2::serve(h2, identify("two", h2.local_endpoint().port)); });
#ifdef PACE_HAS_TLS
                    start(
                        group,
                        [&]
                        {
                            return g::serve_gateway(
                                h2_tls,
                                identify("two", h2_tls.local_endpoint().port),
                                {.tls = &tls}
                            );
                        }
                    );
#endif
#endif
#ifdef PACE_HAS_HTTP3
                    start(group, [&] { return http3::serve(h3, identify("two", h3.local_endpoint().port)); });
                    start(group, [&] { return http3::serve(edge_quic, gateway); });
#endif
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    auto tls_without_config = co_await tcp::connect(edge.local_endpoint());
                    const std::array hello{std::byte{22}};
                    co_await tls_without_config.write_all(hello);
                    std::array<std::byte, 1> eof{};
                    require(co_await tls_without_config.read_some(eof) == 0, "gateway accepted TLS without a context");
                    h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    auto private_request = co_await tcp::connect(edge.local_endpoint());
                    co_await write(
                        private_request,
                        "GET /a?x=y HTTP/1.1\r\nHost: one.example\r\nConnection: X-Private\r\nX-Private: hide\r\n\r\n"
                    );
                    constexpr std::string_view expected = "one HTTP/1.1 /a?x=y";
                    require((co_await head_from(private_request)).starts_with("HTTP/1.1 200"), "HTTP/1 matrix status");
                    require(
                        pace::as_string_view(co_await read_exact(private_request, expected.size())) == expected,
                        "HTTP/1 matrix body"
                    );
                    co_await check_matrix_response(co_await client.request(get("/", "two.example")), "second host");
#ifdef PACE_HAS_HTTP2
                    co_await check_matrix_response(
                        co_await client.request(get("/clear/a?x=y", "two.example")),
                        "two HTTP/2 /a?x=y"
                    );
#ifdef PACE_HAS_TLS
                    co_await check_matrix_response(
                        co_await client.request(get("/tls/a?x=y", "two.example")),
                        "two HTTP/2 /a?x=y"
                    );
#endif
                    auto tcp_one = co_await tcp::connect(edge.local_endpoint());
                    auto tcp_two = co_await tcp::connect(edge.local_endpoint());
                    http2::connection first_h2(std::move(tcp_one), "one.example");
                    http2::connection second_h2(std::move(tcp_two), "two.example");
                    co_await check_matrix_response(co_await first_h2.request(get()), "one HTTP/1.1 /");
                    co_await check_matrix_response(co_await second_h2.request(get("/clear/")), "two HTTP/2 /");
#endif
#ifdef PACE_HAS_HTTP3
                    co_await check_matrix_response(
                        co_await client.request(get("/quic/", "two.example")),
                        "two HTTP/3 /"
                    );
#ifdef PACE_HAS_HTTP2
                    co_await check_matrix_response(co_await second_h2.request(get("/quic/")), "two HTTP/3 /");
#endif
                    auto first_h3 = co_await h3_client(io, settings, edge_quic.local_endpoint().port, "one.example");
                    auto second_h3 = co_await h3_client(io, settings, edge_quic.local_endpoint().port, "two.example");
                    co_await check_matrix_response(co_await first_h3.request(get()), "one HTTP/1.1 /");
                    co_await check_matrix_response(co_await second_h3.request(get("/quic/")), "two HTTP/3 /");
#ifdef PACE_HAS_HTTP2
                    co_await check_matrix_response(co_await second_h3.request(get("/clear/")), "two HTTP/2 /");
#endif
#endif
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_HTTP2
TEST_CASE("HTTP/2 proxy resumes short HTTP/1 reads without blocking sibling streams")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router upstream, gateway;
            channel<bool> resume_origin(io, 1), first_read(io, 1), release_reader(io, 1);
            // Distinct stretches expose stale bytes after a reused window and a short final read.
            const auto tail = std::string(65537, 'a') + std::string(65537, 'b') + std::string(65539, 'c');
            upstream.get(
                "/slow",
                [&](h::request, h::body_reader&, h::body_writer& out) -> task<void>
                {
                    co_await out.start({}, 3 + tail.size());
                    co_await out.write("abc");
                    (void)co_await resume_origin.receive();
                    co_await out.write(tail);
                }
            );
            upstream.get("/", [] { return h::text("ready"); });
            const auto small = std::string(512, '\0') + std::string(512, 'b');
            upstream.get("/small", [&] { return h::text(small); });
            const std::string sibling(262151, 's');
            const std::string wide(6100, 'w');
            upstream.get(
                "/wide",
                [&]
                {
                    auto reply = h::text(std::string(32750, 'w'));
                    reply.headers.push_back({"X-Wide", wide});
                    return reply;
                }
            );
            upstream.get("/below", [] { return h::text(std::string(32749, 'b')); });
            upstream.get("/above", [] { return h::text(std::string(32751, 'a')); });
            upstream.get("/bulk", [&] { return h::text(sibling); });
            gateway.mount("/", g::reverse_proxy("/", {origin_url("http", origin.local_endpoint().port)}));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h1::serve(origin, upstream); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(
                        co_await tcp::connect(edge.local_endpoint()),
                        "gateway",
                        {.initial_stream_receive_window = 4096}
                    );
                    std::string received;
                    h::request_stream slow;
                    slow.receive = [&](const h::response& head, h::body_reader& body) -> task<void>
                    {
                        require(head.status == 200, "upstream response head");
                        while (received.size() < 3)
                        {
                            auto piece = co_await body.read();
                            require(!piece.empty(), "premature EOF");
                            received += piece;
                        }
                        require(received == "abc", "short initial response");
                        (void)first_read.try_send(true);
                        (void)co_await release_reader.receive();
                        for (auto piece = co_await body.read(); !piece.empty(); piece = co_await body.read())
                        {
                            received += piece;
                        }
                    };
                    auto pending = group.spawn(client.request(get("/slow"), std::move(slow)));
                    (void)co_await first_read.receive();
                    require((co_await client.request(get())).body == "ready", "pending origin read blocked sibling");
                    require((co_await client.request(get("/small"))).body == small, "binary response on sibling");
                    const auto split = co_await client.request(get("/wide"));
                    require(split.header("X-Wide") == wide, "split upstream response header");
                    require(split.body == std::string(32750, 'w'), "exact gateway threshold");
                    require(
                        (co_await client.request(get("/below"))).body == std::string(32749, 'b'),
                        "below threshold"
                    );
                    require(
                        (co_await client.request(get("/above"))).body == std::string(32751, 'a'),
                        "above threshold"
                    );
                    (void)resume_origin.try_send(true);
                    require((co_await client.request(get("/bulk"))).body == sibling, "backpressure corrupted sibling");
                    (void)release_reader.try_send(true);
                    (void)co_await std::move(pending);
                    require(received == "abc" + tail, "body changed across handoffs");
                    require((co_await client.request(get())).body == "ready", "connection reuse after body");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 gateway keeps cached and short tails independent of later origin reads")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            tcp::listener edge(io, {"127.0.0.1", 0});
            h::router upstream;
            h::router gateway;
            unsigned hits = 0;
            const auto cached = std::string(65500, 'a') + std::string(65500, '\0') + "z";
            const std::string other(196613, 'b');
            upstream.get(
                "/cached",
                [&]
                {
                    ++hits;
                    auto reply = h::text(cached);
                    reply.headers.push_back({"Cache-Control", "public, max-age=30"});
                    return reply;
                }
            );
            upstream.get("/other", [&] { return h::text(other); });
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = std::size_t{1024} * 1024, .ttl = 30s, .shards = 1};
            gateway.mount("/", g::reverse_proxy("/", {origin_url("http", origin.local_endpoint().port)}, options));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h1::serve(origin, upstream); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                    require((co_await client.request(get("/cached"))).body == cached, "initial binary response");
                    require((co_await client.request(get("/other"))).body == other, "subsequent window reuse");
                    require(
                        (co_await client.request(get("/cached"))).body == cached,
                        "cache retained the original bytes"
                    );
                    require(hits == 1, "second read came from cache");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 proxy rejects premature HTTP/1 EOF after a short streaming handoff")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router gateway;
            gateway.mount("/", g::reverse_proxy("/", {origin_url("http", origin.local_endpoint().port)}));
            channel<bool> consumed(io, 1);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            auto peer = co_await origin.accept();
                            std::array<std::byte, 512> data{};
                            std::string request;
                            while (request.find("\r\n\r\n") == std::string::npos)
                            {
                                auto n = co_await peer.read_some(data);
                                require(n != 0 && request.size() < 8192, "origin request");
                                request.append(as_string_view(std::span(data).first(n)));
                            }
                            co_await peer.write_all(as_bytes("HTTP/1.1 200 OK\r\nContent-Length: 70000\r\n\r\nx"));
                            (void)co_await consumed.receive();
                            co_await peer.shutdown_write();
                        }
                    );
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                    h::request_stream flow;
                    std::string prefix;
                    flow.receive = [&](const h::response&, h::body_reader& body) -> task<void>
                    {
                        prefix = co_await body.read();
                        (void)consumed.try_send(true);
                        (void)co_await body.read();
                    };
                    bool reset = false;
                    try
                    {
                        (void)co_await client.request(get(), std::move(flow));
                    }
                    catch (const h::protocol_error&)
                    {
                        reset = true;
                    }
                    require(reset && prefix == "x", "truncated fixed body must reset the stream");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Gateway pools HTTP/2 streams within the peer limit and replaces a GOAWAY connection")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router gateway;
            gateway.mount("/", g::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}));
            std::size_t accepted = 0;
            const h::handler answer = [&](h::request) -> task<h::response>
            {
                co_await io.sleep_for(35ms);
                co_return h::text("upstream");
            };
            const http2::limits upstream{.max_concurrent_streams = 3, .max_requests_per_connection = 6};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            for (;;)
                            {
                                auto stream = co_await origin.accept();
                                ++accepted;
                                start(
                                    group,
                                    [&, socket = std::move(stream)]() mutable
                                    { return http2::serve_connection(std::move(socket), answer, {.bounds = upstream}); }
                                );
                            }
                        }
                    );
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway.example");
                    auto wave = [&](std::size_t work) -> task<void>
                    {
                        co_await with_task_group(
                            [&](task_group& requests) -> task<void>
                            {
                                for (std::size_t i = 0; i < work; ++i)
                                {
                                    start(
                                        requests,
                                        [&]() -> task<void>
                                        {
                                            const auto reply = co_await client.request(get());
                                            require(reply.body == "upstream", "pooled request failed: " + reply.body);
                                        }
                                    );
                                }
                                co_await requests.join();
                            }
                        );
                    };
                    co_await wave(3);
                    require(accepted == 1, "concurrent requests did not share their upstream");
                    co_await wave(4);
                    require(accepted == 2, "the gateway did not open a second connection at the peer limit");
                    co_await wave(3);
                    require(accepted == 2, "the gateway did not reuse the remaining pooled connection");
                    co_await wave(3);
                    require(accepted == 3, "an unprocessed request was not retried on a fresh connection");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Gateway streams duplex gRPC with backpressure, trailers and stream reset")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            constexpr std::size_t window = 1024;
            const std::string frame = std::string("\0\0\0\x04\0", 5) + std::string(window * 2, 'x');
            h::router upstream, gateway;
            bool received_trailers = false;
            upstream.post(
                "/rpc",
                [&](h::request req, h::body_reader& in, h::body_writer& out) -> task<void>
                {
                    require(req.header("TE") == "trailers", "gateway removed permitted TE field");
                    h::response metadata;
                    metadata.content_type = "application/grpc";
                    co_await out.start(std::move(metadata));
                    for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                    {
                        require(chunk.size() <= window, "upstream client exceeded its flow-control window");
                        co_await out.write(chunk);
                    }
                    received_trailers = in.trailers().get("upload-status") == "done";
                    h::header_map status{{"grpc-status", "0"}};
                    co_await out.finish(std::move(status));
                }
            );
            upstream.get(
                "/reset",
                [&](h::request, h::body_reader&, h::body_writer& out) -> task<void>
                {
                    h::response head;
                    co_await out.start(std::move(head));
                    co_await out.write("before reset");
                    co_await io.sleep_for(15ms);
                    throw std::runtime_error("reset this stream");
                }
            );
            upstream.get("/", [] { return h::text("y"); });
            gateway.mount(
                "/",
                g::reverse_proxy(
                    "/",
                    {origin_url("h2c", origin.local_endpoint().port)},
                    {.timeout = 250ms, .stream_idle_timeout = 1s}
                )
            );
            const http2::limits downstream{.max_body_bytes = 1, .initial_stream_receive_window = window};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http2::serve(origin, upstream, {.bounds = downstream}); });
                    start(group, [&] { return g::serve_gateway(edge, gateway, {.http2 = {.bounds = downstream}}); });
                    http2::connection client(
                        co_await tcp::connect(edge.local_endpoint()),
                        "gateway.example",
                        downstream
                    );
                    channel<bool> started(io, 1);
                    channel<bool> echo_ready(io, 1);
                    std::size_t offered = 0, delivered = 0;
                    const auto start_time = deadline::clock::now();
                    std::string echoed;
                    http::request_stream stream{
                        [&]() -> task<std::string>
                        {
                            if (offered == 0)
                            {
                                (void)co_await started.receive();
                            }
                            else
                            {
                                (void)co_await echo_ready.receive();
                                co_await io.sleep_for(20ms);
                            }
                            co_return offered++ < 16 ? frame : "";
                        },
                        [&](const h::response& head, h::body_reader& in) -> task<void>
                        {
                            require(head.status == 200 && head.content_type == "application/grpc", "RPC response head");
                            (void)started.try_send(true);
                            for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                            {
                                require(chunk.size() <= window, "downstream client exceeded its flow-control window");
                                echoed += chunk;
                                if (echoed.size() / frame.size() > delivered)
                                {
                                    ++delivered;
                                    (void)echo_ready.try_send(true);
                                }
                            }
                        },
                        {},
                        [] { return h::header_map{{"upload-status", "done"}}; }
                    };
                    h::request call{
                        .method = "POST",
                        .target = "/rpc",
                        .version = {},
                        .headers = {{"TE", "trailers"}, {"Content-Type", "application/grpc"}},
                        .body = {}
                    };
                    auto rpc = client.request(std::move(call), std::move(stream));
                    const auto reply = co_await with_deadline(deadline::after(5s), std::move(rpc));
                    require(deadline::clock::now() - start_time > 250ms, "RPC finished within the setup deadline");
                    std::string expected;
                    for (int i = 0; i < 16; ++i)
                    {
                        expected += frame;
                    }
                    require(
                        received_trailers && echoed == expected && reply.trailers.get("grpc-status") == "0",
                        "gateway lost RPC frames or trailers"
                    );
                    std::string partial;
                    http::request_stream reset{
                        {},
                        [&](const h::response&, h::body_reader& body) -> task<void>
                        {
                            partial = co_await body.read();
                            (void)co_await body.read();
                        },
                        {}
                    };
                    try
                    {
                        (void)co_await client.request(get("/reset"), std::move(reset));
                        require(false, "upstream reset was converted to a successful downstream response");
                    }
                    catch (const h::protocol_error&)
                    {
                        require(partial == "before reset", "gateway withheld the partial upstream response");
                    }
                    const auto available = co_await client.request(get());
                    require(available.body == "y", "upstream stream reset ended the downstream connection");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_PROXY
namespace
{
task<tcp::stream> proxy_prefixed(tcp::listener& edge)
{
    using namespace proxy_protocol;
    auto socket = co_await tcp::connect(edge.local_endpoint());
    const header metadata{
        .source = tcp::endpoint{"127.0.0.1", 45678},
        .destination = edge.local_endpoint(),
        .tlvs = {{0xea, {pace::as_bytes("edge").begin(), pace::as_bytes("edge").end()}}}
    };
    const auto wire = encode(metadata);
    co_await socket.write_all(wire);
    co_return socket;
}

task<proxy::connection> bind_socks(tcp::listener& edge, proxy::command command, proxy::address target)
{
    auto socket = co_await proxy_prefixed(edge);
    proxy::stream client(std::move(socket));
    const proxy::authentication auth{proxy::no_auth{}};
    (void)co_await auth.negotiate(client, proxy::role::client, {}, command);
    auto bound = co_await proxy::detail::request_command(client, command, std::move(target));
    co_return proxy::connection{std::move(client), std::move(bound)};
}
} // namespace

TEST_CASE("Gateway acceptance shares SOCKS5 and HTTP on one PROXY v2 listener")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            const tcp::listen_options trusted{.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1"}, 2s}};
            tcp::listener edge(io, {"127.0.0.1", 0}, trusted);
            tcp::listener origin(io, {"127.0.0.1", 0}, trusted);
            tcp::listener http_origin(io, {"127.0.0.1", 0}, trusted);
            udp::socket peer(io, {"127.0.0.1", 0});
            g::gateway_options gateway{.accept_timeout = 120ms};
#ifdef PACE_HAS_TLS
            auto secure = edge_tls();
            secure.alpn = {"h2", "http/1.1"};
            gateway.tls = &secure;
            tls::config trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::load_verify_file(trust, ca_file());
            trust.alpn = {"http/1.1"};
#endif
            std::array<bool, 4> seen{};
            proxy::server_options socks{
                .allowed_commands = {proxy::command::connect, proxy::command::bind, proxy::command::udp_associate},
                .upstream_proxy_protocol = proxy_protocol::version::v2
            };
            socks.authorize = [&](const proxy::access_request& req)
            {
                seen.at(static_cast<std::size_t>(req.cmd)) = true;
                return proxy::access_decision{.allow = req.source.port == 45678};
            };
            auto serve_http = [](const h::request& req)
            {
                if (req.connection && req.connection->peer && req.connection->peer->port == 45678
                    && req.connection->proxy_header && req.connection->proxy_header->tlvs.size() == 1)
                {
                    return h::text(req.version);
                }
                return h::text("missing PROXY metadata", 400);
            };
            h::router routes;
            routes.get("/", serve_http);
#ifdef PACE_HAS_HTTP2
            constexpr std::string_view upstream_scheme = "h2c", upstream_version = "HTTP/2";
#else
            constexpr std::string_view upstream_scheme = "http", upstream_version = "HTTP/1.1";
#endif
            routes.mount(
                "/forward",
                g::reverse_proxy(
                    "/forward",
                    {origin_url(upstream_scheme, http_origin.local_endpoint().port)},
                    {.upstream_proxy_protocol = proxy_protocol::version::v2}
                )
            );
            std::string_view stage;
            try
            {
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        start(group, [&] { return g::serve_gateway(edge, routes, gateway, socks); });
                        start(group, [&] { return g::serve_gateway(http_origin, h::make_handler(serve_http)); });
                        auto idle = co_await proxy_prefixed(edge);
                        auto partial = co_await proxy_prefixed(edge);
                        co_await write(partial, "G");
#ifdef PACE_HAS_HTTP2
                        auto partial_h2 = co_await proxy_prefixed(edge);
                        auto preface = std::string("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") + h2_frame(4, 0, 0, {})
                                       + h2_frame(4, 1, 0, {}) + "x";
                        co_await write(partial_h2, preface);
#endif
                        stage = "HTTP/1";
                        h1::connection h1(co_await proxy_prefixed(edge));
                        require(
                            (co_await h1.request(get("/", "localhost"))).body == "HTTP/1.1",
                            "shared HTTP/1 listener"
                        );
                        const auto forwarded = co_await h1.request(get("/forward", "localhost"));
                        require(forwarded.body == upstream_version, "PROXY v2 round trip through reverse_proxy");
#ifdef PACE_HAS_HTTP2
                        stage = "HTTP/2";
                        http2::connection h2(co_await proxy_prefixed(edge), "localhost");
                        require((co_await h2.request(get())).body == "HTTP/2", "shared h2c listener");
#endif
#ifdef PACE_HAS_TLS
                        stage = "HTTPS";
                        tls::stream stream(co_await proxy_prefixed(edge), trust, tls::role::client);
                        co_await stream.handshake("localhost");
                        h1::secure_connection https(std::move(stream));
                        require(
                            (co_await https.request(get("/", "localhost"))).body == "HTTP/1.1",
                            "shared HTTPS listener"
                        );
#endif
                        stage = "SOCKS CONNECT";
                        auto connect = co_await bind_socks(
                            edge,
                            proxy::command::connect,
                            {"127.0.0.1", origin.local_endpoint().port}
                        );
                        auto accepted = co_await origin.accept();
                        co_await accepted.prepare_proxy_header();
                        require(
                            accepted.remote_endpoint().port == 45678 && accepted.proxy_header()->tlvs.size() == 1,
                            "PROXY v2 did not reach the SOCKS CONNECT origin"
                        );
                        co_await pace::write(accepted, "socks");
                        require(
                            pace::as_string_view(co_await pace::read_exact(connect.transport, 5)) == "socks",
                            "shared SOCKS5 CONNECT"
                        );

                        stage = "SOCKS BIND";
                        auto bound = co_await bind_socks(edge, proxy::command::bind, {"127.0.0.1", 0});
                        auto incoming = co_await tcp::connect({bound.bound.host, bound.bound.port});
                        const auto binding = co_await proxy::receive_reply(bound.transport);
                        require(binding.port == incoming.local_endpoint().port, "shared SOCKS5 BIND accepted endpoint");
                        co_await pace::write(incoming, "bind");
                        require(
                            pace::as_string_view(co_await pace::read_exact(bound.transport, 4)) == "bind",
                            "shared SOCKS5 BIND relay"
                        );

                        stage = "SOCKS UDP";
                        auto association = co_await proxy::udp_association::attach(
                            co_await bind_socks(edge, proxy::command::udp_associate, {})
                        );
                        const proxy::address target{"127.0.0.1", peer.local_endpoint().port};
                        (void)co_await association.send_to(pace::as_bytes("query"), target);
                        const auto datagram = co_await peer.receive();
                        require(pace::as_string_view(datagram.data) == "query", "shared SOCKS5 UDP request");
                        co_await peer.send(pace::as_bytes("reply"), datagram.sender);
                        const auto answer = co_await association.receive_from();
                        require(
                            pace::as_string_view(answer.data) == "reply" && seen[1] && seen[2] && seen[3],
                            "shared SOCKS5 commands bypassed the access policy"
                        );

                        stage = "classification timeout";
                        std::array<std::byte, 1> byte{};
                        const auto expired = co_await with_deadline(deadline::after(1s), idle.read_some(byte));
                        require(expired == 0, "Gateway did not close a connection waiting on its first byte");
                        require(
                            co_await with_deadline(deadline::after(1s), partial.read_some(byte)) == 0,
                            "Gateway did not close an incomplete first request head"
                        );
                        require((co_await h1.request(get("/", "localhost"))).body == "HTTP/1.1", "HTTP/1 keep-alive");
#ifdef PACE_HAS_HTTP2
                        auto drain = [&]() -> task<void>
                        {
                            while (co_await partial_h2.read_some(byte))
                            {
                            }
                        };
                        co_await with_deadline(deadline::after(1s), drain());
                        require((co_await h2.request(get())).body == "HTTP/2", "HTTP/2 keep-alive");
#endif
                        group.cancel();
                    }
                );
            }
            catch (const std::exception& error)
            {
                throw test::failure(std::string(stage) + ": " + error.what());
            }
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_WEBSOCKET)
TEST_CASE("Gateway acceptance echoes WebSockets through HTTP/1, HTTP/2 and HTTP/3 upstreams")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            namespace ws = pace::websocket;
            tcp::listener h1(io, {"127.0.0.1", 0}), h2(io, {"127.0.0.1", 0}), h1_route(io, {"127.0.0.1", 0});
            std::optional<tcp::listener> edge_slot;
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            std::optional<quic::listener> edge_h3_slot;
            bind_same_port(
                [&](std::uint16_t port)
                {
                    edge_slot.emplace(io, tcp::endpoint{"127.0.0.1", port});
                    return edge_slot->local_endpoint().port;
                },
                [&](std::uint16_t port) { edge_h3_slot.emplace(io, udp::endpoint{"127.0.0.1", port}, settings.server); }
            );
            auto& edge_h3 = *edge_h3_slot;
#else
            edge_slot.emplace(io, tcp::endpoint{"127.0.0.1", 0});
#endif
            auto& edge = *edge_slot;
            h::router upstream, gateway, routed;
            auto echo = [](auto& socket) -> task<void>
            {
                auto message = co_await socket.receive();
                require(
                    message && std::get<std::string>(message->payload) == "websocket",
                    "upstream WebSocket did not receive the frame"
                );
                co_await socket.send_text(std::get<std::string>(message->payload));
                (void)co_await socket.receive();
            };
            upstream.add("CONNECT", "/", ws::accept_handler(echo, {"chat"}));
            // An HTTP/1 origin whose WebSocket is an http::router GET route.
            routed.get("/", ws::accept_handler(echo, {"chat"}));
            gateway.mount("/routed", g::reverse_proxy("/routed", {origin_url("http", h1_route.local_endpoint().port)}));
            gateway.mount("/http1", g::reverse_proxy("/http1", {origin_url("http", h1.local_endpoint().port)}));
            gateway.mount("/http2", g::reverse_proxy("/http2", {origin_url("h2c", h2.local_endpoint().port)}));
#ifdef PACE_HAS_HTTP3
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
            gateway.mount(
                "/http3",
                g::reverse_proxy("/http3", {origin_url("h3", h3.local_endpoint().port)}, trusting_ca())
            );
#endif
            const auto verify_echo = [](auto& socket) -> task<void>
            {
                co_await socket.send_text("websocket");
                const auto message = co_await socket.receive();
                require(message && std::get<std::string>(message->payload) == "websocket", "WebSocket echo failed");
                (void)co_await socket.close_gracefully();
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(
                        group,
                        [&]() -> task<void>
                        {
#ifdef PACE_HAS_HTTP3
                            constexpr int clients = 3;
#else
                            constexpr int clients = 2;
#endif
                            for (int i = 0; i < clients; ++i)
                            {
                                ws::stream socket(co_await h1.accept(), ws::role::server);
                                auto received = co_await socket.accept();
                                require(received.target == "/", "HTTP/1 Upgrade path");
                                co_await echo(socket);
                            }
                        }
                    );
                    start(group, [&] { return http2::serve(h2, upstream); });
                    start(group, [&] { return h1::serve(h1_route, routed); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
#ifdef PACE_HAS_HTTP3
                    start(group, [&] { return http3::serve(h3, upstream); });
                    start(group, [&] { return http3::serve(edge_h3, gateway); });
#endif
                    auto tcp_h1 = co_await tcp::connect(edge.local_endpoint());
                    auto client_h1 = co_await ws::upgrade(std::move(tcp_h1), "localhost", "/http1");
                    co_await verify_echo(client_h1);
                    auto tcp_h2 = co_await tcp::connect(edge.local_endpoint());
                    http2::connection client_h2(std::move(tcp_h2), "localhost");
                    co_await ws::connect(client_h2, "/http1", verify_echo);
                    const std::vector<std::string> protocols{"chat"};
                    co_await ws::connect(client_h2, "/http2", verify_echo, protocols);
                    auto routed_h1 = co_await ws::upgrade(
                        co_await tcp::connect(edge.local_endpoint()),
                        "localhost",
                        "/routed",
                        protocols
                    );
                    require(routed_h1.selected_protocol() == "chat", "subprotocol through the HTTP/1 route");
                    co_await verify_echo(routed_h1);
                    co_await ws::connect(client_h2, "/routed", verify_echo, protocols);
#ifdef PACE_HAS_HTTP3
                    auto client_h3 = co_await h3_client(io, settings, edge_h3.local_endpoint().port, "localhost");
                    co_await ws::connect(client_h3, "/http1", verify_echo);
                    co_await ws::connect(client_h3, "/http2", verify_echo, protocols);
                    co_await ws::connect(client_h3, "/http3", verify_echo, protocols);
                    co_await ws::connect(client_h3, "/routed", verify_echo, protocols);
#endif
                    group.cancel();
                }
            );
        }
    );
}
#endif

namespace
{
// The client-identity fields an origin received: one line per name, repeated lines joined with " | ".
h::response identity(const h::request& req)
{
    std::string body = req.version + "\n";
    for (const std::string_view name :
         {"Host", "Forwarded", "X-Forwarded-For", "X-Forwarded-Proto", "X-Forwarded-Host"})
    {
        std::string values;
        for (const auto& field : req.headers)
        {
            if (pace::ascii::iequals(field.name, name))
            {
                values += (values.empty() ? "" : " | ") + field.value;
            }
        }
        body.append(name).append(": ").append(values).append("\n");
    }
    if (!req.header("X-Forwarded-Port").empty())
    {
        body += "X-Forwarded-Port leaked\n";
    }
    for (const auto& field : req.headers)
    {
        if (field.name.find('_') != std::string::npos)
        {
            body += field.name + " leaked\n";
        }
    }
    return h::text(std::move(body));
}

// What `identity` reported: the field lines, without the version line.
std::string fields(
    std::string_view host,
    std::string_view forwarded,
    std::string_view xff,
    std::string_view proto,
    std::string_view xhost
)
{
    return "Host: " + std::string(host) + "\nForwarded: " + std::string(forwarded)
           + "\nX-Forwarded-For: " + std::string(xff) + "\nX-Forwarded-Proto: " + std::string(proto)
           + "\nX-Forwarded-Host: " + std::string(xhost) + "\n";
}

void expect_identity(
    const h::response& reply,
    std::string_view upstream_version,
    const std::string& expected,
    std::string_view what
)
{
    require(
        reply.status == 200 && reply.body == std::string(upstream_version) + "\n" + expected,
        std::string(what) + ": got " + std::to_string(reply.status) + "\n" + reply.body + "expected\n" + expected
    );
}

h::request spoofed(std::string path, std::string host = {})
{
    auto result = get(std::move(path), std::move(host));
    result.headers.push_back({"Forwarded", "for=6.6.6.6;proto=https"});
    result.headers.push_back({"X-Forwarded-For", "6.6.6.6"});
    result.headers.push_back({"X-Forwarded-Proto", "https"});
    result.headers.push_back({"X-Forwarded-Host", "evil.example"});
    result.headers.push_back({"X-Forwarded-Port", "1"});
    // CGI, WSGI, PHP and Rack read these as X-Forwarded-For and X-Forwarded-Host.
    result.headers.push_back({"X_Forwarded_For", "7.7.7.7"});
    result.headers.push_back({"X-Forwarded_Host", "evil.example"});
    return result;
}

// A connection to `listener` that starts with a PROXY v2 header naming `source` as the client.
task<tcp::stream> proxied_from(tcp::listener& listener, tcp::endpoint source, tcp::endpoint destination)
{
    auto socket = co_await tcp::connect(listener.local_endpoint());
    const auto wire = proxy_protocol::encode({.source = std::move(source), .destination = std::move(destination)});
    co_await socket.write_all(wire);
    co_return socket;
}
} // namespace

TEST_CASE("Gateway reverse proxy preserves Host and adds Forwarded and X-Forwarded-* across HTTP versions")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            h::router origin;
            origin.get("/who", [](h::request req) { return identity(req); });
            tcp::listener origin_h1(io, {"127.0.0.1", 0});
            const auto h1_authority = authority(origin_h1.local_endpoint().port);
#ifdef PACE_HAS_HTTP2
            tcp::listener origin_h2(io, {"127.0.0.1", 0});
#endif
            std::optional<tcp::listener> edge_slot;
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener origin_h3(io, {"127.0.0.1", 0}, settings.server);
            std::optional<quic::listener> edge_h3_slot;
            bind_same_port(
                [&](std::uint16_t port)
                {
                    edge_slot.emplace(io, tcp::endpoint{"127.0.0.1", port});
                    return edge_slot->local_endpoint().port;
                },
                [&](std::uint16_t port) { edge_h3_slot.emplace(io, udp::endpoint{"127.0.0.1", port}, settings.server); }
            );
#else
            edge_slot.emplace(io, tcp::endpoint{"127.0.0.1", 0});
#endif
            auto& edge = *edge_slot;
            tcp::listener proxied(
                io,
                {"127.0.0.1", 0},
                {.proxy_protocol = tcp::proxy_protocol_options{.trusted_sources = {"127.0.0.1"}}}
            );

            const auto h1_url = origin_url("http", origin_h1.local_endpoint().port);
            const g::reverse_proxy_options both{.preserve_host = true, .forwarded = g::forwarded_headers::both};
            h::router gateway;
            gateway.mount("/default", g::reverse_proxy("/default", {h1_url}));
            gateway.mount("/h1", g::reverse_proxy("/h1", {h1_url}, both));
            const g::reverse_proxy_options fixed{
                .forwarded = g::forwarded_headers::both,
                .upstream_authority = "backend.example:8080"
            };
            gateway.mount("/fixed", g::reverse_proxy("/fixed", {h1_url}, fixed));
            gateway.mount("/fwd", g::reverse_proxy("/fwd", {h1_url}, {.forwarded = g::forwarded_headers::forwarded}));
            gateway.mount(
                "/xfwd",
                g::reverse_proxy("/xfwd", {h1_url}, {.forwarded = g::forwarded_headers::x_forwarded})
            );
            gateway.mount(
                "/trusted",
                g::reverse_proxy(
                    "/trusted",
                    {h1_url},
                    {.forwarded = g::forwarded_headers::both, .trusted_proxies = {"10.0.0.0/8", "127.0.0.0/8"}}
                )
            );
            gateway.mount(
                "/untrusted",
                g::reverse_proxy(
                    "/untrusted",
                    {h1_url},
                    {.forwarded = g::forwarded_headers::both, .trusted_proxies = {"::1", "192.0.2.0/24"}}
                )
            );
#ifdef PACE_HAS_HTTP2
            gateway.mount("/h2", g::reverse_proxy("/h2", {origin_url("h2c", origin_h2.local_endpoint().port)}, both));
            gateway.mount(
                "/fixed2",
                g::reverse_proxy("/fixed2", {origin_url("h2c", origin_h2.local_endpoint().port)}, fixed)
            );
#endif
#ifdef PACE_HAS_HTTP3
            gateway.mount(
                "/h3",
                g::reverse_proxy("/h3", {origin_url("h3", origin_h3.local_endpoint().port)}, trusting_ca(both))
            );
#endif
            const auto ours = [](std::string_view proto, std::string_view host, std::string_view peer = "127.0.0.1")
            {
                const bool v6 = peer.find(':') != std::string_view::npos;
                const bool token = host.find_first_of(":[]") == std::string_view::npos;
                return "for=" + (v6 ? "\"[" + std::string(peer) + "]\"" : std::string(peer)) + ";proto="
                       + std::string(proto) + ";host=" + (token ? std::string(host) : "\"" + std::string(host) + "\"");
            };
            std::string_view stage;
            try
            {
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        start(group, [&] { return h1::serve(origin_h1, origin); });
#ifdef PACE_HAS_HTTP2
                        start(group, [&] { return http2::serve(origin_h2, origin); });
#endif
#ifdef PACE_HAS_HTTP3
                        start(group, [&] { return http3::serve(origin_h3, origin); });
                        start(group, [&] { return http3::serve(*edge_h3_slot, gateway); });
#endif
                        start(group, [&] { return g::serve_gateway(edge, gateway); });
                        start(group, [&] { return g::serve_gateway(proxied, gateway); });

                        stage = "HTTP/1.1 downstream";
                        const std::string host = "client.example:8080";
                        h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                        expect_identity(
                            co_await client.request(spoofed("/default/who", host)),
                            "HTTP/1.1",
                            fields(h1_authority, "", "", "", ""),
                            "the 1.0 default strips and adds nothing"
                        );
                        const auto fresh = fields(host, ours("http", host), "127.0.0.1", "http", host);
                        const auto rewritten =
                            fields("backend.example:8080", ours("http", host), "127.0.0.1", "http", host);
                        expect_identity(
                            co_await client.request(spoofed("/fixed/who", host)),
                            "HTTP/1.1",
                            rewritten,
                            "fixed Host"
                        );
#ifdef PACE_HAS_HTTP2
                        expect_identity(
                            co_await client.request(spoofed("/fixed2/who", host)),
                            "HTTP/2",
                            rewritten,
                            "fixed :authority"
                        );
#endif
                        expect_identity(
                            co_await client.request(spoofed("/h1/who", host)),
                            "HTTP/1.1",
                            fresh,
                            "preserve_host and both kinds, spoofed fields replaced"
                        );
                        expect_identity(
                            co_await client.request(spoofed("/fwd/who", host)),
                            "HTTP/1.1",
                            fields(h1_authority, ours("http", host), "", "", ""),
                            "Forwarded only"
                        );
                        expect_identity(
                            co_await client.request(spoofed("/xfwd/who", host)),
                            "HTTP/1.1",
                            fields(h1_authority, "", "127.0.0.1", "http", host),
                            "X-Forwarded-* only"
                        );
                        expect_identity(
                            co_await client.request(spoofed("/trusted/who", host)),
                            "HTTP/1.1",
                            fields(
                                h1_authority,
                                "for=6.6.6.6;proto=https, " + ours("http", host),
                                "6.6.6.6, 127.0.0.1",
                                "https",
                                "evil.example"
                            ),
                            "a trusted peer's fields are extended"
                        );
                        expect_identity(
                            co_await client.request(get("/trusted/who", host)),
                            "HTTP/1.1",
                            fields(h1_authority, ours("http", host), "127.0.0.1", "http", host),
                            "a trusted peer without fields"
                        );
                        expect_identity(
                            co_await client.request(spoofed("/untrusted/who", host)),
                            "HTTP/1.1",
                            fields(h1_authority, ours("http", host), "127.0.0.1", "http", host),
                            "a peer outside trusted_proxies"
                        );
#ifdef PACE_HAS_HTTP2
                        expect_identity(
                            co_await client.request(spoofed("/h2/who", host)),
                            "HTTP/2",
                            fresh,
                            "to HTTP/2"
                        );
                        // Each client authority gets its own upstream session.
                        expect_identity(
                            co_await client.request(spoofed("/h2/who", "other.example")),
                            "HTTP/2",
                            fields(
                                "other.example",
                                ours("http", "other.example"),
                                "127.0.0.1",
                                "http",
                                "other.example"
                            ),
                            "to HTTP/2 for another authority"
                        );
                        expect_identity(
                            co_await client.request(spoofed("/h2/who", host)),
                            "HTTP/2",
                            fresh,
                            "reused session"
                        );
#endif
#ifdef PACE_HAS_HTTP3
                        expect_identity(
                            co_await client.request(spoofed("/h3/who", host)),
                            "HTTP/3",
                            fresh,
                            "to HTTP/3"
                        );
#endif

#ifdef PACE_HAS_HTTP2
                        stage = "HTTP/2 downstream";
                        http2::connection h2c(co_await tcp::connect(edge.local_endpoint()), "h2.example");
                        const auto h2_fresh =
                            fields("h2.example", ours("http", "h2.example"), "127.0.0.1", "http", "h2.example");
                        expect_identity(
                            co_await h2c.request(spoofed("/h1/who")),
                            "HTTP/1.1",
                            h2_fresh,
                            "h2c to HTTP/1.1"
                        );
                        expect_identity(co_await h2c.request(spoofed("/h2/who")), "HTTP/2", h2_fresh, "h2c to HTTP/2");
#ifdef PACE_HAS_HTTP3
                        expect_identity(co_await h2c.request(spoofed("/h3/who")), "HTTP/3", h2_fresh, "h2c to HTTP/3");
#endif
                        co_await h2c.close_gracefully();
#endif
#ifdef PACE_HAS_HTTP3
                        stage = "HTTP/3 downstream";
                        auto h3 = co_await h3_client(io, settings, edge_h3_slot->local_endpoint().port, "localhost");
                        const auto h3_fresh =
                            fields("localhost", ours("https", "localhost"), "127.0.0.1", "https", "localhost");
                        expect_identity(
                            co_await h3.request(spoofed("/h1/who")),
                            "HTTP/1.1",
                            h3_fresh,
                            "h3 to HTTP/1.1"
                        );
#ifdef PACE_HAS_HTTP2
                        expect_identity(co_await h3.request(spoofed("/h2/who")), "HTTP/2", h3_fresh, "h3 to HTTP/2");
#endif
                        expect_identity(co_await h3.request(spoofed("/h3/who")), "HTTP/3", h3_fresh, "h3 to HTTP/3");
                        co_await h3.close_gracefully();
#endif

                        stage = "PROXY protocol";
                        const tcp::endpoint destination{"127.0.0.1", proxied.local_endpoint().port};
                        h1::connection v4(co_await proxied_from(proxied, {"192.0.2.7", 45678}, destination));
                        expect_identity(
                            co_await v4.request(spoofed("/h1/who", host)),
                            "HTTP/1.1",
                            fields(host, ours("http", host, "192.0.2.7"), "192.0.2.7", "http", host),
                            "the client a trusted PROXY header names"
                        );
                        expect_identity(
                            co_await v4.request(spoofed("/untrusted/who", host)),
                            "HTTP/1.1",
                            fields(
                                h1_authority,
                                "for=6.6.6.6;proto=https, " + ours("http", host, "192.0.2.7"),
                                "6.6.6.6, 192.0.2.7",
                                "https",
                                "evil.example"
                            ),
                            "trust decided by the PROXY-reported address"
                        );
                        h1::connection v6(co_await proxied_from(proxied, {"2001:db8::7", 45678}, {"2001:db8::1", 443}));
                        expect_identity(
                            co_await v6.request(get("/h1/who", "[2001:db8::1]")),
                            "HTTP/1.1",
                            fields(
                                "[2001:db8::1]",
                                ours("http", "[2001:db8::1]", "2001:db8::7"),
                                "2001:db8::7",
                                "http",
                                "[2001:db8::1]"
                            ),
                            "an IPv6 client is quoted in brackets"
                        );
                        h1::connection mapped(
                            co_await proxied_from(proxied, {"::ffff:192.0.2.9", 45678}, {"2001:db8::1", 443})
                        );
                        expect_identity(
                            co_await mapped.request(get("/xfwd/who", "client.example")),
                            "HTTP/1.1",
                            fields(h1_authority, "", "192.0.2.9", "http", "client.example"),
                            "an IPv4-mapped client is written as IPv4"
                        );
                        expect_identity(
                            co_await mapped.request(get("/fwd/who", "client.example")),
                            "HTTP/1.1",
                            fields(h1_authority, ours("http", "client.example", "192.0.2.9"), "", "", ""),
                            "an IPv4-mapped client in Forwarded"
                        );
                        group.cancel();
                    }
                );
            }
            catch (const std::exception& error)
            {
                throw test::failure(std::string(stage) + ": " + error.what());
            }
        }
    );
}

#ifdef PACE_HAS_HTTP2
namespace
{
task<void> serve_counted(tcp::stream socket, h::handler routes, std::size_t& open)
{
    try
    {
        co_await http2::serve_connection(std::move(socket), std::move(routes));
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): only the count of open connections matters
    {
    }
    --open;
}
} // namespace

TEST_CASE("preserve_host keeps HTTP/2 upstream sessions per normalized authority, for a bounded set of authorities")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            h::router routes;
            routes.get("/who", [](h::request req) { return h::text(std::string(req.header("Host"))); });
            std::size_t accepted = 0;
            std::size_t open = 0;
            const g::reverse_proxy proxy(
                "/",
                {origin_url("h2c", origin.local_endpoint().port)},
                {.max_idle_connections = 2, .preserve_host = true}
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            co_await with_task_group(
                                [&](task_group& connections) -> task<void>
                                {
                                    for (;;)
                                    {
                                        auto socket = co_await origin.accept();
                                        ++accepted;
                                        ++open;
                                        (void)connections.spawn(serve_counted(std::move(socket), routes, open));
                                    }
                                }
                            );
                        }
                    );
                    const auto host_of = [&](std::string host) -> task<std::string>
                    {
                        const auto reply = co_await proxy(get("/who", std::move(host)));
                        require(reply.status == 200, "proxied through HTTP/2: " + reply.body);
                        co_return reply.body;
                    };
                    for (const auto* spelling :
                         {"client.example", "CLIENT.Example:80", "client.example.", "client.example:80"})
                    {
                        require(co_await host_of(spelling) == "client.example", std::string("normalized ") + spelling);
                    }
                    require(accepted == 1, "spellings of one authority share a session");
                    require(co_await host_of("[0:0::1]:8080") == "[::1]:8080", "an IPv6 authority");
                    require(co_await host_of("[::1]:8080") == "[::1]:8080", "the same IPv6 authority");
                    require(accepted == 2, "a second authority has its own session");
                    for (int index = 0; index < 6; ++index)
                    {
                        const auto host = "h" + std::to_string(index) + ".example";
                        require(co_await host_of(host) == host, "authority " + host);
                    }
                    require(accepted == 8, "each new authority dialed once");
                    for (unsigned attempt = 0; attempt < 300 && open > 2; ++attempt)
                    {
                        co_await pace::sleep_for(10ms);
                    }
                    require(
                        open <= 2,
                        "at most max_idle_connections authorities keep sessions: " + std::to_string(open)
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("reverse_proxy validates its forwarding options and names an unknown client")
{
    const auto invalid = [](g::reverse_proxy_options options)
    {
        try
        {
            g::reverse_proxy("/", {"http://127.0.0.1:1"}, std::move(options));
        }
        catch (const std::invalid_argument&)
        {
            return true;
        }
        return false;
    };
    for (const auto* value : {"", "bad name", "user@host", "a:0", "a:65536", "[::1", "a/b", "a?b", "a#b", "a\r\nX: b"})
    {
        require(invalid({.upstream_authority = value}), "invalid fixed authority");
    }
    require(!invalid({.upstream_authority = "[::1]:8443"}), "bracketed IPv6 authority");
    require(invalid({.preserve_host = true, .upstream_authority = "backend"}), "conflicting authority policies");
    g::reverse_proxy_options options;
    options.forwarded = g::forwarded_headers::both;
    options.trusted_proxies = {"not an address"};
    require(invalid(options), "an invalid trusted proxy address");
    options.trusted_proxies = {"10.0.0.0/33"};
    require(invalid(options), "an invalid trusted proxy prefix");
    options.trusted_proxies = {"10.0.0.0/8", "fd00::/8"};
    require(!invalid(options), "valid trusted proxy networks");
    options.forwarded = static_cast<g::forwarded_headers>(7);
    require(invalid(options), "an invalid forwarded_headers value");
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin_h1(io, {"127.0.0.1", 0});
            h::router origin;
            origin.get("/who", [](h::request req) { return identity(req); });
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h1::serve(origin_h1, origin); });
                    // A request that did not come from a server has no peer address.
                    const g::reverse_proxy proxy(
                        "/",
                        {origin_url("http", origin_h1.local_endpoint().port)},
                        {.preserve_host = true, .forwarded = g::forwarded_headers::both}
                    );
                    expect_identity(
                        co_await proxy(spoofed("/who", "app.example")),
                        "HTTP/1.1",
                        fields("app.example", "for=unknown;proto=http;host=app.example", "", "http", "app.example"),
                        "no connection information"
                    );
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_TLS
namespace
{
std::string fixture(const std::string& name)
{
    std::ifstream in(test::certificates() / name, std::ios::binary);
    require(in.good(), "open TLS fixture");
    return {std::istreambuf_iterator<char>(in), {}};
}

tls::config native_server(const std::string& name)
{
    const auto key = fixture(name + "-key.pem");
    tls::config result;
    result.alpn = {"http/1.1"};
    result.identity = std::make_shared<crypto::credentials>(
        crypto::certificates_from_pem(fixture(name + ".pem")),
        pace::as_bytes(key)
    );
    return result;
}

task<void> ech_request(
    const tcp::endpoint& endpoint,
    const tls::config& config,
    const std::string& name,
    const std::string& reply
)
{
    auto socket = co_await tcp::connect(endpoint);
    tls::stream secure(std::move(socket), config, tls::role::client);
    co_await secure.handshake(name);
    require(secure.ech_accepted(), "client failed to authenticate ECH");
    const auto request = "GET / HTTP/1.1\r\nHost: " + name + "\r\nConnection: close\r\n\r\n";
    co_await pace::write(secure, request);
    std::string response;
    std::array<std::byte, 4096> data{};
    while (const auto size = co_await secure.read_some(data))
    {
        require(response.size() < 4096, "ECH HTTP response length");
        response.append(reinterpret_cast<const char*>(data.data()), size);
    }
    require(response.starts_with("HTTP/1.1 200 ") && response.ends_with(reply), "ECH selected the wrong backend");
}
} // namespace

TEST_CASE("Gateway acceptance routes split ECH by inner SNI and retries through the outer backend")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0}), first(io, {"127.0.0.1", 0}), outer(io, {"127.0.0.1", 0});
            const tcp::listen_options trusted{.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1"}}};
            tcp::listener second(io, {"127.0.0.1", 0}, trusted);
            std::array<std::byte, 32> key{}, stale_key{};
            crypto::random_bytes(key);
            crypto::random_bytes(stale_key);
            const tls::ech_keys keys{std::make_shared<tls::ech_key>(7, "a.example", 64, key)};
            const tls::ech_keys stale{std::make_shared<tls::ech_key>(8, "a.example", 64, stale_key)};
            auto local = native_server("localhost");
            auto remote = native_server("b.example");
            auto fallback = native_server("a.example");
            local.ech_backend = remote.ech_backend = true;
            remote.groups = {crypto::named_group::p256};
            fallback.decryption_keys = keys;
            auto roots = std::make_shared<crypto::trust_store>(pace::crypto::trust_roots::none);
            roots->add_root(crypto::certificates_from_pem(fixture("ca.pem")).front());
            roots->add_root(crypto::certificates_from_pem(fixture("sni-ca.pem")).front());
            tls::config client;
            client.trust = roots;
            client.alpn = {"http/1.1"};
            client.ech_configs = tls::ech_config_list(keys);
            g::ech_frontend_options ech{
                keys,
                {{"LOCALHOST:443", first.local_endpoint()},
                 {"*.example", second.local_endpoint(), proxy_protocol::version::v2},
                 {"a.example", outer.local_endpoint()}}
            };
            g::gateway_options front{.ech = std::move(ech)};
            auto local_handler = h::make_handler([] { return h::text("local backend"); });
            auto remote_handler = h::make_handler(
                [&](const h::request& req)
                {
                    const auto metadata = req.connection ? req.connection->proxy_header : nullptr;
                    return metadata && metadata->format == proxy_protocol::version::v2 && metadata->source
                                   && metadata->source->address == "127.0.0.1" && metadata->destination
                                   && metadata->destination->port == edge.local_endpoint().port
                               ? h::text("remote backend")
                               : h::text("missing PROXY v2", 400);
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, local_handler, front); });
                    start(group, [&] { return g::serve_gateway(first, local_handler, {.tls = &local}); });
                    start(group, [&] { return g::serve_gateway(second, remote_handler, {.tls = &remote}); });
                    start(group, [&] { return g::serve_gateway(outer, local_handler, {.tls = &fallback}); });
                    const auto endpoint = edge.local_endpoint();
                    co_await ech_request(endpoint, client, "localhost", "local backend");
                    co_await ech_request(endpoint, client, "b.example", "remote backend");
                    client.ech_configs = tls::ech_config_list(stale);
                    try
                    {
                        co_await ech_request(endpoint, client, "b.example", "remote backend");
                        require(false, "stale ECH configuration was accepted");
                    }
                    catch (const tls::ech_retry_error& retry)
                    {
                        require(
                            retry.retry_configs() == tls::ech_config_list(keys),
                            "outer backend omitted retry configs"
                        );
                        client.ech_configs = retry.retry_configs();
                    }
                    co_await ech_request(endpoint, client, "b.example", "remote backend");
                    group.cancel();
                }
            );
        }
    );
}
#endif

namespace
{
task<void> echo_tunnel(h::request, h::body_reader&, h::body_writer& writer)
{
    auto stream = co_await writer.accept_tunnel();
    const auto request = co_await pace::read_exact(stream, 4);
    co_await pace::write(stream, request);
    co_await stream.shutdown_write();
}

template <class Stream>
task<void> exchange_tunnel(Stream& stream)
{
    co_await pace::write(stream, "ping");
    co_await stream.shutdown_write();
    require(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "ping", "CONNECT round trip");
    std::array<std::byte, 1> byte{};
    require(co_await stream.read_some(byte) == 0, "CONNECT half-close");
}

template <class Stream>
task<std::string> head_from(Stream& stream)
{
    std::string response;
    while (!response.ends_with("\r\n\r\n"))
    {
        require(response.size() < 4096, "CONNECT response headers exceed fixture limit");
        response += pace::as_string_view(co_await read_exact(stream, 1));
    }
    co_return response;
}
} // namespace

TEST_CASE("Gateway acceptance exposes classic and extended CONNECT as duplex streams")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener edge_h3(io, {"127.0.0.1", 0}, settings.server);
#endif
            h::router routes;
            routes.add("CONNECT", "/", echo_tunnel).add("CONNECT", "/echo", echo_tunnel);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, routes); });
                    auto tcp_h1 = co_await tcp::connect(edge.local_endpoint());
                    co_await pace::write(tcp_h1, "CONNECT localhost:443 HTTP/1.1\r\nHost: localhost:443\r\n\r\n");
                    const auto head = co_await head_from(tcp_h1);
                    require(head.starts_with("HTTP/1.1 200 "), "HTTP/1 CONNECT handshake");
                    co_await exchange_tunnel(tcp_h1);
#ifdef PACE_HAS_HTTP2
                    http2::connection two(co_await tcp::connect(edge.local_endpoint()), "localhost:443");
                    auto classic_h2 = co_await two.open_tunnel(
                        h::request{.method = "CONNECT", .target = "localhost:443", .version = {}, .body = {}}
                    );
                    co_await exchange_tunnel(classic_h2);
                    h::request extended{
                        .method = "CONNECT",
                        .target = "/echo",
                        .version = {},
                        .body = {},
                        .connect_protocol = "example"
                    };
                    auto extended_h2 = co_await two.open_tunnel(extended);
                    co_await exchange_tunnel(extended_h2);
#endif
#ifdef PACE_HAS_HTTP3
                    start(group, [&] { return http3::serve(edge_h3, routes); });
                    auto three = co_await h3_client(io, settings, edge_h3.local_endpoint().port, "localhost:443");
                    auto classic_h3 = co_await three.open_tunnel(
                        h::request{.method = "CONNECT", .target = "localhost:443", .version = {}, .body = {}}
                    );
                    co_await exchange_tunnel(classic_h3);
                    auto extended_h3 = co_await three.open_tunnel(
                        h::request{
                            .method = "CONNECT",
                            .target = "/echo",
                            .version = {},
                            .body = {},
                            .connect_protocol = "example"
                        }
                    );
                    co_await exchange_tunnel(extended_h3);
#endif
                    group.cancel();
                }
            );
        }
    );
}

#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_SOCKS5_GSSAPI)
TEST_CASE("Kerberos authenticates SOCKS5 CONNECT on the shared gateway port")
{
    if (!std::getenv("PACE_TEST_KERBEROS"))
    {
        MESSAGE("Skipping shared-port GSS-API. The test requires a Kerberos credential cache and keytab.");
        return;
    }
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            const proxy::authentication kerberos{
                proxy::gss_method{"socks@localhost", proxy::gss_protection::integrity}
            };
            bool authenticated = false;
            proxy::server_options socks;
            socks.authorize = [&](const proxy::access_request& req)
            {
                authenticated = req.user == "client@PACE.TEST";
                return proxy::access_decision{.allow = authenticated};
            };
            const auto handler = h::make_handler([] { return h::text("HTTP still works"); });
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, handler, {}, socks, kerberos); });
                    const auto endpoint = edge.local_endpoint();
                    const proxy::address edge_address{endpoint.address, endpoint.port};
                    const proxy::address destination{"127.0.0.1", origin.local_endpoint().port};
                    auto client = co_await proxy::open(edge_address, proxy::command::connect, destination, kerberos);
                    auto peer = co_await origin.accept();
                    co_await pace::write(peer, "gss");
                    require(
                        pace::as_string_view(co_await pace::read_exact(client.transport, 3)) == "gss" && authenticated,
                        "GSS-API CONNECT passed without the expected principal"
                    );
                    h1::connection http(co_await tcp::connect(endpoint));
                    const auto reply = co_await http.request(get("/", "localhost"));
                    require(reply.body == "HTTP still works", "Kerberos gateway lost HTTP ingress");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_HTTP3) && defined(PACE_HAS_TLS)
TEST_CASE("Gateway acceptance carries DNS and inner QUIC through CONNECT-UDP")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            namespace fixture = pace::test::connect_udp;
            const fixture::quic_configs settings;
            tcp::listener tcp_edge(io, {"127.0.0.1", 0});
            quic::listener quic_edge(io, {"127.0.0.1", 0}, settings.server);
            quic::listener origin(io, {"127.0.0.1", 0}, settings.server);
            auto tls = edge_tls();
#ifdef PACE_HAS_HTTP2
            tls.alpn = {"h2", "http/1.1"};
#else
            tls.alpn = {"http/1.1"};
#endif
            tls::config trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::load_verify_file(trust, ca_file());
            auto routes = fixture::loopback_routes();
            proxy::chain capsule({"https://u:p@" + authority(tcp_edge.local_endpoint().port)});
            proxy::chain datagram({"masque://u:p@" + authority(quic_edge.local_endpoint().port)});
            capsule.connect_udp_path = datagram.connect_udp_path = "/udp/{target_port}/{target_host}/";
            capsule.trust = &trust;
            datagram.quic_trust = &settings.client;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(tcp_edge, routes, {.tls = &tls}); });
                    start(group, [&] { return http3::serve(quic_edge, routes); });
                    co_await fixture::exercise_udp(capsule, false);
                    co_await fixture::exercise_udp(datagram, true);
                    // An idle gap at the origin can exceed the separate 200 ms expiry test.
                    co_await fixture::exercise_inner_quic(group, origin, settings.client, datagram, 500ms);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_WEBSOCKET)
TEST_CASE("Gateway falls back to HTTP/1 Upgrade when the upstream omits extended CONNECT")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            namespace ws = pace::websocket;
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router routes;
            routes.mount("/", g::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            auto probe = co_await origin.accept();
                            constexpr std::string_view preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
                            require(
                                pace::as_string_view(co_await probe.read_exact(preface.size())) == preface,
                                "upstream did not start HTTP/2"
                            );
                            // Empty SETTINGS does not offer extended CONNECT.
                            constexpr std::array bytes{
                                std::byte{0},
                                std::byte{0},
                                std::byte{0},
                                std::byte{4},
                                std::byte{0},
                                std::byte{0},
                                std::byte{0},
                                std::byte{0},
                                std::byte{0}
                            };
                            co_await probe.write_all(bytes);
                            ws::stream legacy(co_await origin.accept(), ws::role::server);
                            const auto upgrade = co_await legacy.accept();
                            require(upgrade.target == "/", "HTTP/1 fallback lost the target");
                            auto payload = co_await legacy.receive();
                            require(
                                payload && std::get<std::string>(payload->payload) == "fallback",
                                "HTTP/1 fallback lost the frame"
                            );
                            co_await legacy.send_text(std::get<std::string>(payload->payload));
                            (void)co_await legacy.receive();
                        }
                    );
                    start(group, [&] { return g::serve_gateway(edge, routes); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "localhost");
                    co_await ws::connect(
                        client,
                        "/",
                        [](ws::tunneled_stream& socket) -> task<void>
                        {
                            co_await socket.send_text("fallback");
                            const auto echoed = co_await socket.receive();
                            require(
                                echoed && std::get<std::string>(echoed->payload) == "fallback",
                                "fallback echo failed"
                            );
                            (void)co_await socket.close_gracefully();
                        }
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("Gateway translates chunked HTTP/1 bodies and trailers to and from HTTP/3")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            const h3_tls settings;
            tcp::listener edge(io, {"127.0.0.1", 0});
            quic::listener origin(io, {"127.0.0.1", 0}, settings.server);
            h::router gateway, upstream;
            gateway.mount("/", g::reverse_proxy("/", {origin_url("h3", origin.local_endpoint().port)}, trusting_ca()));
            upstream.post(
                "/",
                [](h::request, h::body_reader& in, h::body_writer& out) -> task<void>
                {
                    h::response head;
                    co_await out.start(std::move(head));
                    for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                    {
                        co_await out.write(chunk);
                    }
                    require(in.trailers().get("Upload-Status") == "done", "HTTP/3 upstream lost request trailers");
                    h::header_map trailers{{"Reply-Status", "done"}};
                    co_await out.finish(std::move(trailers));
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    start(group, [&] { return http3::serve(origin, upstream); });
                    h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    h::request req{
                        .method = "POST",
                        .target = "/",
                        .version = "HTTP/1.1",
                        .headers = {{"Host", "localhost"}},
                        .body = "request body",
                        .trailers = {{"Upload-Status", "done"}},
                        .chunked = true
                    };
                    const auto reply = co_await client.request(std::move(req));
                    require(
                        reply.body == "request body" && reply.trailers.get("Reply-Status") == "done",
                        "HTTP/1 client lost chunked response data or trailers"
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

namespace
{
#if defined(PACE_HAS_HTTP2)
std::string h2_frame(unsigned type, unsigned flags, unsigned id, std::string_view payload)
{
    const auto size = payload.size();
    const char encoded[] = {
        static_cast<char>(size >> 16),
        static_cast<char>(size >> 8),
        static_cast<char>(size),
        static_cast<char>(type),
        static_cast<char>(flags),
        0,
        0,
        0,
        static_cast<char>(id)
    };
    return std::string(encoded, sizeof(encoded)).append(payload);
}

task<unsigned> read_h2_request(tcp::stream& origin, bool require_end = false)
{
    for (;;)
    {
        const auto frame = co_await origin.read_exact(9);
        const auto size = (std::size_t{static_cast<unsigned char>(frame[0])} << 16)
                          | (std::size_t{static_cast<unsigned char>(frame[1])} << 8)
                          | static_cast<unsigned char>(frame[2]);
        if (size)
        {
            (void)co_await origin.read_exact(size);
        }
        if (frame[3] == std::byte{1})
        {
            if (require_end)
            {
                require((frame[4] & std::byte{1}) != std::byte{}, "missing END_STREAM on Trailers-Only HEADERS");
            }
            co_return static_cast<unsigned char>(frame.back());
        }
    }
}
#endif

template <class Stream>
task<void> stopped_upload(Stream& downstream)
{
    co_await write(downstream, "POST / HTTP/1.1\r\nHost: gateway\r\nContent-Length: 100000\r\n\r\nprefix");
    const auto metadata = co_await head_from(downstream);
    require(metadata.starts_with("HTTP/1.1 413"), "expected upstream 413");
    constexpr std::string_view expected = "4\r\nstop\r\n0\r\nx-end: done\r\n\r\n";
    require(
        pace::as_string_view(co_await read_exact(downstream, expected.size())) == expected,
        "incomplete early response"
    );
    std::array<std::byte, 1> byte{};
    require(co_await downstream.read_some(byte) == 0, "connection with unread input remained open");
}
} // namespace

#if defined(PACE_HAS_HTTP2)
TEST_CASE("Gateway preserves gRPC Trailers-Only errors in one HTTP/2 HEADERS block")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router backend;
            backend.get(
                "/",
                []
                {
                    h::response denied;
                    denied.content_type = "application/grpc";
                    denied.headers = {{"grpc-status", "7"}, {"grpc-message", "denied %25 test"}, {"x-denied", "true"}};
                    return denied;
                }
            );
            g::reverse_proxy proxy("/", {origin_url("h2c", origin.local_endpoint().port)}, {.strip_prefix = false});
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http2::serve(origin, backend); });
                    start(group, [&] { return http2::serve(edge, proxy.as_handler()); });
                    auto peer = co_await tcp::connect(edge.local_endpoint());
                    const auto request = std::string("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") + h2_frame(4, 0, 0, {})
                                         + h2_frame(1, 5, 1, "\x82\x86\x84\x01\x09localhost");
                    co_await write(peer, request);
                    require(co_await read_h2_request(peer, true) == 1, "missing response");
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "localhost");
                    const auto result = co_await client.request(get());
                    require(
                        result.header("grpc-status") == "7" && result.header("grpc-message") == "denied %25 test"
                            && result.header("x-denied") == "true" && result.body.empty(),
                        "lost gRPC metadata"
                    );
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Gateway completes a 413 after HTTP/2 NO_ERROR stops an HTTPS upload")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            g::gateway_options options;
#ifdef PACE_HAS_TLS
            const auto secure = edge_tls();
            options.tls = &secure;
            tls::config trust;
            pace::tls::load_verify_file(trust, ca_file());
#endif
            const auto gateway = g::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}).as_handler();
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, gateway, options); });
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            auto peer = co_await origin.accept();
                            (void)co_await peer.read_exact(24);
                            co_await write(peer, h2_frame(4, 0, 0, {}));
                            const auto id = co_await read_h2_request(peer);
                            // Wait until the gateway's upload pump parks on another downstream read.
                            co_await io.sleep_for(30ms);
                            auto reply = h2_frame(
                                1,
                                4,
                                id,
                                "\x08\x03"
                                "413"
                            );
                            reply += h2_frame(0, 0, id, "stop");
                            reply += h2_frame(
                                1,
                                5,
                                id,
                                std::string_view(
                                    "\x00\x05"
                                    "x-end\x04"
                                    "done",
                                    12
                                )
                            );
                            reply += h2_frame(3, 0, id, std::string(4, '\0'));
                            co_await write(peer, reply);
                            co_await io.sleep_for(5s);
                        }
                    );
                    auto socket = co_await tcp::connect(edge.local_endpoint());
#ifdef PACE_HAS_TLS
                    tls::stream downstream(std::move(socket), trust, pace::tls::role::client);
                    co_await downstream.handshake("localhost");
#else
                    auto& downstream = socket;
#endif
                    co_await with_deadline(deadline::after(3s), stopped_upload(downstream));
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Gateway keeps an HTTP/2 origin after a reset before response headers")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            const auto gateway =
                g::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}, {.fail_timeout = 5s})
                    .as_handler();
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            auto peer = co_await origin.accept();
                            (void)co_await peer.read_exact(24);
                            co_await write(peer, h2_frame(4, 0, 0, {}));
                            const auto failed = co_await read_h2_request(peer);
                            co_await write(peer, h2_frame(3, 0, failed, std::string_view("\0\0\0\x08", 4)));
                            const auto healthy = co_await read_h2_request(peer);
                            co_await write(peer, h2_frame(1, 4, healthy, "\x88") + h2_frame(0, 1, healthy, "healthy"));
                            co_await io.sleep_for(5s);
                        }
                    );
                    h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    const auto first = co_await with_deadline(deadline::after(2s), client.request(get("/", "gateway")));
                    require(first.status == 502, "stream reset should give 502");
                    const auto second =
                        co_await with_deadline(deadline::after(2s), client.request(get("/", "gateway")));
                    require(
                        second.body == "healthy",
                        "stream reset cooled down the origin or discarded the connection"
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("Gateway completes a 413 after HTTP/3 STOP_SENDING stops an upload")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            const h3_tls settings;
            quic::listener origin(io, {"127.0.0.1", 0}, settings.server);
            tcp::listener edge(io, {"127.0.0.1", 0});
            auto gateway =
                g::reverse_proxy("/", {origin_url("h3", origin.local_endpoint().port)}, trusting_ca()).as_handler();
            h::router upstream;
            upstream.post(
                "/",
                [&](h::request, h::body_reader& input, h::body_writer& output) -> task<void>
                {
                    require(co_await input.read() == "prefix", "upload never reached origin");
                    co_await io.sleep_for(30ms);
                    h::response head{.status = 413, .body = {}};
                    co_await output.start(std::move(head));
                    co_await output.write("stop");
                    h::header_map fields{{"x-end", "done"}};
                    co_await output.finish(std::move(fields));
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http3::serve(origin, upstream); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    auto downstream = co_await tcp::connect(edge.local_endpoint());
                    co_await with_deadline(deadline::after(3s), stopped_upload(downstream));
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP2
namespace
{
h::request extended_connect()
{
    auto req = get("/socket");
    req.method = "CONNECT";
    req.connect_protocol = "echo";
    return req;
}
} // namespace

TEST_CASE("Gateway tries the next origin while a tunnel occupies the first origin's only stream")
{
    for (const std::size_t slots : {1U, 2U})
    {
        CAPTURE(slots);
        pace::run(
            [&](io_context& io) -> task<void>
            {
                tcp::listener first(io, {"127.0.0.1", 0}), second(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
                const auto gateway =
                    g::reverse_proxy(
                        "/",
                        {origin_url("h2c", first.local_endpoint().port),
                         origin_url("http", second.local_endpoint().port)},
                        {.balance = g::load_balance::least_connections, .max_connections = 1, .max_idle_connections = 1}
                    )
                        .as_handler();
                h::router tunnel_origin;
                tunnel_origin.add("CONNECT", "/socket", echo_tunnel);
                tunnel_origin.get("/", [] { return h::text("busy origin"); });
                const auto available = h::make_handler([] { return h::text("available origin"); });
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        start(
                            group,
                            [&]
                            {
                                return http2::serve(
                                    first,
                                    tunnel_origin,
                                    {.bounds = {.max_concurrent_streams = slots}}
                                );
                            }
                        );
                        start(group, [&] { return h1::serve(second, available); });
                        start(group, [&] { return g::serve_gateway(edge, gateway); });
                        http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                        auto open = client.open_tunnel(extended_connect());
                        auto tunnel = co_await with_deadline(deadline::after(2s), std::move(open));
                        for (int call = 0; call < 2; ++call)
                        {
                            const auto result = co_await with_deadline(deadline::after(2s), client.request(get()));
                            require(result.body == "available origin", "gateway selected the saturated origin");
                        }
                        co_await exchange_tunnel(tunnel);
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_HTTP3)
TEST_CASE("Gateway waits on HTTP/3 MAX_STREAMS when a session has no credit")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            h3_tls settings;
            quic::listener origin(io, {"127.0.0.1", 0}, settings.server);
            quic::detail::driver::limit_initial_streams(origin, 1, 3);
            tcp::listener edge(io, {"127.0.0.1", 0});
            const auto gateway = g::reverse_proxy(
                                     "/",
                                     {origin_url("h3", origin.local_endpoint().port)},
                                     trusting_ca({.max_connections = 1, .max_idle_connections = 1})
            )
                                     .as_handler();
            h::router upstream;
            std::shared_ptr<const h::connection_info> first_session;
            upstream.add(
                "CONNECT",
                "/socket",
                [&](h::request req, h::body_reader& input, h::body_writer& output) -> task<void>
                {
                    first_session = req.connection;
                    co_await echo_tunnel(std::move(req), input, output);
                }
            );
            upstream.get(
                "/",
                [&](const h::request& req) { return h::text(first_session == req.connection ? "reused" : "redialed"); }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http3::serve(origin, upstream); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                    auto open = client.open_tunnel(extended_connect());
                    auto tunnel = co_await with_deadline(deadline::after(2s), std::move(open));
                    auto request = group.spawn(
                        [&]() -> task<h::response>
                        { co_return co_await with_deadline(deadline::after(2s), client.request(get())); }
                    );
                    co_await io.sleep_for(60ms);
                    co_await exchange_tunnel(tunnel);
                    require(
                        (co_await std::move(request)).body == "reused",
                        "gateway did not wait for a reusable session's credit"
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_HTTP3)
TEST_CASE("Gateway waits for HTTP/3 stream credit rather than fall back to a cooling upstream")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            h3_tls settings;
            quic::listener origin(io, {"127.0.0.1", 0}, settings.server);
            quic::detail::driver::limit_initial_streams(origin, 1, 3);
            tcp::listener edge(io, {"127.0.0.1", 0});
            // A port nothing listens on: the first request fails there and starts its cooldown.
            std::uint16_t dead = 0;
            {
                const tcp::listener closed(io, {"127.0.0.1", 0});
                dead = closed.local_endpoint().port;
            }
            const auto gateway = g::reverse_proxy(
                                     "/",
                                     {origin_url("http", dead), origin_url("h3", origin.local_endpoint().port)},
                                     trusting_ca({.max_connections = 1, .max_idle_connections = 1, .fail_timeout = 30s})
            )
                                     .as_handler();
            h::router upstream;
            upstream.add("CONNECT", "/socket", echo_tunnel);
            upstream.get("/", [] { return h::text("healthy origin"); });
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http3::serve(origin, upstream); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                    // Windows retries a refused loopback connection for about two seconds before it reports it.
                    const auto refused = co_await with_deadline(deadline::after(10s), client.request(get()));
                    require(refused.status == 502, "the dead upstream failed the first request");
                    // The tunnel takes the healthy session's only stream.
                    auto open = client.open_tunnel(extended_connect());
                    auto tunnel = co_await with_deadline(deadline::after(2s), std::move(open));
                    auto request = group.spawn(
                        [&]() -> task<h::response>
                        { co_return co_await with_deadline(deadline::after(2s), client.request(get())); }
                    );
                    co_await io.sleep_for(60ms);
                    co_await exchange_tunnel(tunnel);
                    require(
                        (co_await std::move(request)).body == "healthy origin",
                        "gateway sent the request to the cooling upstream instead of waiting for credit"
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("Gateway forwards Early Hints and preserves bodyless response metadata across HTTP versions")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener h1(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP2
            tcp::listener h2(io, {"127.0.0.1", 0});
#endif
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
            quic::listener edge_h3(io, {"127.0.0.1", 0}, settings.server);
#endif
            constexpr std::string_view link = "</asset>; rel=preload";
            constexpr auto representation_size = std::uint64_t{5} * 1024 * 1024 * 1024;
            h::router upstream, gateway;
            upstream.get(
                "/hints",
                [&](h::request, h::body_reader&, h::body_writer& output) -> task<void>
                {
                    h::response
                        hint{.status = 103, .body = {}, .content_type = {}, .headers = {{"link", std::string(link)}}};
                    co_await output.inform(hint);
                    co_await io.sleep_for(5ms);
                    co_await output.inform(hint);
                    h::response head{.status = 304, .body = {}, .representation_length = representation_size};
                    co_await output.start(std::move(head), 0);
                }
            );
            upstream.get(
                "/head",
                [=] { return h::response{.body = {}, .representation_length = representation_size}; }
            );
            upstream.get("/empty", [] { return h::response{.status = 204, .body = {}}; });
            const auto opts = trusting_ca({.max_response_bytes = 1});
            std::vector<std::string> prefixes{"/h1"};
            gateway.mount("/h1", g::reverse_proxy("/h1", {origin_url("http", h1.local_endpoint().port)}, opts));
#ifdef PACE_HAS_HTTP2
            prefixes.emplace_back("/h2");
            gateway.mount("/h2", g::reverse_proxy("/h2", {origin_url("h2c", h2.local_endpoint().port)}, opts));
#endif
#ifdef PACE_HAS_HTTP3
            prefixes.emplace_back("/h3");
            gateway.mount("/h3", g::reverse_proxy("/h3", {origin_url("h3", h3.local_endpoint().port)}, opts));
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h1::serve(h1, upstream); });
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
#ifdef PACE_HAS_HTTP2
                    start(group, [&] { return http2::serve(h2, upstream); });
                    http2::connection client_h2(co_await tcp::connect(edge.local_endpoint()), "gateway");
#endif
#ifdef PACE_HAS_HTTP3
                    start(group, [&] { return http3::serve(h3, upstream); });
                    start(group, [&] { return http3::serve(edge_h3, gateway); });
                    auto client_h3 = co_await h3_client(io, settings, edge_h3.local_endpoint().port, "gateway");
#endif
                    h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    for (const auto& prefix : prefixes)
                    {
                        std::size_t hints = 0;
                        h::response_head_handler receive = [&](const h::response& interim) -> task<void>
                        {
                            require(interim.status == 103 && interim.header("link") == link, "altered early hints");
                            ++hints;
                            co_return;
                        };
                        auto check = [&](const h::response& reply)
                        {
                            require(hints == 2, "missing or unordered informational heads");
                            require(
                                reply.status == 304 && reply.body.empty()
                                    && reply.header("content-length") == std::to_string(representation_size),
                                "304 lost its representation length"
                            );
                            hints = 0;
                        };
                        check(co_await client.request(get(prefix + "/hints", "gateway"), receive));
#ifdef PACE_HAS_HTTP2
                        http::request_stream hear_h2{{}, {}, {}, {}, receive};
                        check(co_await client_h2.request(get(prefix + "/hints"), std::move(hear_h2)));
#endif
#ifdef PACE_HAS_HTTP3
                        http::request_stream hear_h3{{}, {}, {}, {}, receive};
                        check(co_await client_h3.request(get(prefix + "/hints"), std::move(hear_h3)));
#endif
                        auto head = get(prefix + "/head", "gateway");
                        head.method = "HEAD";
                        const auto metadata = co_await client.request(std::move(head));
                        require(
                            metadata.status == 200 && metadata.representation_length == representation_size,
                            "HEAD lost its representation length"
                        );
                        const auto empty = co_await client.request(get(prefix + "/empty", "gateway"));
                        require(
                            empty.status == 204 && empty.body.empty() && empty.header("content-length").empty(),
                            "204 acquired body framing"
                        );
                    }
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_HTTP2
TEST_CASE("Gateway forwards extended CONNECT rejection bodies and trailers")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener h2(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
#endif
            h::router upstream, gateway;
            constexpr std::string_view rejection = R"({"error":"denied"})";
            upstream.add(
                "CONNECT",
                "/socket",
                [=](h::request, h::body_reader&, h::body_writer& output) -> task<void>
                {
                    h::response head{.status = 403, .body = {}, .content_type = "application/json"};
                    co_await output.start(std::move(head));
                    co_await output.write(rejection);
                    h::header_map trailers{{"x-reason", "policy"}};
                    co_await output.finish(std::move(trailers));
                }
            );
            std::vector<std::string> paths{"/h2/socket"};
            const auto options = trusting_ca();
            gateway.mount("/h2", g::reverse_proxy("/h2", {origin_url("h2c", h2.local_endpoint().port)}, options));
#ifdef PACE_HAS_HTTP3
            paths.emplace_back("/h3/socket");
            gateway.mount("/h3", g::reverse_proxy("/h3", {origin_url("h3", h3.local_endpoint().port)}, options));
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http2::serve(h2, upstream); });
#ifdef PACE_HAS_HTTP3
                    start(group, [&] { return http3::serve(h3, upstream); });
#endif
                    start(group, [&] { return g::serve_gateway(edge, gateway); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                    for (const auto& path : paths)
                    {
                        std::string body;
                        http::request_stream stream{
                            {},
                            [&](const h::response& head, h::body_reader& input) -> task<void>
                            {
                                require(
                                    head.status == 403 && head.content_type == "application/json",
                                    "rejection head"
                                );
                                for (auto chunk = co_await input.read(); !chunk.empty(); chunk = co_await input.read())
                                {
                                    body += chunk;
                                }
                            },
                            {}
                        };
                        auto req = extended_connect();
                        req.target = path;
                        auto exchange = client.request(std::move(req), std::move(stream));
                        const auto result = co_await with_deadline(deadline::after(3s), std::move(exchange));
                        require(
                            body == rejection && result.trailers.get("x-reason") == "policy",
                            "rejection body and trailers"
                        );
                    }
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
TEST_CASE("Gateway response limit does not cap buffered uploads")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            constexpr std::size_t body_limit = 3 * 1024 * 1024;
#ifdef PACE_HAS_HTTP2
            tcp::listener h2(io, {"127.0.0.1", 0});
#endif
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
#endif
            const auto upstream =
                h::make_handler([](h::request req) { return h::text(std::to_string(req.body.size())); });
            const auto opts = trusting_ca({.max_response_bytes = 1024 * 1024});
            h::router gateway;
            std::vector<std::string> paths;
            auto mount = [&](std::string prefix, std::string origin)
            {
                paths.push_back(prefix);
                auto proxy = g::reverse_proxy(prefix, {std::move(origin)}, opts);
                gateway.mount(prefix, [proxy = std::move(proxy)](h::request req) { return proxy(std::move(req)); });
            };
#ifdef PACE_HAS_HTTP2
            mount("/h2", origin_url("h2c", h2.local_endpoint().port));
#endif
#ifdef PACE_HAS_HTTP3
            mount("/h3", origin_url("h3", h3.local_endpoint().port));
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
#ifdef PACE_HAS_HTTP2
                    start(
                        group,
                        [&] { return http2::serve(h2, upstream, {.bounds = {.max_body_bytes = body_limit}}); }
                    );
#endif
#ifdef PACE_HAS_HTTP3
                    start(
                        group,
                        [&] { return http3::serve(h3, upstream, {.bounds = {.max_body_bytes = body_limit}}); }
                    );
#endif
                    start(group, [&] { return h1::serve(edge, gateway, {.bounds = {.max_body_bytes = body_limit}}); });
                    h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    for (const auto& path : paths)
                    {
                        auto req = get(path, "gateway");
                        req.method = "POST";
                        req.body.assign(2 * 1024 * 1024, 'x');
                        auto send = client.request(std::move(req));
                        const auto reply = co_await with_deadline(deadline::after(5s), std::move(send));
                        require(reply.status == 200 && reply.body == "2097152", "response limit capped the upload");
                    }
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_TLS
TEST_CASE("Gateway times out a silent outer-name ECH backend")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0}), outer(io, {"127.0.0.1", 0});
            std::array<std::byte, 32> key{};
            crypto::random_bytes(key);
            g::ech_frontend_options ech{
                {std::make_shared<tls::ech_key>(7, "localhost", 64, key)},
                {{"localhost", outer.local_endpoint()}}
            };
            const g::gateway_options options{.accept_timeout = 150ms, .ech = std::move(ech)};
            const auto answer = h::make_handler([] { return h::text("unused"); });
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return g::serve_gateway(edge, answer, options); });
                    start(
                        group,
                        [&]() -> task<void>
                        {
                            auto backend = co_await outer.accept();
                            auto hello = co_await tls::inspect_client_hello(backend);
                            require(
                                hello.hello().server_name == "localhost",
                                "the backend did not receive ClientHello"
                            );
                            std::array<std::byte, 1> byte{};
                            require(co_await backend.read_some(byte) == 0, "the edge left its outer connection open");
                        }
                    );
                    auto socket = co_await tcp::connect(edge.local_endpoint());
                    tls::stream client(std::move(socket), {}, tls::role::client);
                    bool closed = false;
                    try
                    {
                        co_await with_deadline(deadline::after(2s), client.handshake("localhost"));
                    }
                    catch (const std::system_error& error)
                    {
                        closed = error.code() == std::errc::protocol_error;
                    }
                    require(closed, "the edge did not close the silent TLS handshake");
                    edge.close();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP2
TEST_CASE("Gateway bounds idle and continuously active streams after the response head")
{
    enum class scenario
    {
        idle,
        lifetime,
        renewed
    };
    for (const auto mode : {scenario::idle, scenario::lifetime, scenario::renewed})
    {
        CAPTURE(static_cast<int>(mode));
        pace::run(
            [&](io_context& io) -> task<void>
            {
                tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
                h::router upstream;
                upstream.get(
                    "/",
                    [&](h::request, h::body_reader&, h::body_writer& output) -> task<void>
                    {
                        co_await output.start({});
                        for (int i = 0; i < 50; ++i)
                        {
                            co_await output.write("x");
                            // Make progress beyond the first idle check, then stall.
                            const bool stall = mode == scenario::idle || (mode == scenario::renewed && i == 6);
                            co_await io.sleep_for(stall ? 1500ms : (mode == scenario::renewed ? 50ms : 15ms));
                        }
                    }
                );
                g::reverse_proxy_options options;
                if (mode != scenario::lifetime)
                {
                    options.stream_idle_timeout = mode == scenario::renewed ? 200ms : 80ms;
                }
                else
                {
                    options.stream_timeout = 80ms;
                }
                const auto gateway =
                    g::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}, options).as_handler();
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        start(group, [&] { return http2::serve(origin, upstream); });
                        start(group, [&] { return g::serve_gateway(edge, gateway); });
                        http2::connection client(co_await tcp::connect(edge.local_endpoint()), "gateway");
                        std::size_t bytes = 0;
                        http::request_stream read{
                            {},
                            [&](const h::response&, h::body_reader& input) -> task<void>
                            {
                                for (auto chunk = co_await input.read(); !chunk.empty(); chunk = co_await input.read())
                                {
                                    bytes += chunk.size();
                                }
                            },
                            {}
                        };
                        auto request = client.request(get(), std::move(read));
                        bool interrupted = false;
                        try
                        {
                            (void)co_await with_deadline(deadline::after(1s), std::move(request));
                        }
                        catch (const h::protocol_error&)
                        {
                            interrupted = true;
                        }
                        require(interrupted && bytes > 0 && bytes < 50, "stream ignored its post-head deadline");
                        if (mode == scenario::renewed)
                        {
                            require(bytes == 7, "progress must extend the idle deadline before the final stall");
                        }
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif
