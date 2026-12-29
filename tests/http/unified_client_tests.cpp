#include <pace/http/router.hpp>
#include <pace/pace.hpp>
#include "support/pace_test.hpp"
#ifdef PACE_HAS_HTTP3
#include "http3/native.hpp"
#include "quic/driver.hpp"
#endif
#if defined(PACE_HAS_DNS) && defined(PACE_HAS_HTTP3)
#include "dns/wire.hpp"
#endif

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <thread>
#include <utility>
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

TEST_CASE("header edits preserve order, sensitivity and aliased lookup names")
{
    pace::http::header_map fields;
    CHECK_FALSE(fields.contains("empty"));
    CHECK(fields.remove("absent") == 0);
    fields.set("Empty", "");
    REQUIRE(fields.contains("EMpty"));
    fields.front().never_index = true;
    fields.set("EMPTY", "replacement");
    REQUIRE(fields.size() == 1);
    CHECK(fields.front().name == "EMPTY");
    CHECK(fields.front().never_index);
    CHECK(fields.remove(fields.front().name) == 1);
    CHECK(fields.empty());
    fields.append("A", "a");
    fields.append("Set-Cookie", "one=1");
    fields.append("B", "b");
    fields.push_back({"sEt-CoOkIe", "", true});
    fields.append("Set-Cookie", "two=2");
    fields.append("C", "c");
    auto cookies = fields.get_all(std::string("set-cookie"));
    std::vector<std::string_view> values;
    for (auto value : cookies)
    {
        values.push_back(value);
    }
    CHECK(values == std::vector<std::string_view>{"one=1", "", "two=2"});
    auto missing = fields.get_all("unknown");
    CHECK(missing.begin() == missing.end());
    auto copied = fields;
    CHECK(copied.remove(copied[1].name) == 3);
    REQUIRE(copied.size() == 3);
    CHECK(copied[1].value == "b");
    const std::string long_name(55, 'X');
    copied.append(long_name, "first");
    copied.append("last", "end");
    copied.append(long_name, "second");
    CHECK(copied.remove(copied.back().name) == 2);
    CHECK(copied.back().name == "last");
    fields.set("set-cookie", "new=0");
    REQUIRE(fields.size() == 4);
    CHECK(fields[1].name == "set-cookie");
    CHECK(fields[1].never_index);
    CHECK(fields[2].name == "B");
    CHECK(fields[3].name == "C");
    CHECK(fields.get("SET-cookie") == "new=0");
}

TEST_CASE("HTTP URL helpers leave routing raw and decode arbitrary octets explicitly")
{
    namespace http = pace::http;
    http::request request{.method = "GET", .target = "/users/a%2Fb?first=one+two?three"};
    CHECK(request.path() == "/users/a%2Fb");
    CHECK(request.path().data() == request.target.data());
    CHECK(request.query() == "first=one+two?three");
    http::router routes;
    routes.get("/users/{id}", [](const http::request& req) { return http::text(std::string(req.path_param("id"))); });
    const auto reply = pace::run(routes(std::move(request)));
    CHECK(reply.body == "a%2Fb");
    CHECK(http::percent_decode(reply.body) == "a/b");
    CHECK(http::percent_decode("a+%2b%20b") == "a++ b");
    CHECK(http::percent_decode("%252F") == "%2F");
    CHECK(http::percent_encode("a~b-_. +/=?&") == "a~b-_.%20%2B%2F%3D%3F%26");
    std::string binary;
    for (unsigned i = 0; i < 256; ++i)
    {
        binary.push_back(static_cast<char>(i));
    }
    CHECK(http::percent_decode(http::percent_encode(binary)) == binary);
    for (const auto* bad : {"%", "x%0", "%x0", "%0x", "%AB%"})
    {
        CHECK_FALSE(http::percent_decode(bad).has_value());
    }
    http::request other{.method = "OPTIONS", .target = "*"};
    CHECK(other.path() == "*");
    CHECK(other.query().empty());
    other.target = "/x?";
    CHECK(other.path() == "/x");
    CHECK(other.query().empty());
}

TEST_CASE("HTTP query and form fields keep order, repeated names, empty values and bounds")
{
    namespace http = pace::http;
    const auto parsed = http::parse_query("&x=1&%78=2&y+a=%2B+z%26%3D&&flag&=empty&v=a=b&", 6);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 6);
    CHECK(parsed->get("x") == "1");
    CHECK_FALSE(parsed->get("X").has_value());
    CHECK(parsed->get("y a") == "+ z&=");
    CHECK(parsed->get("flag") == "");
    CHECK(parsed->get("") == "empty");
    CHECK(parsed->get("v") == "a=b");
    CHECK((*parsed)[1].first == "x");
    CHECK((*parsed)[1].second == "2");
    std::string joined;
    for (const auto& [key, value] : *parsed)
    {
        if (key == "x")
        {
            joined += value;
        }
    }
    CHECK(joined == "12");
    const auto empty = http::parse_query("&&", 0);
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
    CHECK_FALSE(http::parse_query("x", 0).has_value());
    CHECK_FALSE(http::parse_query("x=1&x=2", 1).has_value());
    CHECK_FALSE(http::parse_query("valid=a&bad=%").has_value());
    CHECK_FALSE(http::parse_query("%0g=x").has_value());
    std::string many;
    for (int i = 0; i < 1000; ++i)
    {
        many.append("&key");
    }
    CHECK(http::parse_query(many).has_value());
    CHECK_FALSE(http::parse_query(many + "&last").has_value());
}

TEST_CASE("HTTP form decoding treats escaped plus signs and raw separators consistently for all field lengths")
{
    namespace http = pace::http;
    for (const std::size_t length : {0U, 1U, 28U, 29U, 30U, 31U, 32U, 33U, 255U, 256U, 257U, 2048U})
    {
        const std::string padding(length, 'a');
        auto input = "f=" + padding;
        input.append("&").append(padding).append("+k=+").append(padding).append("+b");
        input.append("&f=").append(padding).append("%2B+%26%3D%00");
        const auto fields = http::parse_query(input, 3);
        REQUIRE(fields.has_value());
        REQUIRE(fields->size() == 3);
        std::ranges::fill(input, '!'); // Decoded fields own their text.
        CHECK((*fields)[0].first == "f");
        CHECK((*fields)[0].second == padding);
        CHECK((*fields)[1].first == padding + " k");
        CHECK((*fields)[1].second == " " + padding + " b");
        CHECK((*fields)[2].first == "f");
        CHECK((*fields)[2].second == padding + std::string("+ &=\0", 5));
        CHECK_FALSE(http::parse_query("k=" + padding + "%ZX").has_value());
        CHECK(http::percent_decode(padding + "++") == padding + "++");
    }
    const auto sparse = http::parse_query("x=1" + std::string(4096, '&') + "x=2", 2);
    REQUIRE(sparse.has_value());
    REQUIRE(sparse->size() == 2);
    CHECK((*sparse)[1].second == "2");
}

