#include <pace/pace.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "gateway/drained.hpp"
#include "gateway/listener.hpp"
#include "gateway/worker_balance.hpp"
#include "http/url.hpp"
#include "http1/socket_deadline.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace
{
#ifdef PACE_HAS_WEBSOCKET
// The payload of a WebSocket message as text, whether it arrived as text or binary.
std::string ws_text(const pace::websocket::message& value)
{
    if (const auto* text = std::get_if<std::string>(&value.payload))
    {
        return *text;
    }
    return std::string(pace::as_string_view(std::get<std::vector<std::byte>>(value.payload)));
}
#endif

using namespace std::chrono_literals;
using namespace pace;
using test::require;
namespace g = pace::gateway;
namespace h = pace::http;
namespace h1 = pace::http1;

std::vector<std::byte> owned(std::string_view text)
{
    const auto view = pace::as_bytes(text);
    return {view.begin(), view.end()};
}

h::request get(std::string host = {})
{
    auto request = h::detail::get_request();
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

template <class Stream>
task<std::string> read_head(Stream& socket)
{
    std::string head;
    while (!head.ends_with("\r\n\r\n"))
    {
        require(head.size() < 4096, "test HTTP response head limit");
        head += pace::as_string_view(co_await pace::read_exact(socket, 1));
    }
    co_return head;
}

#ifdef PACE_HAS_TLS
[[maybe_unused]] tls::config server_config(std::string_view certificate = "localhost")
{
    const auto root = test::certificates();
    tls::config server;
    pace::tls::use_certificate_chain(
        server,
        (root / (std::string(certificate) + ".pem")).string(),
        (root / (std::string(certificate) + "-key.pem")).string()
    );
    return server;
}

[[maybe_unused]] tls::config client_config(std::string_view ca = "ca.pem")
{
    tls::config trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
    pace::tls::load_verify_file(trust, (test::certificates() / ca).string());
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
                    (void)group.spawn(h1::serve(a, reply_with("one")));
                    (void)group.spawn(h1::serve(b, reply_with("two")));
                    h::router first, second, routes;
                    first.mount("/", g::reverse_proxy("/", {url(a)}));
                    second.mount("/", g::reverse_proxy("/", {url(b)}));
                    routes.host("one.example", first).host("two.example", second);
                    (void)group.spawn(h1::serve(edge, routes));
                    {
                        h1::connection client(co_await tcp::connect(edge.local_endpoint()));
                        require((co_await client.request(get("one.example"))).body == "one", "first HTTP/1 host");
                        require((co_await client.request(get("two.example"))).body == "two", "second HTTP/1 host");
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
            base.alpn = {"h2", "http/1.1"};
            auto selected = server_config("b.example");
            selected.alpn = {"h2", "http/1.1"};
            pace::tls::add_server_name(base, "*.example", selected);
            auto exact = server_config("a.example");
            exact.alpn = {"h2", "http/1.1"};
            pace::tls::add_server_name(base, "A.EXAMPLE.", exact);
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
                    co_await h1::serve_connection(std::move(connection), routes);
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
                        trust.alpn = {"http/1.1"};
                        auto transport = co_await tls::connect(edge.local_endpoint(), "a.example", {.tls = &trust});
                        h1::secure_connection client(std::move(transport));
                        require((co_await client.request(get("a.example"))).body == "a", "exact TLS context");
                        require((co_await client.request(get("b.example"))).status == 421, "HTTP/1 SNI mismatch");
                        client.transport().close();
                    }
                    {
                        auto trust = client_config("sni-ca.pem");
                        trust.alpn = {"http/1.1"};
                        auto transport = co_await tls::connect(edge.local_endpoint(), "b.example", {.tls = &trust});
                        h1::secure_connection client(std::move(transport));
                        require(
                            (co_await client.request(get("b.example"))).body == "wild",
                            "wildcard SNI selected b certificate"
                        );
                        client.transport().close();
                    }
                    {
                        auto trust = client_config("sni-ca.pem");
                        trust.alpn = {"h2"};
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

TEST_CASE("shared response bodies survive flow control and suppress content on HEAD")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const std::string data(256 * 1024 + 7, 'b');
            h::router routes;
            routes.get("/", [&] { return h::response{.shared_body = std::make_shared<const std::string>(data)}; });
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(g::serve_gateway(listener, routes));
                    const auto exercise = [&](auto& client) -> task<void>
                    {
                        auto head = get("example.org");
                        head.method = "HEAD";
                        const auto metadata = co_await client.request(std::move(head));
                        require(metadata.body.empty() && metadata.representation_length == data.size(), "HEAD length");
                        const auto reply = co_await client.request(get("example.org"));
                        require(reply.status == 200 && reply.body == data && !reply.shared_body, "shared GET bytes");
                    };
                    h1::connection plain(co_await tcp::connect(listener.local_endpoint()));
                    co_await exercise(plain);
#ifdef PACE_HAS_HTTP2
                    http2::connection multiplexed(co_await tcp::connect(listener.local_endpoint()), "example.org");
                    co_await exercise(multiplexed);
#endif
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("gateway probe timeout closes silent connections and leaves a completed probe alone")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const auto endpoint = listener.local_endpoint();
            auto routes = reply_with("ok");
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    g::gateway_options options{.accept_timeout = 200ms};
                    (void)group.spawn(g::serve_gateway(listener, routes, options));
                    auto active = co_await tcp::connect(endpoint);
                    co_await pace::write(active, "GET / HTTP/1.1\r\nHost: local\r\n\r\n");
                    require((co_await read_head(active)).starts_with("HTTP/1.1 200"), "first response");
                    require(as_string_view(co_await active.read_exact(2)) == "ok", "first body");

                    auto silent = co_await tcp::connect(endpoint);
#ifdef PACE_HAS_HTTP2
                    auto split = co_await tcp::connect(endpoint);
                    co_await pace::write(split, "P");
                    co_await io.sleep_for(1ms);
                    co_await pace::write(split, "RI ");
#endif
                    std::array<std::byte, 1> byte{};
                    require(co_await silent.read_some(byte) == 0, "silent probe outlived its deadline");
#ifdef PACE_HAS_HTTP2
                    require(co_await split.read_some(byte) == 0, "partial HTTP/2 preface outlived its deadline");
#endif
                    co_await pace::write(active, "GET / HTTP/1.1\r\nHost: local\r\nConnection: close\r\n\r\n");
                    require((co_await read_head(active)).starts_with("HTTP/1.1 200"), "expired probe closed a session");
                    require(as_string_view(co_await active.read_exact(2)) == "ok", "second body");
                    auto pending = co_await tcp::connect(endpoint);
                    co_await io.yield();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("listener cancellation joins idle HTTP/1 readers and probes without affecting another listener")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener first(io, {"127.0.0.1", 0});
            tcp::listener second(io, {"127.0.0.1", 0});
            auto routes = reply_with("ok");
            auto ping = [](tcp::stream& peer) -> task<void>
            {
                co_await pace::write(peer, "GET / HTTP/1.1\r\nHost: local\r\n\r\n");
                require((co_await read_head(peer)).starts_with("HTTP/1.1 200"), "keep-alive response");
                require(as_string_view(co_await peer.read_exact(2)) == "ok", "keep-alive body");
            };
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    auto serving = group.spawn(g::serve_gateway(first, routes));
                    (void)group.spawn(g::serve_gateway(second, routes));
                    auto peer = co_await tcp::connect(second.local_endpoint());
                    co_await ping(peer);
                    std::vector<tcp::stream> clients;
                    clients.emplace_back(co_await tcp::connect(first.local_endpoint()));
                    for (int i = 0; i < 5; ++i)
                    {
                        auto client = co_await tcp::connect(first.local_endpoint());
                        co_await ping(client);
                        clients.push_back(std::move(client));
                    }
                    // One parser has an incomplete head, another child leaves the
                    // middle of the list. The other sockets still await readiness.
                    co_await pace::write(clients[1], "GET / HTTP/1.1\r\nHost: ");
                    clients[3].close();
                    co_await ping(clients.back());
                    first.close();
                    co_await std::move(serving);
                    std::array<std::byte, 1> byte{};
                    for (auto& client : clients)
                    {
                        if (client.is_open())
                        {
                            const auto read = co_await client.read_some(as_result, byte);
                            require(!read || read.value() == 0, "listener left a read in flight");
                        }
                    }
                    co_await ping(peer);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("a resumed HTTP/1 reader preserves split headers, chunked uploads, pipelines and the head budget")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto routes = reply_with("ok");
            routes.post("/", [](const h::request& req) { return h::text(std::string(req.header("X-Id")) + req.body); });
            g::gateway_options options;
            options.http1.bounds.max_header_bytes = 256;
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(g::serve_gateway(listener, routes, options));
                    auto client = co_await tcp::connect(listener.local_endpoint());
                    co_await pace::write(client, "GET / HTTP/1.1\r\nHost: local\r\n\r\n");
                    require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "first head");
                    require(as_string_view(co_await client.read_exact(2)) == "ok", "first body");
                    co_await pace::write(client, "POST / HTTP/1.1\r\nHost: local\r\nX-Id: a");
                    co_await io.sleep_for(1ms);
                    co_await pace::write(
                        client,
                        "b\r\nTransfer-Encoding: chunked\r\n\r\n2\r\ncd\r\n0\r\n\r\n"
                        "GET / HTTP/1.1\r\nHost: local\r\n\r\n"
                    );
                    require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "continued head");
                    require(as_string_view(co_await client.read_exact(4)) == "abcd", "continued fields and body");
                    require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "pipelined head");
                    require(as_string_view(co_await client.read_exact(2)) == "ok", "pipelined body");
                    std::string full = "GET / HTTP/1.1\r\nHost: local\r\nX-Long: ";
                    full.resize(options.http1.bounds.max_header_bytes, 'x');
                    co_await pace::write(client, full);
                    require((co_await read_head(client)).starts_with("HTTP/1.1 431"), "oversize header budget");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP socket watch releases an earlier phase budget and re-arms when a later phase is bounded")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::array<std::byte, 1> byte{};
            const auto parent = co_await this_task::cancellation();
            h1::socket_deadline watch(io, parent);
            co_await pace::write(client, "a");
            require(co_await watch.run(server, server.read_some(byte), deadline::after(200ms)) == 1, "first phase");
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            co_await io.sleep_for(230ms);
                            co_await pace::write(client, "b");
                        }
                    );
                    require(co_await watch.run(server, server.read_some(byte)) == 1, "unbounded phase");
                }
            );
            std::error_code result;
            try
            {
                (void)co_await watch.run(server, server.read_some(byte), deadline::after(20ms));
            }
            catch (const std::system_error& error)
            {
                result = error.code();
            }
            require(result == std::errc::timed_out, "re-armed phase deadline");
        }
    );
}

