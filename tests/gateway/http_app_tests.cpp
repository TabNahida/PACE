#include <pace/pace.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/drain.hpp"
#include "http/host_pattern.hpp"
#include "http/url.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using namespace pace;
using test::require;
namespace g = pace::gateway;
namespace h = pace::http;
namespace h1 = pace::http1;

h::request get(std::string host, std::string target = "/")
{
    h::request request{.method = "GET", .target = std::move(target)};
    if (!host.empty())
    {
        request.headers.push_back({"Host", std::move(host)});
    }
    return request;
}

// Sends raw HTTP/1 bytes on a fresh connection and returns everything the server sends before it closes.
task<std::string> raw_exchange(tcp::endpoint endpoint, std::string request)
{
    auto stream = co_await tcp::connect(endpoint);
    co_await stream.write_all(as_bytes(request));
    std::string reply;
    std::array<std::byte, 4096> buffer{};
    for (;;)
    {
        const auto count = co_await stream.read_some(buffer);
        if (count == 0)
        {
            co_return reply;
        }
        reply.append(as_string_view(std::span(buffer).first(count)));
    }
}

std::string header(const h::response& reply, std::string_view name)
{
    const auto* field = reply.headers.find(name);
    return field != reply.headers.end() ? field->value : std::string{};
}

// Serves `app` on one context next to `client`, which receives the bound endpoints; then stops the app and waits for
// its graceful stop.
template <class Client>
void with_server(h::app& app, Client client)
{
    pace::run(
        [&](io_context& io) -> task<void>
        {
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    co_await client(io, bound);
                    app.stop();
                    co_await std::move(server);
                }
            );
        }
    );
}

// Runs `app.run(options)` on a thread until the guard is destroyed or the app stops by itself.
class running_app
{
public:
    running_app(h::app& app, h::run_options options)
        : app_(app)
    {
        auto ready = std::make_shared<std::promise<std::vector<tcp::endpoint>>>();
        auto bound = ready->get_future();
        options.on_listening = [ready](std::span<const tcp::endpoint> endpoints)
        { ready->set_value({endpoints.begin(), endpoints.end()}); };
        thread_ = std::thread(
            [this, options = std::move(options)]() mutable
            {
                try
                {
                    app_.run(std::move(options));
                }
                catch (...)
                {
                    failure_ = std::current_exception();
                }
            }
        );
        endpoints_ = bound.get();
    }

    running_app(const running_app&) = delete;
    running_app& operator=(const running_app&) = delete;

    ~running_app()
    {
        if (thread_.joinable())
        {
            app_.stop();
            thread_.join();
        }
    }

    [[nodiscard]] const std::vector<tcp::endpoint>& endpoints() const noexcept
    {
        return endpoints_;
    }

    // Waits for run() to return and rethrows what it threw.
    void join()
    {
        thread_.join();
        if (failure_)
        {
            std::rethrow_exception(failure_);
        }
    }

private:
    h::app& app_;
    std::thread thread_;
    std::vector<tcp::endpoint> endpoints_;
    std::exception_ptr failure_;
};

void send_signal([[maybe_unused]] process_signal value)
{
#ifdef _WIN32
    pace::deliver_signal(value);
#else
    // A real signal: PACE's handler turns it into a delivery for every subscribed signal_set.
    require(std::raise(value == process_signal::hangup ? SIGHUP : SIGTERM) == 0, "raise a signal");
#endif
}

task<bool> refused(tcp::endpoint endpoint)
{
    try
    {
        auto stream = co_await tcp::connect(endpoint);
        co_return false;
    }
    catch (const std::system_error& error)
    {
        co_return error.code() == std::errc::connection_refused;
    }
}

#ifdef PACE_HAS_TLS
std::string file_text(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<std::byte> leaf(std::string_view name)
{
    return crypto::certificates_from_pem(file_text(test::certificates() / (std::string(name) + ".pem"))).front();
}

tls::config client_config(std::vector<std::string> alpn)
{
    tls::config trust{.trust = std::make_shared<crypto::trust_store>(crypto::trust_roots::none)};
    tls::load_verify_file(trust, test::certificates() / "ca.pem");
    tls::load_verify_file(trust, test::certificates() / "sni-ca.pem");
    trust.alpn = std::move(alpn);
    return trust;
}

// The leaf certificate a TLS client sees on `endpoint` when it asks for `server_name`, without verifying it.
task<std::vector<std::byte>> served_leaf(io_context& io, tcp::endpoint endpoint, std::string server_name)
{
    tls::config any{.insecure_skip_verify = true};
    any.alpn = {"http/1.1"};
    auto stream = co_await tls::connect(io, std::move(any), endpoint, std::move(server_name));
    co_return stream.peer_certificates().front();
}

std::filesystem::path scratch_directory(std::string_view name)
{
    auto directory = std::filesystem::temp_directory_path()
                     / ("pace-http-app-" + std::string(name) + "-"
                        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    return directory;
}

void copy_identity(std::string_view name, const std::filesystem::path& directory)
{
    const auto root = test::certificates();
    std::filesystem::copy_file(
        root / (std::string(name) + ".pem"),
        directory / "chain.pem",
        std::filesystem::copy_options::overwrite_existing
    );
    std::filesystem::copy_file(
        root / (std::string(name) + "-key.pem"),
        directory / "key.pem",
        std::filesystem::copy_options::overwrite_existing
    );
}
#endif
// Echoes what the client sends until it ends, then ends its own side: the session of an owned tunnel.
task<void> echo_session(h::tunnel client)
{
    try
    {
        std::array<std::byte, 256> buffer{};
        while (const auto count = co_await client.read_some(buffer))
        {
            co_await client.write_all(std::span(buffer).first(count));
        }
        co_await client.shutdown_write();
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the client went away or the context stopped
    {
    }
}
} // namespace

TEST_CASE("HTTP drain notifies live subscriptions once in registration order despite reentrant changes")
{
    h::drain_signal signal;
    using subscription = decltype(signal.subscribe(std::function<void()>{}));

    struct registration
    {
        subscription handle;

        registration(h::drain_signal& owner, std::function<void()> callback)
            : handle(owner.subscribe(std::move(callback)))
        {
        }
    };

    std::string order;
    std::optional<registration> self;
    std::optional<registration> next;
    std::optional<registration> late;
    auto first = signal.subscribe([&] { order += "first "; });
    {
        auto removed = signal.subscribe([&] { order += "removed "; });
    }
    self.emplace(
        signal,
        [&]
        {
            order += "self ";
            next.reset();
            self.reset();
        }
    );
    next.emplace(signal, [&] { order += "next "; });
    auto nested = signal.subscribe(
        [&]
        {
            REQUIRE(signal.requested());
            REQUIRE_FALSE(late.has_value());
            order += "before ";
            late.emplace(signal, [&] { order += "late "; });
            signal.request();
            order += "after ";
        }
    );
    auto last = signal.subscribe([&] { order += "last"; });

    CHECK_FALSE(signal.requested());
    signal.request();
    CHECK(signal.requested());
    CHECK(order == "first self before after last");
    signal.request();
    CHECK(order == "first self before after last");
}

TEST_CASE("app wildcard sockets share an ephemeral port and preserve native families")
{
    for (const auto* address : {"0.0.0.0", "::", "0:0:0:0:0:0:0:0"})
    {
        h::app app;
        app.get("/", [] { return h::text("both"); });
        app.listen({address, 0});
        with_server(
            app,
            [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                require(bound.size() == 2 && bound[0].port && bound[0].port == bound[1].port, "shared port");
                require(
                    bound[0].family == address_family::ipv4 && bound[1].family == address_family::ipv6,
                    "native families"
                );
                for (const auto* host : {"127.0.0.1", "::1"})
                {
                    h1::connection client(co_await tcp::connect({host, bound[0].port}));
                    require((co_await client.request(get("localhost"), {})).body == "both", "wildcard loopback");
                }
            }
        );
    }
    h::app app;
    app.listen({"::", 0}, {.family = h::listen_family::ipv4});
    app.listen({"0.0.0.0", 0}, {.family = h::listen_family::ipv6});
    app.listen({"127.0.0.1", 0});
    app.listen({"::1", 0});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            require(bound.size() == 4 && bound[0].address == "0.0.0.0" && bound[1].address == "::", "family override");
            require(bound[2].address == "127.0.0.1" && bound[3].address == "::1", "concrete loopbacks");
            require(co_await refused({"::1", bound[0].port}), "IPv4 only");
            require(co_await refused({"127.0.0.1", bound[1].port}), "IPv6 only");
        }
    );
}

TEST_CASE("app wildcard fixed-port conflict releases the other family")
{
    pace::run(
        []() -> task<void>
        {
            auto occupied = tcp::listen({"::", 0});
            auto port = occupied.local_endpoint().port;
            h::app app;
            app.listen({"0.0.0.0", port});
            bool failed = false;
            try
            {
                co_await app.serve({.on_listening = [&](auto) { app.stop(); }});
            }
            catch (const std::system_error& error)
            {
                failed = error.code() == std::errc::address_in_use;
            }
            require(failed, "conflict must not downgrade to IPv4");
            auto free = tcp::listen({"0.0.0.0", port});
            require(free.local_endpoint().port == port, "IPv4 rollback");
        }
    );
}

