#include <pace/pace.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/url.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <cstdlib>
#include <string>
#include <utility>

namespace
{
using namespace std::chrono_literals;
using namespace pace;
using test::require;
namespace h = pace::http;

h::request get(std::string host = {})
{
    auto request = h::url_calls::get_request();
    request.target = "/";
    if (!host.empty())
    {
        request.headers.push_back({"Host", std::move(host)});
    }
    return request;
}

h::router reply_with(std::string body)
{
    h::router routes;
    routes.get("/", [value = std::move(body)] { return h::text(value); });
    return routes;
}

std::string url(const tcp::listener& listener, bool secure = false)
{
    return std::string(secure ? "https://" : "http://") + "127.0.0.1:" + std::to_string(listener.local_endpoint().port);
}

task<std::string> read_head(tcp::stream& socket)
{
    std::string head;
    while (!head.ends_with("\r\n\r\n"))
    {
        require(head.size() < 4096, "test HTTP response head limit");
        head += co_await socket.read_exact(1);
    }
    co_return head;
}

#ifdef PACE_HAS_TLS
tls::context server_config(std::string_view certificate = "localhost")
{
    const auto root = test::certificates();
    tls::context server(tls::role::server);
    server.use_certificate_chain(
        (root / (std::string(certificate) + ".pem")).string(),
        (root / (std::string(certificate) + "-key.pem")).string()
    );
    return server;
}

tls::context client_config(std::string_view ca = "ca.pem")
{
    tls::context trust(tls::role::client, tls::trust_source::application);
    trust.load_verify_file((test::certificates() / ca).string());
    return trust;
}
#endif
} // namespace

TEST_CASE("virtual hosts normalize authorities and select an isolated path table")
{
    pace::run(
        [](pace::io_context&) -> pace::task<void>
        {
            h::router routes;
            routes.host("*.example.com", reply_with("wildcard"))
                .host("*.x.example.com", reply_with("longest"))
                .host("a.x.example.com", reply_with("exact"))
                .host("a.x.example.com:80", reply_with("port"));
            require((co_await routes(get("A.X.Example.Com."))).body == "port", "unqualified default port");
            require((co_await routes(get("a.x.example.com:080"))).body == "port", "explicit default port");
            require((co_await routes(get("a.x.example.com:8080"))).body == "exact", "exact host");
            require((co_await routes(get("a.b.x.example.com"))).body == "longest", "deep longest wildcard");
            require((co_await routes(get("x.example.com"))).body == "wildcard", "wildcard apex rejected");
            require((co_await routes(get("example.com"))).status == 404, "unmatched cleartext host");
            require((co_await routes(get("a..example.com"))).status == 400, "invalid authority");
            require((co_await routes(get())).status == 400, "missing authority");
            auto secure = get("x.example.net");
            secure.connection = std::make_shared<h::connection_info>(h::connection_info{.secure = true});
            require((co_await routes(std::move(secure))).status == 421, "unmatched TLS host");
            auto copy = routes;
            copy.get("/", [] { return h::text("default"); });
            require((co_await copy(get("example.com"))).body == "default", "default host");
            auto missing_path = get("a.x.example.com");
            missing_path.target = "/else";
            copy.get("/else", [] { return h::text("unexpected"); });
            require((co_await copy(std::move(missing_path))).status == 404, "host path fell through");
            require((co_await routes(get("example.com"))).status == 404, "default registration changed a copy");
        }
    );
}

TEST_CASE("virtual hosts select different upstreams on one HTTP listener")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP2
            tcp::listener h2(io, {"127.0.0.1", 0});
#endif
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h::serve(a, reply_with("one")));
                    (void)group.spawn(h::serve(b, reply_with("two")));
                    h::router first, second, routes;
                    first.mount("/", h::reverse_proxy("/", {url(a)}));
                    second.mount("/", h::reverse_proxy("/", {url(b)}));
                    routes.host("one.example", first).host("two.example", second);
                    (void)group.spawn(h::serve(edge, routes));
                    {
                        h::connection_client client(co_await tcp::connect(edge.local_endpoint()));
                        require((co_await client.send(get("one.example"))).body == "one", "first HTTP/1 host");
                        require((co_await client.send(get("two.example"))).body == "two", "second HTTP/1 host");
                    }
#ifdef PACE_HAS_HTTP2
                    (void)group.spawn(http2::serve(h2, routes));
                    for (const auto& [host, body] :
                         std::array{std::pair{"one.example", "one"}, std::pair{"two.example", "two"}})
                    {
                        http2::connection client(co_await tcp::connect(h2.local_endpoint()), host);
                        require(
                            (co_await client.request(get())).body == body,
                            "HTTP/2 authority chose a different origin"
                        );
                        co_await client.close_gracefully();
                    }