TEST_CASE("a complete prefetched HTTP/1 head respects the absolute first-head deadline")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            unsigned calls = 0;
            const h::handler route = [&](const h::request& req)
            {
                ++calls;
                return h::text(req.target);
            };
            const h1::server_options options;
            for (const bool expired : {true, false})
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                auto peer = co_await listener.accept();
                const auto end = deadline::after(expired ? -1s : 2s);
                std::error_code failure;
                try
                {
                    co_await h1::serve_prefixed_http1(
                        peer,
                        route,
                        options,
                        "GET /probe HTTP/1.1\r\nHost: local\r\nConnection: close\r\n\r\n",
                        end
                    );
                }
                catch (const std::system_error& error)
                {
                    failure = error.code();
                }
                if (expired)
                {
                    require(failure == std::errc::timed_out && calls == 0, "expired prefetched head was dispatched");
                    continue;
                }
                require(!failure && calls == 1, "fresh prefetched head was rejected");
                require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "prefetched head status");
                require(as_string_view(co_await client.read_exact(6)) == "/probe", "prefetched request target");
            }
        }
    );
}

TEST_CASE("gateway probing preserves a partial HTTP preface after a trusted PROXY header")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            const tcp::listen_options options{.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1"}, 2s, 128}};
            tcp::listener listener(io, {"127.0.0.1", 0}, options);
            h::router routes;
            routes.post(
                "/",
                [](h::request req)
                {
                    const auto& transport = req.connection;
                    require(transport && transport->proxy_header && transport->peer, "missing PROXY metadata");
                    require(transport->peer->address == "192.0.2.1" && transport->peer->port == 12345, "wrong peer");
                    return h::text(std::move(req.body));
                }
            );
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(g::serve_gateway(listener, routes));
                    auto client = co_await tcp::connect(listener.local_endpoint());
                    co_await pace::write(client, "PROXY TCP4 192.0.2.1 198.51.100.1 12345 80\r\nP");
                    co_await io.sleep_for(1ms);
                    co_await pace::write(
                        client,
                        "OST / HTTP/1.1\r\nHost: local\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"
                    );
                    require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "lost POST prefix");
                    require(as_string_view(co_await client.read_exact(2)) == "ok", "lost body");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("gateway protocol probing preserves a split POST, its pipeline and HTTP/2 frames following the preface")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto routes = reply_with("last");
            routes.post("/", [](h::request req) { return h::text(std::move(req.body)); });
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(g::serve_gateway(listener, routes));
                    // Interleave partial prefaces, with request ends on
                    // either side of the probe and bytes of a second head.
                    constexpr std::array sizes{4U, 186U, 187U, 188U};
                    std::vector<tcp::stream> clients;
                    clients.reserve(sizes.size());
                    for (std::size_t i = 0; i < sizes.size(); ++i)
                    {
                        clients.push_back(co_await tcp::connect(listener.local_endpoint()));
                        co_await pace::write(clients.back(), "P");
                    }
                    co_await io.sleep_for(1ms);
                    for (std::size_t i = 0; i < sizes.size(); ++i)
                    {
                        std::string rest = "OST / HTTP/1.1\r\nHost: local\r\nContent-Length: ";
                        rest += std::to_string(sizes[i]);
                        rest += "\r\n\r\n";
                        rest.append(sizes[i], static_cast<char>('a' + i));
                        rest += "GET / HTTP/1.1\r\nHost: local\r\nConnection: close\r\n\r\n";
                        co_await pace::write(clients[i], rest);
                    }
                    for (std::size_t i = 0; i < sizes.size(); ++i)
                    {
                        auto& client = clients[i];
                        const std::string body(sizes[i], static_cast<char>('a' + i));
                        require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "split POST");
                        require(as_string_view(co_await client.read_exact(body.size())) == body, "POST body");
                        require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "pipelined head");
                        require(as_string_view(co_await client.read_exact(4)) == "last", "pipelined body");
                    }