TEST_CASE("HTTP authorities distinguish DNS labels from numeric literals without DNS fallback")
{
    for (const auto* name : {"localhost", "1api.example", "127.0.0.1.example", "1.2.a.", "xn--bcher-kva.example"})
    {
        CAPTURE(name);
        const auto url = h::http_url::parse_url(std::string("https://") + name + ":8443/a?q=1");
        CHECK_FALSE(url.numeric);
        CHECK(url.host == name);
        CHECK(url.port == 8443);
        CHECK(url.target == "/a?q=1");
    }
    const auto dns = h::parse_authority("123.Example.:80");
    CHECK(dns.name == "123.example");
    CHECK(dns.port == 80);
    CHECK_FALSE(dns.numeric);
    const auto v4 = h::parse_authority("192.0.2.1:8080");
    CHECK(v4.numeric);
    CHECK(v4.name == "192.0.2.1");
    CHECK(v4.port == 8080);
    const auto v6 = h::parse_authority("[2001:db8:0:0:0:0:0:1]:443");
    CHECK(v6.numeric);
    CHECK(v6.name == "2001:db8::1");
    CHECK(v6.port == 443);
    for (const auto* invalid :
         {":80",
          ".",
          "123",
          "127.0.0.999",
          "127.0.0.1.",
          "[]",
          "[127.0.0.1]",
          "[example.org]",
          "[fe80::1%eth0]",
          "::1",
          "a..example",
          "-a.test",
          "a-.test",
          "a_b.test",
          "a.test:0",
          "a.test:65536"})
    {
        CAPTURE(invalid);
        CHECK_THROWS_AS((void)h::parse_authority(invalid), std::invalid_argument);
    }
    CHECK_THROWS_AS((void)h::parse_authority(std::string(64, 'a') + ".test"), std::invalid_argument);
}

TEST_CASE("Dynamic router switches mounted handlers on the same HTTP/1 keep-alive connection")
{
    h::app app;
    h::router live({.dynamic = true});
    app.site({"a.example"}).mount_routes("/v", live);
    app.listen({"127.0.0.1", 0});
    with_server(
        app,
        [&](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection client(co_await tcp::connect(bound[0]));
            const auto fetch = [&] { return client.request(get("a.example", "/v/items/42")); };
            require((co_await fetch()).status == 404, "empty live mount");
            live.get("/v/items/:id", [] { return h::text("original"); });
            require((co_await fetch()).body == "original", "added route");
            h::router next;
            next.get(
                "/v/items/:id",
                [](h::request req, h::body_reader&, h::body_writer& writer) -> task<void>
                {
                    auto value = req.path_param("id");
                    co_await writer.start({}, value.size());
                    co_await writer.write(value);
                }
            );
            live.publish(std::move(next));
            require((co_await fetch()).body == "42", "replacement stream");
            require(live.remove("GET", "/v/items/:id"), "remove from live mount");
            require((co_await fetch()).status == 404, "removed route");
        }
    );
}

TEST_CASE("http::app binds route parameters on persistent and multiplexed requests")
{
    h::app app;
    auto& site = app.site({"a.example"});
    site.get(
        "/assets/*",
        [](h::request req, h::body_reader&, h::body_writer& writer) -> task<void>
        {
            co_await pace::yield();
            auto value = req.path_param("*");
            co_await writer.start({}, value.size());
            co_await writer.write(value);
        }
    );
    site.get("/users/{id}", [](const h::request& req) { return h::text(std::string(req.path_param("id"))); });
#ifdef PACE_HAS_HTTP_REGEX
    app.get_regex("/items/([0-9]+)", [](const h::request& req) { return h::text(std::string(req.path_capture(1))); });
    app.get_regex(
        "/part/",
        "(\\d+)",
        ".bin",
        [](const h::request& req) { return h::text(std::string(req.path_capture(1))); }
    );
    const auto stream_name = [](h::request req, h::body_reader&, h::body_writer& writer) -> task<void>
    {
        co_await pace::yield();
        auto value = std::string(req.path_param("name"));
        co_await writer.start({}, value.size());
        co_await writer.write(value);
    };
    site.get("/v{ver:[0-9]+}/{name:[a-z]{2,6}}.json", stream_name);
    app.get("/users/{id:[0-9]{2}}", [](const h::request& req) { return h::text(std::string(req.path_param("id"))); });
    site.get_regex("/files/", "(?P<name>.+)", ".raw", stream_name);
    site.get_regex("/files/(?P<name>.+)", stream_name);
#endif
    app.listen({"127.0.0.1", 0});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection client(co_await tcp::connect(bound[0]));
            require((co_await client.request(get("a.example", "/users/2?x=a"))).body == "2", "parameter");
            require((co_await client.request(get("a.example", "/assets/a/b?q=x"))).body == "a/b", "stream tail");
            require((co_await client.request(get("a.example", "/users/3"))).body == "3", "next request");
#ifdef PACE_HAS_HTTP_REGEX
            require((co_await client.request(get("a.example", "/v1/photo.json?x"))).body == "photo", "inline stream");
            require((co_await client.request(get("localhost", "/users/42"))).body == "42", "inline default");
            require((co_await client.request(get("a.example", "/files/a/b.raw?x=x"))).body == "a/b", "stream middle");
            require((co_await client.request(get("a.example", "/files/a/b?x=x"))).body == "a/b", "stream capture");
            require((co_await client.request(get("localhost", "/part/23.bin"))).body == "23", "regex middle");
            require((co_await client.request(get("localhost", "/items/12"))).body == "12", "default site");
#endif
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(bound[0]), "a.example");
            require((co_await h2c.request({.method = "GET", .target = "/assets/v/a"})).body == "v/a", "h2c tail");
            require((co_await h2c.request({.method = "GET", .target = "/users/5"})).body == "5", "h2c parameter");
#ifdef PACE_HAS_HTTP_REGEX
            require((co_await h2c.request({.method = "GET", .target = "/v2/img.json"})).body == "img", "h2c inline");
            require((co_await h2c.request({.method = "GET", .target = "/files/foo.raw"})).body == "foo", "h2c middle");
            require((co_await h2c.request({.method = "GET", .target = "/files/foo"})).body == "foo", "h2c capture");
#endif
            co_await h2c.close_gracefully();
#endif
        }
    );
}

TEST_CASE("http::app serves HTTP/1.1 and h2c on a cleartext listener and selects sites by Host")
{
    h::app app;
    app.get("/", [] { return h::text("default"); });
    app.site({"a.example"}).get("/", [] { return h::text("a"); });
    app.site({"123.example", "127.0.0.1", "[2001:db8::1]"}).get("/", [] { return h::text("numeric"); });
    app.site({"*.b.example", "B2.Example."}).get("/", [] { return h::text("b"); });
    app.site({"api.b.example"}).get("/", [] { return h::text("exact"); });
    app.listen({"127.0.0.1", 0});
    require(app.site({"c.example"}).names() == std::vector<std::string>{"c.example"}, "normalized name");
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection client(co_await tcp::connect(bound[0]));
            require((co_await client.request(get("a.example"))).body == "a", "exact host");
            for (const auto* host : {"123.EXAMPLE.:8080", "127.0.0.1", "[2001:db8::1]:8080"})
            {
                require((co_await client.request(get(host))).body == "numeric", "numeric and digit-leading sites");
            }
            require((co_await client.request(get("A.EXAMPLE:8080"))).body == "a", "case and port ignored");
            require((co_await client.request(get("x.y.b.example"))).body == "b", "wildcard host");
            for (const auto* name : {"api.b.example", "Api.B.Example.:8080"})
            {
                require((co_await client.request(get(name))).body == "exact", "exact site before wildcard");
            }
            require((co_await client.request(get("b2.example"))).body == "b", "second host name");
            require((co_await client.request(get("b.example"))).body == "default", "a wildcard needs a label");
            require((co_await client.request(get("other.example"))).body == "default", "default site");
            require((co_await client.request(get("c.example"))).status == 404, "a site without the route");
            require((co_await client.request(get("a..example"))).status == 400, "invalid Host");
            // The HTTP/1 server answers 400 before the app sees the request: HTTP/1.1 without Host, two Host lines,
            // a Host that is not uri-host[:port]. HTTP/1.0 without Host goes to the default site.
            const auto status_of = [&](std::string request) -> task<std::string>
            {
                const auto reply = co_await raw_exchange(bound[0], std::move(request));
                co_return reply.substr(0, std::min<std::size_t>(reply.find("\r\n"), reply.size()));
            };
            const auto body_of = [&](std::string request) -> task<std::string>
            {
                const auto reply = co_await raw_exchange(bound[0], std::move(request));
                const auto end = reply.find("\r\n\r\n");
                co_return end == std::string::npos ? std::string{} : reply.substr(end + 4);
            };
            require(
                (co_await status_of("GET / HTTP/1.1\r\nConnection: close\r\n\r\n")).starts_with("HTTP/1.1 400"),
                "HTTP/1.1 without Host"
            );
            require(
                (co_await status_of("GET / HTTP/1.1\r\nHost: a.example\r\nHost: a.example\r\n\r\n"))
                    .starts_with("HTTP/1.1 400"),
                "two Host lines"
            );
            require(
                (co_await status_of("GET / HTTP/1.1\r\nHost: a.example/x\r\n\r\n")).starts_with("HTTP/1.1 400"),
                "Host with a path"
            );
            require(
                (co_await status_of("GET / HTTP/1.1\r\nHost: my_host\r\nConnection: close\r\n\r\n"))
                    .starts_with("HTTP/1.1 400"),
                "a Host that is not a DNS name or an IP address"
            );
            require(
                (co_await status_of("GET / HTTP/1.1\r\nHost: 2001:db8::1\r\nConnection: close\r\n\r\n"))
                    .starts_with("HTTP/1.1 400"),
                "unbracketed IPv6 must not match a normalized site key"
            );
            require((co_await body_of("GET / HTTP/1.0\r\n\r\n")) == "default", "HTTP/1.0 without Host");
            require((co_await body_of("GET / HTTP/1.0\r\nHost: a.example\r\n\r\n")) == "a", "HTTP/1.0 with Host");
            require(
                (co_await body_of("GET / HTTP/1.1\r\nHost: [::1]:80\r\nConnection: close\r\n\r\n")) == "default",
                "an IP literal no site claims"
            );
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(bound[0]), "a.example");
            const auto reply = co_await h2c.request({.method = "GET", .target = "/"});
            require(reply.body == "a" && reply.version == "HTTP/2", "h2c prior knowledge on the same port");
            co_await h2c.close_gracefully();
