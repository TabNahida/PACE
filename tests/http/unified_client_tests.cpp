#include <pace/http/router.hpp>
#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <filesystem>
#include <thread>
using namespace std::chrono_literals;

using pace::test::require;

TEST_CASE("header maps retain matching field order across inline storage and overflow")
{
    pace::http::header_map fields{{"SET-cookie", ""}};
    CHECK(fields.find(pace::http::header_names::set_cookie) == fields.begin());
    CHECK(fields.find("absent") == fields.end());
    fields.push_back({"set-COOKIE", "second"});
    auto copy = fields;
    fields.clear();
    CHECK(copy.get("Set-Cookie").empty());
    CHECK(copy[1].name == "set-COOKIE");
    copy.erase_if([](const auto& field) { return field.value.empty(); });
    CHECK(copy.get("SET-cookie") == "second");
}

pace::http::router routes()
{
    pace::http::router result;
    result.get("/", [] { return pace::http::text("ok"); });
    result.post(
        "/",
        [](pace::http::request request)
        {
            if (request.header("content-type") != "text/plain")
            {
                throw std::runtime_error("POST content type");
            }
            return pace::http::text(std::move(request.body));
        }
    );
    result.post(
        "/stream",
        [](pace::http::request head,
           pace::http::body_reader& input,
           pace::http::body_writer& output) -> pace::task<void>
        {
            require(head.body.empty(), "streaming handler received a buffered body");
            const bool fixed = head.target.ends_with("?fixed");
            co_await output.start({}, fixed ? std::optional<std::size_t>(200000) : std::nullopt);
            for (;;)
            {
                auto chunk = co_await input.read();
                if (chunk.empty())
                {
                    break;
                }
                require(chunk.size() <= 65535, "request body was buffered before dispatch");
                co_await output.write(chunk);
            }
        }
    );
    result.post(
        "/count",
        [](pace::http::request, pace::http::body_reader& input, pace::http::body_writer& output) -> pace::task<void>
        {
            while (!(co_await input.read()).empty())
            {
            }
            co_await output.start({}, 0);
        }
    );
    result.get(
        "/slow",
        []() -> pace::task<pace::http::response>
        {
            co_await pace::sleep_for(1h);
            co_return pace::http::text("late");
        }
    );
    return result;
}

struct server_thread
{
    pace::io_context& io;
    std::exception_ptr failure;
    std::thread thread;

    explicit server_thread(pace::io_context& context)
        : io(context)
        , thread(
              [this]
              {
                  try
                  {
                      io.run();
                  }
                  catch (...)
                  {
                      failure = std::current_exception();
                  }
              }
          )
    {
    }

    void finish()
    {
        io.stop();
        thread.join();
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

    ~server_thread()
    {
        io.stop();
        if (thread.joinable())
        {
            thread.join();
        }
    }
};

template <class Get, class Post, class Fetch, class AsyncGet>
void exercise(const std::string& url, Get get, Post post, Fetch fetch, AsyncGet async_get)
{
    require(get(url).body == "ok", "direct GET contract");
    require(post(url, std::string("x\0y", 3)).body == std::string("x\0y", 3), "direct POST contract");
    pace::http::request request;
    request.method = "HEAD";
    auto head = fetch(url, std::move(request));
    require(head.status == 200 && head.body.empty(), "HEAD contract");
    require(pace::run(async_get(url)).body == "ok", "async URL contract");
    const std::string body(200000, 'x');
    require(post(url + "stream", body).body == body, "streamed request/response round trip");
    require(post(url + "stream?fixed", body).body == body, "fixed-length stream round trip");
    bool expired = false;
    try
    {
        pace::run(pace::with_deadline(pace::deadline::after(20ms), async_get(url + "slow")));
    }
    catch (const std::system_error& e)
    {
        expired = e.code() == std::errc::timed_out;
    }
    require(expired, "shared deadline did not cancel HTTP request");
    require(get(url).body == "ok", "one timeout affected another request");
    request.method = "GET";
    request.headers = {{"Host", "override.invalid"}};
    CHECK_THROWS_AS((void)fetch(url, std::move(request)), std::invalid_argument);
}
#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2)
template <class Serve, class Get>
pace::task<void> listener_scope(Serve serve, Get get)
{
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    bool entered = false, finished = false;
    pace::http::handler handler = [&](pace::http::request) -> pace::task<pace::http::response>
    {
        struct finish
        {
            bool& value;
            ~finish()
            {
                value = true;
            }
        } done{finished};
        entered = true;
        co_await pace::sleep_for(1h);
        co_return pace::http::text("late");
    };
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto server = group.spawn(serve(listener, handler));
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    try
                    {
                        (void)co_await get(url);
                    }
                    catch (const std::exception&)
                    {
                    }
                }
            );
            while (!entered)
            {
                co_await pace::yield();
            }
            listener.close();
            co_await server;
            require(finished, "serve returned before canceled handler finished");
            require(!pace::this_context().stopped(), "listener close stopped unrelated context");
        },
        {.deadline = pace::deadline::after(2s)}
    );
}
#endif

