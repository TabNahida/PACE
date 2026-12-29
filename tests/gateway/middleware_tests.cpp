#include <pace/pace.hpp>
#include "http/proxy_route.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using test::require;

http::request get(std::string target)
{
    return {.method = "GET", .target = std::move(target), .headers = {{"Host", "localhost"}}};
}

http::middleware mark(std::string& order, char enter, char leave)
{
    return {
        .before = [&, enter](http::request& req) -> task<std::optional<http::response>>
        {
            order += enter;
            req.headers.set("X-Entered", order);
            if (req.header("X-Stop") == std::string(1, enter))
            {
                co_return http::text("rejected", 403);
            }
            co_return std::nullopt;
        },
        .head =
            [&, leave](unsigned, http::header_map& fields)
        {
            order += leave;
            fields.set("X-Order", order);
        }
    };
}

TEST_CASE("Response-only middleware preserves synchronous dispatch and moves the first content type")
{
    auto handler = http::wrap(
        [] { return http::text("inline"); },
        {.head = [](unsigned, http::header_map& fields)
         {
             fields.set("content-type", "application/example-with-a-long-subtype");
             fields.append("Content-Type", "application/duplicate");
         }}
    );
    auto nested =
        http::wrap(handler, {.head = [](unsigned, http::header_map& fields) { fields.set("X-Order", "outer"); }});
    const auto* direct = http::detail::handler_access::get(nested);
    REQUIRE(direct != nullptr);
    REQUIRE(direct->call_sync != nullptr);
    auto req = get("/inline");
    const auto reply = direct->call_sync(*direct, req);
    CHECK(reply.body == "inline");
    CHECK(reply.content_type == "application/example-with-a-long-subtype");
    CHECK_FALSE(reply.headers.contains("Content-Type"));
    CHECK(reply.header("x-order") == "outer");

    auto guarded = http::wrap(
        handler,
        {.before = [](http::request&) -> task<std::optional<http::response>> { co_return std::nullopt; }}
    );
    const auto* suspended = http::detail::handler_access::get(guarded);
    REQUIRE(suspended != nullptr);
    CHECK(suspended->call_sync == nullptr);
    auto invalid = http::wrap(
        handler,
        {.head = [](unsigned, http::header_map& fields) { fields.set("Transfer-Encoding", "chunked"); }}
    );
    const auto* edited = http::detail::handler_access::get(invalid);
    REQUIRE(edited != nullptr);
    REQUIRE(edited->call_sync != nullptr);
    CHECK_THROWS_AS(edited->call_sync(*edited, req), std::invalid_argument);
}