#endif
        }
    );
}

TEST_CASE("http::app hands an owned HTTP/1 CONNECT tunnel to a session that outlives its stop")
{
    h::app app;
    app.route(
        "CONNECT",
        "/",
        [](h::request incoming, h::body_reader&, h::body_writer& writer) -> task<void>
        {
            require(incoming.form == h::target_form::authority, "CONNECT target form");
            auto tunnel = co_await writer.accept_tunnel({.status = 200}, h::tunnel_ownership::owned);
            // The session runs on the handler's context, as a task of its own; the handler returns at once.
            auto& context = tunnel.context();
            context.spawn(echo_session(std::move(tunnel)));
        }
    );
    app.listen({"127.0.0.1", 0});
    pace::run(
        [&](io_context& io) -> task<void>
        {
            std::vector<tcp::endpoint> bound;
            std::optional<tcp::stream> client;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    client.emplace(co_await tcp::connect(bound[0]));
                    const std::string head = "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n";
                    co_await write(*client, head);
                    std::string answer;
                    while (!answer.ends_with("\r\n\r\n"))
                    {
                        answer += as_string_view(co_await read_exact(*client, 1));
                    }
                    require(answer.starts_with("HTTP/1.1 200"), "CONNECT accepted");
                    co_await write(*client, "ping");
                    require(as_string_view(co_await read_exact(*client, 4)) == "ping", "session before the stop");
                    // A graceful stop neither drains nor closes the owned connection.
                    app.stop();
                    co_await std::move(server);
                }
            );
            co_await write(*client, "late");
            require(as_string_view(co_await read_exact(*client, 4)) == "late", "session after the stop");
            co_await client->shutdown_write();
            std::array<std::byte, 1> byte{};
            require(co_await client->read_some(byte) == 0, "session ended its side");
        }
    );
}

TEST_CASE("http::app closes connections beyond a listener's max_connections and answers an h2c Upgrade")
{
    {
        h::app app;
        app.listen({"127.0.0.1", 0}, {.max_connections = 0});
        CHECK_THROWS_AS(app.run(), std::invalid_argument);
        h::app send;
        send.listen({"127.0.0.1", 0}, {.http1 = {.send_timeout = 0ms}});
        CHECK_THROWS_AS(send.run(), std::invalid_argument);
    }
    h::app app;
    app.get("/", [] { return h::text("default"); });
    app.listen({"127.0.0.1", 0}, {.max_connections = 2});
    with_server(
        app,
        [](io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection first(co_await tcp::connect(bound[0]));
            h1::connection second(co_await tcp::connect(bound[0]));
            require((co_await first.request(get("a.example"))).body == "default", "first connection");
            require((co_await second.request(get("a.example"))).body == "default", "second connection");
            // The third is accepted by the kernel and closed by the app without an answer.
            bool refused = false;
            try
            {
                refused = (co_await raw_exchange(bound[0], "GET / HTTP/1.1\r\nHost: a.example\r\n\r\n")).empty();
            }
            catch (const std::system_error&)
            {
                refused = true;
            }
            require(refused, "a connection over max_connections was served");
            require((co_await first.request(get("a.example"))).body == "default", "an open connection suffered");
            // A closed connection frees its place.
            second.close();
            std::string reply;
            for (unsigned attempt = 0; attempt < 200 && reply.empty(); ++attempt)
            {
                co_await io.sleep_for(5ms);
                try
                {
                    // What curl --http2 sends to a cleartext server: answered over HTTP/1.1.
                    reply = co_await raw_exchange(
                        bound[0],
                        "GET / HTTP/1.1\r\nHost: a.example\r\nConnection: Upgrade, HTTP2-Settings, close\r\n"
                        "Upgrade: h2c\r\nHTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n\r\n"
                    );
                }
                catch (const std::system_error&)
                {
                    reply.clear();
                }
            }
            require(reply.starts_with("HTTP/1.1 200 OK\r\n"), "no place was freed, or the Upgrade was refused");
            require(reply.find("\r\nDate: ") != std::string::npos, "http::app response without Date");
        }
    );
}

TEST_CASE("http::app redirects a cleartext listener to https")
{
    h::app app;
    app.get("/", [] { return h::text("not served"); });
    app.listen({"127.0.0.1", 0}, {.https_redirect = h::https_redirect_options{.port = 8443}});
    app.listen({"127.0.0.1", 0}, {.https_redirect = h::https_redirect_options{}});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection custom(co_await tcp::connect(bound[0]));
            auto reply = co_await custom.request(get("A.Example:80", "/p?q=1"));
            require(reply.status == 308, "permanent redirect");
            require(header(reply, "Location") == "https://a.example:8443/p?q=1", "redirect to the HTTPS port");
            h1::connection standard(co_await tcp::connect(bound[1]));
            reply = co_await standard.request(get("[::1]:80", "/"));
            require(header(reply, "Location") == "https://[::1]/", "443 is left out and IPv6 keeps brackets");
            // GCC 13 crashes on a designated-initializer argument here.
            h::request form{.method = "POST", .target = "/form", .headers = {{"Host", "x"}}};
            reply = co_await standard.request(std::move(form));
            require(reply.status == 308 && header(reply, "Location") == "https://x/form", "308 for every method");
        }
    );
}

TEST_CASE("gateway listener parsing requires a numeric address and an explicit port")
{
    const auto v4 = h::parse_listen_endpoint("127.0.0.1:8080");
    CHECK(v4.address == "127.0.0.1");
    CHECK(v4.port == 8080);
    const auto v6 = h::parse_listen_endpoint("[::1]:443");
    CHECK(v6.address == "::1");
    CHECK(v6.port == 443);
    for (const auto* invalid : {"localhost:80", "127.0.0.1", "::1:80", "127.0.0.1:80/path", "[::1]:65536"})
    {
        CHECK_THROWS_AS((void)h::parse_listen_endpoint(invalid), std::invalid_argument);
    }
}

struct gateway_probe final : g::observer
{
    std::shared_ptr<g::pool_counts> pool = std::make_shared<g::pool_counts>();
    std::size_t started = 0, finished = 0, selected = 0;
    bool valid = true;
    g::request_outcome last;
    std::optional<g::http1_transfer> transfer;

    struct record final : g::request_observer
    {
        gateway_probe& owner;

        explicit record(gateway_probe& probe)
            : owner(probe)
        {
        }

        std::shared_ptr<g::pool_counts> selected(std::string_view prefix, std::size_t index) noexcept override
        {
            ++owner.selected;
            owner.valid = owner.valid && prefix == "/api" && index == 0;
            return owner.pool;
        }

        void finish(g::request_outcome outcome) noexcept override
        {
            ++owner.finished;
            owner.last = outcome;
        }

        void finish_http1(g::request_outcome outcome, g::http1_transfer transfer) noexcept override
        {
            owner.transfer = transfer;
            finish(outcome);
        }
    };

    std::unique_ptr<g::request_observer> start(std::size_t site, const h::request& req) override
    {
        if (site == 0)
        {
            return {};
        }
        ++started;
        valid = valid && site == 1 && req.target.starts_with("/api/");
        return std::make_unique<record>(*this);
    }
};