#ifdef PACE_HAS_HTTP1
TEST_CASE("closing an HTTP/1 listener cancels its handlers before serve returns")
{
    pace::run(listener_scope(
        [](auto& l, auto h) { return pace::http::serve(l, h); },
        [](auto u) { return pace::http1::async_get(u); }
    ));
}

TEST_CASE("unified HTTP URL methods over HTTP/1")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http::serve(listener, routes()));
    server_thread server(io);
    exercise(
        url,
        [](auto u) { return pace::http::get(u); },
        [](auto u, auto b) { return pace::http::post(u, b, "text/plain"); },
        [](auto u, auto r) { return pace::http::fetch(u, r); },
        [](auto u) { return pace::http::async_get(u); }
    );
    server.finish();
}
#endif
#ifdef PACE_HAS_HTTP2
TEST_CASE("closing an HTTP/2 listener cancels its handlers before serve returns")
{
    pace::run(listener_scope(
        [](auto& l, auto h) { return pace::http2::serve(l, h); },
        [](auto u) { return pace::http2::async_get(u); }
    ));
}

TEST_CASE("unified HTTP URL methods over cleartext HTTP/2")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http2::serve(listener, routes()));
    server_thread server(io);
    exercise(
        url,
        [](auto u) { return pace::http2::get(u); },
        [](auto u, auto b) { return pace::http2::post(u, b, "text/plain"); },
        [](auto u, auto r) { return pace::http2::fetch(u, r); },
        [](auto u) { return pace::http2::async_get(u); }
    );
    pace::http::request
        oversized{.method = "POST", .target = {}, .version = {}, .body = std::string(1024 * 1024 + 1, 'x')};
    CHECK_THROWS_AS(
        (void)pace::http2::fetch(url + "count", std::move(oversized), {}, {.max_body_bytes = 2 * 1024 * 1024}),
        std::exception
    );
    server.finish();
}
#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/2 over TLS accepts a verified URL and refuses an untrusted one")
{
    const auto certs = pace::test::certificates();
    pace::tls::context security(pace::tls::role::server), trust;
    security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
    security.set_alpn_protocols({"h2"});
    trust.load_verify_file((certs / "ca.pem").string());
    trust.set_alpn_protocols({"h2"});
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http2::serve(listener, security, routes()));
    server_thread server(io);
    require(pace::http2::get(trust, url).body == "ok", "HTTP2 verified URL");
    CHECK_THROWS_AS((void)pace::http2::get(url), std::exception);
    server.finish();
}
#endif
#endif
#ifdef PACE_HAS_HTTP3
TEST_CASE("unified HTTP URL methods over verified HTTP/3 without insecure fallback")
{
    const auto certs = pace::test::certificates();
    pace::quic::context security(pace::quic::role::server), trust;
    security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
    security.set_alpn_protocols({"h3"});
    trust.load_verify_file((certs / "ca.pem").string());
    trust.set_alpn_protocols({"h3"});
    pace::io_context io;
    pace::quic::listener listener(io, {"127.0.0.1", 0}, security);
    auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http3::serve(listener, routes()));
    server_thread server(io);
    exercise(
        url,
        [&](auto u) { return pace::http3::get(trust, u); },
        [&](auto u, auto b)
        {
            pace::http::request r;
            r.method = "POST";
            r.body = std::move(b);
            r.headers = {{"Content-Type", "text/plain"}};
            return pace::http3::fetch(trust, u, std::move(r));
        },
        [&](auto u, auto r) { return pace::http3::fetch(trust, u, r); },
        [&](auto u) -> pace::task<pace::http::response>
        { co_return co_await pace::http3::async_get(pace::this_context(), trust, u); }
    );
    CHECK_THROWS_AS((void)pace::http3::get(url), std::exception);
    CHECK_THROWS_AS((void)pace::http3::get("http://127.0.0.1/"), std::invalid_argument);
    pace::http::request
        oversized{.method = "POST", .target = {}, .version = {}, .body = std::string(1024 * 1024 + 1, 'x')};
    CHECK_THROWS_AS(
        (void)pace::http3::fetch(trust, url + "count", std::move(oversized), {}, {.max_body_bytes = 2 * 1024 * 1024}),
        std::exception
    );
    server.finish();
}
#endif

