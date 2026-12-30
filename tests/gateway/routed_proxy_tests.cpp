#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>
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

http::response public_object(std::string body)
{
    auto reply = http::text(std::move(body));
    reply.headers.push_back({"cache-control", "public, s-maxage=60"});
    return reply;
}

TEST_CASE("Proxy field hooks see filtered fields and run in proxy then route order after cache lookup")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            auto traffic = std::make_shared<counters>();
            unsigned requests = 0;
            unsigned responses = 0;
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .shards = 1};
            options.request_headers = [&](const http::request& req, http::header_map& fields)
            {
                ++requests;
                require(
                    req.target.starts_with("/api/") && req.header("Host") == "one.test",
                    "original target and host"
                );
                require(!fields.contains("connection") && !fields.contains("host"), "wire-managed fields");
                require(!fields.contains("x-hop") && fields.remove("x-client") == 1, "filtered client fields");
                fields.set("x-added", "proxy");
                if (req.target == "/api/echo")
                {
                    require(req.body == "upload", "original buffered body");
                }
            };
            options.response_headers = [&](unsigned, http::header_map& fields)
            {
                require(!fields.contains("x-edited") && !fields.contains("set-cookie"), "cached unedited fields");
                require(!fields.contains("connection") && !fields.contains("content-length"), "filtered framing");
                fields.set("x-edited", "proxy");
                fields.append("Set-Cookie", "n=" + std::to_string(++responses));
            };
            options.route = [&](const http::request& req) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.cache_scope = "site";
                if (req.target == "/api/deny")
                {
                    policy.rejection = http::text("rejected", 403);
                }
                else if (req.target != "/api/unavailable")
                {
                    policy.connect = [&](const g::upstream_target&) { return dial(origin.local_endpoint(), traffic); };
                }
                policy.response_headers = [](unsigned, http::header_map& fields)
                {
                    require(fields.get("x-edited") == "proxy", "global before route");
                    fields.set("x-edited", "route");
                };
                co_return policy;
            };
            g::reverse_proxy proxy("/api", {"http://routed.invalid"}, options);
            auto backend = http::make_handler(
                [](const http::request& req)
                {
                    require(req.header("x-added") == "proxy" && !req.headers.contains("x-client"), "outgoing edit");
                    return public_object(req.target == "/echo" ? req.body : req.target);
                }
            );
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(origin, backend));
                    unsigned expected = 0;
                    for (const auto& [path, status] : std::array<std::pair<std::string_view, unsigned>, 5>{
                             {{"cached", 200}, {"cached", 200}, {"echo", 200}, {"deny", 403}, {"unavailable", 502}}
                         })
                    {
                        auto req = incoming("one.test", "/api/" + std::string(path));
                        req.headers.append("Connection", "X-Hop");
                        req.headers.append("X-Hop", "skip");
                        req.headers.append("X-Client", "remove");
                        if (path == "echo")
                        {
                            req.method = "POST";
                            req.body = "upload";
                        }
                        const auto result = co_await proxy(std::move(req));
                        require(result.status == status && result.header("x-edited") == "route", "final reply");
                        require(result.header("set-cookie") == "n=" + std::to_string(++expected), "one fresh edit");
                        if (status == 200)
                        {
                            require(result.body == (path == "echo" ? "upload" : "/cached"), "buffered body preserved");
                        }
                    }
                    require(requests == 2 && responses == 5 && proxy.cache_statistics().hits == 1, "hook counts");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Proxy invalid field hooks fail once before commitment")
{
    g::reverse_proxy_options incompatible;
    incompatible.http1_response_headers = [](unsigned, http::header_map&) {};
    incompatible.response_headers = incompatible.http1_response_headers;
    CHECK_THROWS_AS(g::reverse_proxy("/", {"http://localhost"}, incompatible), std::invalid_argument);

    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            tcp::listener edge(io, {"127.0.0.1", 0});
            unsigned sent = 0;
            unsigned replies = 0;
            unsigned received = 0;
            http::header_field edit;
            bool edit_request = true;
            g::reverse_proxy_options options;
            options.request_headers = [&](const http::request&, http::header_map& fields)
            {
                ++sent;
                if (edit_request)
                {
                    if (edit.name.empty())
                    {
                        throw std::runtime_error("invalid request edit");
                    }
                    fields.push_back(edit);
                }
            };
            options.response_headers = [&](unsigned, http::header_map& fields)
            {
                ++replies;
                if (edit.name.empty())
                {
                    throw std::runtime_error("invalid response edit");
                }
                fields.push_back(edit);
            };
            g::reverse_proxy proxy("/", {"http://127.0.0.1:" + std::to_string(origin.local_endpoint().port)}, options);
            auto backend = http::make_handler(
                [&]
                {
                    ++received;
                    return http::text("origin");
                }
            );
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(origin, backend));
                    (void)group.spawn(http1::serve(edge, proxy.as_handler()));
                    http1::connection client(co_await tcp::connect(edge.local_endpoint()));
                    for (const auto& field : std::vector<http::header_field>{
                             {"host", "other.example"},
                             {"Expect", "100-continue"},
                             {"content-length", "0"},
                             {"X-Hop", "nominated"},
                             {"Bad Name", "bad"},
                             {"x-control", "bad\r\n"},
                             {}
                         })
                    {
                        edit = field;
                        auto req = incoming();
                        req.headers.append("Connection", "X-Hop");
                        auto result = co_await proxy(std::move(req));
                        require(result.status == 500 && !result.headers.contains("x-control"), "invalid request edit");
                    }
                    require(sent == 7 && !received && !replies, "no origin request and no recursive edit");
                    edit_request = false;
                    for (const auto& field :
                         std::vector<http::header_field>{{"Content-Length", "5"}, {"TE", "trailers"}, {}})
                    {
                        edit = field;
                        auto req = incoming();
                        req.method = "POST";
                        req.body = "upload";
                        const auto streamed = co_await client.request(req);
                        require(streamed.status == 500 && streamed.body != "origin", "streamed edit failure");
                        const auto buffered = co_await proxy(std::move(req));
                        require(buffered.status == 500 && buffered.body != "origin", "buffered edit failure");
                    }
                    require(replies == 6 && received == 6 && sent == 13, "failures are not retried");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Routed proxy freezes the selected node and partitions both connections and objects")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            const auto traffic = std::make_shared<counters>();
            bool second = false;
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .shards = 1};
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                ++traffic->decisions;
                g::upstream_route policy;
                auto peer = second ? b.local_endpoint() : a.local_endpoint();
                policy.reuse_scope = second ? "node-b" : "node-a";
                policy.cache_scope = policy.reuse_scope;
                policy.connect = [peer, traffic](const g::upstream_target&) { return dial(peer, traffic); };
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, std::move(options));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(a, http::make_handler([] { return public_object("A"); })));
                    (void)group.spawn(http1::serve(b, http::make_handler([] { return public_object("B"); })));
                    require((co_await proxy(incoming())).body == "A", "initial node");
                    second = true;
                    require((co_await proxy(incoming())).body == "B", "cache and pool isolated after switch");
                    second = false;
                    require((co_await proxy(incoming())).body == "A", "reuse original object");
                    require((co_await proxy(incoming("one.test", "/other"))).body == "A", "reuse original session");
                    require(traffic->decisions == 4 && traffic->dials == 2, "one connection per node");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Routed cache isolates representations and bypasses private, partial and stale responses")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            const auto traffic = std::make_shared<counters>();
            bool suspend = false;
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .max_object_bytes = 8, .shards = 1};
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                if (suspend)
                {
                    co_await io.sleep_for(5s);
                }
                g::upstream_route policy;
                policy.connect = [&](const g::upstream_target&) { return dial(origin.local_endpoint(), traffic); };
                policy.cache_scope = "site";
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, options);
            auto backend = [](const http::request& req)
            {
                auto reply = public_object(req.target == "/oversize" ? "123456789" : "object");
                if (req.target == "/private" || req.target == "/no-store")
                {
                    reply.headers.push_back({"Cache-Control", req.target.substr(1)});
                }
                if (req.target == "/vary")
                {
                    reply.headers.push_back({"Vary", "Origin"});
                }
                if (req.target == "/cookie")
                {
                    reply.headers.push_back({"Set-Cookie", "session=one"});
                }
                if (req.target == "/grpc")
                {
                    reply.content_type = "application/grpc+proto";
                }
                if (req.target == "/trailers")
                {
                    reply.chunked = true;
                    reply.trailers.push_back({"x-end", "ok"});
                }
                if (req.target == "/ttl")
                {
                    reply.headers.push_back({"Age", "59"});
                }
                return reply;
            };
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(origin, http::make_handler(backend)));
                    const auto fetch = [&](http::request req, bool hit) -> task<void>
                    {
                        const auto before = traffic->dials;
                        const auto reply = co_await proxy(std::move(req));
                        require(
                            reply.status == 200 && traffic->dials == before + (hit ? 0U : 1U),
                            "unexpected origin count"
                        );
                    };
                    co_await fetch(incoming(), false);
                    co_await fetch(incoming(), true);
                    suspend = true;
                    bool cancelled = false;
                    try
                    {
                        (void)co_await with_deadline(deadline::after(30ms), proxy(incoming()));
                    }
                    catch (const std::system_error& e)
                    {
                        cancelled = e.code() == std::errc::timed_out;
                    }
                    suspend = false;
                    require(cancelled && proxy.cache_statistics().hits == 1, "cancellation must precede lookup");
                    co_await fetch(incoming("other.test"), false);
                    co_await fetch(incoming("one.test", "/?v=1"), false);
                    auto secure = incoming();
                    auto info = std::make_shared<http::connection_info>();
                    info->secure = true;
                    secure.connection = info;
                    co_await fetch(secure, false);
                    auto encoded = incoming();
                    encoded.headers.push_back({"Accept-Encoding", "gzip"});
                    co_await fetch(encoded, false);
                    co_await fetch(encoded, true);
                    for (auto field :
                         {"Cookie", "Authorization", "Proxy-Authorization", "Range", "If-None-Match", "Cache-Control"})
                    {
                        auto req = incoming();
                        req.headers.push_back({field, "test"});
                        co_await fetch(std::move(req), false);
                    }
                    auto grpc = incoming();
                    grpc.headers.push_back({"Content-Type", "application/grpc"});
                    co_await fetch(std::move(grpc), false);
                    for (const char* path :
                         {"/private", "/no-store", "/vary", "/cookie", "/grpc", "/oversize", "/trailers"})
                    {
                        co_await fetch(incoming("one.test", path), false);
                        co_await fetch(incoming("one.test", path), false);
                    }
                    const auto timed = incoming("one.test", "/ttl");
                    co_await fetch(timed, false);
                    const auto before = traffic->dials;
                    require((co_await proxy(timed)).header("Age") == "59" && traffic->dials == before, "initial Age");
                    co_await io.sleep_for(1100ms);
                    co_await fetch(timed, false);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Routed cache streams a miss and a late fill stays in its original policy generation")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            auto traffic = std::make_shared<counters>();
            std::string revision = "old";
            channel<bool> release(io, 1);
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .max_object_bytes = 12, .shards = 1};
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.connect = [&](const g::upstream_target&) { return dial(origin.local_endpoint(), traffic); };
                policy.cache_scope = revision;
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, options);
            auto backend = [&](const http::request& req, http::body_reader&, http::body_writer& out) -> task<void>
            {
                co_await out.start(public_object(""));
                co_await out.write(revision);
                if (revision == "old")
                {
                    (void)co_await release.receive();
                }
                co_await out.write(req.target == "/big" ? "-too-large" : "-body");
                http::header_map trailers;
                if (req.target == "/trailers")
                {
                    trailers.push_back({"x-end", "yes"});
                }
                co_await out.finish(std::move(trailers));
            };
            co_await with_task_group(
                {.deadline = deadline::after(8s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(origin, http::make_handler(backend)));
                    (void)group.spawn(http1::serve(edge, proxy.as_handler()));
                    http1::connection a(co_await tcp::connect(edge.local_endpoint())),
                        b(co_await tcp::connect(edge.local_endpoint()));
                    http::request_stream flow;
                    flow.receive = [&](const http::response&, http::body_reader& body) -> task<void>
                    {
                        require(
                            (co_await body.read()) == "old" && !proxy.cache_statistics().entries,
                            "stream before EOF"
                        );
                        revision = "new";
                        require((co_await b.request(incoming())).body == "new-body", "new generation fill");
                        (void)release.try_send(true);
                        require((co_await body.read()) == "-body" && (co_await body.read()).empty(), "old tail");
                    };
                    (void)co_await a.request(incoming(), std::move(flow));
                    require(
                        (co_await b.request(incoming())).body == "new-body" && traffic->dials == 2,
                        "late publication"
                    );
                    for (int i = 0; i < 2; ++i)
                    {
                        const auto big = co_await b.request(incoming("one.test", "/big"));
                        require(big.body == "new-too-large", "forward past copy limit");
                        const auto end = co_await b.request(incoming("one.test", "/trailers"));
                        require(end.trailers.get("x-end") == "yes", "uncached trailing fields");
                    }
                    require(
                        traffic->dials == 6 && proxy.cache_statistics().entries == 2,
                        "publish only complete objects"
                    );
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("Routed cache discards a truncated stream and releases its fill budget")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            auto traffic = std::make_shared<counters>();
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 8192, .shards = 1};
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.connect = [&](const g::upstream_target&) { return dial(origin.local_endpoint(), traffic); };
                policy.cache_scope = "site";
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, options);
            co_await with_task_group(
                {.deadline = deadline::after(5s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            for (bool complete : {false, true})
                            {
                                auto socket = co_await origin.accept();
                                std::array<char, 1024> buffer{};
                                std::string wire;
                                while (wire.find("\r\n\r\n") == wire.npos)
                                {
                                    const auto count = co_await socket.read_some(as_writable_bytes(buffer));
                                    require(count && wire.size() < buffer.size(), "read request head");
                                    wire.append(buffer.data(), count);
                                }
                                co_await pace::write(
                                    socket,
                                    "HTTP/1.1 200 OK\r\nCache-Control: public\r\nTransfer-Encoding: "
                                    "chunked\r\n\r\n3\r\none\r\n"
                                );
                                if (complete)
                                {
                                    co_await pace::write(socket, "3\r\ntwo\r\n0\r\n\r\n");
                                }
                            }
                        }
                    );
                    (void)group.spawn(http1::serve(edge, proxy.as_handler()));
                    http1::connection first(co_await tcp::connect(edge.local_endpoint()));
                    bool interrupted = false;
                    try
                    {
                        (void)co_await first.request(incoming());
                    }
                    catch (const http::protocol_error&)
                    {
                        interrupted = true;
                    }
                    catch (const std::system_error&)
                    {
                        interrupted = true;
                    }
                    require(interrupted && !proxy.cache_statistics().entries, "partial object published");
                    http1::connection second(co_await tcp::connect(edge.local_endpoint()));
                    require((co_await second.request(incoming())).body == "onetwo", "retry after truncation");
                    require(
                        (co_await second.request(incoming())).body == "onetwo" && traffic->dials == 2,
                        "fresh complete entry"
                    );
                    group.cancel();
                }
            );
        }
    );
}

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
            options.cache.max_bytes = 65536;
            options.route = [&](const http::request& req) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.cache_scope = "test";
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
            options.cache.max_bytes = 65536;
            unsigned requests = 0;
            unsigned replies = 0;
            options.request_headers = [&](const http::request& original, http::header_map& fields)
            {
                require(original.header("Upgrade") == "websocket" && !fields.contains("upgrade"), "managed Upgrade");
                ++requests;
                fields.set("X-Proxy", "yes");
            };
            options.response_headers = [&](unsigned status, http::header_map& fields)
            {
                require(status == 101 && !fields.contains("upgrade"), "protected Upgrade response");
                ++replies;
                fields.set("X-Proxy", "yes");
            };
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                g::upstream_route policy;
                policy.cache_scope = "test";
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
                    require(requests == 1 && replies == 1, "both Upgrade hooks ran once before tunnel traffic");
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
                    require(!proxy.cache_statistics().misses, "no upgrade lookup");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