#ifndef _WIN32
TEST_CASE("HTTP/1 proxy decoration preserves early relay and observes the final write once")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            auto probe = std::make_shared<gateway_probe>();
            bool release = false;
            unsigned edits = 0;
            g::reverse_proxy_options options;
            options.relay_threshold = 131072;
            options.http1_response_headers = [&](unsigned status, h::header_map& fields)
            {
                ++edits;
                require(status == 200 && fields.get("x-origin") == "yes", "final origin head");
                require(fields.get("x-private").empty() && fields.get("content-length").empty(), "filtered fields");
                fields.erase_if([](const auto& field) { return field.name == "X-Origin"; });
                fields.push_back({"X-Edge", "yes"});
            };
            g::reverse_proxy proxy(
                "/api",
                {"http://127.0.0.1:" + std::to_string(origin.local_endpoint().port)},
                options
            );
            h::app app;
            app.observe(probe).listen({"127.0.0.1", 0});
            app.site({"api.example"}).get("/api/item", proxy.as_handler());
            auto backend = [&]() -> task<void>
            {
                auto socket = co_await origin.accept();
                std::array<std::byte, 1024> buffer{};
                std::string request;
                while (request.find("\r\n\r\n") == request.npos)
                {
                    const auto n = co_await socket.read_some(buffer);
                    require(n != 0, "origin request");
                    request.append(as_string_view(std::span(buffer).first(n)));
                }
                co_await write(
                    socket,
                    "HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 131072\r\n"
                    "X-Origin: yes\r\nX-Private: omit\r\nConnection: X-Private\r\n\r\nabc"
                );
                while (!release)
                {
                    co_await io.sleep_for(1ms);
                }
                co_await write(socket, std::string(131072 - 3, 'x'));
            };
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(backend());
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.yield();
                    }
                    auto client = co_await tcp::connect(bound.front());
                    co_await write(client, "GET /api/item HTTP/1.1\r\nHost: api.example\r\nConnection: close\r\n\r\n");
                    std::array<std::byte, 4096> buffer{};
                    std::string wire;
                    while (const auto n = co_await client.read_some(buffer))
                    {
                        wire.append(as_string_view(std::span(buffer).first(n)));
                        if (!release && wire.ends_with("\r\n\r\nabc"))
                        {
                            require(probe->finished == 0 && edits == 1, "prefix before completion");
                            release = true;
                        }
                    }
                    const auto pos = wire.find("HTTP/1.1 200 ");
                    require(release && wire.starts_with("HTTP/1.1 103 ") && pos != wire.npos, "early relay");
                    require(wire.find("X-Edge: yes") != wire.npos && wire.find("X-Origin") == wire.npos, "edits");
                    require(wire.substr(wire.find("\r\n\r\n", pos) + 4) == "abc" + std::string(131069, 'x'), "body");
                    require(probe->finished == 1 && probe->transfer && probe->transfer->relayed, "one completion");
                    require(
                        probe->transfer->bytes_sent == wire.size() - pos && probe->transfer->body_bytes_sent == 131072,
                        "only the final response counts"
                    );
                    require(probe->last.status == 200 && !probe->last.aborted, "complete transfer");
                    app.stop();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 rejects invalid proxy edits before commitment")
{
    run(
        [](io_context&) -> task<void>
        {
            auto origin = tcp::listen({"127.0.0.1", 0});
            auto gateway = tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy_options options;
            options.relay_threshold = 1;
            h::header_field edit;
            options.http1_response_headers = [&](unsigned, h::header_map& fields)
            {
                if (edit.name.empty())
                {
                    throw std::runtime_error("failed decorator");
                }
                fields.push_back(edit);
            };
            g::reverse_proxy proxy("/", {"http://127.0.0.1:" + std::to_string(origin.local_endpoint().port)}, options);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, h::make_handler([] { return h::text("original"); })));
                    (void)group.spawn(h1::serve(gateway, proxy));
                    h1::connection client(co_await tcp::connect(gateway.local_endpoint()));
                    for (const auto& field : std::vector<h::header_field>{
                             {"Content-Length", "5"},
                             {"Transfer-Encoding", "chunked"},
                             {"Connection", "close"},
                             {"Bad Name", "x"},
                             {"X-Edge", "x\r\nInvalid: yes"},
                             {}
                         })
                    {
                        edit = field;
                        const auto result = co_await client.request(get("api.example"));
                        require(result.status == 500 && result.header("X-Edge").empty(), "local failure");
                    }
                    edit = {"X-Edge", "ok"};
                    const auto result = co_await client.request(get("api.example"));
                    require(result.body == "original" && result.header("X-Edge") == "ok", "clean next exchange");
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("gateway observer completes once on handler failure and can be detached")
{
    h::app app;
    auto probe = std::make_shared<gateway_probe>();
    app.observe(probe).listen({"127.0.0.1", 0});
    app.site({"api.example"}).get("/api/fail", []() -> h::response { throw std::runtime_error("failed"); });
    auto request = [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
    {
        h1::connection client(co_await tcp::connect(bound[0]));
        const auto reply = co_await client.request(get("api.example", "/api/fail"));
        require(reply.status == 500, "server catches handler failure");
    };
    with_server(app, request);
    CHECK(probe->started == 1);
    CHECK(probe->finished == 1);
    CHECK(probe->last.aborted);
    CHECK(probe->last.status == 0);
    app.observe(nullptr);
    with_server(app, request);
    CHECK(probe->started == 1);
    CHECK(probe->connections.accepted == 1);
}

TEST_CASE("Routed cache authorizes each connection, edits only its reply and observes misses, hits and bypasses")
{
    auto probe = std::make_shared<gateway_probe>();
    run(
        [&](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            int decisions = 0, requests = 0;
            bool deny = false, limited = false;
            std::optional<std::string> scope = std::string("site\0v1", 7);
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .shards = 1};
            options.route = [&](const h::request&) -> task<g::upstream_route>
            {
                const auto id = std::to_string(++decisions);
                g::upstream_route route;
                if (deny)
                {
                    route.rejection = h::text("denied", 403);
                    co_return route;
                }
                route.cache_scope = scope;
                route.reuse_scope = id;
                route.max_request_bytes = 0;
                if (limited)
                {
                    route.max_response_bytes = 1;
                }
                route.connect = [&](const g::upstream_target&) -> task<any_stream>
                { co_return any_stream(co_await tcp::connect(origin.local_endpoint())); };
                route.response_headers = [id](unsigned, h::header_map& fields)
                {
                    require(fields.get("x-client").empty(), "cached a per-client header");
                    fields.push_back({"x-client", id});
                };
                co_return route;
            };
            h::app app;
            app.observe(probe).listen({"127.0.0.1", 0});
            app.site({"api.example"}).proxy("/api", "http://routed.invalid", options);
            auto backend = [&](const h::request&)
            {
                auto reply = h::text("object-" + std::to_string(++requests));
                reply.headers.push_back({"Cache-Control", "public, max-age=60"});
                return reply;
            };
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, h::make_handler(backend)));
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.yield();
                    }
                    h1::connection a(co_await tcp::connect(bound[0])), b(co_await tcp::connect(bound[0]));
                    const auto req = get("api.example", "/api/item");
                    auto reply = co_await a.request(req);
                    require(
                        reply.body == "object-1" && reply.header("x-client") == "1" && probe->last.cache_miss,
                        "first miss"
                    );
                    reply = co_await b.request(req);
                    require(
                        reply.body == "object-1" && reply.header("x-client") == "2" && probe->last.cache_hit
                            && !probe->last.cache_miss && probe->selected == 1 && requests == 1 && decisions == 2,
                        "shared hit"
                    );
                    deny = true;
                    require((co_await b.request(req)).status == 403 && !probe->last.cache_hit, "denial before lookup");
                    deny = false;
                    limited = true;
                    require((co_await b.request(req)).status == 502 && !probe->last.cache_hit, "new response cap");
                    limited = false;
                    auto upload = req;
                    upload.body = "x";
                    require((co_await a.request(upload)).status == 413 && requests == 1, "new upload cap");
                    scope.reset();
                    reply = co_await b.request(req);
                    require(reply.body == "object-2" && !probe->last.cache_miss && !probe->last.cache_hit, "no scope");
                    scope = std::string("site\0v2", 7);
                    require((co_await b.request(req)).body == "object-3", "binary revision");
                    scope = std::string("site\0v1", 7);
                    require((co_await b.request(req)).body == "object-1" && requests == 3, "original scope unchanged");
                    app.stop();
                    co_await std::move(server);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("gateway observes pooled HTTP/1 and multiplexed requests once without losing data or trailers")
{
    auto probe = std::make_shared<gateway_probe>();
    pace::run(
        [&](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            h::router upstream;
            upstream.get(
                "/inspect",
                [](const h::request& req)
                {
                    if (!req.trailers.empty())
                    {
                        return h::text(std::string(req.trailers.get("x-end")));
                    }
                    return h::text(req.body.empty() ? (req.chunked ? "chunked" : "empty") : req.body);
                }
            );
            upstream.post("/echo", [](h::request req) { return h::text(std::move(req.body)); });
            h::app app;
            app.observe(probe).listen({"127.0.0.1", 0});
            app.site({"api.example"}).proxy("/api", "http://127.0.0.1:" + std::to_string(origin.local_endpoint().port));
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, upstream));
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    h1::connection client(co_await tcp::connect(bound[0]));
                    require((co_await client.request(get("other.example"))).status == 404, "unobserved default site");
                    auto reply = co_await client.request(get("api.example", "/api/inspect"));
                    require(reply.body == "empty" && !probe->last.reused, "first request dials");
                    require(probe->pool->created == 1 && probe->pool->idle == 1, "idle pool");
                    for (const auto size : {65535, 65536, 65537, 1048576})
                    {
                        auto post = get("api.example", "/api/echo");
                        post.method = "POST";
                        post.body = std::string(size, 'A');
                        post.body[16384] = '\0';
                        post.body.back() = 'Z';
                        reply = co_await client.request(post);
                        require(reply.body == post.body, "exact bytes across read windows " + std::to_string(size));
                        require(probe->last.reused, "pooled HTTP/1 connection after upload");
                    }
                    std::size_t expected = 5;
#ifdef PACE_HAS_HTTP2
                    http2::connection two(co_await tcp::connect(bound[0]), "api.example");
                    for (const auto& payload : {std::string{}, std::string("data")})
                    {
                        h::request req{.method = "GET", .target = "/api/inspect"};
                        req.body = payload;
                        reply = co_await two.request(std::move(req));
                        require(reply.body == (payload.empty() ? "empty" : payload), "HTTP/2 end stream or DATA");
                        ++expected;
                    }
                    h::request trailers{.method = "GET", .target = "/api/inspect"};
                    trailers.trailers.push_back({"x-end", "preserved"});
                    reply = co_await two.request(std::move(trailers));
                    require(reply.body == "preserved", "HTTP/2 trailers without DATA");
                    ++expected;
                    co_await two.close_gracefully();
#endif
                    require(
                        probe->started == expected && probe->finished == expected && probe->selected == expected,
                        "one record per observed request"
                    );
                    require(probe->valid && probe->last.status == 200 && !probe->last.aborted, "observer fields");
                    app.stop();
                    co_await std::move(server);
                    group.cancel();
                }
            );
        }
    );
    CHECK(probe->connections.accepted > 0);
    CHECK(probe->connections.active == 0);
    CHECK(probe->pool->open == 0);
    CHECK(probe->pool->idle == 0);
}

