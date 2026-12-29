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

} // namespace