TEST_CASE("HTTP Cookie fields are searched separately and Set-Cookie attributes are validated")
{
    namespace http = pace::http;
    const http::header_map headers{
        {"Cookie", "a=1; A=upper; empty=; quoted=\"two=2\""},
        {"Set-Cookie", "unrelated=value"},
        {"cOOkIe", " a=2;\tcode=abc%20+d; tail = z\t"}
    };
    CHECK(http::cookie(headers, "a") == "1");
    CHECK(http::cookie(headers, "A") == "upper");
    CHECK(http::cookie(headers, "empty") == "");
    CHECK(http::cookie(headers, "quoted") == "two=2");
    CHECK(http::cookie(headers, "code") == "abc%20+d");
    CHECK(http::cookie(headers, "tail") == "z");
    CHECK_FALSE(http::cookie(headers, "unrelated").has_value());
    CHECK_FALSE(http::cookie(headers, "a=").has_value());
    CHECK_FALSE(http::cookie({{"Cookie", "a=one\rtwo"}}, "a").has_value());

    http::set_cookie item{
        .name = "id",
        .value = "a=b",
        .path = "/scope",
        .domain = ".example.org",
        .max_age = 60s,
        .secure = true,
        .http_only = true,
        .same_site = http::cookie_same_site::none
    };
    CHECK(
        http::to_string(item) == "id=a=b; Path=/scope; Domain=.example.org; Max-Age=60; Secure; HttpOnly; SameSite=None"
    );
    item.secure = false;
    CHECK_THROWS_AS((void)http::to_string(item), std::invalid_argument);
    item = {.name = "id", .max_age = -1s, .same_site = http::cookie_same_site::lax};
    CHECK(http::to_string(item) == "id=; Max-Age=0; SameSite=Lax");
    item.same_site = http::cookie_same_site::strict;
    CHECK(http::to_string(item) == "id=; Max-Age=0; SameSite=Strict");
    for (const auto& bad :
         {http::set_cookie{},
          http::set_cookie{.name = "bad=name"},
          http::set_cookie{.name = "id", .value = "two words"},
          http::set_cookie{.name = "id", .value = "abc\r\n"},
          http::set_cookie{.name = "id", .value = "x;y"},
          http::set_cookie{.name = "id", .value = "x,y"},
          http::set_cookie{.name = "id", .path = "/x; Secure"},
          http::set_cookie{.name = "id", .domain = "unrelated.example;path=/"},
          http::set_cookie{.name = "id", .domain = "."}})
    {
        CHECK_THROWS_AS((void)http::to_string(bad), std::invalid_argument);
    }
}

TEST_CASE("HTTP URL parsing owns host and request target without changing HTTP client schemes")
{
    using pace::http::url;
    const auto value = url::parse(std::string("HtTpS://Example.org:444/a%2fb?q=x+y#part"));
    REQUIRE(value.has_value());
    CHECK(value->scheme == "https");
    CHECK(value->host == "Example.org");
    CHECK(value->authority == "Example.org:444");
    CHECK(value->port == 444);
    CHECK(value->target == "/a%2fb?q=x+y");
    const auto ipv6 = url::parse("WS://[::1]:9090?raw=a+b");
    REQUIRE(ipv6.has_value());
    CHECK(ipv6->scheme == "ws");
    CHECK(ipv6->host == "::1");
    CHECK(ipv6->authority == "[::1]:9090");
    CHECK(ipv6->port == 9090);
    CHECK(ipv6->target == "/?raw=a+b");
    for (const auto& [scheme, port] :
         {std::pair{"http", 80}, std::pair{"https", 443}, std::pair{"ws", 80}, std::pair{"wss", 443}})
    {
        const auto parsed = url::parse(std::string(scheme) + "://example.org");
        REQUIRE(parsed.has_value());
        CHECK(parsed->scheme == scheme);
        CHECK(parsed->port == port);
        CHECK(parsed->target == "/");
    }
    for (const auto& bad :
         {"relative",
          "ftp://example.org",
          "https://",
          "http://u:p@foo",
          "http://[::1",
          "http://a..b/",
          "http://x:0",
          "http://x:65536",
          "http://x/hi there",
          "http://x/%2",
          "wss://x#fragment",
          "ws://x/#",
          "http://x/?bad=%xy",
          "http://x\\y"})
    {
        CHECK_FALSE(url::parse(bad).has_value());
    }
    CHECK_THROWS_AS((void)pace::http::get("ws://127.0.0.1/"), std::invalid_argument);
    CHECK_THROWS_AS((void)pace::http::get("wss://127.0.0.1/"), std::invalid_argument);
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
                require(chunk.size() <= 1024 * 1024, "request body was buffered before dispatch");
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

#ifdef PACE_HAS_HTTP1
static_assert(
    pace::http1::client_options{pace::http1::client_close_policy::no_wait, 0ms, false, nullptr}.tls == nullptr
);
#endif
#ifdef PACE_HAS_HTTP2
static_assert(pace::http2::client_options{nullptr}.tls == nullptr);
#endif
#ifdef PACE_HAS_HTTP3
static_assert(pace::http3::client_options{nullptr, nullptr}.tls == nullptr);
#endif

#if !defined(PACE_HAS_TLS) && (defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2))
TEST_CASE("HTTPS URL calls over TCP report missing TLS support before dialing")
{
    auto check = [](auto get)
    {
        try
        {
            get();
            FAIL("HTTPS without TLS must fail");
        }
        catch (const std::system_error& error)
        {
            CHECK(error.code() == std::errc::not_supported);
        }
    };
#ifdef PACE_HAS_HTTP1
    check([] { (void)pace::http1::get("https://127.0.0.1/"); });
#endif
#ifdef PACE_HAS_HTTP2
    check([] { (void)pace::http2::get("https://127.0.0.1/"); });
#endif
}
#endif

#if defined(PACE_HAS_TLS) || defined(PACE_HAS_HTTP3)
template <class Bounds, class Options>
static void exercise_url_tls(const std::string& url, pace::tls::config trust, Bounds bounds, Options options)
{
    // The protocol owns its ALPN offer, never the caller's configuration.
    trust.alpn = {"override-me"};
    options.tls = &trust;
    const std::string body("x\0y", 3);
    CHECK(post(url, body, "text/plain", {}, bounds, options).body == body);
    auto pending = async_post(url, body, "text/plain", bounds, options);
    options.tls = nullptr;
    CHECK(pace::run(std::move(pending)).body == body);
    CHECK(get(trust, url, {}, bounds, options).body == "ok");
    options.tls = &trust;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            const auto reply = co_await async_post(io, url, body, "text/plain", bounds, options);
            CHECK(reply.body == body);
            CHECK_THROWS_AS(co_await async_get(io, trust, url, bounds, options), std::invalid_argument);
        }
    );
    CHECK_THROWS_AS((void)get(trust, url, {}, bounds, options), std::invalid_argument);
    CHECK_THROWS_AS((void)get("http://127.0.0.1/", {}, bounds, options), std::invalid_argument);
    CHECK(trust.alpn == std::vector<std::string>{"override-me"});
}
#endif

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
        {.deadline = pace::deadline::after(2s)},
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
            co_await std::move(server);
            require(finished, "serve returned before cancelled handler finished");
            require(!pace::this_context().stopped(), "listener close stopped unrelated context");
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP1
TEST_CASE("closing an HTTP/1 listener cancels its handlers before serve returns")
{
    pace::run(listener_scope(
        [](auto& l, auto h) { return pace::http1::serve(l, h); },
        [](auto u) { return pace::http1::async_get(u); }
    ));
}