#ifdef PACE_HAS_HTTP2
                    const std::string preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
                    const std::string settings("\0\0\0\4\0\0\0\0\0", 9);
                    const std::string ping("\0\0\10\6\0\0\0\0\0probe-ok", 17);
                    for (const auto split : {0U, 1U, 23U})
                    {
                        auto peer = co_await tcp::connect(listener.local_endpoint());
                        if (split)
                        {
                            co_await pace::write(peer, preface.substr(0, split));
                            co_await io.sleep_for(1ms);
                        }
                        auto tail = preface.substr(split);
                        tail += settings;
                        tail += ping;
                        co_await pace::write(peer, tail);
                        bool ack = false;
                        for (unsigned i = 0; i < 6 && !ack; ++i)
                        {
                            const auto frame = co_await peer.read_exact(9);
                            require(frame[0] == std::byte{} && frame[1] == std::byte{}, "unexpected frame length");
                            const auto body = co_await peer.read_exact(std::to_integer<unsigned>(frame[2]));
                            ack = frame[3] == std::byte{6} && frame[4] == std::byte{1}
                                  && as_string_view(body) == "probe-ok";
                        }
                        require(ack, "missing PING after prefetched SETTINGS");
                    }
#endif
                    group.cancel();
                }
            );
        }
    );
}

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
                    (void)group.spawn(h1::serve(listener, routes));
                    auto client = co_await tcp::connect(listener.local_endpoint());
                    const std::string next = "GET /next HTTP/1.1\r\nHost: local\r\n\r\n";
                    require(next.size() == 35, "test pipelined request length");
                    co_await pace::write(client, "GET /raw HTTP/1.1\r\nHost: local\r\n\r\n" + next);
                    require(
                        pace::as_string_view(co_await client.read_exact(next.size())) == next,
                        "raw takeover lost pipelined bytes"
                    );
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
            routes.mount("/", g::reverse_proxy("/", {url(origin)}));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, upstream));
                    (void)group.spawn(h1::serve(edge, routes));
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
                        require(
                            pace::as_string_view(co_await socket.read_exact(4)) == "ping",
                            "custom upgrade relay bytes"
                        );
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
                        require(pace::as_string_view(co_await socket.read_exact(6)) == "denied", "refusal body");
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
                    require(message && ws_text(*message) == "websocket", "upstream WebSocket frame");
                    co_await peer.send_text(ws_text(*message));
                    (void)co_await peer.receive();
                }
            };
            h::router routes;
            routes.mount("/", g::reverse_proxy("/", {url(origin)}));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(upstream());
                    (void)group.spawn(h1::serve(edge, routes));
                    {
                        auto client =
                            co_await ws::upgrade(co_await tcp::connect(edge.local_endpoint()), "example.test");
                        co_await client.send_text("websocket");
                        const auto message = co_await client.receive();
                        require(message && ws_text(*message) == "websocket", "HTTP/1 WebSocket echo");
                        (void)co_await client.close_gracefully();
                    }