TEST_CASE("http::app mounts static files and proxies through a site")
{
    const auto directory =
        std::filesystem::temp_directory_path()
        / ("pace-http-app-static-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    std::ofstream(directory / "hello.txt") << "hello from disk";
    pace::run(
        [&](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            h::router upstream;
            upstream.get("/x", [](h::request incoming) { return h::text("upstream " + incoming.target); });
            h::app app;
            app.site({"files.example"}).mount("/static", directory);
            app.site({"api.example"}).proxy("/api", "http://127.0.0.1:" + std::to_string(origin.local_endpoint().port));
            app.listen({"127.0.0.1", 0});
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, upstream));
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    h1::connection client(co_await tcp::connect(bound[0]));
                    auto reply = co_await client.request(get("files.example", "/static/hello.txt"));
                    require(reply.status == 200 && reply.body == "hello from disk", "static mount on a site");
                    reply = co_await client.request(get("api.example", "/api/x"));
                    require(reply.status == 200 && reply.body == "upstream /x", "reverse proxy on a site");
                    reply = co_await client.request(get("files.example", "/api/x"));
                    require(reply.status == 404, "the proxy belongs to its site only");
                    app.stop();
                    co_await std::move(server);
                    group.cancel();
                }
            );
        }
    );
    std::filesystem::remove_all(directory);
}