TEST_CASE("unified HTTP URL methods over HTTP/1")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http1::serve(listener, routes()));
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
#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/1 URL calls accept origin TLS settings and reject them on an existing transport or endpoint")
{
    const auto certs = pace::test::certificates();
    pace::tls::config security;
    pace::tls::config trust;
    pace::tls::use_certificate_chain(
        security,
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    security.alpn = {"http/1.1"};
    pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http1::serve(listener, security, routes()));
    server_thread server(io);
    exercise_url_tls(url, trust, pace::http1::limits{}, pace::http1::client_options{});
    CHECK_THROWS_AS((void)pace::http1::get(url), std::exception);
    server.finish();

    const pace::http1::client_options options{.tls = &trust};
    CHECK_THROWS_AS((void)pace::http1::connection(pace::tcp::stream(io), {}, options), std::invalid_argument);
    pace::run(
        [&](pace::io_context& ctx) -> pace::task<void>
        {
            const pace::tcp::endpoint endpoint{"127.0.0.1", 1};
            CHECK_THROWS_AS(co_await pace::http1::async_get(ctx, endpoint, "/", {}, options), std::invalid_argument);
        }
    );
}
#endif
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
    io.spawn(pace::http2::serve(listener, routes(), {.bounds = {.max_streamed_body_bytes = 1024 * 1024}}));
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
    pace::tls::config security, trust;
    pace::tls::use_certificate_chain(
        security,
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    security.alpn = {"h2"};
    pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
    trust.alpn = {"h2"};
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    io.spawn(pace::http2::serve(listener, security, routes()));
    server_thread server(io);
    require(pace::http2::get(trust, url).body == "ok", "HTTP2 verified URL");
    exercise_url_tls(url, trust, pace::http2::limits{}, pace::http2::client_options{});
    CHECK_THROWS_AS((void)pace::http2::get(url), std::exception);
    server.finish();
}
#endif
#endif
#ifdef PACE_HAS_HTTP3
TEST_CASE("unified HTTP URL methods over verified HTTP/3 without insecure fallback")
{
    const auto certs = pace::test::certificates();
    pace::tls::config security, trust;
    security.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    security.alpn = {"h3"};
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    trust.alpn = {"h3"};
    pace::io_context io;
    pace::quic::listener listener(io, {"127.0.0.1", 0}, security);
    auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    auto handlers = routes();
    handlers.get(
        "/cookies",
        [](pace::http::request request)
        {
            require(request.header("cookie") == "a=1; b=2", "HTTP/3 cookie crumbs");
            const auto* secret = request.headers.find("x-private");
            require(secret != request.headers.end() && secret->never_index, "HTTP/3 request flag");
            auto response = pace::http::text("ok");
            response.headers.push_back(*secret);
            return response;
        }
    );
    io.spawn(pace::http3::serve(listener, handlers, {.bounds = {.max_streamed_body_bytes = 2 * 1024 * 1024}}));
    server_thread server(io);
    exercise_url_tls(url, trust, pace::http3::limits{}, pace::http3::client_options{});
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
    const pace::http3::limits larger{.max_body_bytes = 3 * 1024 * 1024};
    pace::http::request streamed{.method = "POST", .body = std::string(1024 * 1024 + 1, 'x')};
    const auto streamed_reply = pace::http3::fetch(trust, url + "stream", streamed, {}, larger);
    require(streamed_reply.body == streamed.body, "HTTP/3 stream exceeded the buffered-body limit");
    streamed.body.resize(2 * 1024 * 1024 + 1);
    CHECK_THROWS_AS((void)pace::http3::fetch(trust, url + "count", std::move(streamed), {}, larger), std::exception);
    pace::http::request cookies{
        .method = "GET",
        .headers = {{"cookie", "a=1"}, {"x-private", "secret", true}, {"cookie", "b=2"}}
    };
    const auto reply = pace::http3::fetch(trust, url + "cookies", std::move(cookies));
    const auto* forwarded = reply.headers.find("x-private");
    require(reply.status == 200 && forwarded != reply.headers.end() && forwarded->never_index, "HTTP/3 response flag");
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
            (void)entered.try_send(true);
            (void)co_await release.receive();
            co_return pace::http::text("first");
        }
    );
    routes.get("/next", [] { return pace::http::text("next"); });
    const bool multiplex = options.version != pace::http::protocol::http1;
    co_await pace::with_task_group(
        {.deadline = pace::deadline::after(3s)},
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
            (void)release.try_send(true);
            co_await std::move(first);
            const auto reused = co_await pool.get(url + "/next");
            require(reused.body == "next", "pooled idle connection reuse");
        }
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
                [](auto stream, auto routes) { return pace::http1::serve_connection(std::move(stream), routes); }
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
                    (void)group.spawn(pace::http1::serve(first, redirect));
                    (void)group.spawn(pace::http1::serve(second, other));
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
            pace::tls::config security;
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h2"};
            pace::http::pool_options options{.version = pace::http::protocol::http2};
            options.tls.emplace();
            pace::tls::load_verify_file(*options.tls, (certs / "ca.pem").string());
            options.tls->alpn = {"h2"};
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
            pace::tls::config security, trust;
            security.identity = pace::crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h3"};
            trust.trust =
                pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            trust.alpn = {"h3"};
            auto listener = pace::quic::listen({"127.0.0.1", 0}, security);
            co_await check_pool(
                listener,
                "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port),
                {.version = pace::http::protocol::http3, .http3_tls = trust},
                [](auto stream, auto routes) { return pace::http3::serve_connection(std::move(stream), routes); }
            );
        }
    );
}
#endif
#endif

#if defined(PACE_HAS_HTTP_CLIENT) && defined(PACE_HAS_HTTP1)
namespace
{
pace::task<void> read_request_head(pace::tcp::stream& socket)
{
    std::string head;
    std::array<std::byte, 512> buffer{};
    while (!head.ends_with("\r\n\r\n"))
    {
        const auto count = co_await socket.read_some(buffer);
        require(count != 0, "pool closed before sending a request");
        head.append(pace::as_string_view(std::span(buffer).first(count)));
    }
}

constexpr std::string_view first_response = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nfirst";
constexpr std::string_view unsolicited = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nextra";

pace::task<void> check_unsolicited(unsigned mode)
{
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    auto& io = pace::this_context();
    auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
    pace::channel<bool> response_read(io, 1);
    pace::http::client pool(io, {.idle_timeout = std::nullopt});
    co_await pace::with_task_group(
        {.deadline = pace::deadline::after(2s)},
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto closed = group.spawn(
                [&]() -> pace::task<void>
                {
                    auto old = co_await listener.accept();
                    co_await read_request_head(old);
                    auto wire = std::string(first_response);
                    if (mode == 0)
                    {
                        wire += unsolicited;
                    }
                    co_await old.write_all(pace::as_bytes(wire));
                    if (mode != 0)
                    {
                        (void)co_await response_read.receive();
                        if (mode == 1)
                        {
                            co_await old.write_all(pace::as_bytes(unsolicited));
                        }
                        else
                        {
                            co_await old.shutdown_write();
                        }
                    }
                    // A close with unread unsolicited bytes can arrive as a TCP reset.
                    std::array<std::byte, 1> byte{};
                    const auto result = co_await old.read_some(pace::as_result, byte);
#ifdef _WIN32
                    // MinGW's libstdc++ does not map this Winsock code to std::errc::connection_reset.
                    const std::error_code reset(WSAECONNRESET, std::system_category());
#else
                    const auto reset = std::make_error_code(std::errc::connection_reset);
#endif
                    if (mode == 1 && result.error() == reset)
                    {
                        co_return;
                    }
                    require(result.value() == 0, "pool sent bytes on the old connection");
                }
            );
            const auto first = co_await pool.get(url);
            require(first.body == "first", "valid response was lost");
            if (mode == 0)
            {
                require(first.close, "coalesced surplus did not immediately retire the connection");
            }
            else
            {
                (void)response_read.try_send(true);
            }
            // Wait for retirement before issuing another request. A completed peer write only queues data in TCP.
            co_await std::move(closed);
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    auto fresh = co_await listener.accept();
                    co_await read_request_head(fresh);
                    co_await fresh.write_all(pace::as_bytes("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nfresh"));
                }
            );
            const auto fresh = co_await pool.get(url);
            require(fresh.body == "fresh", "pooled HTTP/1 call used a contaminated or closed connection");
        }
    );
}

pace::task<void> expect_idle_fin(pace::tcp::listener& listener)
{
    auto peer = co_await listener.accept();
    co_await read_request_head(peer);
    co_await peer.write_all(pace::as_bytes(first_response));
    std::array<std::byte, 1> byte{};
    require(co_await peer.read_some(byte) == 0, "client sent another request on the evicted connection");
}
} // namespace

TEST_CASE("HTTP/1 pool retires coalesced responses, idle unsolicited responses and idle FIN")
{
    for (unsigned mode : {0u, 1u, 2u})
    {
        CAPTURE(mode);
        pace::run(check_unsolicited(mode));
    }
}