#endif
                    group.cancel();
                }
            );
        }
    );
}

#if defined(PACE_HAS_TLS) && defined(PACE_HAS_HTTP2)
TEST_CASE("TLS exact and wildcard SNI choose certificates and pin HTTP virtual hosts")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            auto base = server_config("a.example");
            base.set_alpn_protocols({"h2", "http/1.1"});
            auto selected = server_config("b.example");
            selected.set_alpn_protocols({"h2", "http/1.1"});
            base.add_server_name("*.example", selected);
            auto exact = server_config("a.example");
            exact.set_alpn_protocols({"h2", "http/1.1"});
            base.add_server_name("A.EXAMPLE.", exact);
            h::router routes;
            routes.host("a.example", reply_with("a")).host("*.example", reply_with("wild"));
            auto serve_accepted = [&](tcp::stream accepted) -> task<void>
            {
                auto connection = co_await tls::accept(std::move(accepted), base);
                if (connection.selected_protocol() == "h2")
                {
                    co_await http2::serve_connection(std::move(connection), routes);
                }
                else
                {
                    co_await h::serve_connection(std::move(connection), routes);
                }
            };
            auto accept = [&]() -> task<void>
            {
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        for (int i = 0; i < 3; ++i)
                        {
                            auto accepted = co_await edge.accept();
                            (void)group.spawn(serve_accepted(std::move(accepted)));
                        }
                        co_await group.join();
                    }
                );
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(accept());
                    {
                        auto trust = client_config("sni-ca.pem");
                        trust.set_alpn_protocols({"http/1.1"});
                        auto transport = co_await tls::connect(edge.local_endpoint(), "a.example", {.tls = &trust});
                        h::secure_client client(std::move(transport));
                        require((co_await client.send(get("a.example"))).body == "a", "exact TLS context");
                        require((co_await client.send(get("b.example"))).status == 421, "HTTP/1 SNI mismatch");
                        client.transport().close();
                    }
                    {
                        auto trust = client_config("sni-ca.pem");
                        trust.set_alpn_protocols({"http/1.1"});
                        auto transport = co_await tls::connect(edge.local_endpoint(), "b.example", {.tls = &trust});
                        h::secure_client client(std::move(transport));
                        require(
                            (co_await client.send(get("b.example"))).body == "wild",
                            "wildcard SNI selected b certificate"
                        );
                        client.transport().close();
                    }
                    {
                        auto trust = client_config("sni-ca.pem");
                        trust.set_alpn_protocols({"h2"});
                        auto transport = co_await tls::connect(edge.local_endpoint(), "a.example", {.tls = &trust});
                        http2::connection client(std::move(transport), "b.example");
                        require((co_await client.request(get())).status == 421, "HTTP/2 SNI mismatch");
                        co_await client.close_gracefully();
                    }
                    co_await group.join();
                }
            );
        }
    );
}
#endif