#ifdef PACE_HAS_HTTP2
                    (void)group.spawn(http2::serve(h2, routes));
                    http2::connection client(co_await tcp::connect(h2.local_endpoint()), "example.test");
                    co_await ws::connect(
                        client,
                        "/",
                        [](ws::tunneled_stream& socket) -> task<void>
                        {
                            co_await socket.send_text("websocket");
                            const auto message = co_await socket.receive();
                            require(message && ws_text(*message) == "websocket", "HTTP/2 WebSocket echo");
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
            proxy_tls.alpn = {"h2"};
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
                tls::stream secure(std::move(transport), trust, pace::tls::role::client);
                co_await secure.handshake("localhost");
                h1::secure_connection client(std::move(secure));
                auto request = get("localhost");
                request.keep_alive = false;
                const auto reply = co_await client.request(std::move(request));
                require(reply.body == "origin", "TLS origin through CONNECT");
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, server, reply_with("origin")));
                    (void)group.spawn(h1::serve(h1, routes));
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
                    require(
                        pace::as_string_view(co_await pace::read_exact(tunnel, 4)) == "more",
                        "reading after sending END_STREAM"
                    );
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
                    require(
                        pace::as_string_view(co_await pace::read_exact(tunnel, 4)) == "echo",
                        "extended CONNECT data"
                    );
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
                        received == 16 * frame.size() && in.trailers().get("client-status") == "done",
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
                    (void)group.spawn(http2::serve(edge, routes, {.bounds = limits}));
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "example.test", limits);
                    channel<bool> started(io, 1);
                    unsigned sent = 0;
                    std::string bytes;
                    http::request_stream stream{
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
                            (void)started.try_send(true);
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
                        http::request_stream stream{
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
                                (void)release_upload.try_send(true);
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
                                && pace::as_string_view(header->tlvs.front().value) == std::string("ext\0", 4),
                            "TLV lost in forwarding"
                        );
                    }
                    return h::text("proxy " + std::to_string(header->format == version::v2 ? 2 : 1));
                }
            );
            const auto handler = [&](proxy_protocol::version format)
            { return g::reverse_proxy("/", {url(origin)}, {.upstream_proxy_protocol = format}).as_handler(); };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, routes));
                    (void)group.spawn(h1::serve(v1, handler(version::v1)));
                    (void)group.spawn(h1::serve(v2, handler(version::v2)));
                    (void)group.spawn(h1::serve(untrusted, routes));
                    header announced{
                        .source = tcp::endpoint{"192.0.2.10", 54321},
                        .destination = tcp::endpoint{"198.51.100.2", 443},
                        .tlvs = {{0xea, owned(std::string_view("ext\0", 4))}}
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
                        co_await stalled.write_all(std::span(v2_wire).first(8));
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
                        h1::connection client(std::move(socket));
                        require(
                            (co_await client.request(get("example.test"))).body == (binary ? "proxy 2" : "proxy 1"),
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
         {header{.tlvs = {{0xeb, owned("opaque")}}},
          header{.local = true, .local_payload = owned(std::string_view("a\0b", 3)), .local_family = 0x21}})
    {
        const auto wire = encode(value);
        for (std::size_t prefix = 0; prefix < wire.size(); ++prefix)
        {
            CHECK_FALSE(parse(std::span(wire).first(prefix)));
        }
        auto extended = wire;
        const auto application = pace::as_bytes("application");
        extended.insert(extended.end(), application.begin(), application.end());
        const auto parsed = parse(extended);
        REQUIRE(parsed);
        CHECK(parsed->consumed == wire.size());
        CHECK_FALSE(parsed->value.source);
        CHECK(encode(parsed->value) == wire);
        CHECK_THROWS_AS((void)parse(wire, wire.size() - 1), std::system_error);
    }
    CHECK_THROWS_AS((void)parse(pace::as_bytes("PROXY TCP4 192.0.2.1 192.0.2.2 65536 3\r\n")), std::system_error);
    CHECK_THROWS_AS((void)parse(pace::as_bytes("PROXY UNKNOWN\n")), std::system_error);
    CHECK_FALSE(parse(pace::as_bytes("PROXY UNKNOWN extra\r\n"))->value.source);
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
            server.alpn = {"h2"};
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
                return proxy::access_decision{.allow = true};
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
                    (void)group.spawn(h1::serve(forward, forward_routes));
                    (void)group.spawn(h1::serve(h1, reply_with("origin")));
#ifdef PACE_HAS_HTTP2
                    (void)group.spawn(http2::serve(h2, reply_with("origin")));
#endif
#if defined(PACE_HAS_TLS) && defined(PACE_HAS_HTTP2)
                    (void)group.spawn(http2::serve(tls_origin, server, reply_with("origin")));
#elif defined(PACE_HAS_TLS)
                    (void)group.spawn(h1::serve(tls_origin, server, reply_with("origin")));
#endif
                    for (const bool use_socks : {true, false})
                    {
                        const auto& count = use_socks ? socks_connections : http_connections;
                        const proxy::chain route({use_socks ? socks_url(socks) : url(forward)});
                        if (use_socks)
                        {
                            h::pool_options settings{.proxy = route};
                            co_await verify(std::move(settings), url(h1), count, "HTTP/1.1");
                        }
#ifdef PACE_HAS_HTTP2
                        h::pool_options prior{.version = h::protocol::http2, .proxy = route};
                        co_await verify(std::move(prior), url(h2), count, "HTTP/2");
#endif
#ifdef PACE_HAS_TLS
                        auto origin_trust = client_config();
                        h::pool_options secure{.tls = std::move(origin_trust), .proxy = route};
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
                    h::pool_options environment{.tls = client_config(), .use_environment_proxy = true};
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
                return proxy::access_decision{.allow = true};
            };
            count_second.authorize = [&](const proxy::access_request&)
            {
                ++second_connections;
                return proxy::access_decision{.allow = true};
            };
            count_first.authorize_endpoint = count_second.authorize_endpoint = [](const auto&) { return true; };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(proxy::serve(first, count_first));
                    (void)group.spawn(proxy::serve(second, count_second));
                    (void)group.spawn(h1::serve(origin, reply_with("origin")));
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
            tls::config server;
            server.identity = pace::crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            server.alpn = {"h3"};
            auto origin = quic::listen(io, {"127.0.0.1", 0}, server);
            tcp::listener socks(io, {"127.0.0.1", 0});
            tls::config trust;
            trust.alpn = {"h3"};
            trust.trust =
                pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            int associations = 0;
            proxy::server_options options{.allowed_commands = {proxy::command::connect, proxy::command::udp_associate}};
            options.authorize = [&](const proxy::access_request& request)
            {
                if (request.cmd == proxy::command::udp_associate && request.target.port == 0)
                {
                    ++associations;
                }
                return proxy::access_decision{.allow = true};
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(proxy::serve(socks, options));
                    (void)group.spawn(http3::serve(origin, h::router{}.host("127.0.0.1", reply_with("origin"))));
                    const proxy::chain route({socks_url(socks)});
                    h::client client(
                        io,
                        {.version = h::protocol::http3, .http3_tls = std::move(trust), .proxy = route}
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
                co_await upstream.prepare_proxy_header();
                const auto metadata = upstream.proxy_header();
                require(
                    upstream.remote_endpoint().address == "192.0.2.20" && metadata && metadata->tlvs.size() == 1
                        && pace::as_string_view(metadata->tlvs.front().value) == "test",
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
                        .tlvs = {{0xea, {pace::as_bytes("test").begin(), pace::as_bytes("test").end()}}}
                    };
                    co_await pace::write(socket, encode(metadata));
                    proxy::stream client(std::move(socket));
                    proxy::authentication auth{proxy::no_auth{}};
                    (void)co_await auth.negotiate(client, proxy::role::client, {}, proxy::command::connect);
                    (void)co_await proxy::detail::request_command(
                        client,
                        proxy::command::connect,
                        {peer.address, peer.port}
                    );
                    require(
                        pace::as_string_view(co_await pace::read_exact(client, 6)) == "origin",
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

TEST_CASE("reverse proxy bounds tunnels, keeps an HTTP/1 tunnel's connection slot and limits tunnel lifetimes")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            auto upstream = reply_with("ordinary");
            upstream.get(
                "/upgrade",
                [](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    auto socket = co_await writer.takeover();
                    co_await pace::write(
                        socket,
                        "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n"
                        "Upgrade: test-wire\r\n\r\n"
                    );
                    std::array<std::byte, 32> bytes{};
                    while (const auto count = co_await socket.read_some(bytes))
                    {
                        co_await socket.write_all(std::span(bytes).first(count));
                    }
                    co_await socket.shutdown_write();
                }
            );
            h::router routes;
            g::reverse_proxy_options options{
                .max_connections = 2,
                .max_idle_connections = 1,
                .max_tunnels = 1,
                .timeout = 150ms,
                .idle_timeout = 1s,
                .tunnel_idle_timeout = 2s
            };
            routes.mount("/", g::reverse_proxy("/", {url(origin)}, options));
            routes.mount(
                "/single",
                g::reverse_proxy("/single", {url(origin)}, {.max_connections = 1, .max_idle_connections = 1})
            );
            options.tunnel_timeout = 250ms;
            routes.mount("/total", g::reverse_proxy("/total", {url(origin)}, options));
            constexpr std::string_view upgrade =
                "GET /upgrade HTTP/1.1\r\nHost: local\r\nConnection: Upgrade\r\nUpgrade: test-wire\r\n\r\n";
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, upstream));
                    (void)group.spawn(h1::serve(edge, routes));
                    auto first = co_await tcp::connect(edge.local_endpoint());
                    co_await first.write_all(as_bytes(upgrade));
                    require((co_await read_head(first)).starts_with("HTTP/1.1 101"), "upgrade failed");
                    auto extra = co_await tcp::connect(edge.local_endpoint());
                    co_await extra.write_all(as_bytes(upgrade));
                    require((co_await read_head(extra)).starts_with("HTTP/1.1 503"), "tunnel cap ignored");
                    require(
                        (co_await h1::async_get(io, url(edge))).body == "ordinary",
                        "a tunnel took a slot it does not hold"
                    );
                    auto single = co_await tcp::connect(edge.local_endpoint());
                    co_await pace::write(
                        single,
                        "GET /single/upgrade HTTP/1.1\r\nHost: local\r\nConnection: Upgrade\r\n"
                        "Upgrade: test-wire\r\n\r\n"
                    );
                    require((co_await read_head(single)).starts_with("HTTP/1.1 101"), "single-slot upgrade failed");
                    require(
                        (co_await h1::async_get(io, url(edge) + "/single")).status == 503,
                        "an established HTTP/1 tunnel released its connection slot"
                    );
                    single.close();
                    for (int i = 0; i < 4; ++i)
                    {
                        co_await io.sleep_for(55ms);
                        co_await pace::write(first, "ping");
                        require(
                            pace::as_string_view(co_await first.read_exact(4)) == "ping",
                            "request deadline closed an active tunnel"
                        );
                    }
                    co_await io.sleep_for(1100ms);
                    co_await pace::write(first, "pong");
                    require(
                        pace::as_string_view(co_await first.read_exact(4)) == "pong",
                        "pool idle timeout closed a quiet tunnel"
                    );
                    std::array<std::byte, 1> byte{};
                    require(
                        co_await with_deadline(deadline::after(3s), first.read_some(byte)) == 0,
                        "tunnel inactivity limit did not close the relay"
                    );
                    auto total = co_await tcp::connect(edge.local_endpoint());
                    co_await pace::write(
                        total,
                        "GET /total/upgrade HTTP/1.1\r\nHost: local\r\nConnection: Upgrade\r\n"
                        "Upgrade: test-wire\r\n\r\n"
                    );
                    require((co_await read_head(total)).starts_with("HTTP/1.1 101"), "total limit upgrade failed");
                    co_await pace::write(total, "test");
                    require(
                        pace::as_string_view(co_await total.read_exact(4)) == "test",
                        "tunnel closed before its total limit"
                    );
                    require(
                        co_await with_deadline(deadline::after(1s), total.read_some(byte)) == 0,
                        "tunnel total limit did not close the relay"
                    );
                    group.cancel();
                }
            );
        }
    );
}

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_WEBSOCKET)
TEST_CASE("an ordinary HTTP 200 refusing extended CONNECT does not cool down the upstream")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0}), edge(io, {"127.0.0.1", 0});
            auto upstream = reply_with("normal");
            upstream.get(
                "/ws",
                [](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    co_await writer.start({}, 12);
                    co_await writer.write("SPA fallback");
                }
            );
            auto router = g::reverse_proxy("/", {url(origin)}, {.fail_timeout = 5s}).as_handler();
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, upstream));
                    (void)group.spawn(http2::serve(edge, router));
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "local");
                    bool refused = false;
                    try
                    {
                        co_await websocket::connect(
                            client,
                            "/ws",
                            [](websocket::tunneled_stream&) -> task<void>
                            {
                                throw std::runtime_error("unexpected tunnel");
                                co_return;
                            }
                        );
                    }
                    catch (const websocket::protocol_error& error)
                    {
                        refused = std::string_view(error.what()).find("(status 502)") != std::string_view::npos;
                    }
                    require(refused, "a fallback page accepted the tunnel");
                    require((co_await client.request(get())).body == "normal", "refusal triggered upstream cooldown");
                    co_await client.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