#ifdef PACE_HAS_HTTP_CLIENT
namespace
{
template <class Listener, class Serve>
pace::task<void> check_pool(Listener& listener, std::string url, pace::http::pool_options options, Serve serve)
{
    auto& io = pace::this_context();
    pace::channel<bool> entered(io, 1), release(io, 1);
    pace::http::router routes;
    routes.get(
        "/hold",
        [&]() -> pace::task<pace::http::response>
        {
            entered.try_send(true);
            (void)co_await release.receive();
            co_return pace::http::text("first");
        }
    );
    routes.get("/next", [] { return pace::http::text("next"); });
    const bool multiplex = options.version != pace::http::protocol::http1;
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            // Accept exactly once. A second handshake or connection cannot serve the next request.
            (void)group.spawn([&]() -> pace::task<void> { co_await serve(co_await listener.accept(), routes); });
            pace::http::client pool(io, std::move(options));
            auto first = group.spawn(
                [&]() -> pace::task<void>
                {
                    auto reply = co_await pool.get(url + "/hold");
                    require(reply.body == "first", "pooled stream response");
                }
            );
            (void)co_await entered.receive();
            if (multiplex)
            {
                bool invalid = false;
                try
                {
                    (void)co_await pool.fetch(
                        url + "/invalid",
                        {.method = "invalid method", .target = {}, .version = {}, .body = {}}
                    );
                }
                catch (const std::invalid_argument&)
                {
                    invalid = true;
                }
                require(invalid, "invalid multiplexed request was accepted");
                const auto concurrent = co_await pool.get(url + "/next");
                require(concurrent.body == "next", "later stream blocked behind held request");
            }
            release.try_send(true);
            co_await first;
            const auto reused = co_await pool.get(url + "/next");
            require(reused.body == "next", "pooled idle connection reuse");
        },
        {.deadline = pace::deadline::after(3s)}
    );
}
} // namespace

#ifdef PACE_HAS_HTTP1
TEST_CASE("HTTP origin pool reuses an HTTP/1 connection after a complete response")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await check_pool(
                listener,
                "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port),
                {.version = pace::http::protocol::http1},
                [](auto stream, auto routes) { return pace::http::serve_connection(std::move(stream), routes); }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP1
TEST_CASE("HTTP pool separates ports, returns redirects and retires closed connections")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto first = pace::tcp::listen({"127.0.0.1", 0});
            auto second = pace::tcp::listen({"127.0.0.1", 0});
            auto url = [](auto& listener)
            { return "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/"; };
            std::size_t calls = 0;
            pace::http::router redirect, other;
            redirect.get(
                "/",
                [&]
                {
                    ++calls;
                    return pace::http::response{
                        .status = 307,
                        .body = "stay",
                        .headers = {{"Location", url(second)}},
                        .close = true
                    };
                }
            );
            other.get("/", [] { return pace::http::text("second origin"); });
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http::serve(first, redirect));
                    (void)group.spawn(pace::http::serve(second, other));
                    pace::http::client client(io);
                    const auto result = co_await client.get(url(first));
                    require(result.status == 307 && result.close, "redirect must be returned");
                    require((co_await client.get(url(second))).body == "second origin", "origin separation");
                    require((co_await client.get(url(first))).status == 307 && calls == 2, "closed session was reused");
                    require(
                        (co_await pace::http::async_get(pace::http::protocol::http1, url(second))).body
                            == "second origin",
                        "explicit protocol selection"
                    );
                    first.close();
                    second.close();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP2
TEST_CASE("HTTP origin pool multiplexes late HTTP/2 requests and reuses the session")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await check_pool(
                listener,
                "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port),
                {.version = pace::http::protocol::http2},
                [](auto stream, auto routes) { return pace::http2::serve_connection(std::move(stream), routes); }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_TLS) && defined(PACE_HAS_HTTP2)
TEST_CASE("HTTP origin pool verifies HTTP/2 over TLS and reuses the negotiated session")
{
    pace::run(
        []() -> pace::task<void>
        {
            const auto certs = pace::test::certificates();
            pace::tls::context security(pace::tls::role::server);
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            security.set_alpn_protocols({"h2"});
            pace::http::pool_options options{.version = pace::http::protocol::http2};
            options.tls_config.emplace();
            options.tls_config->load_verify_file((certs / "ca.pem").string());
            options.tls_config->set_alpn_protocols({"h2"});
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await check_pool(
                listener,
                "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port),
                std::move(options),
                [&](auto stream, auto routes) -> pace::task<void>
                {
                    pace::tls::stream tls(std::move(stream), security);
                    co_await tls.handshake();
                    co_await pace::http2::serve_connection(std::move(tls), routes);
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("HTTP origin pool multiplexes late HTTP/3 requests and reuses the session")
{
    pace::run(
        []() -> pace::task<void>
        {
            const auto certs = pace::test::certificates();
            pace::quic::context security(pace::quic::role::server), trust;
            security.use_certificate_chain((certs / "localhost.pem").string(), (certs / "localhost-key.pem").string());
            security.set_alpn_protocols({"h3"});
            trust.load_verify_file((certs / "ca.pem").string());
            trust.set_alpn_protocols({"h3"});
            auto listener = pace::quic::listen({"127.0.0.1", 0}, security);
            co_await check_pool(
                listener,
                "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port),
                {.version = pace::http::protocol::http3, .quic_config = trust},
                [](auto stream, auto routes) { return pace::http3::serve_connection(std::move(stream), routes); }
            );
        }
    );
}
#endif
#endif