TEST_CASE("HTTP/1 takeover receives bytes already read with the head")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            h::router routes;
            routes.get(
                "/raw",
                [](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    auto raw = co_await writer.takeover();
                    const auto bytes = co_await pace::read_exact(raw, 35);
                    co_await pace::write(raw, bytes);
                    co_await raw.shutdown_write();
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h::serve(listener, routes));
                    auto client = co_await tcp::connect(listener.local_endpoint());
                    const std::string next = "GET /next HTTP/1.1\r\nHost: local\r\n\r\n";
                    require(next.size() == 35, "test pipelined request length");
                    co_await pace::write(client, "GET /raw HTTP/1.1\r\nHost: local\r\n\r\n" + next);
                    require(co_await client.read_exact(next.size()) == next, "raw takeover lost pipelined bytes");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy relays custom Upgrade and an ordinary refusal")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            h::router upstream, routes;
            upstream.get(
                "/upgrade",
                [](h::request req, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    require(req.header("X-Client-Hop").empty(), "connection-nominated client header leaked");
                    auto tunnel = co_await writer.takeover();
                    co_await pace::write(
                        tunnel,
                        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: test-wire\r\n"
                        "Connection: Upgrade, X-Upstream-Hop\r\nX-Upstream-Hop: private\r\n\r\n"
                    );
                    const auto bytes = co_await pace::read_exact(tunnel, 4);
                    co_await pace::write(tunnel, bytes);
                    co_await tunnel.shutdown_write();
                }
            );
            upstream.get(
                "/deny",
                [](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    h::response denied{.status = 403, .headers = {{"X-Reason", "policy"}}};
                    co_await writer.start(std::move(denied), 6);
                    co_await writer.write("denied");
                }
            );
            routes.mount("/", h::reverse_proxy("/", {url(origin)}));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h::serve(origin, upstream));
                    (void)group.spawn(h::serve(edge, routes));
                    {
                        auto socket = co_await tcp::connect(edge.local_endpoint());
                        co_await pace::write(
                            socket,
                            "GET /upgrade HTTP/1.1\r\nHost: local\r\nConnection: Upgrade, X-Client-Hop\r\n"
                            "Upgrade: test-wire\r\nX-Client-Hop: private\r\n\r\nping"
                        );
                        const auto head = co_await read_head(socket);
                        require(
                            head.starts_with("HTTP/1.1 101") && head.find("Upgrade: test-wire") != std::string::npos
                                && head.find("X-Upstream-Hop") == std::string::npos,
                            "custom Upgrade response"
                        );
                        require(co_await socket.read_exact(4) == "ping", "custom upgrade relay bytes");
                    }
                    {
                        auto socket = co_await tcp::connect(edge.local_endpoint());
                        co_await pace::write(
                            socket,
                            "GET /deny HTTP/1.1\r\nHost: local\r\nConnection: Upgrade\r\n"
                            "Upgrade: test-wire\r\n\r\n"
                        );
                        const auto head = co_await read_head(socket);
                        require(
                            head.starts_with("HTTP/1.1 403") && head.find("X-Reason: policy") != std::string::npos,
                            "refused Upgrade went into tunnel mode"
                        );
                        require(co_await socket.read_exact(6) == "denied", "refusal body");
                    }
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("reverse proxy relays WebSockets from HTTP/1 and HTTP/2 to HTTP/1")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            namespace ws = pace::websocket;
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP2
            tcp::listener h2(io, {"127.0.0.1", 0});
#endif
            auto upstream = [&]() -> task<void>
            {
#ifdef PACE_HAS_HTTP2
                constexpr int count = 2;
#else
                constexpr int count = 1;
#endif
                for (int i = 0; i < count; ++i)
                {
                    ws::stream peer(co_await origin.accept(), ws::role::server);
                    (void)co_await peer.accept();
                    auto message = co_await peer.receive();
                    require(message && message->data == "websocket", "upstream WebSocket frame");
                    co_await peer.send_text(message->data);
                    (void)co_await peer.receive();
                }
            };
            h::router routes;
            routes.mount("/", h::reverse_proxy("/", {url(origin)}));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(upstream());
                    (void)group.spawn(h::serve(edge, routes));
                    {
                        auto client =
                            co_await ws::upgrade(co_await tcp::connect(edge.local_endpoint()), "example.test");
                        co_await client.send_text("websocket");
                        const auto message = co_await client.receive();
                        require(message && message->data == "websocket", "HTTP/1 WebSocket echo");
                        (void)co_await client.close_gracefully();
                    }
#ifdef PACE_HAS_HTTP2
                    (void)group.spawn(http2::serve(h2, routes));
                    http2::connection client(co_await tcp::connect(h2.local_endpoint()), "example.test");
                    co_await ws::connect_http2(
                        client,
                        "/",
                        [](ws::http2_stream& socket) -> task<void>
                        {
                            co_await socket.send_text("websocket");
                            const auto message = co_await socket.receive();
                            require(message && message->data == "websocket", "HTTP/2 WebSocket echo");
                            (void)co_await socket.close_gracefully();
                        }
                    );
                    co_await client.close_gracefully();
                    h2.close();
#endif
                    edge.close();
                    co_await group.join();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_TLS) && defined(PACE_HAS_HTTP2)