TEST_CASE("classic CONNECT uses the default virtual host or TLS SNI on HTTP/1 and HTTP/2")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener plain1(io, {"127.0.0.1", 0}), plain2(io, {"127.0.0.1", 0});
            tcp::listener tls1(io, {"127.0.0.1", 0}), tls2(io, {"127.0.0.1", 0});
            auto server = server_config("a.example");
            server.alpn = {"h2", "http/1.1"};
            constexpr std::string_view authority = "target.example:8443";
            const auto connect_route = [](std::string name)
            {
                h::router route;
                route.add(
                    "CONNECT",
                    "/",
                    [name = std::move(name)](h::request req, h::body_reader&, h::body_writer& writer) -> task<void>
                    {
                        require(req.target == "target.example:8443", "classic CONNECT target changed");
                        auto tunnel = co_await writer.accept_tunnel();
                        co_await pace::write(tunnel, name);
                        co_await tunnel.shutdown_write();
                    }
                );
                return route;
            };
            auto routes = connect_route("default");
            routes.host(authority, connect_route("target")).host("a.example:443", connect_route("via-sni"));
            auto http1 = [authority](auto& socket, std::string_view expected) -> task<void>
            {
                const auto request =
                    "CONNECT " + std::string(authority) + " HTTP/1.1\r\nHost: " + std::string(authority) + "\r\n\r\n";
                co_await pace::write(socket, request);
                const auto head = co_await read_head(socket);
                require(head.starts_with("HTTP/1.1 200"), "classic HTTP/1 CONNECT rejected");
                require(
                    pace::as_string_view(co_await pace::read_exact(socket, expected.size())) == expected,
                    "wrong HTTP/1 virtual host"
                );
            };
            auto http2_connect = [](http2::connection& client, std::string_view expected) -> task<void>
            {
                auto tunnel = co_await client.open_tunnel({.method = "CONNECT", .target = {}, .body = {}});
                require(
                    pace::as_string_view(co_await pace::read_exact(tunnel, expected.size())) == expected,
                    "wrong HTTP/2 virtual host"
                );
                co_await tunnel.shutdown_write();
                co_await client.close_gracefully();
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(plain1, routes));
                    (void)group.spawn(http2::serve(plain2, routes));
                    (void)group.spawn(h1::serve(tls1, server, routes));
                    (void)group.spawn(http2::serve(tls2, server, routes));
                    auto clear1 = co_await tcp::connect(plain1.local_endpoint());
                    co_await http1(clear1, "default");
                    http2::connection clear2(co_await tcp::connect(plain2.local_endpoint()), std::string(authority));
                    co_await http2_connect(clear2, "default");
                    auto trust = client_config("sni-ca.pem");
                    trust.alpn = {"http/1.1"};
                    auto secure1 = co_await tls::connect(tls1.local_endpoint(), "a.example", {.tls = &trust});
                    co_await http1(secure1, "via-sni");
                    auto trust2 = client_config("sni-ca.pem");
                    trust2.alpn = {"h2"};
                    auto secure2 = co_await tls::connect(tls2.local_endpoint(), "a.example", {.tls = &trust2});
                    http2::connection client(std::move(secure2), std::string(authority));
                    co_await http2_connect(client, "via-sni");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 and HTTP/2 serve TLS over a CONNECT tunnel without TCP endpoints")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            auto server = server_config();
            server.alpn = {"h2", "http/1.1"};
            h::router origin;
            origin.get(
                "/",
                [](const h::request& req)
                {
                    require(
                        req.connection && req.connection->secure && req.connection->server_name == "localhost"
                            && !req.connection->peer && !req.connection->local,
                        "TLS transport metadata"
                    );
                    return h::text("intercepted");
                }
            );
            h::router routes;
            routes.add(
                "CONNECT",
                "/",
                [&](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    auto tunnel = co_await writer.accept_tunnel();
                    tls::stream secure(std::move(tunnel), server);
                    co_await secure.handshake();
                    if (secure.selected_protocol() == "h2")
                    {
                        co_await http2::serve_connection(std::move(secure), origin);
                    }
                    else
                    {
                        co_await h1::serve_connection(std::move(secure), origin);
                    }
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(listener, routes));
                    http2::connection outer(co_await tcp::connect(listener.local_endpoint()), "localhost:443");
                    for (const bool h2 : {false, true})
                    {
                        auto tunnel = co_await outer.open_tunnel({.method = "CONNECT", .target = {}, .body = {}});
                        auto trust = client_config();
                        trust.alpn = {h2 ? "h2" : "http/1.1"};
                        tls::stream secure(std::move(tunnel), trust, pace::tls::role::client);
                        co_await secure.handshake("localhost");
                        if (h2)
                        {
                            auto duplex = relay_access::endpoint(secure);
                            http2::connection inner(h::tunnel::borrow(duplex), "localhost", h::scheme::https);
                            require((co_await inner.request(get())).body == "intercepted", "inner HTTP/2 response");
                            co_await inner.close_gracefully();
                        }
                        else
                        {
                            h1::secure_connection inner(std::move(secure));
                            auto request = get("localhost");
                            request.keep_alive = false;
                            require(
                                (co_await inner.request(std::move(request))).body == "intercepted",
                                "inner HTTP/1 response"
                            );
                        }
                    }
                    co_await outer.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("an incomplete PROXY header does not delay another accept")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            const tcp::listen_options options{.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1"}, 2s, 128}};
            tcp::listener listener(io, {"127.0.0.1", 0}, options);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(listener, reply_with("second")));
                    auto silent = co_await tcp::connect(listener.local_endpoint());
                    auto next = co_await tcp::connect(listener.local_endpoint());
                    // The request shares a write with the end of the v1 header.
                    co_await pace::write(next, "PROXY TCP4 192.0.2.1 198.51.100.1 12345 80\r");
                    co_await pace::write(next, "\nGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
                    const auto validate = [&]() -> task<void>
                    {
                        require((co_await read_head(next)).starts_with("HTTP/1.1 200"), "second peer not served");
                        require(
                            pace::as_string_view(co_await next.read_exact(6)) == "second",
                            "PROXY reader consumed request data"
                        );
                    };
                    co_await with_deadline(deadline::after(500ms), validate());
                    group.cancel();
                }
            );
        }
    );
}