TEST_CASE("Middleware decorates registered and future routes and unwinds only entered steps")
{
    run(
        [](io_context& io) -> task<void>
        {
            std::string order;
            http::router routes;
            auto handler = [&](const http::request& req)
            {
                require(req.header("X-Entered") == "ABC", "request edits visible to the handler");
                order += 'H';
                return http::text(std::string(req.path_param("id")));
            };
            routes.get("/old", handler).get("/users/:id", handler).get("/assets/*", handler);
            routes.post(
                "/users/:other",
                [](const http::request& req) { return http::text(std::string(req.path_param("other"))); }
            );
#ifdef PACE_HAS_HTTP_REGEX
            routes.get_regex(R"(/regex/(?P<id>[0-9]+))", handler);
#endif
            routes.use(mark(order, 'A', 'a'));
            routes.use(mark(order, 'B', 'b')).get("/new", handler);
            routes.use(mark(order, 'C', 'c'));
            routes.get("/future/{id}", handler);
            routes.get(
                "/suspend/:id",
                http::wrap(
                    handler,
                    {.before = [&](http::request& req) -> task<std::optional<http::response>>
                     {
                         co_await io.yield();
                         require(req.path_param("id") == "42", "path binding before a suspending filter");
                         co_return std::nullopt;
                     }}
                )
            );

            for (const auto* path : {"/old", "/new", "/assets/a/b", "/users/42", "/future/42", "/suspend/42"})
            {
                order.clear();
                auto reply = co_await routes(get(path));
                require(reply.header("x-order") == "ABCHcba", "outer first and outer last");
                if (std::string_view(path).ends_with("42"))
                {
                    require(reply.body == "42", "handler retained bound parameter");
                }
            }
            order.clear();
            auto post = get("/users/123");
            post.method = "POST";
            require((co_await routes(post)).body == "123" && order == "ABCcba", "per-method capture names");
#ifdef PACE_HAS_HTTP_REGEX
            order.clear();
            require(
                (co_await routes(get("/regex/42"))).body == "42" && order == "ABCHcba",
                "regular expression capture"
            );
#endif
            order.clear();
            auto req = get("/new");
            req.headers.append("X-Stop", "B");
            const auto stopped = co_await routes(std::move(req));
            require(stopped.status == 403 && order == "ABba", "skip handler and remaining steps");
            order.clear();
            require((co_await routes(get("/missing"))).status == 404, "ordinary miss");
            routes.not_found([] { return http::text("custom", 404); });
            require((co_await routes(get("/missing"))).body == "custom", "custom miss");
            auto method = get("/new");
            method.method = "POST";
            require((co_await routes(method)).status == 405 && order.empty(), "unmatched method");
            routes.method_not_allowed([] { return http::text("method", 405); });
            require((co_await routes(method)).body == "method" && order.empty(), "custom 405 outside scope");
            auto saved = http::wrap([] { return http::text("saved"); }, mark(order, 'X', 'x'))(get("/"));
            require((co_await std::move(saved)).header("x-order") == "Xx", "temporary wrapper stays alive");
        }
    );
}

TEST_CASE("Middleware preserves mounted and virtual host scopes across copy and publication")
{
    run(
        [](io_context&) -> task<void>
        {
            std::string order;
            http::router child;
            child.use(mark(order, 'C', 'c')).get("/site/x", [] { return http::text("child"); });
            http::router root;
            root.mount("/site", child);
            root.host("one.test", child);
            root.use(mark(order, 'A', 'a')).host("two.test", child);
            const auto frozen = root;
            root.use(mark(order, 'B', 'b'));
            for (const auto* name : {"one.test", "two.test", "localhost"})
            {
                auto req = get("/site/x");
                req.headers.set("Host", name);
                order.clear();
                require((co_await root(req)).header("x-order") == "ABCcba", "nested host or mount");
                order.clear();
                require((co_await frozen(req)).header("x-order") == "ACca", "copy before new filter");
            }
            http::router live({.dynamic = true});
            live.publish(root);
            http::handler bound = live;
            auto current = live.snapshot();
            live.use(mark(order, 'D', 'd'));
            order.clear();
            require((co_await bound(get("/site/x"))).header("x-order") == "ABDCcdba", "new live chain");
            order.clear();
            require((co_await current(get("/site/x"))).header("x-order") == "ABCcba", "old snapshot");
            order.clear();
            require((co_await child(get("/site/x"))).header("x-order") == "Cc", "unmodified child");
        }
    );
}

TEST_CASE("Middleware keeps a selected dynamic streaming route through suspension")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0});
            http::router live({.dynamic = true});
            auto token = std::make_shared<int>(1);
            std::weak_ptr<int> old = token;
            live.get(
                "/item/:id",
                [](http::request req, http::body_reader&, http::body_writer& out) -> task<void>
                {
                    require(req.path_param("id") == "42", "streaming handler capture");
                    co_await out.start({.status = 200}, 3);
                    co_await out.write("old");
                }
            );
            live.use(
                {.before = [&](http::request& req) -> task<std::optional<http::response>>
                 {
                     require(req.path_param("id") == "42", "streaming middleware capture");
                     http::router next;
                     next.get("/item/:id", [] { return http::text("new"); });
                     live.publish(std::move(next));
                     co_await io.yield();
                     co_return std::nullopt;
                 },
                 .head = [token](unsigned, http::header_map& fields)
                 { fields.set("X-Generation", std::to_string(*token)); }}
            );
            token.reset();
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(edge, live));
                    http1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    auto first = co_await client.request(get("/item/42"));
                    require(first.body == "old" && first.header("x-generation") == "1", "pinned old middleware");
                    auto second = co_await client.request(get("/item/42"));
                    require(second.body == "new" && !second.headers.contains("x-generation"), "published replacement");
                    require(old.expired(), "retired chain released after the exchange");
                    group.cancel();
                }
            );
        }
    );
}