#ifdef PACE_HAS_TLS
TEST_CASE("pooled HTTPS/1 reuses its connection for a duplex streaming upload")
{
    pace::run(
        []() -> pace::task<void>
        {
            const auto certs = pace::test::certificates();
            pace::tls::config server;
            pace::tls::use_certificate_chain(
                server,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            server.alpn = {"http/1.1"};
            pace::http::pool_options options{.version = pace::http::protocol::http1};
            options.tls.emplace();
            pace::tls::load_verify_file(*options.tls, (certs / "ca.pem").string());
            options.tls->alpn = {"http/1.1"};
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port);
            pace::http::client pool(pace::this_context(), std::move(options));
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream stream(co_await listener.accept(), server);
                            co_await stream.handshake();
                            co_await pace::http1::serve_connection(std::move(stream), routes());
                        }
                    );
                    const auto first = co_await pool.get(url + "/");
                    require(first.body == "ok", "initial HTTPS request");
                    const std::string upload(700000, 'r');
                    const auto echo = co_await pool.post(url + "/stream", upload);
                    require(echo.body == upload, "TLS upload stalled or the pool discarded the connection");
                    const auto reused = co_await pool.get(url + "/");
                    require(reused.body == "ok", "duplex TLS exchange lost reuse");
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("HTTP pool caps idle connections at completion and expires them without another call")
{
    for (bool expire : {false, true})
    {
        CAPTURE(expire);
        pace::run(
            [&]() -> pace::task<void>
            {
                auto& io = pace::this_context();
                auto first = pace::tcp::listen({"127.0.0.1", 0});
                auto second = pace::tcp::listen({"127.0.0.1", 0});
                auto url = [](auto& listener)
                { return "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/"; };
                pace::http::client pool(
                    io,
                    {.version = pace::http::protocol::http1,
                     .idle_timeout = expire ? std::optional<std::chrono::milliseconds>(30ms) : std::nullopt,
                     .max_idle_connections = 1}
                );
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(2s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto oldest = group.spawn(expect_idle_fin(first));
                        const auto one = co_await pool.get(url(first));
                        require(one.body == "first", "first origin response");
                        if (!expire)
                        {
                            (void)group.spawn(expect_idle_fin(second));
                            const auto two = co_await pool.get(url(second));
                            require(two.body == "first", "second origin response");
                        }
                        co_await std::move(oldest);
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif

#if defined(PACE_HAS_HTTP_CLIENT) && (defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3))
namespace
{
template <class Listener, class Serve>
pace::task<void> test_stream_isolation(
    Listener& listener,
    std::string url,
    pace::http::pool_options options,
    Serve serve
)
{
    auto& io = pace::this_context();
    pace::channel<bool> holding(io, 1), release(io, 1), cancellable(io, 1), reset(io, 1);
    pace::http::router router;
    router.get(
        "/hold",
        [&]() -> pace::task<pace::http::response>
        {
            (void)holding.try_send(true);
            (void)co_await release.receive();
            co_return pace::http::text("held");
        }
    );
    router.get(
        "/cancel",
        [&](pace::http::request, pace::http::body_reader&, pace::http::body_writer&) -> pace::task<void>
        {
            (void)cancellable.try_send(true);
            try
            {
                co_await pace::sleep_for(1h);
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::operation_canceled)
                {
                    (void)reset.try_send(true);
                }
                throw;
            }
        }
    );
    router.get(
        "/partial",
        [](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            co_await writer.start({}, 8);
            co_await writer.write("part");
            throw std::runtime_error("response interrupted");
        }
    );
    router.get(
        "/fail",
        [](pace::http::request, pace::http::body_reader&, pace::http::body_writer&) -> pace::task<void>
        {
            co_await pace::yield();
            throw std::runtime_error("failed before response head");
        }
    );
    router.get(
        "/staged",
        [](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            co_await writer.start({}, 4);
            throw std::runtime_error("failed before the staged head was sent");
        }
    );
    router.get(
        "/authority",
        [](const pace::http::request& incoming) { return pace::http::text(std::string(incoming.header("Host"))); }
    );
    pace::http::client pool(io, std::move(options));
    co_await pace::with_task_group(
        {.deadline = pace::deadline::after(3s)},
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn([&]() -> pace::task<void> { co_await serve(co_await listener.accept(), router); });
            auto held = group.spawn([&] { return pool.get(url + "/hold"); });
            (void)co_await holding.receive();
            const auto failed = co_await pool.get(url + "/fail");
            require(failed.status == 500, "failure before the head did not return 500");
            const auto staged = co_await pool.get(url + "/staged");
            require(staged.status == 500, "failure before sending a staged head did not return 500");
            bool interrupted = false;
            try
            {
                (void)co_await pool.get(url + "/partial");
            }
            catch (const pace::http::protocol_error&)
            {
                interrupted = true;
            }
            require(interrupted, "partial streamed response did not reset");

            pace::cancellation_source cancellation;
            auto wait = group.spawn(
                [&]() -> pace::task<bool>
                {
                    try
                    {
                        (void)co_await pace::with_cancellation(cancellation.token(), pool.get(url + "/cancel"));
                    }
                    catch (const std::system_error& error)
                    {
                        co_return error.code() == std::errc::operation_canceled;
                    }
                    co_return false;
                }
            );
            (void)co_await cancellable.receive();
            cancellation.request_cancellation();
            const bool cancelled = co_await std::move(wait);
            require(cancelled, "pooled caller was not cancelled");
            (void)co_await reset.receive();

            // A new connection cannot serve these requests. The other stream still occupies one of two slots.
            const auto authority = url.substr(url.find("://") + 3);
            const auto first = co_await pool.get(url + "/authority");
            require(first.body == authority, "first URL authority");
            auto equivalent = url;
            equivalent.insert(equivalent.rfind(':') + 1, "0");
            if (const auto ipv6 = equivalent.find("[::1]"); ipv6 != equivalent.npos)
            {
                equivalent.replace(ipv6, 5, "[0:0:0:0:0:0:0:1]");
            }
            const auto second = co_await pool.get(equivalent + "/authority");
            require(
                second.body == equivalent.substr(equivalent.find("://") + 3),
                "pool reused the first URL's authority"
            );
            (void)release.try_send(true);
            const auto alive = co_await std::move(held);
            require(alive.body == "held", "a failed or cancelled stream interrupted an unrelated call");
            group.cancel();
        }
    );
}
} // namespace

#ifdef PACE_HAS_HTTP2
TEST_CASE("pooled HTTP/2 isolates streaming errors and cancellation and sends the authority of each URL")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"::1", 0});
            pace::http::pool_options options{.version = pace::http::protocol::http2};
            options.h2.max_concurrent_streams = 2;
            co_await test_stream_isolation(
                listener,
                "http://[::1]:" + std::to_string(listener.local_endpoint().port),
                std::move(options),
                [](auto stream, auto routes) { return pace::http2::serve_connection(std::move(stream), routes); }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("pooled HTTP/3 isolates streaming errors and cancellation and sends the authority of each URL")
{
    pace::run(
        []() -> pace::task<void>
        {
            const auto certs = pace::test::certificates();
            pace::tls::config security, trust;
            security.identity = pace::crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h3"};
            trust.trust =
                pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            trust.alpn = {"h3"};
            auto listener = pace::quic::listen({"127.0.0.1", 0}, security);
            trust.record_size_limit = 1024;
            trust.version = pace::tls::protocol_version::tls12;
            pace::http::pool_options options{.version = pace::http::protocol::http3, .tls = trust};
            options.h3.max_concurrent_streams = 2;
            co_await test_stream_isolation(
                listener,
                "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port),
                std::move(options),
                [](auto stream, auto routes) { return pace::http3::serve_connection(std::move(stream), routes); }
            );
        }
    );
}
#endif
#endif

#if defined(PACE_HAS_HTTP_CLIENT) && defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
TEST_CASE("HTTPS pools and one-shot requests offer HTTP/2 and can keep HTTP/1")
{
    for (int mode : {0, 1, 2, 3})
    {
        CAPTURE(mode);
        pace::run(
            [mode]() -> pace::task<void>
            {
                const auto certs = pace::test::certificates();
                pace::tls::config server;
                pace::tls::use_certificate_chain(
                    server,
                    (certs / "localhost.pem").string(),
                    (certs / "localhost-key.pem").string()
                );
                server.alpn =
                    mode == 3 ? std::vector<std::string>{"http/1.1"} : std::vector<std::string>{"h2", "http/1.1"};
                pace::http::pool_options options;
                options.upgrades = mode == 1   ? pace::http::upgrade_policy::none
                                   : mode == 2 ? pace::http::upgrade_policy::http3
                                               : pace::http::upgrade_policy::any;
                options.tls.emplace();
                pace::tls::load_verify_file(*options.tls, (certs / "ca.pem").string());
                pace::tls::config trust;
                pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
                auto listener = pace::tcp::listen({"127.0.0.1", 0});
                const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
                auto accept = [&]() -> pace::task<void>
                {
                    pace::tls::stream stream(co_await listener.accept(), server);
                    co_await stream.handshake();
                    auto handler = routes();
                    if (stream.selected_protocol() == "h2")
                    {
                        co_await pace::http2::serve_connection(std::move(stream), handler);
                    }
                    else
                    {
                        co_await pace::http1::serve_connection(std::move(stream), handler);
                    }
                };
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto first = group.spawn(accept());
                        {
                            pace::http::client client(pace::this_context(), std::move(options));
                            const std::string_view expected = mode == 0 ? "HTTP/2" : "HTTP/1.1";
                            if (mode == 0)
                            {
                                auto pending = group.spawn(client.get(url));
                                const auto second = co_await client.get(url);
                                require(second.version == expected, "multiplexed HTTPS ALPN");
                                const auto first_reply = co_await std::move(pending);
                                require(first_reply.version == expected, "first multiplexed HTTPS response");
                            }
                            else
                            {
                                for (unsigned i = 0; i < 2; ++i)
                                {
                                    const auto reply = co_await client.get(url);
                                    require(reply.version == expected, "HTTPS pooled fallback");
                                }
                            }
                        }
                        // Graceful HTTP/1 teardown can observe the peer's transport close.
                        co_await std::move(first);
                        auto second = group.spawn(accept());
                        pace::http1::client_options http1_options;
                        http1_options.allow_http2 = mode != 2;
                        const auto result =
                            co_await pace::http1::async_get(pace::this_context(), trust, url, {}, http1_options);
                        require(result.version == (mode < 2 ? "HTTP/2" : "HTTP/1.1"), "one-shot ALPN");
                        co_await std::move(second);
                        auto third = group.spawn(accept());
                        http1_options.tls = &trust;
                        const auto via_options = co_await pace::http1::async_get(url, {}, http1_options);
                        require(via_options.version == result.version, "one-shot ALPN via client_options");
                        co_await std::move(third);
                    }
                );
            }
        );
    }
}

TEST_CASE("HTTPS pool redistributes a burst when ALPN selects HTTP/1.1")
{
    pace::run(
        []() -> pace::task<void>
        {
            constexpr std::size_t burst = 4;
            auto& io = pace::this_context();
            const auto certs = pace::test::certificates();
            pace::tls::config server;
            pace::tls::use_certificate_chain(
                server,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            server.alpn = {"http/1.1"};
            pace::http::pool_options options;
            options.tls.emplace();
            pace::tls::load_verify_file(*options.tls, (certs / "ca.pem").string());
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
            unsigned accepted = 0;
            const auto handle = [](pace::http::request) -> pace::task<pace::http::response>
            {
                co_await pace::sleep_for(150ms);
                co_return pace::http::text("ok");
            };
            const auto serve = [&](pace::tcp::stream socket) -> pace::task<void>
            {
                pace::tls::stream secure(std::move(socket), server);
                co_await secure.handshake();
                co_await pace::http1::serve_connection(std::move(secure), pace::http::make_handler(handle));
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            while (accepted < burst)
                            {
                                auto transport = co_await listener.accept();
                                ++accepted;
                                (void)group.spawn(serve(std::move(transport)));
                            }
                        }
                    );
                    pace::http::client client(io, std::move(options));
                    const auto start = std::chrono::steady_clock::now();
                    std::vector<pace::join_handle<pace::http::response>> requests;
                    for (std::size_t i = 0; i < burst; ++i)
                    {
                        requests.push_back(group.spawn(client.get(url)));
                    }
                    for (auto& request : requests)
                    {
                        const auto response = co_await std::move(request);
                        require(response.version == "HTTP/1.1" && response.body == "ok", "fallback response");
                    }
                    require(accepted == burst, "queued HTTP/1.1 requests reused the negotiating connection serially");
                    require(std::chrono::steady_clock::now() - start < 550ms, "HTTPS burst ran serially");
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP_CLIENT) && defined(PACE_HAS_HTTP1) && defined(PACE_HAS_HTTP3) && defined(PACE_HAS_TLS)
namespace
{
pace::http::pool_options upgrade_options(const char* ca = "ca.pem")
{
    const auto trust = (pace::test::certificates() / ca).string();
    pace::http::pool_options options;
    options.tls.emplace();
    pace::tls::load_verify_file(*options.tls, trust);
    options.http3_tls.emplace();
    options.http3_tls->trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(trust);
    return options;
}

void upgrade_server(pace::tls::config& server, const char* protocol = "http/1.1")
{
    const auto certs = pace::test::certificates();
    pace::tls::use_certificate_chain(
        server,
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    server.alpn = {protocol};
}

pace::tls::config upgrade_quic_server(const char* certificate = "localhost.pem", const char* key = "localhost-key.pem")
{
    const auto certs = pace::test::certificates();
    pace::tls::config server;
    server.identity = pace::crypto::credentials::from_pem_files((certs / certificate).string(), (certs / key).string());
    server.alpn = {"h3"};
    return server;
}

pace::task<void> check_protocol(pace::http::client& client, std::string url, std::string_view version)
{
    const auto response = co_await client.get(std::move(url));
    require(response.version == version, "unexpected HTTP protocol: " + response.version);
}
} // namespace

TEST_CASE("HTTP/3 upgrade uses runtime Alt-Svc state, reuses QUIC and respects clear and persist")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            pace::tls::config server;
            upgrade_server(server);
            auto tcp = pace::tcp::listen({"127.0.0.1", 0});
            auto h3_config = upgrade_quic_server();
            auto quic = pace::quic::listen(io, {"127.0.0.1", 0}, h3_config);
            constexpr auto v2 = pace::quic::version::v2;
            const auto url = "https://127.0.0.1:" + std::to_string(tcp.local_endpoint().port);
            const auto authority = "127.0.0.1:" + std::to_string(quic.local_endpoint().port);
            const auto advertisement = "h2=\":1\", h3=\":" + std::to_string(quic.local_endpoint().port) + "\"";
            unsigned h3_requests = 0;
            const auto tcp_handler = pace::http::make_handler(
                [&](const pace::http::request& request)
                {
                    auto reply = pace::http::text("tcp");
                    if (request.target == "/advertise")
                    {
                        reply.headers.push_back({"alt-svc", advertisement + "; ma=20; persist=1"});
                    }
                    if (request.target == "/transient")
                    {
                        reply.headers.push_back({"alt-svc", advertisement + "; ma=20"});
                    }
                    if (request.target == "/aged")
                    {
                        reply.headers.push_back({"alt-svc", advertisement + "; ma=1"});
                        reply.headers.push_back({"age", "1"});
                    }
                    return reply;
                }
            );
            const auto h3_handler = pace::http::make_handler(
                [&](const pace::http::request& request)
                {
                    ++h3_requests;
                    require(request.header("alt-used") == authority, "Alt-Used did not name the alternative");
                    auto reply = pace::http::text("quic");
                    if (request.target == "/clear")
                    {
                        reply.headers.push_back({"alt-svc", advertisement + ", clear"});
                    }
                    else if (request.target == "/misdirected")
                    {
                        reply.status = 421;
                        reply.headers.push_back({"alt-svc", advertisement});
                    }
                    return reply;
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(4s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(tcp, server, tcp_handler));
                    unsigned handshakes = 0;
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            for (;;)
                            {
                                auto connection = co_await quic.accept();
                                CHECK(connection.negotiated_version() == v2);
                                ++handshakes;
                                (void)group.spawn(pace::http3::serve_connection(std::move(connection), h3_handler));
                            }
                        }
                    );
                    pace::http::client origin(io, upgrade_options());
                    co_await check_protocol(origin, url + "/advertise", "HTTP/1.1");
                    auto disabled = upgrade_options();
                    disabled.upgrades = pace::http::upgrade_policy::http2;
                    pace::http::client http1(io, std::move(disabled));
                    co_await check_protocol(http1, url + "/", "HTTP/1.1");
                    auto global = upgrade_options();
                    global.upgrades = pace::http::upgrade_policy::none;
                    pace::http::client no_upgrades(io, std::move(global));
                    co_await check_protocol(no_upgrades, url + "/", "HTTP/1.1");
                    auto h3_options = upgrade_options();
                    h3_options.http3_tls.reset();
                    h3_options.tls->record_size_limit = 1024;
                    h3_options.tls->version = pace::tls::protocol_version::tls12;
                    h3_options.http3_transport.versions = {v2};
                    pace::http::client upgraded(io, std::move(h3_options));
                    upgraded.notify_network_change();
                    co_await check_protocol(upgraded, url + "/", "HTTP/3");
                    const auto misdirected = co_await upgraded.get(url + "/misdirected");
                    require(misdirected.body == "tcp" && handshakes == 1, "421 did not retry on the origin");
                    co_await check_protocol(upgraded, url + "/advertise", "HTTP/1.1");
                    upgraded.notify_network_change();
                    co_await check_protocol(upgraded, url + "/clear", "HTTP/3");
                    co_await check_protocol(upgraded, url + "/aged", "HTTP/1.1");
                    co_await check_protocol(upgraded, url + "/transient", "HTTP/1.1");
                    upgraded.notify_network_change();
                    co_await check_protocol(upgraded, url + "/", "HTTP/1.1");
                    require(h3_requests == 3, "requests ignored Alt-Svc age, clear or persist");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/3 upgrade falls back after UDP drops and retries only after origin backoff")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto options = upgrade_options();
            constexpr auto head_start = 80ms;
            options.http3_race_delay = head_start;
            options.http3_retry_delay = 350ms;
            pace::http::client client(io, std::move(options));
            pace::tls::config server;
#ifdef PACE_HAS_HTTP2
            upgrade_server(server, "h2");
            constexpr std::string_view tcp_version = "HTTP/2";
#else
            upgrade_server(server);
            constexpr std::string_view tcp_version = "HTTP/1.1";
#endif
            auto tcp = pace::tcp::listen({"127.0.0.1", 0});
            auto sink = pace::udp::bind({"127.0.0.1", 0});
            const auto url = "https://127.0.0.1:" + std::to_string(tcp.local_endpoint().port);
            const auto alt = "h3=\":" + std::to_string(sink.local_endpoint().port) + "\"";
            unsigned packets = 0;
            unsigned accepts = 0;
            std::chrono::steady_clock::time_point second_accept;
            auto handler = pace::http::make_handler(
                [&](const pace::http::request&)
                {
                    auto reply = pace::http::text("tcp");
                    reply.headers.push_back({"alt-svc", alt});
                    return reply;
                }
            );
            auto serve_tcp = [&](pace::tcp::stream socket) -> pace::task<void>
            {
                pace::tls::stream stream(std::move(socket), server);
                co_await stream.handshake();
#ifdef PACE_HAS_HTTP2
                co_await pace::http2::serve_connection(std::move(stream), handler);
#else
                co_await pace::http1::serve_connection(std::move(stream), handler);
#endif
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(4s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            std::array<std::byte, 2048> discard{};
                            for (;;)
                            {
                                (void)co_await sink.receive_from(discard);
                                ++packets;
                            }
                        }
                    );
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            while (accepts < 2)
                            {
                                auto socket = co_await tcp.accept();
                                if (++accepts == 2)
                                {
                                    second_accept = std::chrono::steady_clock::now();
                                }
                                (void)group.spawn(serve_tcp(std::move(socket)));
                            }
                        }
                    );
                    {
                        pace::http::client publisher(io, upgrade_options());
                        co_await check_protocol(publisher, url + "/", tcp_version);
                    }
                    const auto start = std::chrono::steady_clock::now();
                    co_await check_protocol(client, url + "/", tcp_version);
                    require(second_accept - start >= head_start, "TCP connected before the QUIC head start elapsed");
                    const auto raced = packets;
                    require(raced != 0, "QUIC was never tried");
                    require(std::chrono::steady_clock::now() - start < 400ms, "QUIC delayed TCP fallback");
                    co_await check_protocol(client, url + "/", tcp_version);
                    require(packets == raced, "QUIC was tried during backoff");
                    co_await pace::sleep_for(400ms);
                    co_await check_protocol(client, url + "/", tcp_version);
                    require(
                        packets > raced && accepts == 2,
                        "backoff did not expire or fallback opened a duplicate TCP connection"
                    );
                    group.cancel();
                }
            );
        }
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/3 upgrade inherits the TCP application's root store")
{
    for (bool matching_root : {true, false})
    {
        pace::run(
            [matching_root]() -> pace::task<void>
            {
                auto& io = pace::this_context();
                pace::tls::config security;
                upgrade_server(security);
                auto tcp = pace::tcp::listen({"127.0.0.1", 0});
                auto h3_config =
                    matching_root ? upgrade_quic_server() : upgrade_quic_server("ocsp-localhost-chain.pem");
                auto quic = pace::quic::listen(io, {"127.0.0.1", 0}, h3_config);
                const auto url = "https://127.0.0.1:" + std::to_string(tcp.local_endpoint().port);
                const auto alt = "h3=\":" + std::to_string(quic.local_endpoint().port) + "\"";
                const auto h1 = pace::http::make_handler(
                    [&]
                    {
                        auto reply = pace::http::text("origin");
                        reply.headers.push_back({"alt-svc", alt});
                        return reply;
                    }
                );
                const auto h3 = pace::http::make_handler([] { return pace::http::text("alternative"); });
                pace::http::pool_options options;
                options.tls.emplace();
                options.tls->trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
                pace::tls::load_verify_file(*options.tls, (pace::test::certificates() / "ca.pem").string());
                pace::http::client client(io, std::move(options));
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::http1::serve(tcp, security, h1));
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            {
                                try
                                {
                                    auto connection = co_await quic.accept();
                                    require(matching_root, "HTTP/3 accepted a certificate from another root");
                                    co_await pace::http3::serve_connection(std::move(connection), h3);
                                }
                                catch (const std::system_error&)
                                {
                                    if (matching_root)
                                    {
                                        throw;
                                    }
                                }
                            }
                        );
                        co_await check_protocol(client, url, "HTTP/1.1");
                        co_await check_protocol(client, url, matching_root ? "HTTP/3" : "HTTP/1.1");
                        group.cancel();
                    }
                );
            }
        );
    }
}
#endif