TEST_CASE("CONNECT routes carry origin TLS end to end over HTTP/1 and HTTP/2")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), h1(io, {"127.0.0.1", 0}), h2(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_PROXY
            tcp::listener h2tls(io, {"127.0.0.1", 0});
            auto proxy_tls = server_config();
            proxy_tls.set_alpn_protocols({"h2"});
#endif
            const auto peer = origin.local_endpoint();
            const auto authority = peer.address + ":" + std::to_string(peer.port);
            auto server = server_config();
            auto trust = client_config();
            h::router routes;
            routes.add(
                "CONNECT",
                "/",
                [peer, authority](h::request request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    require(
                        request.target == authority && request.connection && request.connection->peer
                            && request.connection->peer->address == "127.0.0.1",
                        "CONNECT target and client address"
                    );
                    auto upstream = co_await tcp::connect(peer);
                    auto downstream = co_await writer.accept_tunnel();
                    (void)co_await relay(downstream, upstream, {.idle_timeout = 3s, .linger = 1s});
                }
            );
            auto get_origin = [&](auto transport) -> task<void>
            {
                tls::stream secure(std::move(transport), trust);
                co_await secure.handshake("localhost");
                h::secure_client client(std::move(secure));
                auto request = get("localhost");
                request.keep_alive = false;
                const auto reply = co_await client.send(std::move(request));
                require(reply.body == "origin", "TLS origin through CONNECT");
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h::serve(origin, server, reply_with("origin")));
                    (void)group.spawn(h::serve(h1, routes));
                    (void)group.spawn(http2::serve(h2, routes));
#ifdef PACE_HAS_PROXY
                    (void)group.spawn(http2::serve(h2tls, proxy_tls, routes));
#endif
                    {
                        auto socket = co_await tcp::connect(h1.local_endpoint());
                        co_await pace::write(
                            socket,
                            "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority + "\r\n\r\n"
                        );
                        const auto response = co_await read_head(socket);
                        require(
                            response.starts_with("HTTP/1.1 200")
                                && response.find("Content-Length") == std::string::npos,
                            "CONNECT acceptance framing"
                        );
                        co_await get_origin(std::move(socket));
                    }
                    {
                        http2::connection client(co_await tcp::connect(h2.local_endpoint()), authority);
                        auto tunnel =
                            co_await client.open_tunnel({.method = "CONNECT", .target = {}, .version = {}, .body = {}});
                        co_await get_origin(std::move(tunnel));
                        co_await client.close_gracefully();
                    }
#ifdef PACE_HAS_PROXY
                    {
                        proxy::chain route({url(h2tls, true)});
                        route.trust = &trust;
                        auto tunnel = co_await route.connect({peer.address, peer.port});
                        co_await get_origin(std::move(tunnel));
                    }
#endif
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP2
TEST_CASE("HTTP/2 exposes a generic extended CONNECT and half closes its stream")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            h::router routes;
            routes.add(
                "CONNECT",
                "/echo",
                [](h::request request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    require(request.connect_protocol == "Echo-Test", "extended CONNECT protocol");
                    auto tunnel = co_await writer.accept_tunnel({.status = 205, .body = {}});
                    const auto data = co_await pace::read_exact(tunnel, 4);
                    co_await pace::write(tunnel, data);
                    co_await tunnel.shutdown_write();
                    require(co_await pace::read_exact(tunnel, 4) == "more", "reading after sending END_STREAM");
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(edge, routes));
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "example.test");
                    auto tunnel = co_await client.open_tunnel(
                        {.method = "CONNECT",
                         .target = "/echo",
                         .version = {},
                         .body = {},
                         .connect_protocol = "Echo-Test"}
                    );
                    co_await pace::write(tunnel, "echo");
                    require(co_await pace::read_exact(tunnel, 4) == "echo", "extended CONNECT data");
                    std::array<std::byte, 1> byte{};
                    require(co_await tunnel.read_some(byte) == 0, "HTTP/2 tunnel did not deliver peer END_STREAM");
                    co_await pace::write(tunnel, "more");
                    co_await tunnel.shutdown_write();
                    co_await client.close_gracefully();
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 duplex RPC returns trailers and bounds buffering with flow control")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            h::router routes;
            constexpr std::size_t window = 1024;
            const std::string frame = std::string("\0\0\0\x04\0", 5) + std::string(window, 'x');
            routes.post(
                "/rpc",
                [&](h::request, h::body_reader& in, h::body_writer& out) -> task<void>
                {
                    h::response metadata;
                    metadata.content_type = "application/grpc";
                    co_await out.start(std::move(metadata));
                    std::size_t received = 0;
                    while (true)
                    {
                        auto chunk = co_await in.read();
                        if (chunk.empty())
                        {
                            break;
                        }
                        require(chunk.size() <= window, "server buffered above receive window");
                        received += chunk.size();
                        co_await out.write(chunk);
                    }
                    require(
                        received == 16 * frame.size() && in.trailers.get("client-status") == "done",
                        "RPC upload not complete"
                    );
                    h::header_map trailers{{"grpc-status", "0"}};
                    co_await out.finish(std::move(trailers));
                }
            );
            const http2::limits limits{.max_body_bytes = 1, .initial_stream_receive_window = window};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(edge, routes, limits));
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "example.test", limits);
                    channel<bool> started(io, 1);
                    unsigned sent = 0;
                    std::string bytes;
                    http2::request_stream stream{
                        [&]() -> task<std::string>
                        {
                            if (sent == 0)
                            {
                                (void)co_await started.receive();
                            }
                            co_return sent++ < 16 ? frame : "";
                        },
                        [&](const h::response& head, h::body_reader& in) -> task<void>
                        {
                            require(head.content_type == "application/grpc", "response started while upload idle");
                            started.try_send(true);
                            for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                            {
                                require(chunk.size() <= window, "client buffered above receive window");
                                bytes += chunk;
                            }
                        },
                        {}
                    };
                    h::request call{
                        .method = "POST",
                        .target = "/rpc",
                        .version = {},
                        .body = {},
                        .trailers = {{"client-status", "done"}}
                    };
                    auto response = co_await client.request(std::move(call), std::move(stream));
                    std::string expected;
                    for (int i = 0; i < 16; ++i)
                    {
                        expected += frame;
                    }
                    require(
                        bytes == expected && response.trailers.get("grpc-status") == "0",
                        "RPC data or status lost"
                    );
                    co_await client.close_gracefully();
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 SSE and long polling respond while the request stream stays idle")
{
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            h::router routes;
            routes.mount(
                "/",
                [](h::request req, h::body_reader&, h::body_writer& out) -> task<void>
                {
                    if (req.target == "/events")
                    {
                        h::response sse;
                        sse.content_type = "text/event-stream";
                        co_await out.start(std::move(sse));
                        co_await out.write("data: first\n\n");
                        co_await pace::sleep_for(10ms);
                        co_await out.write("data: second\n\n");
                    }
                    else
                    {
                        co_await pace::sleep_for(10ms);
                        co_await out.start({}, 5);
                        co_await out.write("ready");
                    }
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(edge, routes));
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "example.test");
                    for (const std::string_view path : {"/events", "/poll"})
                    {
                        channel<bool> release_upload(io, 1);
                        std::string bytes;
                        http2::request_stream stream{
                            [&]() -> task<std::string>
                            {
                                (void)co_await release_upload.receive();
                                co_return std::string{};
                            },
                            [&](const h::response&, h::body_reader& reader) -> task<void>
                            {
                                while (!(path == "/events" ? bytes.ends_with("second\n\n") : bytes == "ready"))
                                {
                                    const auto part = co_await reader.read();
                                    require(!part.empty(), "idle request ended its response early");
                                    bytes += part;
                                }
                                release_upload.try_send(true);
                            },
                            {}
                        };
                        h::request request{.method = "POST", .target = std::string(path), .version = {}, .body = {}};
                        require(
                            (co_await client.request(std::move(request), std::move(stream))).status == 200,
                            "stream response"
                        );
                    }
                    co_await client.close_gracefully();
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}
#endif