void decorate_cache(g::reverse_proxy_options& options)
{
    options.http1_connection = g::http1_connection_policy::close;
    options.request_headers = [](const http::request&, http::header_map& fields) { fields.set("x-sent", "yes"); };
    options.response_headers = [](unsigned, http::header_map& fields)
    {
        require(!fields.contains("x-decorated"), "cached original fields");
        fields.set("x-decorated", "yes");
    };
}

template <class Client>
task<void> check_multiplexed_cache(Client& client, g::reverse_proxy& proxy)
{
    http::request req{.method = "GET", .target = "/cached"};
    const http::response miss = co_await client.request(req);
    require(miss.body == "shared", "streamed miss");
    const http::response hit = co_await client.request(req);
    require(hit.body == "shared", "multiplexed hit");
    require(miss.header("x-decorated") == "yes" && hit.header("x-decorated") == "yes", "decorate miss and hit");
    const auto stats = proxy.cache_statistics();
    require(stats.hits == 1 && stats.misses == 1 && stats.entries == 1, "one lookup per multiplexed GET");
    req.body = "data";
    const http::response data = co_await client.request(req);
    require(data.body == "data", "do not serve a hit to a GET carrying DATA");
    req.body.clear();
    req.trailers.push_back({"x-end", "trailer"});
    const http::response trailers = co_await client.request(req);
    require(trailers.body == "trailer", "do not serve a hit to a GET carrying trailers");
    require(proxy.cache_statistics().hits == 1 && proxy.cache_statistics().misses == 1, "body or trailers looked up");

    http::request connect{.method = "CONNECT", .target = "/socket", .connect_protocol = "echo"};
    http::request_stream stream;
    stream.receive = [](const http::response&, http::body_reader& input) -> task<void>
    {
        for (;;)
        {
            const auto chunk = co_await input.read();
            if (chunk.empty())
            {
                co_return;
            }
        }
    };
    auto rejected = co_await client.request(std::move(connect), std::move(stream));
    require(rejected.status == 501, "suppressed Upgrade disallows extended CONNECT before dial or fallback");
}

