#include <pace/pace.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "support/pace_test.hpp"
#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_HTTP3) && defined(PACE_HAS_TLS)
#include "support/connect_udp.hpp"
#endif

#include <array>
#include <cstdlib>
#include <fstream>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using test::require;
namespace h = pace::http;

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

[[maybe_unused]] std::string ca_file()
{
    return (test::certificates() / "ca.pem").string();
}

#ifdef PACE_HAS_TLS
tls::context edge_tls()
{
    tls::context result(tls::role::server);
    const auto certs = test::certificates();
    result.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
    return result;
}
#endif

#ifdef PACE_HAS_HTTP3
struct h3_tls
{
    quic::context server{quic::role::server}, client;

    h3_tls()
    {
        const auto certs = test::certificates();
        server.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
        server.set_alpn_protocols({"h3"});
        client.load_verify_file(ca_file());
        client.set_alpn_protocols({"h3"});
    }
};

task<http3::connection> h3_client(io_context& io, const h3_tls& settings, std::uint16_t port, std::string host)
{
    auto transport = co_await quic::connect(io, settings.client, {"127.0.0.1", port}, "127.0.0.1");
    co_return http3::connection(std::move(transport), std::move(host));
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
            tls.set_alpn_protocols({"http/1.1", "h2"});
#endif
#endif
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
            quic::listener edge_quic(io, {"127.0.0.1", 0}, settings.server);
            tcp::listener edge(io, {"127.0.0.1", edge_quic.local_endpoint().port});
#else
            tcp::listener edge(io, {"127.0.0.1", 0});
#endif
            [[maybe_unused]] const h::proxy_options options{.upstream_ca_file = ca_file()};
            h::router first, second, gateway;
            first.mount("/", h::reverse_proxy("/", {origin_url("http", h1.local_endpoint().port)}));
#ifdef PACE_HAS_HTTP2
            second.mount("/clear", h::reverse_proxy("/clear", {origin_url("h2c", h2.local_endpoint().port)}, options));
#ifdef PACE_HAS_TLS
            second.mount("/tls", h::reverse_proxy("/tls", {origin_url("h2", h2_tls.local_endpoint().port)}, options));
#endif
#endif
#ifdef PACE_HAS_HTTP3
            second.mount("/quic", h::reverse_proxy("/quic", {origin_url("h3", h3.local_endpoint().port)}, options));
#endif
            second.get("/", [] { return h::text("second host"); });
            gateway.host("one.example", first).host("two.example", second);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h::serve(h1, identify("one", h1.local_endpoint().port)); });
#ifdef PACE_HAS_HTTP2
                    start(group, [&] { return http2::serve(h2, identify("two", h2.local_endpoint().port)); });