#if defined(PACE_HAS_PROXY) && defined(PACE_HAS_HTTP_CLIENT)
TEST_CASE("HTTP_PROXY authenticates requests and pools across origins")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener forward(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            const auto proxy_url = "http://user:pass@127.0.0.1:" + std::to_string(forward.local_endpoint().port);
            environment_override lower_proxy("http_proxy", nullptr), lower_no_proxy("no_proxy", nullptr);
            environment_override selected("HTTP_PROXY", proxy_url.c_str()), bypass("NO_PROXY", nullptr);
            unsigned connects = 0, forwards = 0;
            std::shared_ptr<const h::connection_info> forwarded_connection;
            h1::server_options policy;
            policy.admit = [&](const h1::request_head& request)
            {
                h1::admission result;
                if (request.method == "CONNECT" && request.target.ends_with(":80"))
                {
                    ++connects;
                    result.rejection = h::text("CONNECT to port 80 denied", 403);
                }
                return result;
            };
            auto handler = h::make_handler(
                [&](h::request req) -> task<h::response>
                {
                    const auto expected_host = forwards == 1 ? "second.example" : "first.example";
                    require(req.header("Host") == expected_host && req.target.starts_with("/page?"), "proxy target");
                    require(req.header("Proxy-Authorization") == "Basic dXNlcjpwYXNz", "proxy authorization missing");
                    if (forwards++ == 0)
                    {
                        forwarded_connection = req.connection;
                    }
                    else if (forwards == 2)
                    {
                        require(req.connection == forwarded_connection, "proxy connection not reused across origins");
                    }
                    auto reply = co_await h1::async_get(io, url(origin) + req.target);
                    co_return h::text(std::move(reply.body), reply.status);
                }
            );
            h::router upstream;
            upstream.get("/page", [](h::request req) { return h::text(req.target); });
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(forward, handler, policy));
                    (void)group.spawn(h1::serve(origin, upstream));
                    auto probe = co_await tcp::connect(forward.local_endpoint());
                    co_await pace::write(probe, "CONNECT first.example:80 HTTP/1.1\r\nHost: first.example:80\r\n\r\n");
                    require((co_await read_head(probe)).starts_with("HTTP/1.1 403"), "CONNECT policy did not reject");
                    h::client client(io, {.use_environment_proxy = true});
                    require(
                        (co_await client.get("http://first.example/page?one")).body == "/page?one",
                        "HTTP_PROXY first origin"
                    );
                    require(
                        (co_await client.get("http://second.example/page?two")).body == "/page?two",
                        "HTTP_PROXY second origin"
                    );
                    const proxy::chain route({proxy_url});
                    auto one_shot =
                        co_await h1::async_get(io, "http://first.example/page?three", {}, {.proxy = &route});
                    require(one_shot.body == "/page?three", "one-shot HTTP request did not use absolute form");
                    require(connects == 1 && forwards == 3, "HTTP client attempted CONNECT or missed a proxy request");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("proxied HTTP/1 retires idle EOF and retries an idempotent exchange once before response bytes")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            for (const bool secure : {
#ifdef PACE_HAS_TLS
                     true,
#endif
                     false
                 })
            {
                tcp::listener socks(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
                auto config = server_config();
                config.alpn = {"http/1.1"};
#endif
                const auto serve_origin = [&](auto& stream, int accepted) -> task<void>
                {
                    const auto head = co_await read_head(stream);
                    if (accepted == 3)
                    {
                        require(head.starts_with("POST / HTTP/1.1"), "POST did not get a fresh connection");
                        require(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "body", "POST body");
                    }
                    co_await pace::write(
                        stream,
                        "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n" + std::to_string(accepted)
                    );
                    if (accepted == 1)
                    {
                        // Close in the exchange, after the request arrived and before any response bytes.
                        const auto next_head = co_await read_head(stream);
                        require(next_head.starts_with("GET / HTTP/1.1"), "client did not reuse socket");
                    }
                    else if (accepted == 2)
                    {
                        co_await io.sleep_for(30ms);
                    }
                    co_await stream.shutdown_write();
                };
                const auto origin_server = [&]() -> task<void>
                {
                    for (int accepted = 1; accepted <= 3; ++accepted)
                    {
                        auto stream = co_await origin.accept();
#ifdef PACE_HAS_TLS
                        if (secure)
                        {
                            auto tls_stream = co_await tls::accept(std::move(stream), config);
                            co_await serve_origin(tls_stream, accepted);
                            continue;
                        }
#endif
                        co_await serve_origin(stream, accepted);
                    }
                };
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        proxy::server_options permission;
                        permission.authorize_endpoint = [](const auto&) { return true; };
                        (void)group.spawn(proxy::serve(socks, permission));
                        (void)group.spawn(origin_server());
                        h::pool_options settings{
                            .upgrades = h::upgrade_policy::http3,
                            .proxy = proxy::chain({socks_url(socks)})
                        };
#ifdef PACE_HAS_TLS
                        settings.tls = client_config();
#endif
                        h::client client(io, std::move(settings));
                        const auto address = url(origin, secure);
                        require((co_await client.get(address)).body == "1", "first origin response");
                        require((co_await client.get(address)).body == "2", "reused exchange was not retried");
                        co_await io.sleep_for(200ms);
                        require(
                            (co_await client.post(address, "body", "text/plain")).body == "3",
                            "idle EOF was not retired"
                        );
                        group.cancel();
                    }
                );
            }
        }
    );
}
#endif

namespace
{
pace::task<void> hold_slot(pace::gateway::connection_slot)
{
    co_return;
}
} // namespace

TEST_CASE("a connection slot returns its place when its task is destroyed, started or not")
{
    pace::gateway::connection_cap cap;
    cap.limit = 2;
    {
        pace::gateway::connection_slot first(cap);
        pace::gateway::connection_slot second(cap);
        const pace::gateway::connection_slot third(cap);
        CHECK(first);
        CHECK(second);
        CHECK(!third);
        CHECK(cap.open.load() == 2);
        // A task that never runs still owns the slot it was given.
        {
            const auto unstarted = hold_slot(std::move(first));
            CHECK(cap.open.load() == 2);
        }
        CHECK(cap.open.load() == 1);
        auto moved = std::move(second);
        CHECK(cap.open.load() == 1);
    }
    CHECK(cap.open.load() == 0);
}

TEST_CASE("worker activity counts each repeatedly used connection once per period and forgets idle workers")
{
    g::worker_activity workers(2);
    std::array<std::array<g::worker_activity::sample, 8>, 2> peers{};
    const auto start = std::chrono::steady_clock::time_point{} + 2s;
    const auto observe = [&](std::size_t id, unsigned period)
    {
        const auto now = start + 125ms * period;
        unsigned moves = 0;
        for (auto& sample : peers[id])
        {
            moves += workers.choose(id, sample, now) != id;
            moves += workers.choose(id, sample, now) != id;
            CHECK(workers.choose(id, sample, now) == id);
        }
        return moves;
    };
    CHECK(observe(0, 0) == 0);
    CHECK(observe(1, 0) == 0);
    CHECK(observe(0, 1) == 0);
    CHECK(observe(1, 1) == 0);
    CHECK(observe(0, 2) == 0);
    CHECK(observe(0, 3) == 2);
    CHECK(observe(0, 7) == 0);
}

TEST_CASE("worker activity ignores a brief slowdown and rotates among equally quiet peers")
{
    g::worker_activity workers(4);
    std::array<std::array<g::worker_activity::sample, 24>, 4> peers{};
    const auto start = std::chrono::steady_clock::time_point{} + 2s;
    for (unsigned period = 0; period != 7; ++period)
    {
        const auto now = start + 125ms * period;
        std::array<unsigned, 4> targets{};
        for (std::size_t id = 0; id < (period < 5 ? peers.size() : 1); ++id)
        {
            const auto count = id == 1 && period == 2 ? 8U : 24U;
            for (unsigned i = 0; i < count; ++i)
            {
                auto& sample = peers[id][i];
                const auto target = workers.choose(id, sample, now);
                if (target != id)
                {
                    CHECK(id == 0);
                    ++targets.at(target);
                }
                // Slower peers complete only once per sample period.
                if (id == 0 || period == 0)
                {
                    CHECK(workers.choose(id, sample, now) == id);
                }
            }
        }
        const auto expected = period == 6 ? 2U : 0U;
        for (std::size_t peer = 1; peer < peers.size(); ++peer)
        {
            CHECK(targets[peer] == expected);
        }
    }
}