template <class Client>
task<void> check_middleware(Client& client, unsigned& heads, unsigned& reads)
{
    const auto start = heads;
    auto reply = co_await client.request(get("/buffer"));
    require(reply.body == "buffer" && reply.header("x-final") == "yes", "buffered handler");
    auto req = get("/upload");
    req.method = "POST";
    req.body = "part one and part two";
    const auto count = reads;
    reply = co_await client.request(req);
    require(reply.body == req.body && reply.header("x-final") == "yes" && reads == count + 1, "streamed upload");
    reply = co_await client.request(get("/proxy/item"));
    require(reply.body == "upstream" && reply.header("x-final") == "yes", "native proxy");
    require(reply.header("x-order") == "proxy-inner-outer", "nested head order");
    // HTTP/1 closes a rejected upload with unread bytes. Test it last.
    req.headers.append("X-Reject", "yes");
    reply = co_await client.request(req);
    require(reply.status == 403 && reply.header("x-final") == "yes" && reads == count + 1, "short circuit");
    require(heads == start + 4, "one head callback per exchange");
}

#ifdef PACE_HAS_WEBSOCKET
template <class Socket>
task<void> exchange_message(Socket& socket)
{
    co_await socket.send_text("echo");
    auto reply = co_await socket.receive();
    require(reply && std::get<std::string>(reply->payload) == "echo", "WebSocket echo");
    require(co_await socket.close_gracefully(1000, {}, 2s), "WebSocket close");
}
#endif