http::response multiplexed_object(const http::request& req)
{
    require(req.header("x-sent") == "yes", "multiplexed request edit");
    require(!req.headers.contains("Connection") && !req.headers.contains("Upgrade"), "no hop fields on streams");
    if (req.target != "/cached")
    {
        return http::text("h3");
    }
    if (!req.trailers.empty())
    {
        return public_object(std::string(req.trailers.get("x-end")));
    }
    return public_object(req.body.empty() ? "shared" : req.body);
}
#endif

#ifdef PACE_HAS_HTTP2
TEST_CASE("Routed HTTP/2 cache authorizes each stream before lookup")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener edge(io, {"127.0.0.1", 0}), origin(io, {"127.0.0.1", 0});
            auto traffic = std::make_shared<counters>();
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .shards = 1};
            decorate_cache(options);
            options.route = [&](const http::request&) -> task<g::upstream_route>
            {
                ++traffic->decisions;
                g::upstream_route route;
                route.cache_scope = "site";
                route.connect = [&](const g::upstream_target&) { return dial(origin.local_endpoint(), traffic); };
                co_return route;
            };
            g::reverse_proxy proxy("/", {"h2c://routed.invalid"}, options);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(origin, http::make_handler(multiplexed_object)));
                    (void)group.spawn(http2::serve(edge, proxy.as_handler()));
                    http2::connection client(co_await tcp::connect(edge.local_endpoint()), "one.test");
                    co_await check_multiplexed_cache(client, proxy);
                    require(traffic->decisions == 5 && traffic->dials == 3, "authorize HTTP/2 streams before dial");
                    co_await client.close_gracefully();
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
            quic::listener alternate(io, {"127.0.0.1", 0}, server);
            quic::listener edge(io, {"127.0.0.1", 0}, server);
            int dials = 0, decisions = 0;
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .shards = 1};
            decorate_cache(options);
            options.route = [&](const http::request& req) -> task<g::upstream_route>
            {
                ++decisions;
                g::upstream_route policy;
                if (req.target == "/cached")
                {
                    policy.cache_scope = "site";
                }
                policy.reuse_scope = std::string(req.header("Host"));
                auto peer = req.header("Host") == "b.test" ? alternate.local_endpoint() : origin.local_endpoint();
                policy.connect_quic = [&, peer](const g::upstream_target& target) -> task<quic::connection_base>
                {
                    require(target.protocol == g::upstream_protocol::http3 && target.secure, "expected HTTP/3");
                    ++dials;
                    auto transport = co_await quic::connect(io, client, peer, "localhost");
                    co_return std::move(transport);
                };
                co_return policy;
            };
            g::reverse_proxy proxy("/", {"h3://routed.invalid"}, std::move(options));
            auto backend = http::make_handler(multiplexed_object);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(origin, backend); });
                    (void)group.spawn(
                        http3::serve(alternate, http::make_handler([] { return http::text("alternate"); }))
                    );
                    for (std::string_view host : {"a.test", "b.test", "a.test"})
                    {
                        const auto reply = co_await proxy(incoming(std::string(host)));
                        require(reply.body == (host == "b.test" ? "alternate" : "h3"), "routed HTTP/3 request");
                    }
                    require(dials == 2, "QUIC session isolation");
                    (void)group.spawn(http3::serve(edge, proxy.as_handler()));
                    auto transport = co_await quic::connect(io, client, edge.local_endpoint(), "localhost");
                    http3::connection downstream(std::move(transport), "one.test");
                    co_await check_multiplexed_cache(downstream, proxy);
                    require(decisions == 8 && dials == 3, "authorize each HTTP/3 stream");
                    group.cancel();
                }
            );
        }
    );
}
#endif

} // namespace