#ifdef PACE_HAS_TLS
                    start(
                        group,
                        [&]
                        {
                            return h::serve_gateway(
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
                    start(group, [&] { return h::serve_gateway(edge, gateway); });
                    auto tls_without_config = co_await tcp::connect(edge.local_endpoint());
                    const std::array hello{std::byte{22}};
                    co_await tls_without_config.write_all(hello);
                    std::array<std::byte, 1> eof{};
                    require(co_await tls_without_config.read_some(eof) == 0, "gateway accepted TLS without a context");
                    h::connection_client client(co_await tcp::connect(edge.local_endpoint()));
                    co_await check_matrix_response(
                        co_await client.send(get("/a?x=y", "one.example")),
                        "one HTTP/1.1 /a?x=y"
                    );
                    co_await check_matrix_response(co_await client.send(get("/", "two.example")), "second host");
#ifdef PACE_HAS_HTTP2
                    co_await check_matrix_response(
                        co_await client.send(get("/clear/a?x=y", "two.example")),
                        "two HTTP/2 /a?x=y"
                    );
#ifdef PACE_HAS_TLS
                    co_await check_matrix_response(
                        co_await client.send(get("/tls/a?x=y", "two.example")),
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
                    co_await check_matrix_response(co_await client.send(get("/quic/", "two.example")), "two HTTP/3 /");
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
TEST_CASE("Gateway pools HTTP/2 streams within the peer limit and replaces a GOAWAY connection")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router gateway;
            gateway.mount("/", h::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}));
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
                                    { return http2::serve_connection(std::move(socket), answer, upstream); }
                                );
                            }
                        }
                    );
                    start(group, [&] { return h::serve_gateway(edge, gateway); });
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
                    received_trailers = in.trailers.get("upload-status") == "done";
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
            gateway.mount("/", h::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}));
            const http2::limits downstream{.max_body_bytes = 1, .initial_stream_receive_window = window};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return http2::serve(origin, upstream, downstream); });
                    start(group, [&] { return h::serve_gateway(edge, gateway, {.http2 = downstream}); });
                    http2::connection client(
                        co_await tcp::connect(edge.local_endpoint()),
                        "gateway.example",
                        downstream
                    );
                    channel<bool> started(io, 1);
                    std::size_t offered = 0;
                    std::string echoed;
                    http2::request_stream stream{
                        [&]() -> task<std::string>
                        {
                            if (offered == 0)
                            {
                                (void)co_await started.receive();
                            }
                            co_return offered++ < 16 ? frame : "";
                        },
                        [&](const h::response& head, h::body_reader& in) -> task<void>
                        {
                            require(head.status == 200 && head.content_type == "application/grpc", "RPC response head");
                            started.try_send(true);
                            for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                            {
                                require(chunk.size() <= window, "downstream client exceeded its flow-control window");
                                echoed += chunk;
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
                    const auto reply = co_await client.request(std::move(call), std::move(stream));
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
                    http2::request_stream reset{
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
        .tlvs = {{0xea, "edge"}}
    };
    const auto wire = encode(metadata);
    co_await socket.write_all(pace::as_bytes(wire));
    co_return socket;
}

task<proxy::connection> bind_socks(tcp::listener& edge, proxy::command command, proxy::address target)
{
    auto socket = co_await proxy_prefixed(edge);
    proxy::stream client(std::move(socket));
    const proxy::authentication auth{proxy::no_auth{}};
    (void)co_await auth.negotiate(client, proxy::side::client, {}, command);
    auto bound = co_await proxy::request_command(client, command, std::move(target));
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
            h::gateway_options gateway{.accept_timeout = 120ms};
#ifdef PACE_HAS_TLS
            auto secure = edge_tls();
            secure.set_alpn_protocols({"h2", "http/1.1"});
            gateway.tls = &secure;
            tls::context trust(tls::role::client, tls::trust_source::application);
            trust.load_verify_file(ca_file());
            trust.set_alpn_protocols({"http/1.1"});
#endif
            std::array<bool, 4> seen{};
            proxy::server_options socks{.upstream_proxy_protocol = proxy_protocol::version::v2};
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
                h::reverse_proxy(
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
                        start(group, [&] { return h::serve_gateway(edge, routes, gateway, socks); });
                        start(group, [&] { return h::serve_gateway(http_origin, h::make_handler(serve_http)); });
                        auto idle = co_await proxy_prefixed(edge);
                        stage = "HTTP/1";
                        h::connection_client h1(co_await proxy_prefixed(edge));
                        require((co_await h1.send(get("/", "localhost"))).body == "HTTP/1.1", "shared HTTP/1 listener");
                        const auto forwarded = co_await h1.send(get("/forward", "localhost"));
                        require(forwarded.body == upstream_version, "PROXY v2 round trip through reverse_proxy");
#ifdef PACE_HAS_HTTP2
                        stage = "HTTP/2";
                        http2::connection h2(co_await proxy_prefixed(edge), "localhost");
                        require((co_await h2.request(get())).body == "HTTP/2", "shared h2c listener");
#endif
#ifdef PACE_HAS_TLS
                        stage = "HTTPS";
                        tls::stream stream(co_await proxy_prefixed(edge), trust);
                        co_await stream.handshake("localhost");
                        h::secure_client https(std::move(stream));
                        require(
                            (co_await https.send(get("/", "localhost"))).body == "HTTP/1.1",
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
                        require(co_await pace::read_exact(connect.transport, 5) == "socks", "shared SOCKS5 CONNECT");

                        stage = "SOCKS BIND";
                        auto bound = co_await bind_socks(edge, proxy::command::bind, {"127.0.0.1", 0});
                        auto incoming = co_await tcp::connect({bound.bound.host, bound.bound.port});
                        const auto binding = co_await proxy::receive_reply(bound.transport);
                        require(binding.port == incoming.local_endpoint().port, "shared SOCKS5 BIND accepted endpoint");
                        co_await pace::write(incoming, "bind");
                        require(co_await pace::read_exact(bound.transport, 4) == "bind", "shared SOCKS5 BIND relay");

                        stage = "SOCKS UDP";
                        auto association = co_await proxy::udp_association::attach(
                            co_await bind_socks(edge, proxy::command::udp_associate, {})
                        );
                        const proxy::address target{"127.0.0.1", peer.local_endpoint().port};
                        (void)co_await association.send_to(pace::as_bytes("query"), target);
                        const auto datagram = co_await peer.receive();
                        require(datagram.data == "query", "shared SOCKS5 UDP request");
                        co_await peer.send("reply", datagram.sender);
                        const auto answer = co_await association.receive_from();
                        require(
                            answer.data == "reply" && seen[1] && seen[2] && seen[3],
                            "shared SOCKS5 commands bypassed the access policy"
                        );

                        stage = "classification timeout";
                        std::array<std::byte, 1> byte{};
                        const auto expired = co_await with_deadline(deadline::after(1s), idle.read_some(byte));
                        require(expired == 0, "Gateway did not close a connection waiting on its first byte");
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
            tcp::listener h1(io, {"127.0.0.1", 0}), h2(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router upstream, gateway;
            auto echo = [](auto& socket) -> task<void>
            {
                auto message = co_await socket.receive();
                require(message && message->data == "websocket", "upstream WebSocket did not receive the frame");
                co_await socket.send_text(message->data);
                (void)co_await socket.receive();
            };
            upstream.add("CONNECT", "/", ws::accept_http2(echo, {"chat"}));
            gateway.mount("/http1", h::reverse_proxy("/http1", {origin_url("http", h1.local_endpoint().port)}));
            gateway.mount("/http2", h::reverse_proxy("/http2", {origin_url("h2c", h2.local_endpoint().port)}));
#ifdef PACE_HAS_HTTP3
            const h3_tls settings;
            quic::listener h3(io, {"127.0.0.1", 0}, settings.server);
            quic::listener edge_h3(io, {"127.0.0.1", edge.local_endpoint().port}, settings.server);
            gateway.mount(
                "/http3",
                h::reverse_proxy(
                    "/http3",
                    {origin_url("h3", h3.local_endpoint().port)},
                    {.upstream_ca_file = ca_file()}
                )
            );
#endif
            const auto verify_echo = [](auto& socket) -> task<void>
            {
                co_await socket.send_text("websocket");
                const auto message = co_await socket.receive();
                require(message && message->data == "websocket", "WebSocket echo failed");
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
                    start(group, [&] { return h::serve_gateway(edge, gateway); });
#ifdef PACE_HAS_HTTP3
                    start(group, [&] { return http3::serve(h3, upstream); });
                    start(group, [&] { return http3::serve(edge_h3, gateway); });
#endif
                    auto tcp_h1 = co_await tcp::connect(edge.local_endpoint());
                    auto client_h1 = co_await ws::upgrade(std::move(tcp_h1), "localhost", "/http1");
                    co_await verify_echo(client_h1);
                    auto tcp_h2 = co_await tcp::connect(edge.local_endpoint());
                    http2::connection client_h2(std::move(tcp_h2), "localhost");
                    co_await ws::connect_http2(client_h2, "/http1", verify_echo);
                    const std::vector<std::string> protocols{"chat"};
                    co_await ws::connect_http2(client_h2, "/http2", verify_echo, protocols);
#ifdef PACE_HAS_HTTP3
                    auto client_h3 = co_await h3_client(io, settings, edge_h3.local_endpoint().port, "localhost");
                    co_await ws::connect_http3(client_h3, "/http1", verify_echo);
                    co_await ws::connect_http3(client_h3, "/http2", verify_echo, protocols);
                    co_await ws::connect_http3(client_h3, "/http3", verify_echo, protocols);
#endif
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_NATIVE_TLS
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
        crypto::bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size())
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
    auto secure = tls::native_stream<tcp::stream>::client(std::move(socket), config, name);
    co_await secure.handshake();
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
            std::array<std::uint8_t, 32> key{}, stale_key{};
            crypto::random_bytes(key);
            crypto::random_bytes(stale_key);
            const tls::ech_keys keys{std::make_shared<tls::ech_key>(7, "a.example", 64, key)};
            const tls::ech_keys stale{std::make_shared<tls::ech_key>(8, "a.example", 64, stale_key)};
            auto local = native_server("localhost");
            auto remote = native_server("b.example");
            auto fallback = native_server("a.example");
            local.ech_backend = remote.ech_backend = true;
            remote.key_exchange_group = crypto::group::p256;
            fallback.decryption_keys = keys;
            auto roots = std::make_shared<crypto::trust_store>(false);
            roots->add_root(crypto::certificates_from_pem(fixture("ca.pem")).front());
            roots->add_root(crypto::certificates_from_pem(fixture("sni-ca.pem")).front());
            tls::config client;
            client.trust = roots;
            client.alpn = {"http/1.1"};
            client.ech_configs = tls::ech_config_list(keys);
            h::ech_frontend_options ech{
                keys,
                {{"LOCALHOST:443", first.local_endpoint()},
                 {"*.example", second.local_endpoint(), proxy_protocol::version::v2},
                 {"a.example", outer.local_endpoint()}}
            };
            h::gateway_options front{.ech = std::move(ech)};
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
                    start(group, [&] { return h::serve_gateway(edge, local_handler, front); });
                    start(group, [&] { return h::serve_gateway(first, local_handler, {.native_tls = &local}); });
                    start(group, [&] { return h::serve_gateway(second, remote_handler, {.native_tls = &remote}); });
                    start(group, [&] { return h::serve_gateway(outer, local_handler, {.native_tls = &fallback}); });
                    const auto endpoint = edge.local_endpoint();
                    co_await ech_request(endpoint, client, "localhost", "local backend");
                    co_await ech_request(endpoint, client, "b.example", "remote backend");
                    client.ech_configs = tls::ech_config_list(stale);
                    try
                    {
                        co_await ech_request(endpoint, client, "b.example", "remote backend");
                        require(false, "stale ECH configuration was accepted");
                    }
                    catch (const tls::ech_retry& retry)
                    {
                        require(retry.configs() == tls::ech_config_list(keys), "outer backend omitted retry configs");
                        client.ech_configs = retry.configs();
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
    require(co_await pace::read_exact(stream, 4) == "ping", "CONNECT round trip");
    std::array<std::byte, 1> byte{};
    require(co_await stream.read_some(byte) == 0, "CONNECT half-close");
}

task<std::string> head_from(tcp::stream& stream)
{
    std::string response;
    while (!response.ends_with("\r\n\r\n"))
    {
        require(response.size() < 4096, "CONNECT response headers exceed fixture limit");
        response += co_await stream.read_exact(1);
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
                    start(group, [&] { return h::serve_gateway(edge, routes); });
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
            const proxy::authentication kerberos{proxy::gss_method{"socks@localhost", proxy::protection::integrity}};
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
                    start(group, [&] { return h::serve_gateway(edge, handler, {}, socks, kerberos); });
                    const auto endpoint = edge.local_endpoint();
                    const proxy::address edge_address{endpoint.address, endpoint.port};
                    const proxy::address destination{"127.0.0.1", origin.local_endpoint().port};
                    auto client = co_await proxy::open(edge_address, proxy::command::connect, destination, kerberos);
                    auto peer = co_await origin.accept();
                    co_await pace::write(peer, "gss");
                    require(
                        co_await pace::read_exact(client.transport, 3) == "gss" && authenticated,
                        "GSS-API CONNECT passed without the expected principal"
                    );
                    h::connection_client http(co_await tcp::connect(endpoint));
                    const auto reply = co_await http.send(get("/", "localhost"));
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
            tls.set_alpn_protocols({"h2", "http/1.1"});
#else
            tls.set_alpn_protocols({"http/1.1"});
#endif
            tls::context trust(tls::role::client, tls::trust_source::application);
            trust.load_verify_file(ca_file());
            h::router routes;
            routes.mount("/udp", proxy::connect_udp(fixture::loopback_policy()));
            proxy::chain capsule({"https://u:p@" + authority(tcp_edge.local_endpoint().port)});
            proxy::chain datagram({"masque://u:p@" + authority(quic_edge.local_endpoint().port)});
            capsule.connect_udp_path = datagram.connect_udp_path = "/udp/{target_port}/{target_host}/";
            capsule.trust = &trust;
            datagram.quic_trust = &settings.client;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h::serve_gateway(tcp_edge, routes, {.tls = &tls}); });
                    start(group, [&] { return http3::serve(quic_edge, routes); });
                    co_await fixture::exercise_udp(capsule, false);
                    co_await fixture::exercise_udp(datagram, true);
                    co_await fixture::exercise_inner_quic(group, origin, settings.client, datagram);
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
            routes.mount("/", h::reverse_proxy("/", {origin_url("h2c", origin.local_endpoint().port)}));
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
                                co_await probe.read_exact(preface.size()) == preface,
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
                            require(payload && payload->data == "fallback", "HTTP/1 fallback lost the frame");
                            co_await legacy.send_text(payload->data);
                            (void)co_await legacy.receive();
                        }
                    );
                    start(group, [&] { return h::serve_gateway(edge, routes); });
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "localhost");
                    co_await ws::connect_http2(
                        client,
                        "/",
                        [](ws::http2_stream& socket) -> task<void>
                        {
                            co_await socket.send_text("fallback");
                            const auto echoed = co_await socket.receive();
                            require(echoed && echoed->data == "fallback", "fallback echo failed");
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
            gateway.mount(
                "/",
                h::reverse_proxy("/", {origin_url("h3", origin.local_endpoint().port)}, {.upstream_ca_file = ca_file()})
            );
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
                    require(in.trailers.get("Upload-Status") == "done", "HTTP/3 upstream lost request trailers");
                    h::header_map trailers{{"Reply-Status", "done"}};
                    co_await out.finish(std::move(trailers));
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    start(group, [&] { return h::serve_gateway(edge, gateway); });
                    start(group, [&] { return http3::serve(origin, upstream); });
                    h::connection_client client(co_await tcp::connect(edge.local_endpoint()));
                    h::request req{
                        .method = "POST",
                        .target = "/",
                        .version = "HTTP/1.1",
                        .headers = {{"Host", "localhost"}},
                        .body = "request body",
                        .trailers = {{"Upload-Status", "done"}},
                        .chunked = true
                    };
                    const auto reply = co_await client.send(std::move(req));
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