TEST_CASE("Middleware preserves streaming uploads, proxy paths, WebSocket and extended CONNECT")
{
    run(
        [](io_context& io) -> task<void>
        {
            unsigned heads = 0;
            unsigned reads = 0;
            unsigned last = 0;
            tcp::listener edge(io, {"127.0.0.1", 0});
            tcp::listener backend(io, {"127.0.0.1", 0});
            gateway::reverse_proxy_options options;
            options.response_headers = [](unsigned, http::header_map& fields) { fields.set("X-Order", "proxy"); };
            gateway::reverse_proxy proxy(
                "/proxy",
                {"http://127.0.0.1:" + std::to_string(backend.local_endpoint().port)},
                options
            );
            http::router routes;
            routes.get(
                "/buffer",
                [](const http::request& req)
                {
                    require(req.header("x-entered") == "yes", "pre-handler edit");
                    return http::text("buffer");
                }
            );
            routes.post(
                "/upload",
                [&](const http::request& req, http::body_reader& in, http::body_writer& out) -> task<void>
                {
                    ++reads;
                    require(req.body.empty() && req.header("x-entered") == "yes", "no pre-buffering");
                    co_await out.start({.status = 200});
                    for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                    {
                        co_await out.write(chunk);
                    }
                }
            );
            routes.mount(
                "/proxy",
                http::wrap(
                    proxy.as_handler(),
                    {.head = [](unsigned, http::header_map& fields)
                     {
                         require(fields.get("x-order") == "proxy", "proxy before explicit wrapper");
                         fields.set("x-order", "proxy-inner");
                     }}
                )
            );

#ifdef PACE_HAS_WEBSOCKET
            const auto chat = websocket::accept_handler(
                [](websocket::tunneled_stream& socket) -> task<void>
                {
                    while (auto message = co_await socket.receive())
                    {
                        co_await socket.send(std::move(*message));
                    }
                },
                {"chat"}
            );
            routes.get("/chat", chat).add("CONNECT", "/chat", chat);
#endif
            routes.use(
                {.before = [](http::request& req) -> task<std::optional<http::response>>
                 {
                     if (req.header("X-Reject") == "yes")
                     {
                         co_return http::text("blocked", 403);
                     }
                     req.headers.set("X-Entered", "yes");
                     co_return std::nullopt;
                 },
                 .head =
                     [&](unsigned status, http::header_map& fields)
                 {
                     ++heads;
                     last = status;
                     if (fields.contains("x-order"))
                     {
                         require(fields.get("x-order") == "proxy-inner", "inner before outer");
                         fields.set("x-order", "proxy-inner-outer");
                     }
                     fields.set("X-Final", "yes");
                 }}
            );
            http::handler root = routes;
            auto request = get("/proxy/item");
            const auto* selected = http::detail::select_stream(root, request);
            require(selected && selected->target<http::proxy_route>(), "preserve direct proxy selection");

#ifdef PACE_HAS_HTTP2
            tcp::listener second(io, {"127.0.0.1", 0});
#endif
#ifdef PACE_HAS_HTTP3
            const auto certs = test::certificates();
            tls::config server;
            tls::config client;
            server.identity = crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            server.alpn = {"h3"};
            client.trust = crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            client.alpn = {"h3"};
            quic::listener third(io, {"127.0.0.1", 0}, server);
#endif
            co_await with_task_group(
                {.deadline = deadline::after(15s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        http1::serve(
                            backend,
                            http::make_handler(
                                [](const http::request& req)
                                {
                                    require(req.header("x-entered") == "yes", "upstream received middleware value");
                                    return http::text("upstream");
                                }
                            )
                        )
                    );
                    (void)group.spawn(http1::serve(edge, root));
                    http1::connection one(co_await tcp::connect(edge.local_endpoint()));
                    co_await check_middleware(one, heads, reads);
                    require(last == 403, "early response status");
                    auto blocked = co_await tcp::connect(edge.local_endpoint());
                    co_await write(
                        blocked,
                        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 9\r\n"
                        "Expect: 100-continue\r\nX-Reject: yes\r\n\r\n"
                    );
                    std::string wire;
                    std::array<std::byte, 2048> buffer{};
                    while (!wire.ends_with("\r\n\r\nblocked"))
                    {
                        const auto n = co_await blocked.read_some(buffer);
                        require(n > 0, "early response without body");
                        wire.append(as_string_view(std::span(buffer).first(n)));
                    }
                    require(wire.starts_with("HTTP/1.1 403") && reads == 1, "no 100 Continue or body read");
                    blocked.close();
#ifdef PACE_HAS_WEBSOCKET
                    auto classic = co_await websocket::connect(edge.local_endpoint(), "localhost", "/chat", {"chat"});
                    co_await exchange_message(classic);
                    require(last == 101 && heads == 6, "HTTP/1 Upgrade head");
#endif

#ifdef PACE_HAS_HTTP2
                    (void)group.spawn(http2::serve(second, root));
                    http2::connection two(co_await tcp::connect(second.local_endpoint()), "localhost");
                    co_await check_middleware(two, heads, reads);
#ifdef PACE_HAS_WEBSOCKET
                    const auto before_two = heads;
                    co_await websocket::connect(two, "/chat", exchange_message<websocket::tunneled_stream>, {"chat"});
                    require(last == 200 && heads == before_two + 1, "HTTP/2 extended CONNECT head");
#endif
                    co_await two.close_gracefully();
#endif
#ifdef PACE_HAS_HTTP3
                    (void)group.spawn(http3::serve(third, root));
                    auto transport = co_await quic::connect(io, client, third.local_endpoint(), "localhost");
                    http3::connection three(std::move(transport), "localhost");
                    co_await check_middleware(three, heads, reads);
#ifdef PACE_HAS_WEBSOCKET
                    const auto before_three = heads;
                    co_await websocket::connect(three, "/chat", exchange_message<websocket::tunneled_stream>, {"chat"});
                    require(last == 200 && heads == before_three + 1, "HTTP/3 extended CONNECT head");
#endif
                    co_await three.close_gracefully();
#endif
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Middleware rejects invalid head fields and changes to the selected route")
{
    run(
        []() -> task<void>
        {
            bool called = false;
            auto inner = [&]
            {
                called = true;
                return http::text("ok");
            };
            const auto changed = http::wrap(
                inner,
                {.before = [](http::request& req) -> task<std::optional<http::response>>
                 {
                     req.target = "/different";
                     co_return std::nullopt;
                 }}
            );
            bool failed = false;
            try
            {
                (void)co_await changed(get("/original"));
            }
            catch (const std::invalid_argument&)
            {
                failed = true;
            }
            require(failed && !called, "do not reroute a request from middleware");
            for (const auto& field : std::vector<http::header_field>{
                     {"Content-Length", "3"},
                     {"Connection", "close"},
                     {"bad field", "x"},
                     {"x-invalid", "\r\n"}
                 })
            {
                auto invalid =
                    http::wrap(inner, {.head = [&](unsigned, http::header_map& fields) { fields.push_back(field); }});
                failed = false;
                try
                {
                    (void)co_await invalid(get("/"));
                }
                catch (const std::invalid_argument&)
                {
                    failed = true;
                }
                require(failed, "reject invalid or managed response fields");
            }
        }
    );
}

#ifndef _WIN32
TEST_CASE("Middleware preserves the early HTTP/1 bounded relay and proxy editor order")
{
    run(
        [](io_context& io) -> task<void>
        {
            for (const bool legacy : {false, true})
            {
                tcp::listener edge(io, {"127.0.0.1", 0});
                tcp::listener backend(io, {"127.0.0.1", 0});
                gateway::reverse_proxy_options options;
                options.relay_threshold = 131072;
                auto& hook = legacy ? options.http1_response_headers : options.response_headers;
                hook = [](unsigned, http::header_map& fields) { fields.set("X-Edited", "origin"); };
                gateway::reverse_proxy proxy(
                    "/",
                    {"http://127.0.0.1:" + std::to_string(backend.local_endpoint().port)},
                    options
                );
                http::router routes;
                routes.mount("/", proxy.as_handler());
                unsigned edits = 0;
                routes.use(
                    {.head = [&](unsigned status, http::header_map& fields)
                     {
                         require(status == 200 && fields.get("x-edited") == "origin", "proxy edit before middleware");
                         ++edits;
                         fields.set("X-Edited", "middleware");
                     }}
                );

                bool release = false;
                auto origin = [&]() -> task<void>
                {
                    auto socket = co_await backend.accept();
                    std::array<std::byte, 1024> buffer{};
                    std::string wire;
                    while (!wire.ends_with("\r\n\r\n"))
                    {
                        const auto n = co_await socket.read_some(buffer);
                        require(n != 0, "origin request");
                        wire.append(as_string_view(std::span(buffer).first(n)));
                    }
                    co_await write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 131072\r\n\r\nabc");
                    while (!release)
                    {
                        co_await io.sleep_for(1ms);
                    }
                    co_await write(socket, std::string(131072 - 3, 'x'));
                };
                co_await with_task_group(
                    {.deadline = deadline::after(10s)},
                    [&](task_group& group) -> task<void>
                    {
                        (void)group.spawn(origin());
                        (void)group.spawn(http1::serve(edge, routes));
                        auto client = co_await tcp::connect(edge.local_endpoint());
                        co_await write(client, "GET /item HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
                        std::array<std::byte, 4096> buffer{};
                        std::string wire;
                        while (const auto n = co_await client.read_some(buffer))
                        {
                            wire.append(as_string_view(std::span(buffer).first(n)));
                            if (!release && wire.ends_with("\r\n\r\nabc"))
                            {
                                require(
                                    wire.find("X-Edited: middleware\r\n") != std::string::npos,
                                    "edited before relay"
                                );
                                release = true;
                            }
                        }
                        require(
                            release && edits == 1 && wire.size() == wire.find("\r\n\r\n") + 4 + 131072,
                            "early relay"
                        );
                        group.cancel();
                    }
                );
            }
        }
    );
}
#endif

} // namespace