TEST_CASE("worker activity sees a recovered peer before its first response of the next period")
{
    for (const bool recovered : {false, true})
    {
        g::worker_activity workers(2);
        std::array<std::array<g::worker_activity::sample, 32>, 2> peers{};
        const auto start = std::chrono::steady_clock::time_point{} + 2s;
        const auto observe = [&](unsigned worker, unsigned period, unsigned count)
        {
            const auto now = start + 125ms * period;
            unsigned moves = 0;
            for (unsigned i = 0; i < count; ++i)
            {
                moves += workers.choose(worker, peers[worker][i], now) != worker;
            }
            return moves;
        };
        CHECK(observe(0, 0, 32) == 0);
        CHECK(observe(1, 0, 8) == 0);
        CHECK(observe(0, 1, 32) == 0);
        CHECK(observe(1, 1, recovered ? 32 : 8) == 0);
        // The busy worker crosses the boundary first. The peer's previous
        // period is still observable, including a recovery after startup.
        CHECK(observe(0, 2, 32) == (recovered ? 0U : 8U));
    }
}

TEST_CASE("a rejected keep-alive move keeps its original worker and request budget")
{
    g::worker_activity activity(2);
    std::vector<g::keep_alive_transfer> busy(32, g::keep_alive_transfer{activity, 1, {}});
    std::array<g::worker_activity::sample, 8> quiet{};
    const auto start = std::chrono::steady_clock::time_point{} + 2s;
    unsigned moved = 0;
    for (unsigned period = 0; period < 3; ++period)
    {
        const auto now = start + 125ms * period;
        for (auto& entry : busy)
        {
            const auto served = 100U + period;
            if (entry.requested(served, now))
            {
                ++moved;
                CHECK(entry.target == 0);
                CHECK(entry.position.served == served);
                CHECK(entry.position.idle_since == now);
                // The destination filled between selection and delivery.
                entry.target = 1;
                CHECK_FALSE(entry.requested(served + 1, now));
                CHECK(entry.position.served == served);
                CHECK(entry.position.idle_since == now);
            }
            CHECK(entry.target == 1);
        }
        for (auto& entry : quiet)
        {
            (void)activity.choose(0, entry, now);
        }
    }
    CHECK(moved == 8);
}

TEST_CASE("worker activity limits offers by the sustained gap when several senders share a target")
{
    for (const unsigned quiet : {248U, 232U, 128U})
    {
        g::worker_activity workers(3);
        std::array<std::array<g::worker_activity::sample, 256>, 3> peers{};
        const auto start = std::chrono::steady_clock::time_point{} + 2s;
        for (unsigned period = 0; period != 7; ++period)
        {
            const auto now = start + 125ms * period;
            // Worker 1 reports a brief dip in period 1 and a sustained gap from period 3.
            for (const auto id : {1U, 0U, 2U})
            {
                const auto count = id == 1 && (period == 1 || period >= 3) ? quiet : 256U;
                unsigned moves = 0;
                for (unsigned i = 0; i < count; ++i)
                {
                    auto& sample = peers[id][i];
                    const auto target = workers.choose(id, sample, now);
                    if (target != id)
                    {
                        CHECK(target == 1);
                        ++moves;
                    }
                    CHECK(workers.choose(id, sample, now) == id);
                }
                // Each sender sees the same report until the next sampling period.
                const auto limit = quiet == 232 ? 2U : 32U;
                CHECK(moves == (quiet != 248 && period >= 5 && id != 1 ? limit : 0U));
            }
        }
    }
}

TEST_CASE("worker activity does not throttle a lone busy source in a large worker pool")
{
    g::worker_activity workers(64);
    std::array<g::worker_activity::sample, 48> peers{};
    const auto start = std::chrono::steady_clock::time_point{} + 2s;
    for (unsigned period = 0; period != 3; ++period)
    {
        const auto now = start + 125ms * period;
        unsigned moves = 0;
        for (auto& sample : peers)
        {
            moves += workers.choose(0, sample, now) != 0;
        }
        CHECK(moves == (period == 2 ? 12U : 0U));
    }
}

TEST_CASE("worker activity rotates a fractional correction among otherwise equal senders")
{
    g::worker_activity workers(16);
    std::array<std::array<g::worker_activity::sample, 64>, 16> peers{};
    std::array<unsigned, 16> offers{};
    const auto start = std::chrono::steady_clock::time_point{} + 2s;
    // A gap of 16 gives the pool four offers per period. Keep the reported
    // loads stable for four eligible periods so every sender gets a turn.
    for (unsigned period = 0; period != 6; ++period)
    {
        const auto now = start + 125ms * period;
        for (unsigned id = 0; id < peers.size(); ++id)
        {
            for (unsigned i = 0; i < (id ? 64U : 48U); ++i)
            {
                const auto target = workers.choose(id, peers[id][i], now);
                if (target != id)
                {
                    CHECK(period >= 2);
                    CHECK(target == 0);
                    ++offers[id];
                }
            }
        }
    }
    CHECK(offers[0] == 0);
    for (unsigned id = 1; id < offers.size(); ++id)
    {
        CHECK(offers[id] == 1);
    }
}

TEST_CASE("worker activity limits small senders sharing one idle destination")
{
    g::worker_activity workers(8);
    std::array<std::array<g::worker_activity::sample, 32>, 7> peers{};
    const auto start = std::chrono::steady_clock::time_point{} + 2s;
    for (unsigned period = 0; period != 3; ++period)
    {
        const auto now = start + 125ms * period;
        for (unsigned id = 0; id < peers.size(); ++id)
        {
            unsigned moves = 0;
            for (auto& sample : peers[id])
            {
                const auto target = workers.choose(id, sample, now);
                if (target != id)
                {
                    CHECK(target == 7);
                    ++moves;
                }
            }
            CHECK(moves == (period == 2 ? 4U : 0U));
        }
    }
}

#ifndef _WIN32
TEST_CASE("idle HTTP handoff preserves queue time and falls back to a usable socket on saturation")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            g::connection_cap cap;
            cap.limit = 2;
            g::worker_balance balance(2, true);
            balance.add(io);
            balance.inbox.emplace_back(io, 1);
            auto client = co_await tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            g::connection_slot local(cap);
            require(!balance.handoff(0, server, {}, local), "first connection stayed local");
            auto queued = co_await tcp::connect(listener.local_endpoint());
            auto second = co_await listener.accept();
            g::connection_slot remote(cap);
            require(balance.handoff(0, second, {}, remote), "could not fill destination inbox");
            const g::keep_alive_position position{3, std::chrono::steady_clock::now() - 5s};
            require(!balance.move_idle(0, 1, server, local, position), "full inbox accepted another connection");
            require(server.is_open() && local && balance.active[0] == 1 && balance.active[1] == 1, "lost owner");
            co_await client.write_all(as_bytes("x"));
            require(as_string_view(co_await server.read_exact(1)) == "x", "detached socket did not rearm");
            auto item = balance.inbox[1].try_receive();
            item.reset();
            require(balance.move_idle(0, 1, server, local, position), "idle handoff failed");
            auto delivered = balance.inbox[1].try_receive();
            require(delivered && delivered->position.served == 3 && cap.open == 1, "lost connection accounting");
            auto socket = std::move(delivered->socket).take(io);
            g::keep_alive_transfer transfer{balance.activity, 1, delivered->position};
            bool called = false;
            const h::handler handler = [&]
            {
                called = true;
                return h::text("unexpected");
            };
            h1::server_options options;
            options.header_timeout = 1s;
            co_await client.write_all(as_bytes("GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"));
            co_await h1::serve_prefixed_http1(socket, handler, options, {}, {}, nullptr, &transfer);
            require(!called, "queue time restarted the HTTP header deadline");
        }
    );
}
#endif