TEST_CASE("trusted PROXY headers carry client addresses and preserve v2 TLVs through a reverse proxy")
{
    using namespace pace::proxy_protocol;
    pace::run(
        [](pace::io_context& io) -> task<void>
        {
            tcp::listen_options require_header{
                .proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.0/24"}, 30ms, 128}
            };
            tcp::listener origin(io, {"127.0.0.1", 0}, require_header);
            tcp::listener v1(io, {"127.0.0.1", 0}, require_header), v2(io, {"127.0.0.1", 0}, require_header);
            tcp::listener untrusted(
                io,
                {"127.0.0.1", 0},
                {.proxy_protocol = tcp::proxy_protocol_options{{"192.0.2.0/24"}, 30ms, 128}}
            );
            h::router routes;
            routes.get(
                "/",
                [](h::request request)
                {
                    require(
                        request.connection && request.connection->peer
                            && request.connection->peer->address == "192.0.2.10"
                            && request.connection->peer->port == 54321,
                        "origin did not see the genuine peer"
                    );
                    const auto& header = request.connection->proxy_header;
                    require(
                        header && header->destination && header->destination->address == "198.51.100.2",
                        "original destination lost"
                    );
                    if (header->format == version::v2)
                    {
                        require(
                            header->tlvs.size() == 1 && header->tlvs.front().type == 0xea
                                && header->tlvs.front().value == std::string("ext\0", 4),
                            "TLV lost in forwarding"
                        );
                    }
                    return h::text("proxy " + std::to_string(header->format == version::v2 ? 2 : 1));
                }
            );
            const auto handler = [&](version format)
            { return h::reverse_proxy("/", {url(origin)}, {.upstream_proxy_protocol = format}).as_handler(); };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h::serve(origin, routes));
                    (void)group.spawn(h::serve(v1, handler(version::v1)));
                    (void)group.spawn(h::serve(v2, handler(version::v2)));
                    (void)group.spawn(h::serve(untrusted, routes));
                    header announced{
                        .source = tcp::endpoint{"192.0.2.10", 54321},
                        .destination = tcp::endpoint{"198.51.100.2", 443},
                        .tlvs = {{0xea, std::string("ext\0", 4)}}
                    };
                    const auto v2_wire = encode(announced);
                    {
                        auto blocked = co_await tcp::connect(untrusted.local_endpoint());
                        try
                        {
                            co_await pace::write(blocked, v2_wire);
                            std::array<std::byte, 1> byte{};
                            require(co_await blocked.read_some(byte) == 0, "untrusted PROXY source was accepted");
                        }
                        catch (const std::system_error&)
                        {
                            // Closing a socket with unread input may report a reset.
                        }
                    }
                    {
                        auto stalled = co_await tcp::connect(v2.local_endpoint());
                        co_await pace::write(stalled, v2_wire.substr(0, 8));
                        std::array<std::byte, 1> byte{};
                        auto count = co_await with_deadline(deadline::after(1s), stalled.read_some(byte));
                        require(count == 0, "partial PROXY header did not hit its own deadline");
                    }
                    for (const auto* listener : {&v1, &v2})
                    {
                        const bool binary = listener == &v2;
                        auto socket = co_await tcp::connect(listener->local_endpoint());
                        announced.format = binary ? version::v2 : version::v1;
                        co_await pace::write(socket, encode(announced));
                        h::connection_client client(std::move(socket));
                        require(
                            (co_await client.send(get("example.test"))).body == (binary ? "proxy 2" : "proxy 1"),
                            "PROXY version did not round trip"
                        );
                    }
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("PROXY parser handles UNSPEC, LOCAL, malformed lengths and bytes after a header")
{
    using namespace pace::proxy_protocol;
    for (const auto& value :
         {header{.tlvs = {{0xeb, "opaque"}}},
          header{.local = true, .local_payload = std::string("a\0b", 3), .local_family = 0x21}})
    {
        const auto wire = encode(value);
        for (std::size_t prefix = 0; prefix < wire.size(); ++prefix)
        {
            CHECK_FALSE(parse(std::string_view(wire).substr(0, prefix)));
        }
        const auto parsed = parse(wire + "application");
        REQUIRE(parsed);
        CHECK(parsed->consumed == wire.size());
        CHECK_FALSE(parsed->value.source);
        CHECK(encode(parsed->value) == wire);
        CHECK_THROWS_AS(parse(wire, wire.size() - 1), std::invalid_argument);
    }
    CHECK_THROWS_AS(parse("PROXY TCP4 192.0.2.1 192.0.2.2 65536 3\r\n"), std::invalid_argument);
    CHECK_THROWS_AS(parse("PROXY UNKNOWN\n"), std::invalid_argument);
    CHECK_FALSE(parse("PROXY UNKNOWN extra\r\n")->value.source);
}

#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_HTTP_CLIENT)
namespace
{
class environment_override
{
    const char* name_;
    std::optional<std::string> original_;

public:
    environment_override(const char* name, const char* value)
        : name_(name)
    {
        if (const auto* original = std::getenv(name))
        {
            original_ = original;
        }
        set(value);
    }

    environment_override(const environment_override&) = delete;
    environment_override& operator=(const environment_override&) = delete;

    ~environment_override()
    {
        set(original_ ? original_->c_str() : nullptr);
    }

    void set(const char* value) const
    {
#ifdef _WIN32
        (void)_putenv_s(name_, value ? value : "");
#else
        if (value)
        {
            (void)setenv(name_, value, 1);
        }
        else
        {
            (void)unsetenv(name_);
        }
#endif
    }
};

std::string socks_url(const tcp::listener& listener)
{
    return "socks5h://127.0.0.1:" + std::to_string(listener.local_endpoint().port);
}
} // namespace

TEST_CASE("pooled HTTP/1 and HTTP/2 reuse SOCKS5 and HTTP CONNECT connections")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener socks(io, {"127.0.0.1", 0}), forward(io, {"127.0.0.1", 0}), h1(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
            tcp::listener tls_origin(io, {"127.0.0.1", 0});
            auto server = server_config();
#ifdef PACE_HAS_HTTP2
            server.set_alpn_protocols({"h2"});
#endif
#endif
#ifdef PACE_HAS_HTTP2
            tcp::listener h2(io, {"127.0.0.1", 0});
#endif
            int socks_connections = 0, http_connections = 0;
            proxy::server_options proxy_options;
            proxy_options.authorize = [&](const proxy::access_request&)
            {
                ++socks_connections;
                return proxy::access_decision{};
            };
            proxy_options.authorize_endpoint = [](const auto&) { return true; };
            h::router forward_routes;
            forward_routes.add(
                "CONNECT",
                "/",
                [&](h::request request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    const auto target = h::http_url::parse_url("http://" + request.target);
                    require(target.host == "127.0.0.1", "unauthorized test origin");
                    ++http_connections;
                    auto upstream = co_await tcp::connect(tcp::endpoint{target.host, target.port});
                    auto down = co_await writer.accept_tunnel();
                    (void)co_await relay(down, upstream);
                }
            );
            const auto verify = [&](h::pool_options settings,
                                    std::string address,
                                    const int& count,
                                    std::string_view version) -> task<void>
            {
                const auto before = count;
                h::client client(io, std::move(settings));
                for (int i = 0; i < 2; ++i)
                {
                    const auto reply = co_await client.get(address);
                    require(reply.body == "origin" && reply.version == version, "unexpected pooled origin/protocol");
                }
                require(count == before + 1, "pool did not reuse the proxy route");
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(proxy::serve(socks, proxy_options));
                    (void)group.spawn(h::serve(forward, forward_routes));
                    (void)group.spawn(h::serve(h1, reply_with("origin")));
#ifdef PACE_HAS_HTTP2
                    (void)group.spawn(http2::serve(h2, reply_with("origin")));
#endif
#if defined(PACE_HAS_TLS) && defined(PACE_HAS_HTTP2)
                    (void)group.spawn(http2::serve(tls_origin, server, reply_with("origin")));
#elif defined(PACE_HAS_TLS)
                    (void)group.spawn(h::serve(tls_origin, server, reply_with("origin")));
#endif
                    for (const bool use_socks : {true, false})
                    {
                        const auto& count = use_socks ? socks_connections : http_connections;
                        const proxy::chain route({use_socks ? socks_url(socks) : url(forward)});
                        h::pool_options settings{.proxy = route};
                        co_await verify(std::move(settings), url(h1), count, "HTTP/1.1");
#ifdef PACE_HAS_HTTP2
                        h::pool_options prior{.version = h::protocol::http2, .proxy = route};
                        co_await verify(std::move(prior), url(h2), count, "HTTP/2");
#endif
#ifdef PACE_HAS_TLS
                        auto origin_trust = client_config();
                        h::pool_options secure{.tls_config = std::move(origin_trust), .proxy = route};
#ifdef PACE_HAS_HTTP2
                        co_await verify(std::move(secure), url(tls_origin, true), count, "HTTP/2");
#else
                        co_await verify(std::move(secure), url(tls_origin, true), count, "HTTP/1.1");
#endif
#endif
                    }
#ifdef PACE_HAS_TLS
                    const auto proxy_address = url(forward);
                    environment_override lower("https_proxy", nullptr), upper("HTTPS_PROXY", proxy_address.c_str());
                    environment_override no_lower("no_proxy", nullptr), no_upper("NO_PROXY", nullptr);
                    h::pool_options environment{.tls_config = client_config(), .use_environment_proxy = true};
#ifdef PACE_HAS_HTTP2
                    co_await verify(std::move(environment), url(tls_origin, true), http_connections, "HTTP/2");
#else
                    co_await verify(std::move(environment), url(tls_origin, true), http_connections, "HTTP/1.1");
#endif
#endif
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("HTTP_PROXY and NO_PROXY select different pooled routes for one origin")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener first(io, {"127.0.0.1", 0}), second(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            const auto first_url = socks_url(first);
            const auto second_url = socks_url(second);
            environment_override lower_proxy("http_proxy", nullptr), lower_no_proxy("no_proxy", nullptr);
            environment_override selected("HTTP_PROXY", first_url.c_str()), bypass("NO_PROXY", nullptr);
            int first_connections = 0, second_connections = 0;
            proxy::server_options count_first, count_second;
            count_first.authorize = [&](const proxy::access_request&)
            {
                ++first_connections;
                return proxy::access_decision{};
            };
            count_second.authorize = [&](const proxy::access_request&)
            {
                ++second_connections;
                return proxy::access_decision{};
            };
            count_first.authorize_endpoint = count_second.authorize_endpoint = [](const auto&) { return true; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(proxy::serve(first, count_first));
                    (void)group.spawn(proxy::serve(second, count_second));
                    (void)group.spawn(h::serve(origin, reply_with("origin")));
                    h::client client(io, {.use_environment_proxy = true});
                    const auto address = url(origin);
                    require(
                        (co_await client.get(address)).body == "origin" && first_connections == 1,
                        "HTTP_PROXY ignored"
                    );
                    bypass.set("127.0.0.1");
                    require(
                        (co_await client.get(address)).body == "origin" && first_connections == 1,
                        "NO_PROXY ignored"
                    );
                    bypass.set(nullptr);
                    selected.set(second_url.c_str());
                    require(
                        (co_await client.get(address)).body == "origin" && second_connections == 1,
                        "pool reused a connection through the wrong route"
                    );
                    selected.set(first_url.c_str());
                    require(
                        (co_await client.get(address)).body == "origin" && first_connections == 1,
                        "pool did not reuse its original route"
                    );
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}

#ifdef PACE_HAS_HTTP3
TEST_CASE("pooled HTTP/3 reuses a SOCKS UDP association")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            const auto certs = test::certificates();
            quic::context server(quic::role::server);
            server.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            server.set_alpn_protocols({"h3"});
            auto origin = quic::listen(io, {"127.0.0.1", 0}, server);
            tcp::listener socks(io, {"127.0.0.1", 0});
            quic::context trust(quic::role::client);
            trust.set_alpn_protocols({"h3"});
            trust.load_verify_file((certs / "ca.pem").string());
            int associations = 0;
            proxy::server_options options;
            options.authorize = [&](const proxy::access_request& request)
            {
                if (request.cmd == proxy::command::udp_associate && request.target.port == 0)
                {
                    ++associations;
                }
                return proxy::access_decision{};
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(proxy::serve(socks, options));
                    (void)group.spawn(http3::serve(origin, h::router{}.host("127.0.0.1", reply_with("origin"))));
                    const proxy::chain route({socks_url(socks)});
                    h::client client(
                        io,
                        {.version = h::protocol::http3, .quic_config = std::move(trust), .proxy = route}
                    );
                    const auto address = "https://127.0.0.1:" + std::to_string(origin.local_endpoint().port);
                    for (int i = 0; i < 2; ++i)
                    {
                        require((co_await client.get(address)).body == "origin", "HTTP/3 through SOCKS");
                    }
                    require(associations == 1, "HTTP/3 pool did not reuse association");

                    h::client tcp_only(io, {.version = h::protocol::http3, .proxy = proxy::chain({url(socks)})});
                    bool unsupported = false;
                    try
                    {
                        (void)co_await tcp_only.get(address);
                    }
                    catch (const std::system_error& error)
                    {
                        unsupported = error.code() == proxy::make_error_code(proxy::reply::command_unsupported);
                    }
                    require(unsupported, "HTTP/3 tried to send UDP through classic HTTP CONNECT");
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}
#endif
#endif

#ifdef PACE_HAS_PROXY
TEST_CASE("SOCKS access and CONNECT forwarding use trusted PROXY metadata")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            using namespace pace::proxy_protocol;
            const tcp::listen_options listen{.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1"}}};
            tcp::listener origin(io, {"127.0.0.1", 0}, listen), socks(io, {"127.0.0.1", 0}, listen);
            const auto peer = origin.local_endpoint();
            proxy::server_options options{.upstream_proxy_protocol = version::v2};
            options.authorize = [](const proxy::access_request& request)
            { return proxy::access_decision{.allow = request.source.address == "192.0.2.20"}; };
            const auto accept = [&]() -> task<void>
            {
                auto upstream = co_await origin.accept();
                const auto metadata = upstream.proxy_header();
                require(
                    upstream.remote_endpoint().address == "192.0.2.20" && metadata && metadata->tlvs.size() == 1
                        && metadata->tlvs.front().value == "test",
                    "SOCKS outbound PROXY metadata"
                );
                co_await pace::write(upstream, "origin");
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(accept());
                    (void)group.spawn(proxy::serve(socks, options));
                    auto socket = co_await tcp::connect(socks.local_endpoint());
                    const header metadata{
                        .source = tcp::endpoint{"192.0.2.20", 49152},
                        .destination = socks.local_endpoint(),
                        .tlvs = {{0xea, "test"}}
                    };
                    co_await pace::write(socket, encode(metadata));
                    proxy::stream client(std::move(socket));
                    proxy::authentication auth{proxy::no_auth{}};
                    (void)co_await auth.negotiate(client, proxy::side::client, {}, proxy::command::connect);
                    (void)co_await proxy::request_command(client, proxy::command::connect, {peer.address, peer.port});
                    require(
                        co_await pace::read_exact(client, 6) == "origin",
                        "SOCKS CONNECT through PROXY listener failed"
                    );
                    group.cancel();
                    co_await group.join();
                }
            );
        }
    );
}
#endif