TEST_CASE("HTTP/3 upgrade distinguishes refused requests and stream errors from connection failures")
{
    enum class outcome
    {
        no_stream_credit,
        closed_get,
        closed_post,
        closed_put,
        partial_reply,
        stream_error,
        refused
    };
    for (const auto failure :
         {outcome::no_stream_credit,
          outcome::closed_get,
          outcome::closed_post,
          outcome::closed_put,
          outcome::partial_reply,
          outcome::stream_error,
          outcome::refused})
    {
        pace::run(
            [failure]() -> pace::task<void>
            {
                auto& io = pace::this_context();
                auto options = upgrade_options();
                options.http3_race_delay = failure == outcome::refused ? 250ms : 80ms;
                pace::http::client client(io, std::move(options));
                pace::tls::config server;
                upgrade_server(server);
                auto tcp = pace::tcp::listen({"127.0.0.1", 0});
                auto h3_security = upgrade_quic_server();
                auto quic = pace::quic::listen(io, {"127.0.0.1", 0}, h3_security);
                if (failure == outcome::no_stream_credit)
                {
                    pace::quic::detail::driver::limit_initial_streams(quic, 64, 0);
                }
                const auto url = "https://127.0.0.1:" + std::to_string(tcp.local_endpoint().port);
                const auto advertisement = "h3=\":" + std::to_string(quic.local_endpoint().port) + "\"";
                unsigned tcp_requests = 0;
                bool submitted = false;
                const auto handler = pace::http::make_handler(
                    [&](const pace::http::request& request)
                    {
                        ++tcp_requests;
                        auto reply = pace::http::text(request.body);
                        reply.headers.push_back({"alt-svc", advertisement});
                        return reply;
                    }
                );
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::http1::serve(tcp, server, handler));
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            {
                                auto connection = co_await quic.accept();
                                if (failure == outcome::no_stream_credit)
                                {
                                    co_await pace::sleep_for(2s);
                                    co_return;
                                }
                                std::vector<pace::quic::stream> controls;
                                for (;;)
                                {
                                    auto stream = co_await connection.accept_stream();
                                    if (stream.is_unidirectional())
                                    {
                                        controls.push_back(std::move(stream));
                                        continue;
                                    }
                                    std::array<std::byte, 1> first{};
                                    submitted = co_await stream.read_some(first) == 1;
                                    if (failure == outcome::stream_error || failure == outcome::refused)
                                    {
                                        const auto code = failure == outcome::refused
                                                              ? pace::http3::wire::request_rejected
                                                              : pace::http3::wire::request_cancelled;
                                        if (failure == outcome::refused
                                            || !pace::quic::detail::driver::stop_read(stream, code))
                                        {
                                            stream.reset(code);
                                        }
                                        auto next = co_await quic.accept();
                                        co_await pace::http3::serve_connection(
                                            std::move(next),
                                            pace::http::make_handler([](const pace::http::request& request)
                                                                     { return pace::http::text(request.body); })
                                        );
                                    }
                                    else
                                    {
                                        if (failure == outcome::partial_reply)
                                        {
                                            // Send the HEADERS frame type without a length or header block.
                                            const std::array header{std::byte{1}};
                                            co_await stream.write_all(header);
                                            co_await stream.drain();
                                            co_await pace::sleep_for(20ms);
                                        }
                                        connection.close(0x102);
                                    }
                                    co_return;
                                }
                            }
                        );
                        co_await check_protocol(client, url, "HTTP/1.1");
                        if (failure == outcome::closed_post || failure == outcome::partial_reply)
                        {
                            bool failed = false;
                            try
                            {
                                if (failure == outcome::closed_post)
                                {
                                    (void)co_await client.post(url, "once");
                                }
                                else
                                {
                                    (void)co_await client.get(url);
                                }
                            }
                            catch (const std::exception&)
                            {
                                failed = true;
                            }
                            require(failed && submitted && tcp_requests == 1, "request was unexpectedly replayed");
                        }
                        else if (failure == outcome::closed_put)
                        {
                            const auto reply = co_await client.fetch(url, {.method = "PUT", .body = "replay me"});
                            require(
                                reply.version == "HTTP/1.1" && reply.body == "replay me",
                                "PUT lost its replay body"
                            );
                            require(submitted && tcp_requests == 2, "PUT was not submitted on both transports");
                        }
                        else if (failure == outcome::stream_error)
                        {
                            bool failed = false;
                            try
                            {
                                (void)co_await client.fetch(
                                    url,
                                    {.method = "PUT", .body = std::string(std::size_t{512} * 1024, 'x')}
                                );
                            }
                            catch (const pace::http::protocol_error&)
                            {
                                failed = true;
                            }
                            require(failed && submitted && tcp_requests == 1, "stream error triggered TCP replay");
                        }
                        else if (failure == outcome::refused)
                        {
                            const auto reply = co_await client.post(url, "retry refused request");
                            require(reply.body == "retry refused request", "refused POST lost its replay body");
                            require(reply.version == "HTTP/3", "refusal retried with " + reply.version);
                            require(submitted && tcp_requests == 1, "refusal triggered TCP fallback");
                        }
                        else
                        {
                            co_await check_protocol(client, url, "HTTP/1.1");
                            require(
                                submitted == (failure == outcome::closed_get) && tcp_requests == 2,
                                "HTTP/3 did not fall back"
                            );
                        }
                        group.cancel();
                    }
                );
            }
        );
    }
}