TEST_CASE("http::app::stop drains: requests in flight finish and new connections are refused")
{
    h::app app;
    int started = 0;
    bool release = false;
    app.get(
        "/slow",
        [&]() -> task<h::response>
        {
            ++started;
            while (!release)
            {
                co_await pace::sleep_for(1ms);
            }
            co_return h::text("done");
        }
    );
    app.get("/", [] { return h::text("fast"); });
    app.listen({"127.0.0.1", 0});
    pace::run(
        [&](io_context& io) -> task<void>
        {
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto server = group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    h1::connection busy(co_await tcp::connect(bound[0]));
                    auto first = group.spawn(busy.request(get("x", "/slow")));
                    int expected = 1;
#ifdef PACE_HAS_HTTP2
                    http2::connection multiplexed(co_await tcp::connect(bound[0]), "x");
                    auto second = group.spawn(multiplexed.request({.method = "GET", .target = "/slow"}));
                    ++expected;
#endif
                    h1::connection idle(co_await tcp::connect(bound[0]));
                    require((co_await idle.request(get("x"))).body == "fast", "keep-alive connection");
                    while (started < expected)
                    {
                        co_await io.sleep_for(1ms);
                    }
                    app.stop();
                    co_await io.sleep_for(20ms);
                    require(co_await refused(bound[0]), "the listener closed");
                    bool idle_closed = false;
                    try
                    {
                        (void)co_await idle.request(get("x"));
                    }
                    catch (const std::exception&)
                    {
                        idle_closed = true;
                    }
                    require(idle_closed, "an idle HTTP/1 connection closes");
                    release = true;
                    const auto reply = co_await std::move(first);
                    require(reply.body == "done" && reply.close, "the HTTP/1 request finished with Connection: close");
#ifdef PACE_HAS_HTTP2
                    require((co_await std::move(second)).body == "done", "the HTTP/2 stream finished after GOAWAY");
#endif
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("http::app closes what is still busy when the drain timeout passes")
{
    h::app app;
    bool started = false;
    app.get(
        "/",
        [&]() -> task<h::response>
        {
            started = true;
            co_await pace::sleep_for(1h);
            co_return h::text("late");
        }
    );
    app.listen({"127.0.0.1", 0});
    pace::run(
        [&](io_context& io) -> task<void>
        {
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto server = group.spawn(app.serve(
                        {.drain_timeout = 50ms,
                         .on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    h1::connection client(co_await tcp::connect(bound[0]));
                    auto pending = group.spawn(
                        [&]() -> task<bool>
                        {
                            try
                            {
                                (void)co_await client.request(get("x"));
                                co_return false;
                            }
                            catch (const std::exception&)
                            {
                                co_return true;
                            }
                        }
                    );
                    while (!started)
                    {
                        co_await io.sleep_for(1ms);
                    }
                    const auto stopped = std::chrono::steady_clock::now();
                    app.stop();
                    co_await std::move(server);
                    require(std::chrono::steady_clock::now() - stopped < 5s, "the drain was bounded");
                    require(co_await std::move(pending), "the busy connection was closed");
                }
            );
        }
    );
}

TEST_CASE("http::app::run stops gracefully on SIGTERM")
{
    h::app app;
    std::atomic<bool> started = false, release = false;
    app.get(
        "/",
        [&]() -> task<h::response>
        {
            started = true;
            while (!release)
            {
                co_await pace::sleep_for(2ms);
            }
            co_return h::text("finished");
        }
    );
    app.listen({"127.0.0.1", 0});
    running_app server(app, {});
    const auto endpoint = server.endpoints().front();
    pace::run(
        [&](io_context& io) -> task<void>
        {
            h1::connection client(co_await tcp::connect(endpoint));
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto pending = group.spawn(client.request(get("x")));
                    while (!started)
                    {
                        co_await io.sleep_for(1ms);
                    }
                    send_signal(process_signal::terminate);
                    co_await io.sleep_for(50ms);
                    require(co_await refused(endpoint), "SIGTERM closed the listener");
                    release = true;
                    const auto reply = co_await std::move(pending);
                    require(reply.body == "finished" && reply.close, "the request in flight finished");
                }
            );
        }
    );
    server.join();
}

TEST_CASE("http::app::run serves on several workers and stop() ends it")
{
    h::app app;
    std::mutex mutex;
    std::set<std::thread::id> threads;
    app.get(
        "/",
        [&]
        {
            const std::scoped_lock lock(mutex);
            threads.insert(std::this_thread::get_id());
            return h::text("ok");
        }
    );
    app.listen({"127.0.0.1", 0});
    {
#ifdef _WIN32
        constexpr std::size_t workers = 1; // No SO_REUSEPORT.
#else
        constexpr std::size_t workers = 3;
#endif
        running_app server(app, {.workers = workers});
        pace::run(
            [&](io_context&) -> task<void>
            {
                for (int i = 0; i < 24; ++i)
                {
                    h1::connection client(co_await tcp::connect(server.endpoints().front()));
                    require((co_await client.request(get("x"))).body == "ok", "a worker answered");
                }
            }
        );
        app.stop();
        server.join();
    }
    require(!threads.empty(), "workers served requests");
    // A stop requested while nothing runs ends the next run once it has bound its listeners.
    app.stop();
    running_app again(app, {});
    again.join();
}

#ifndef _WIN32
TEST_CASE("http::app balances persistent TCP connections and refills the idle worker")
{
    h::app app;
    auto probe = std::make_shared<g::observer>();
    std::mutex mutex;
    std::map<std::thread::id, std::size_t> ids;
    app.get(
        "/",
        [&]
        {
            const std::scoped_lock lock(mutex);
            auto id = ids.try_emplace(std::this_thread::get_id(), ids.size()).first->second;
            return h::text(std::to_string(id));
        }
    );
    app.observe(probe).listen({"127.0.0.1", 0}, {.max_connections = 32});
    running_app server(app, {.workers = 4});
    const auto endpoint = server.endpoints().front();
    pace::run(
        [&](io_context& io) -> task<void>
        {
            std::array<std::vector<std::unique_ptr<h1::connection>>, 4> held;
            auto connect_one = [&]() -> task<void>
            {
                auto client = std::make_unique<h1::connection>(co_await tcp::connect(endpoint));
                const auto id = (co_await client->request(get("x"))).body;
                require((co_await client->request(get("x"))).body == id, "connection stays on its worker");
                held.at(std::stoul(id)).push_back(std::move(client));
            };
            for (int i = 0; i < 32; ++i)
            {
                co_await connect_one();
            }
            for (const auto& group : held)
            {
                require(group.size() == 8, "eight connections per worker");
            }
            auto rejected = co_await tcp::connect(endpoint);
            std::array<std::byte, 1> buffer{};
            const auto read = co_await rejected.read_some(as_result, buffer);
            require(!read || read.value() == 0, "shared cap refused an extra connection");
            held[1].clear();
            while (probe->connections.active != 24)
            {
                co_await io.sleep_for(1ms);
            }
            for (int i = 0; i < 8; ++i)
            {
                co_await connect_one();
            }
            require(held[1].size() == 8, "idle worker took the replacements");
            app.stop();
            server.join();
        }
    );
    CHECK(probe->connections.active == 0);
    CHECK(probe->connections.accepted == 40);
    CHECK(probe->connections.rejected == 1);
}
#endif

TEST_CASE("http::app rejects misconfiguration before binding")
{
    const auto invalid = [](h::app& app, h::run_options options = {})
    {
        bool thrown = false;
        try
        {
            app.run(std::move(options));
        }
        catch (const std::invalid_argument&)
        {
            thrown = true;
        }
        return thrown;
    };
    {
        h::app app;
        require(invalid(app), "no listener");
        app.listen({"127.0.0.1", 0});
        require(invalid(app, {.workers = 0}), "no worker");
        require(invalid(app, {.drain_timeout = 0ms}), "drain timeout zero");
    }
    {
        h::app app;
        app.site({"a.example", "*.b.example"});
        CHECK_THROWS_AS(app.site({"A.example."}), std::invalid_argument);
        CHECK_THROWS_AS(app.site({"x.example", "*.B.example"}), std::invalid_argument);
        CHECK_THROWS_AS(app.site({}), std::invalid_argument);
        CHECK_THROWS_AS(app.site({"port.example:80"}), std::invalid_argument);
        CHECK_THROWS_AS(app.site({"bad host"}), std::invalid_argument);
        CHECK_THROWS_AS(app.site({"*.127.0.0.1"}), std::invalid_argument);
        CHECK_THROWS_AS(app.site({"dup.example", "DUP.example"}), std::invalid_argument);
    }
    {
        h::app app;
        app.listen({"127.0.0.1", 0}, {.accept_timeout = 0ms});
        require(invalid(app), "accept timeout zero");
    }
    {
        h::app app;
        app.listen({"127.0.0.1", 0}, {.http1 = {.header_timeout = 0ms}});
        require(invalid(app), "HTTP/1 timeout zero");
    }
    {
        h::app app;
        app.listen({"127.0.0.1", 0}, {.https_redirect = h::https_redirect_options{.port = 0}});
        require(invalid(app), "redirect port zero");
    }
#ifdef PACE_HAS_TLS
    const auto root = test::certificates();
    {
        h::app app;
        app.listen_tls({"127.0.0.1", 0});
        require(invalid(app), "TLS listener without a certificate");
    }
    {
        h::app app;
        app.certificate(root / "localhost.pem", root / "localhost-key.pem");
        tls::config base;
        base.alpn = {"h2"};
        app.listen_tls({"127.0.0.1", 0}, {.tls = base});
        require(invalid(app), "the app owns ALPN");
    }
    {
        h::app app;
        app.certificate(root / "localhost.pem", root / "localhost-key.pem");
        tls::config base;
        base.unknown_sni = tls::sni_policy::reject;
        app.listen_tls({"127.0.0.1", 0}, {.tls = base});
        require(invalid(app), "the app owns SNI selection");
    }
    {
        // Asking clients for certificates without a way to verify them fails when the app starts, with or without
        // HTTP/3, not one silently dropped connection at a time.
        h::app app;
        app.certificate(root / "localhost.pem", root / "localhost-key.pem");
        tls::config base;
        base.client_auth = tls::client_authentication::require;
        app.listen_tls({"127.0.0.1", 0}, {.tls = base});
        require(invalid(app), "client authentication without a verification policy");
    }
    {
        tls::config server;
        tls::use_certificate_chain(server, root / "localhost.pem", root / "localhost-key.pem");
        server.client_auth = tls::client_authentication::request;
        bool thrown = false;
        pace::run(
            [&](io_context& io) -> task<void>
            {
                tcp::listener listener(io, {"127.0.0.1", 0});
                try
                {
                    co_await g::serve_gateway(listener, h::handler{}, {.tls = &server});
                }
                catch (const std::invalid_argument&)
                {
                    thrown = true;
                }
            }
        );
        require(thrown, "serve_gateway with client authentication and no verification policy");
    }
    {
        h::app app;
        CHECK_THROWS_AS(app.certificate(nullptr), std::invalid_argument);
        app.certificate(root / "missing.pem", root / "missing-key.pem");
        app.listen_tls({"127.0.0.1", 0});
        bool missing = false;
        try
        {
            app.run();
        }
        catch (const std::system_error& error)
        {
            missing = error.code() == std::errc::no_such_file_or_directory;
        }
        require(missing, "an unreadable certificate file fails before binding");
    }
#ifdef PACE_HAS_HTTP3
    {
        h::app app;
        app.certificate(root / "localhost.pem", root / "localhost-key.pem");
        app.listen_tls(
            {"127.0.0.1", 0},
            {.http3 = h::http3_listen_options{.alt_svc_max_age = std::chrono::seconds(-1)}}
        );
        require(invalid(app), "negative Alt-Svc max age");
    }
#endif
#endif
    {
        h::app app;
        app.listen({"127.0.0.1", 0});
        bool nested = false;
        pace::run(
            [&](io_context&) -> task<void>
            {
                try
                {
                    app.run();
                }
                catch (const std::logic_error&)
                {
                    nested = true;
                }
                co_return;
            }
        );
        require(nested, "run inside a running context");
    }
}

#ifdef PACE_HAS_TLS
TEST_CASE("http::app selects certificates by SNI, negotiates ALPN and answers 421 to a misdirected Host")
{
    const auto root = test::certificates();
    h::app app;
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    app.get("/", [] { return h::text("default"); });
    app.site({"a.example"})
        .certificate(root / "a.example.pem", root / "a.example-key.pem")
        .get("/", [] { return h::text("a"); });
    app.site({"b.example"})
        .certificate(root / "b.example.pem", root / "b.example-key.pem")
        .get("/", [] { return h::text("b"); });
    // Served with the default certificate.
    app.site({"localhost"}).get("/", [] { return h::text("localhost"); });
    // Its own certificate does not cover the address, but the default certificate does: connection reuse.
    app.site({"127.0.0.1"})
        .certificate(root / "b.example.pem", root / "b.example-key.pem")
        .get("/", [] { return h::text("address"); });
    app.listen_tls({"127.0.0.1", 0});
    with_server(
        app,
        [&](io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            auto first = co_await tls::connect(io, client_config({"http/1.1"}), bound[0], "a.example");
            require(first.peer_certificates().front() == leaf("a.example"), "SNI a.example chose its certificate");
            require(first.selected_protocol() == "http/1.1", "ALPN http/1.1");
            h1::secure_connection a(std::move(first));
            require((co_await a.request(get("a.example"))).body == "a", "site by Host");
            // HTTP/1 closes the connection after a 421: the client retries on a new one.
            const auto misdirected = [&](std::string sni, std::string host) -> task<unsigned>
            {
                h1::secure_connection client(co_await tls::connect(io, client_config({"http/1.1"}), bound[0], sni));
                co_return (co_await client.request(get(std::move(host)))).status;
            };
            require(co_await misdirected("a.example", "b.example") == 421, "a's certificate does not cover b");
            require(co_await misdirected("a.example", "unknown.example") == 421, "nor the default site");
            require(co_await misdirected("127.0.0.1", "a.example") == 421, "the default certificate does not cover a");

#ifdef PACE_HAS_HTTP2
            auto second = co_await tls::connect(io, client_config({"h2", "http/1.1"}), bound[0], "b.example");
            require(second.peer_certificates().front() == leaf("b.example"), "SNI b.example chose its certificate");
            require(second.selected_protocol() == "h2", "ALPN h2");
            http2::connection b(std::move(second), "b.example");
            const auto reply = co_await b.request({.method = "GET", .target = "/"});
            require(reply.body == "b" && reply.version == "HTTP/2", "HTTP/2 over TLS");
            co_await b.close_gracefully();
#endif

            auto third = co_await tls::connect(io, client_config({"http/1.1"}), bound[0], "127.0.0.1");
            require(third.peer_certificates().front() == leaf("localhost"), "no SNI: the default certificate");
            h1::secure_connection plain(std::move(third));
            require((co_await plain.request(get("localhost"))).body == "localhost", "a site without a certificate");
            require((co_await plain.request(get("127.0.0.1"))).body == "address", "a covered site");
            require((co_await plain.request(get("other.example"))).body == "default", "default site fallback");

            auto unknown_sni = client_config({"http/1.1"});
            unknown_sni.server_name = "unknown.example";
            auto fourth = co_await tls::connect(io, std::move(unknown_sni), bound[0], "localhost");
            require(fourth.peer_certificates().front() == leaf("localhost"), "unknown SNI: the default certificate");
        }
    );
}

TEST_CASE("http::app reloads certificates on SIGHUP and on request, keeping them when a reload fails")
{
    const auto directory = scratch_directory("reload");
    copy_identity("localhost", directory);
    h::app app;
    app.certificate(directory / "chain.pem", directory / "key.pem");
    app.get("/", [] { return h::text("ok"); });
    h::tls_listen_options options;
#ifdef PACE_HAS_HTTP3
    options.http3 = h::http3_listen_options{};
#endif
    app.listen_tls({"127.0.0.1", 0}, std::move(options));
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::exception_ptr> reloads;
    const auto next_reload = [&]
    {
        std::unique_lock lock(mutex);
        const auto seen = reloads.size();
        send_signal(process_signal::hangup);
        require(changed.wait_for(lock, 10s, [&] { return reloads.size() > seen; }), "SIGHUP reloaded");
        return reloads.back();
    };
    running_app server(
        app,
        {.on_reload = [&](std::exception_ptr error)
         {
             const std::scoped_lock lock(mutex);
             reloads.push_back(std::move(error));
             changed.notify_all();
         }}
    );
    const auto endpoint = server.endpoints().front();
    const auto seen = [&]
    {
        std::vector<std::byte> tcp_leaf;
        pace::run([&](io_context& io) -> task<void> { tcp_leaf = co_await served_leaf(io, endpoint, "localhost"); });
#ifdef PACE_HAS_HTTP3
        std::vector<std::byte> quic_leaf;
        pace::run(
            [&](io_context& io) -> task<void>
            {
                tls::config any{.insecure_skip_verify = true};
                any.alpn = {"h3"};
                auto connection =
                    co_await quic::connect(io, std::move(any), udp::endpoint{"127.0.0.1", endpoint.port}, "localhost");
                quic_leaf = connection.peer_certificates().front();
                connection.close();
            }
        );
        require(tcp_leaf == quic_leaf, "TCP and QUIC serve the same certificate");
#endif
        return tcp_leaf;
    };
    require(seen() == leaf("localhost"), "initial certificate");

    copy_identity("a.example", directory);
    require(!next_reload(), "SIGHUP reload succeeded");
    require(seen() == leaf("a.example"), "SIGHUP installed the new certificate");

    std::ofstream(directory / "chain.pem", std::ios::trunc) << "not a certificate";
    CHECK_THROWS_AS(app.reload_certificates(), std::invalid_argument);
    require(seen() == leaf("a.example"), "a failed explicit reload kept the certificate");
    require(next_reload() != nullptr, "a failed SIGHUP reload is reported");
    require(seen() == leaf("a.example"), "a failed SIGHUP reload kept the certificate");

    copy_identity("localhost", directory);
    app.reload_certificates();
    require(seen() == leaf("localhost"), "an explicit reload installed the certificate");
    app.stop();
    server.join();
    std::filesystem::remove_all(directory);
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("app wildcard TLS and HTTP/3 use the same port on both loopbacks")
{
    const auto root = test::certificates();
    h::app app;
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    app.get("/", [] { return h::text("hello"); });
    app.listen_tls({"::", 0}, {.http3 = h::http3_listen_options{}});
    with_server(
        app,
        [](io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            require(bound.size() == 2 && bound[0].port == bound[1].port, "shared TLS and QUIC port");
            for (const auto* host : {"127.0.0.1", "::1"})
            {
                h1::secure_connection client(
                    co_await tls::connect(io, client_config({"http/1.1"}), {host, bound[0].port}, "localhost")
                );
                std::string bytes;
                h::request_stream flow{
                    .receive = [&](const h::response&, h::body_reader& reader) -> task<void>
                    {
                        for (auto data = co_await reader.read(); !data.empty(); data = co_await reader.read())
                        {
                            bytes += data;
                        }
                    }
                };
                auto reply = co_await client.request(get("localhost"), std::move(flow));
                require(bytes == "hello" && reply.body.empty(), "TLS streamed download");
                auto connection =
                    co_await quic::connect(io, client_config({"h3"}), udp::endpoint{host, bound[0].port}, "localhost");
                require(
                    (co_await http3::async_get(std::move(connection), "localhost", "/")).body == "hello",
                    "QUIC wildcard"
                );
            }
        }
    );
}

TEST_CASE("http::app serves HTTP/3 on a TLS listener's port and advertises it with Alt-Svc")
{
    const auto root = test::certificates();
    h::app app;
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    app.get("/", [] { return h::text("hello"); });
    app.get(
        "/stream",
        [](h::request, h::body_reader&, h::body_writer& out) -> task<void>
        {
            co_await out.start({.status = 200}, 6);
            co_await out.write("stream");
        }
    );
    app.get(
        "/own",
        []
        {
            h::response reply = h::text("own");
            reply.headers.push_back({"Alt-Svc", "clear"});
            return reply;
        }
    );
    bool started = false, release = false;
    app.get(
        "/slow",
        [&]() -> task<h::response>
        {
            started = true;
            while (!release)
            {
                co_await pace::sleep_for(1ms);
            }
            co_return h::text("drained");
        }
    );
    app.listen_tls({"127.0.0.1", 0}, {.http3 = h::http3_listen_options{}});
    with_server(
        app,
        [&](io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            const auto expected = "h3=\":" + std::to_string(bound[0].port) + "\"; ma=86400";
            h1::secure_connection one(co_await tls::connect(io, client_config({"http/1.1"}), bound[0], "localhost"));
            auto reply = co_await one.request(get("localhost"));
            require(reply.body == "hello" && header(reply, "Alt-Svc") == expected, "Alt-Svc on HTTP/1");
            reply = co_await one.request(get("localhost", "/stream"));
            require(reply.body == "stream" && header(reply, "Alt-Svc") == expected, "Alt-Svc on a streamed response");
            reply = co_await one.request(get("localhost", "/own"));
            require(header(reply, "Alt-Svc") == "clear", "a handler's own Alt-Svc wins");
#ifdef PACE_HAS_HTTP2
            http2::connection two(co_await tls::connect(io, client_config({"h2"}), bound[0], "localhost"), "localhost");
            reply = co_await two.request({.method = "GET", .target = "/"});
            require(reply.version == "HTTP/2" && header(reply, "Alt-Svc") == expected, "Alt-Svc on HTTP/2");
            co_await two.close_gracefully();
#endif
            auto connection = co_await quic::connect(
                io,
                client_config({"h3"}),
                udp::endpoint{"127.0.0.1", bound[0].port},
                "localhost"
            );
            reply = co_await http3::async_get(std::move(connection), "localhost", "/");
            require(reply.body == "hello" && reply.version == "HTTP/3", "HTTP/3 on the TLS port number");
            require(header(reply, "Alt-Svc").empty(), "no Alt-Svc over HTTP/3");

            // A graceful stop sends GOAWAY and lets the HTTP/3 request in flight finish.
            auto busy = co_await quic::connect(
                io,
                client_config({"h3"}),
                udp::endpoint{"127.0.0.1", bound[0].port},
                "localhost"
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto pending = group.spawn(http3::async_get(std::move(busy), "localhost", "/slow"));
                    while (!started)
                    {
                        co_await io.sleep_for(1ms);
                    }
                    app.stop();
                    co_await io.sleep_for(20ms);
                    require(co_await refused(bound[0]), "the TCP listener closed");
                    release = true;
                    require((co_await std::move(pending)).body == "drained", "the HTTP/3 request finished");
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP3) && !defined(_WIN32)
TEST_CASE("http::app::run serves HTTP/3 on the workers http3_listen_options::workers names")
{
    const auto root = test::certificates();
    // Every platform this test runs on has SO_REUSEPORT.
    constexpr bool spread_by_default = true;
    for (const auto workers : {h::http3_workers::every, h::http3_workers::first, h::http3_workers::automatic})
    {
        CAPTURE(static_cast<int>(workers));
        h::app app;
        app.certificate(root / "localhost.pem", root / "localhost-key.pem");
        std::mutex mutex;
        std::set<std::thread::id> threads;
        app.get(
            "/",
            [&]
            {
                const std::scoped_lock lock(mutex);
                threads.insert(std::this_thread::get_id());
                return h::text("ok");
            }
        );
        app.listen_tls({"127.0.0.1", 0}, {.http3 = h::http3_listen_options{.workers = workers}});
        running_app server(app, {.workers = 3});
        const udp::endpoint endpoint{"127.0.0.1", server.endpoints().front().port};
        pace::run(
            [&](io_context& io) -> task<void>
            {
                for (int i = 0; i < 16; ++i)
                {
                    auto connection = co_await quic::connect(io, client_config({"h3"}), endpoint, "localhost");
                    const auto reply = co_await http3::async_get(std::move(connection), "localhost", "/");
                    require(reply.body == "ok" && reply.version == "HTTP/3", "a worker answered over HTTP/3");
                }
            }
        );
        app.stop();
        server.join();
        const bool spread =
            workers == h::http3_workers::every || (workers == h::http3_workers::automatic && spread_by_default);
        if (spread)
        {
            CHECK(threads.size() >= 2);
        }
        else
        {
            CHECK(threads.size() == 1);
        }
    }
}
#endif

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("http::app serves one WebSocket route over the HTTP/1.1 Upgrade and extended CONNECT")
{
    namespace ws = pace::websocket;
    h::app app;
    const auto chat = ws::accept_handler(
        [](ws::tunneled_stream& socket) -> task<void>
        {
            while (auto message = co_await socket.receive())
            {
                co_await socket.send(std::move(*message));
            }
        },
        {"chat"},
        [](const ws::upgrade_request& offered)
        { return offered.target == "/chat" && offered.origin != "https://evil.example"; }
    );
    app.route("CONNECT", "/chat", chat).get("/chat", chat);
    app.get("/plain", [] { return h::text("plain"); });
    app.listen({"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
    const auto root = test::certificates();
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    h::tls_listen_options secure;
#ifdef PACE_HAS_HTTP3
    secure.http3 = h::http3_listen_options{};
#endif
    app.listen_tls({"127.0.0.1", 0}, std::move(secure));
#endif
    with_server(
        app,
        [&]([[maybe_unused]] io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            const auto echo = [](auto& socket, std::string text) -> task<void>
            {
                require(socket.selected_protocol() == "chat", "subprotocol over " + text);
                co_await socket.send_text(text);
                const auto reply = co_await socket.receive();
                require(reply && std::get<std::string>(reply->payload) == text, "echo over " + text);
                require(co_await socket.close_gracefully(1000, {}, 1s), "closing handshake over " + text);
            };
            auto classic = co_await ws::connect(bound[0], "localhost", "/chat", {"chat"});
            co_await echo(classic, "ws");

            const auto status_of = [&](std::string request) -> task<std::string>
            {
                const auto reply = co_await raw_exchange(bound[0], std::move(request));
                require(
                    reply.find("\r\nConnection: close\r\n") != std::string::npos
                        || reply.find("\r\nConnection: upgrade, close\r\n") != std::string::npos,
                    "a rejection keeps the connection"
                );
                co_return reply.substr(0, std::min<std::size_t>(reply.find("\r\n"), reply.size()));
            };
            const auto upgrade = [](std::string_view fields)
            {
                return "GET /chat HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                       + std::string(fields) + "\r\n";
            };
            require(
                (co_await status_of(upgrade("Sec-WebSocket-Version: 13\r\n"))).starts_with("HTTP/1.1 400"),
                "missing Sec-WebSocket-Key"
            );
            require(
                (co_await status_of(upgrade("Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: short==\r\n")))
                    .starts_with("HTTP/1.1 400"),
                "invalid Sec-WebSocket-Key"
            );
            require(
                (co_await status_of(
                     upgrade("Sec-WebSocket-Version: 7\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n")
                 ))
                    .starts_with("HTTP/1.1 426"),
                "wrong version"
            );
            require(
                (co_await status_of(upgrade(
                     "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Origin: https://evil.example\r\n"
                 )))
                    .starts_with("HTTP/1.1 403"),
                "the Origin policy of authorize"
            );
            // A route that is not a WebSocket answers an Upgrade request as if it had not asked, and closes.
            const auto plain = co_await raw_exchange(
                bound[0],
                "GET /plain HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n"
            );
            require(
                plain.starts_with("HTTP/1.1 200 OK\r\n") && plain.find("\r\nConnection: close\r\n") != std::string::npos
                    && plain.ends_with("plain"),
                "a non-WebSocket route ignored the 1.0 Upgrade rule: " + plain
            );
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(bound[0]), "localhost");
            co_await ws::connect(
                h2c,
                "/chat",
                [&](ws::tunneled_stream& socket) { return echo(socket, "h2c"); },
                {"chat"}
            );
            co_await h2c.close_gracefully();
#endif
#ifdef PACE_HAS_TLS
            auto secure_stream = co_await ws::upgrade(
                co_await tls::connect(io, client_config({"http/1.1"}), bound[1], "localhost"),
                "localhost",
                "/chat",
                {"chat"}
            );
            co_await echo(secure_stream, "wss");
#ifdef PACE_HAS_HTTP2
            http2::connection h2(co_await tls::connect(io, client_config({"h2"}), bound[1], "localhost"), "localhost");
            co_await ws::connect(
                h2,
                "/chat",
                [&](ws::tunneled_stream& socket) { return echo(socket, "h2"); },
                {"chat"}
            );
            co_await h2.close_gracefully();
#endif
#ifdef PACE_HAS_HTTP3
            http3::connection h3(
                co_await quic::connect(
                    io,
                    client_config({"h3"}),
                    udp::endpoint{"127.0.0.1", bound[1].port},
                    "localhost"
                ),
                "localhost"
            );
            co_await ws::connect(
                h3,
                "/chat",
                [&](ws::tunneled_stream& socket) { return echo(socket, "h3"); },
                {"chat"}
            );
            co_await h3.close_gracefully();
#endif
#endif
        }
    );
}
#endif

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("http::app WebSocket sessions honour a handler's deadline and end when a client never sends its FIN")
{
    namespace ws = pace::websocket;
    h::app app;
    int timed_out = 0, finished = 0;
    const auto idle = ws::accept_handler(
        [&](ws::tunneled_stream& socket) -> task<void>
        {
            const auto started = std::chrono::steady_clock::now();
            try
            {
                (void)co_await with_deadline(deadline::after(100ms), socket.receive());
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::timed_out && std::chrono::steady_clock::now() - started < 2s)
                {
                    ++timed_out;
                }
            }
        }
    );
    const auto closing = ws::accept_handler(
        [&](ws::tunneled_stream& socket) -> task<void>
        {
            while (co_await socket.receive())
            {
            }
            ++finished;
        }
    );
    app.route("CONNECT", "/idle", idle).get("/idle", idle).get("/close", closing);
    app.listen({"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
    const auto root = test::certificates();
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    app.listen_tls({"127.0.0.1", 0});
#endif
    with_server(
        app,
        [&]([[maybe_unused]] io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            const auto wait_for = [&](const int& counter, int value, std::string what) -> task<void>
            {
                for (unsigned attempt = 0; attempt < 300 && counter < value; ++attempt)
                {
                    co_await pace::sleep_for(10ms);
                }
                require(counter == value, what);
            };
            // An idle ws:// client: the handler's own deadline ends the pending receive.
            auto quiet = co_await ws::connect(bound[0], "localhost", "/idle");
            co_await wait_for(timed_out, 1, "a deadline around receive() on an upgraded HTTP/1.1 connection");
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(bound[0]), "localhost");
            try
            {
                // The server's session ends abortively, which resets the stream.
                co_await ws::connect(
                    h2c,
                    "/idle",
                    [](ws::tunneled_stream& socket) -> task<void> { (void)co_await socket.receive(); }
                );
            }
            catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the server's side is checked
            {
            }
            co_await wait_for(timed_out, 2, "a deadline around receive() on an extended CONNECT stream");
            co_await h2c.close_gracefully();
#endif
            // A client that sends Close and then neither reads nor sends its FIN: the server's close linger ends.
            auto silent = co_await ws::connect(bound[0], "localhost", "/close");
            co_await silent.send_close();
            co_await wait_for(finished, 1, "the close linger of a ws:// session");
#ifdef PACE_HAS_TLS
            auto secure = co_await ws::upgrade(
                co_await tls::connect(io, client_config({"http/1.1"}), bound[1], "localhost"),
                "localhost",
                "/close"
            );
            co_await secure.send_close();
            co_await wait_for(finished, 2, "the close linger of a wss:// session");
#endif
        }
    );
}
#endif