TEST_CASE("accepted HTTP/1 sessions retain the listener lease and resumed request budget")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            g::worker_balance balance(2, true);
            balance.add(io);
            balance.add(io);
            const h1::gateway_worker worker{&balance, 0};
            g::connection_cap cap;
            cap.limit = 1;
            h1::server_options options;
            options.header_timeout = 5s;
            options.bounds.max_requests_per_connection = 5;
            unsigned calls = 0;
            const h::handler route = [&](const h::request& req) -> task<h::response>
            {
                ++calls;
                co_await io.yield();
                co_return h::text(req.target);
            };
            for (const bool expired : {false, true})
            {
                auto client = co_await tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                g::connection_slot slot(cap);
                require(slot && !balance.handoff(0, server, {}, slot), "first reservation did not stay local");
                const auto since = std::chrono::steady_clock::now() - (expired ? 10s : 0s);
                if (expired)
                {
                    co_await pace::write(client, "GET /late HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
                }
                co_await with_task_group(
                    {.deadline = deadline::after(5s)},
                    [&](task_group& group) -> task<void>
                    {
                        auto& shared = h1::gateway_connections::attach(group, route, options, nullptr);
                        h1::start_prefixed_http1(
                            std::move(server),
                            {},
                            {},
                            shared,
                            std::move(slot),
                            group_access::isolated_root(group),
                            worker,
                            {3, since}
                        );
                        if (expired)
                        {
                            co_return;
                        }
                        require(cap.open == 1 && balance.active[0] == 1, "lost a live reservation");
                        co_await pace::write(client, "GET /a HTTP/1.1\r\nHost: x\r\n\r\n");
                        require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "bad resumed status");
                        require(as_string_view(co_await client.read_exact(2)) == "/a", "bad first response");
                        require(cap.open == 1 && !g::connection_slot(cap), "idle session returned its slot early");
                        co_await pace::write(client, "GET /b HTTP/1.1\r\nHost: x\r\n\r\n");
                        require((co_await read_head(client)).starts_with("HTTP/1.1 200"), "lost last response");
                        require(as_string_view(co_await client.read_exact(2)) == "/b", "bad last response");
                    }
                );
                std::array<std::byte, 1> tail{};
                const auto read = co_await client.read_some(as_result, tail);
                require(!read || !read.value(), "acceptance restarted the request limit or head timeout");
                require(cap.open == 0 && balance.active[0] == 0 && balance.active[1] == 0, "leaked a reservation");
                require(calls == 2, "unexpected handler dispatch");
            }
        }
    );
}

TEST_CASE("accepted HTTP/1 sessions drain separately while sharing a listener group")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const h1::gateway_worker worker{nullptr, 0};
            h::drain_signal drain;
            g::connection_cap cap;
            cap.limit = 2;
            const h1::server_options options;
            channel<int> started(io, 1);
            channel<int> finish(io, 1);
            std::array<std::shared_ptr<const h::connection_info>, 2> addresses{};
            const h::handler route = [&](const h::request& req) -> task<h::response>
            {
                const bool hold = req.target == "/a";
                addresses[hold ? 0 : 1] = req.connection;
                if (hold)
                {
                    (void)co_await started.send(1);
                    (void)co_await finish.receive();
                }
                co_return h::text(req.target);
            };
            auto first = co_await tcp::connect(listener.local_endpoint());
            auto first_socket = co_await listener.accept();
            auto second = co_await tcp::connect(listener.local_endpoint());
            auto second_socket = co_await listener.accept();
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    auto& shared = h1::gateway_connections::attach(group, route, options, &drain);
                    for (auto* socket : {&first_socket, &second_socket})
                    {
                        h1::start_prefixed_http1(
                            std::move(*socket),
                            {},
                            {},
                            shared,
                            g::connection_slot(cap),
                            group_access::isolated_root(group),
                            worker,
                            {}
                        );
                    }
                    co_await pace::write(first, "GET /a HTTP/1.1\r\nHost: a\r\n\r\n");
                    (void)co_await started.receive();
                    co_await pace::write(second, "GET /b HTTP/1.1\r\nHost: b\r\n\r\n");
                    require((co_await read_head(second)).starts_with("HTTP/1.1 200"), "second response");
                    require(as_string_view(co_await second.read_exact(2)) == "/b", "second body");
                    require(cap.open == 2, "listener lost a live lease");
                    drain.request();
                    std::array<std::byte, 1> tail{};
                    require((co_await second.read_some(tail)) == 0, "drain left the idle socket open");
                    (void)co_await finish.send(1);
                    require((co_await read_head(first)).starts_with("HTTP/1.1 200"), "active handler ended early");
                    require(as_string_view(co_await first.read_exact(2)) == "/a", "lost suspended request");
                    require((co_await first.read_some(tail)) == 0, "drain left the active socket open");
                }
            );
            require(cap.open == 0, "drained sessions leaked leases");
            require(addresses[0] && addresses[1] && addresses[0] != addresses[1], "connection metadata was shared");
        }
    );
}

TEST_CASE("gateway reserves queued accepts and falls back locally when the destination stops")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            g::connection_cap cap;
            cap.limit = 3;
            {
                g::worker_balance balance(2);
                balance.add(io);
                balance.add(io);
                auto first = co_await tcp::connect(listener.local_endpoint());
                auto local = co_await listener.accept();
                g::connection_slot held(cap);
                require(!balance.handoff(0, local, {}, held), "tie stays local");
                auto second = co_await tcp::connect(listener.local_endpoint());
                auto remote = co_await listener.accept();
                g::connection_slot sent(cap);
                const auto expires = deadline::after(5s);
                require(balance.handoff(0, remote, expires, sent), "lighter worker reserved");
                require(!remote.is_open() && !sent && cap.open == 2, "queue owns socket and cap slot");
                auto item = balance.inbox[1].try_receive();
                require(item && item->expires.time() == expires.time(), "deadline preserved");
                item.reset();
                require(cap.open == 1 && balance.active[1] == 0, "abandoned delivery released both slots");
                balance.inbox[1].close();
                auto third = co_await tcp::connect(listener.local_endpoint());
                auto retry = co_await listener.accept();
                g::connection_slot kept(cap);
                require(!balance.handoff(0, retry, {}, kept), "closed receiver falls back");
                require(retry.is_open() && kept && balance.active[0] == 2 && balance.active[1] == 0, "local ownership");
                co_await retry.write_all(as_bytes("x"));
                require(as_string_view(co_await third.read_exact(1)) == "x", "fallback remains usable");
#ifndef _WIN32
                co_await third.write_all(as_bytes("a"));
                require(as_string_view(co_await retry.read_exact(1)) == "a", "first registered read");
                const g::keep_alive_position cursor{7, std::chrono::steady_clock::now()};
                require(!balance.move_idle(0, 1, retry, kept, cursor), "closed inbox accepted idle socket");
                require(retry.is_open() && kept && balance.active[0] == 2 && balance.active[1] == 0, "restored slots");
                co_await third.write_all(as_bytes("b"));
                require(
                    as_string_view(co_await retry.read_exact(1)) == "b",
                    "detached socket could not register again"
                );
#endif
            }
            require(cap.open == 0, "all places returned");
        }
    );
}