#ifdef PACE_HAS_DNS
namespace
{
void dns_service_record(std::string& reply, std::string value)
{
    reply.append("\xc0\x0c", 2);
    pace::dns::wire::append16(reply, 65);
    pace::dns::wire::append16(reply, 1);
    reply.append("\0\0\0\x3c", 4);
    pace::dns::wire::append16(reply, static_cast<std::uint16_t>(value.size()));
    reply += value;
}

pace::task<void> https_fixture(
    pace::udp::socket& socket,
    std::string owner,
    std::uint16_t port,
    unsigned& looked_up,
    std::string ech,
    std::string alpn = "h3",
    bool alias_only = false,
    bool origin_address = false
)
{
    using namespace pace::dns;
    std::array<std::byte, 1024> bytes{};
    for (;;)
    {
        const auto request = co_await socket.receive_from(bytes);
        const std::string_view packet(reinterpret_cast<const char*>(bytes.data()), request.size);
        auto question = std::string(packet);
        question[2] = static_cast<char>(0x81);
        const auto query = wire::decode(question);
        auto reply = wire::encode(query.name, query.type, false, false).packet;
        reply[0] = packet[0];
        reply[1] = packet[1];
        reply[2] = static_cast<char>(0x81);
        if (query.type == record_type::https && query.name == owner)
        {
            ++looked_up;
            reply[7] = 1;
            std::string alias(
                "\0\0\x3svc\x7"
                "example\0",
                15
            );
            dns_service_record(reply, std::move(alias));
        }
        if (query.type == record_type::https && query.name == "svc.example" && !alias_only)
        {
            ++looked_up;
            reply[7] = 2;
            // Incompatible higher-priority record, with an unknown mandatory key.
            std::string unknown("\0\1\0\0\0\0\2\0\x64\0\1\0\3\2h3", 16);
            unknown.append("\0\x64\0\0", 4);
            dns_service_record(reply, std::move(unknown));
            std::string service("\0\2\0", 3);
            wire::append16(service, 1);
            wire::append16(service, static_cast<std::uint16_t>(alpn.size() + 1));
            service += static_cast<char>(alpn.size());
            service += alpn;
            service.append("\0\2\0\0\0\3\0\2", 8);
            wire::append16(service, port);
            service.append("\0\4\0\4\x7f\0\0\1", 8);
            if (!ech.empty())
            {
                wire::append16(service, 5);
                wire::append16(service, static_cast<std::uint16_t>(ech.size()));
                service += ech;
            }
            dns_service_record(reply, std::move(service));
        }
        if (query.type == record_type::a
            && ((alias_only && query.name == "svc.example") || (origin_address && query.name == "a.example")))
        {
            reply[7] = 1;
            reply.append("\xc0\x0c\0\1\0\1\0\0\0\x3c\0\4\x7f\0\0\1", 16);
        }
        co_await socket.send_to(pace::as_bytes(reply), request.sender);
    }
}
} // namespace

TEST_CASE("HTTPS AliasMode and hinted ServiceMode use HTTP/3 before the first request")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto dns = pace::udp::bind({"127.0.0.1", 0});
            auto tcp = pace::tcp::listen({"127.0.0.1", 0});
            std::string ech;
            auto options = upgrade_options("sni-ca.pem");
            constexpr auto v2 = pace::quic::version::v2;
            options.http3_transport.versions = {v2};
#ifdef PACE_HAS_TLS
            const auto load = [](const char* name)
            {
                std::ifstream file(pace::test::certificates() / name, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(file), {});
            };
            const auto key = load("a.example-key.pem");
            pace::tls::config native;
            native.identity = std::make_shared<pace::crypto::credentials>(
                pace::crypto::certificates_from_pem(load("a.example.pem")),
                pace::as_bytes(key)
            );
            native.alpn = {"h3"};
            native.decryption_keys = {
                std::make_shared<pace::tls::ech_key>(17, "public.example", 64, std::array<std::byte, 32>{})
            };
            const auto configs = pace::tls::ech_config_list(native.decryption_keys);
            ech = std::string(pace::as_string_view(configs));
            const pace::tls::config security = native;
            auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
            trust->add_root(pace::crypto::certificates_from_pem(load("sni-ca.pem")).front());
            options.http3_tls.emplace().trust = std::move(trust);
#else
            auto security = upgrade_quic_server("a.example.pem", "a.example-key.pem");
#endif
            auto quic = pace::quic::listen(io, {"127.0.0.1", 0}, security);
            const auto port = std::to_string(tcp.local_endpoint().port);
            const auto url = "https://a.example:" + port + "/";
            options.dns.servers = {"127.0.0.1:" + std::to_string(dns.local_endpoint().port)};
            pace::http::client client(io, std::move(options));
            unsigned queries = 0;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto handler = pace::http::make_handler(
                        [&](const pace::http::request& request)
                        {
                            require(request.header("host") == "a.example:" + port, "HTTPS record rewrote the origin");
                            return pace::http::text("ok");
                        }
                    );
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto connection = co_await quic.accept();
                            CHECK(connection.negotiated_version() == v2);
#ifdef PACE_HAS_TLS
                            require(connection.ech_accepted(), "HTTPS record ECH config was not used");
#endif
                            co_await pace::http3::serve_connection(std::move(connection), handler);
                        }
                    );
                    (void)group.spawn(
                        https_fixture(dns, "_" + port + "._https.a.example", quic.local_endpoint().port, queries, ech)
                    );
                    co_await check_protocol(client, url, "HTTP/3");
                    require(queries == 2, "HTTPS AliasMode was not followed once");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTPS ServiceMode and an AliasMode address-only target route TCP with origin identity")
{
    for (bool alias_only : {false, true})
    {
        pace::run(
            [alias_only]() -> pace::task<void>
            {
                auto& io = pace::this_context();
                auto dns = pace::udp::bind({"127.0.0.1", 0});
                auto tcp = pace::tcp::listen({"127.0.0.1", 0});
                auto unused = pace::tcp::listen({"127.0.0.1", 0});
                const auto port = std::to_string((alias_only ? tcp : unused).local_endpoint().port);
                const auto url = "https://a.example:" + port;
                pace::tls::config security;
                const auto certs = pace::test::certificates();
                pace::tls::use_certificate_chain(
                    security,
                    (certs / "a.example.pem").string(),
                    (certs / "a.example-key.pem").string()
                );
                security.alpn = {"http/1.1"};
                auto options = upgrade_options("sni-ca.pem");
                options.dns.servers = {"127.0.0.1:" + std::to_string(dns.local_endpoint().port)};
                pace::http::client client(io, std::move(options));
                unsigned queries = 0;
                const auto handler = pace::http::make_handler(
                    [&](const pace::http::request& request)
                    {
                        require(request.header("host") == "a.example:" + port, "HTTPS RR changed the HTTP authority");
                        return pace::http::text("bound");
                    }
                );
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::http1::serve(tcp, security, handler));
                        (void)group.spawn(https_fixture(
                            dns,
                            "_" + port + "._https.a.example",
                            tcp.local_endpoint().port,
                            queries,
                            "",
                            "http/1.1",
                            alias_only
                        ));
                        const auto response = co_await client.get(url);
                        require(response.body == "bound", "did not connect to the HTTPS binding's TCP target");
                        group.cancel();
                    }
                );
            }
        );
    }
}

TEST_CASE("An ECH-only HTTPS RRset prevents the origin TCP handshake")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto dns = pace::udp::bind({"127.0.0.1", 0});
            auto tcp = pace::tcp::listen({"127.0.0.1", 0});
            auto sink = pace::udp::bind({"127.0.0.1", 0});
            const auto port = std::to_string(tcp.local_endpoint().port);
            auto options = upgrade_options("sni-ca.pem");
            options.http3_race_delay = 20ms;
            options.dns.servers = {"127.0.0.1:" + std::to_string(dns.local_endpoint().port)};
            pace::http::client client(io, std::move(options));
            unsigned queries = 0;
            bool dialed_tcp = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(1s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    // The list framing is valid. The opaque QUIC context cannot apply the ECHConfigList.
                    const std::string ech("\0\5\xfe\x0d\0\1x", 7);
                    (void)group.spawn(https_fixture(
                        dns,
                        "_" + port + "._https.a.example",
                        sink.local_endpoint().port,
                        queries,
                        ech,
                        "h3",
                        false,
                        true
                    ));
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto socket = co_await tcp.accept();
                            dialed_tcp = true;
                        }
                    );
                    bool rejected = false;
                    try
                    {
                        (void)co_await client.get("https://a.example:" + port);
                    }
                    catch (const std::system_error& error)
                    {
                        rejected = error.code() == std::errc::protocol_error;
                    }
                    require(rejected && queries == 2 && !dialed_tcp, "ECH binding allowed an origin TCP handshake");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("A warm TCP pool probes a DNS HTTP/3 route after backoff and suppresses it on 421")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto dns = pace::udp::bind({"127.0.0.1", 0});
            auto tcp = pace::tcp::listen({"127.0.0.1", 0});
            auto sink = pace::udp::bind({"127.0.0.1", 0});
            const auto udp_port = sink.local_endpoint().port;
            const auto port = std::to_string(tcp.local_endpoint().port);
            const auto url = "https://a.example:" + port;
            const auto certs = pace::test::certificates();
            pace::tls::config security;
            pace::tls::use_certificate_chain(
                security,
                (certs / "a.example.pem").string(),
                (certs / "a.example-key.pem").string()
            );
            security.alpn = {"http/1.1"};
            auto options = upgrade_options("sni-ca.pem");
            options.http3_race_delay = 40ms;
            options.http3_retry_delay = 150ms;
            options.dns.servers = {"127.0.0.1:" + std::to_string(dns.local_endpoint().port)};
            pace::http::client client(io, std::move(options));
            unsigned queries = 0;
            unsigned misdirected = 0;
            auto h3_security = upgrade_quic_server("a.example.pem", "a.example-key.pem");
            std::optional<pace::quic::listener> quic;
            const auto h1 = pace::http::make_handler([] { return pace::http::text("origin"); });
            const auto h3 = pace::http::make_handler(
                [&](const pace::http::request& request)
                {
                    require(request.header("alt-used").empty(), "DNS route sent Alt-Used");
                    auto reply = pace::http::text("alternative");
                    if (request.target == "/misdirected")
                    {
                        ++misdirected;
                        reply.status = 421;
                    }
                    return reply;
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(tcp, security, h1));
                    (void)group.spawn(
                        https_fixture(dns, "_" + port + "._https.a.example", udp_port, queries, "", "h3", false, true)
                    );
                    co_await check_protocol(client, url, "HTTP/1.1");
                    sink.close();
                    quic.emplace(io, pace::udp::endpoint{"127.0.0.1", udp_port}, h3_security);
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto connection = co_await quic->accept();
                            co_await pace::http3::serve_connection(std::move(connection), h3);
                        }
                    );
                    co_await pace::sleep_for(200ms);
                    co_await check_protocol(client, url, "HTTP/1.1");
                    for (;;)
                    {
                        const auto response = co_await client.get(url);
                        if (response.version == "HTTP/3")
                        {
                            break;
                        }
                        co_await pace::sleep_for(5ms);
                    }
                    co_await check_protocol(client, url + "/misdirected", "HTTP/1.1");
                    co_await check_protocol(client, url + "/misdirected", "HTTP/1.1");
                    require(misdirected == 1, "DNS route was reused after 421");
                    group.cancel();
                }
            );
        }
    );
}
#endif
#endif

TEST_CASE("HTTP client moves, closes and rejects calls after close")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::http::client first(io);
            require(first.is_open(), "a new client is open");
            pace::http::client second(std::move(first));
            // NOLINTNEXTLINE(bugprone-use-after-move): the moved-from rule allows is_open() and close()
            require(!first.is_open() && second.is_open(), "moving a client moves its pool");
            first.close();
            second.close();
            second.close();
            require(!second.is_open(), "close() closes the client");
            bool rejected = false;
            try
            {
                (void)co_await second.get("http://127.0.0.1:9/");
            }
            catch (const std::logic_error&)
            {
                rejected = true;
            }
            require(rejected, "a closed client accepted a call");
            first = pace::http::client(io);
            require(first.is_open(), "assigning to a moved-from client");
        }
    );
}
