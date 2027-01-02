#include <pace/pace.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/drain.hpp"
#include "http/host_pattern.hpp"
#include "http/url.hpp"
#include "net/socket_address.hpp"
#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
#include "http2/pool.hpp"
#endif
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

#ifndef _WIN32
#include <sys/socket.h>
#endif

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

#ifdef PACE_HAS_HTTP2
TEST_CASE("single-site HTTP/2 rechecks each authority and uses the current router")
{
    for (const bool dynamic : {false, true})
    {
        h::app app({.dynamic = dynamic});
        unsigned calls = 0;
        app.get(
            "/",
            [&](const h::request& incoming)
            {
                ++calls;
                return h::text(std::string(incoming.header("Host")));
            }
        );
        app.listen({"127.0.0.1", 0});
        with_server(
            app,
            [&](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                const auto check = [&](const char* name, bool valid) -> task<void>
                {
                    http2::connection client(co_await tcp::connect(bound.front()), name);
                    for (unsigned i = 0; i < 3; ++i)
                    {
                        const auto before = calls;
                        const auto reply = co_await client.request({.method = "GET", .target = "/"});
                        require(reply.status == (valid ? 200U : 400U), "single-site authority status");
                        require(calls == before + valid, "a rejected request reached the handler");
                        require(!valid || reply.body == name, "the authority spelling changed");
                    }
                    co_await client.close_gracefully();
                };
                for (const auto* host : {"a.example:1", "127.0.0.1:65535", "[::1]:80", "1.2.3.4.x", "A.Example.:00080"})
                {
                    co_await check(host, true);
                }
                for (const auto* host : {"a.example:0", "a_b", "a:65536", "127.0.0.1:0", "a..b", "192.0.2.999"})
                {
                    co_await check(host, false);
                }
                if (!dynamic)
                {
                    co_return;
                }
                http2::connection client(co_await tcp::connect(bound.front()), "a.example");
                for (unsigned i = 0; i < 2; ++i)
                {
                    require((co_await client.request({.method = "GET", .target = "/"})).body == "a.example", "initial");
                }
                h::router next;
                next.get("/", [] { return h::text("replaced"); });
                app.default_site().routes().publish(std::move(next));
                require((co_await client.request({.method = "GET", .target = "/"})).body == "replaced", "published");
                co_await client.close_gracefully();
            }
        );
    }
}
#endif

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
    const auto label63 = std::string(63, 'x') + ".";
    const auto maximum = label63 + label63 + label63 + std::string(60, 'y') + ".";
    REQUIRE(maximum.size() == 253);
    const auto prefix = maximum + ":" + std::string(256, '0');
    CHECK(h::http_url::is_origin_site(prefix + "65535"));
    CHECK(h::parse_authority(prefix + "65535").port == 65535);
    CHECK_FALSE(h::http_url::is_origin_site(maximum + "z:80"));
    CHECK_FALSE(h::http_url::valid_hostname("a.example:80"));
    for (const auto* tail : {"", "65536", "4294967376", "1:2", "+80", "8 0"})
    {
        CAPTURE(tail);
        CHECK_FALSE(h::http_url::is_origin_site(prefix + tail));
        CHECK_THROWS_AS((void)h::parse_authority(prefix + tail), std::invalid_argument);
    }
    const auto dns = h::parse_authority("123.Example.:80");
    CHECK(dns.name == "123.example");
    CHECK(dns.port == 80);
    CHECK_FALSE(dns.numeric);
    const auto v4 = h::parse_authority("192.0.2.1:8080");
    CHECK(v4.numeric);
    CHECK(v4.name == "192.0.2.1");
    CHECK(v4.port == 8080);
    // A full literal must end at the view boundary or immediately before the port.
    const std::string_view longer = "255.255.255.255:65535.example";
    const auto bounded = h::parse_authority(longer.substr(0, 21));
    CHECK(bounded.numeric);
    CHECK(bounded.name == "255.255.255.255");
    CHECK(bounded.port == 65535);
    CHECK_THROWS_AS((void)h::parse_authority(longer), std::invalid_argument);
    const auto label = h::parse_authority("192.0.2.15a.Example.:80");
    CHECK_FALSE(label.numeric);
    CHECK(label.name == "192.0.2.15a.example");
    CHECK(label.port == 80);
    CHECK_FALSE(h::parse_authority("0.0.0.0.example").numeric);
    CHECK(h::parse_authority("0.0.0.0").numeric);
    CHECK_THROWS_AS((void)h::parse_authority("0.0.0.0:0"), std::invalid_argument);
    CHECK_THROWS_AS((void)h::parse_authority("192.0.2.1@other.test"), std::invalid_argument);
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
        CHECK_THROWS_AS((void)h::http_url::split_host_port(invalid), std::invalid_argument);
    }
    CHECK_THROWS_AS((void)h::parse_authority(std::string(64, 'a') + ".test"), std::invalid_argument);
    for (const auto* invalid :
         {"host/path:80",
          "host?x:80",
          "host#x:80",
          "u@host:80",
          "host:8x",
          "host:",
          "[::1]80",
          "host\\path:80",
          "host:80/",
          "host\t:80"})
    {
        CAPTURE(invalid);
        CHECK_THROWS_AS((void)h::parse_authority(invalid), std::invalid_argument);
        CHECK_FALSE(h::http_url::valid_connect_authority(invalid));
    }
    const std::string embedded("local\0host:80", 13);
    CHECK_THROWS_AS((void)h::parse_authority(embedded), std::invalid_argument);
    const auto original = h::http_url::parse_url("https://ExAMPle.org.:8443/t");
    CHECK(original.authority == "ExAMPle.org.:8443");
    CHECK(original.host == "ExAMPle.org.");
    CHECK(h::parse_authority(original.authority).name == "example.org");
    CHECK_FALSE(h::http_url::valid_connect_authority("[::1]"));
    CHECK(h::http_url::valid_connect_authority("[::1]:443"));
}

TEST_CASE("HTTP authority validation borrows the original spelling and shares URL and CONNECT rules")
{
    const auto verify = [](std::string_view authority, std::string_view name, bool numeric)
    {
        const auto parts = h::http_url::split_host_port(authority);
        const auto parsed = h::http_url::parse_host_port(authority, false);
        CHECK(parts.name == name);
        CHECK(parts.name.data() == authority.data() + (authority.starts_with('[') ? 1 : 0));
        CHECK(parts.numeric == numeric);
        CHECK(parts.port == 443);
        CHECK(parsed.name == name);
        CHECK(parsed.numeric == numeric);
        CHECK(parsed.port == parts.port);
        CHECK(h::http_url::valid_connect_authority(authority));
    };
    verify("123.North.East.Example.Test.:000443", "123.North.East.Example.Test.", false);
    verify("192.0.2.1:" + std::string(300, '0') + "443", "192.0.2.1", true);
    verify("[2001:0DB8:0:0:0:0:0:1]:00443", "2001:0DB8:0:0:0:0:0:1", true);
    verify("[::ffff:192.0.2.1]:443", "::ffff:192.0.2.1", true);
    const std::string embedded("192.0.2.1\0x:443", 15);
    CHECK_THROWS_AS((void)h::http_url::split_host_port(embedded), std::invalid_argument);
    CHECK_FALSE(h::http_url::valid_connect_authority(embedded));
    CHECK_FALSE(h::http_url::valid_connect_authority("[192.0.2.1]:443"));
    // The platform decides which leading-zero spellings are numeric.
    for (const auto& host : {std::string("192.000.002.001"), std::string(64, '0') + "1.2.3.4"})
    {
        CAPTURE(host);
        bool accepted = true;
        try
        {
            (void)net::parse_socket_address(host, 443, address_family::ipv4);
        }
        catch (const std::invalid_argument&)
        {
            accepted = false;
        }
        CHECK(h::http_url::valid_connect_authority(host + ":443") == accepted);
    }
}

TEST_CASE("HTTP applications constructed with empty braces keep automatic OPTIONS disabled")
{
    h1::app small({});
    h::app app({});
    const auto verify = [](auto& target)
    {
        target.get("/", [] { return h::text("ok"); });
        auto req = get("localhost");
        req.method = "OPTIONS";
        CHECK(pace::run(target.routes()(std::move(req))).status == 405);
    };
    verify(small);
    verify(app.default_site());
}

TEST_CASE("HTTP applications and sites share the method registration shortcuts")
{
    const auto install = [](auto& target)
    {
        target.put("/item", [] { return h::text("put"); })
            .patch("/item", [] { return h::text("patch"); })
            .del("/item", [] { return h::text("del"); })
            .head("/item", [] { return h::text("head"); })
            .options("/item", [] { return h::text("options"); })
            .any("/item", [] { return h::text("any"); });
    };
    const auto verify = [](const h::router& routes)
    {
        const auto invoke = [&](std::string method)
        {
            auto req = get("localhost", "/item");
            req.method = std::move(method);
            return pace::run(routes(std::move(req))).body;
        };
        CHECK(invoke("PUT") == "put");
        CHECK(invoke("PATCH") == "patch");
        CHECK(invoke("DELETE") == "del");
        CHECK(invoke("HEAD") == "head");
        CHECK(invoke("OPTIONS") == "options");
        CHECK(invoke("OTHER") == "any");
    };
    h1::app small({.automatic_options = true});
    h::app app({.automatic_options = true});
    auto& site = app.site({"app.example"});
    install(small);
    install(app);
    install(site);
    verify(small.routes());
    verify(app.default_site().routes());
    verify(site.routes());
    small.patch("/auto", [] { return h::text("ok"); });
    auto req = get("localhost", "/auto");
    req.method = "OPTIONS";
    const auto reply = pace::run(small.routes()(std::move(req)));
    CHECK(reply.status == 204);
    CHECK(reply.header("Allow") == "PATCH, OPTIONS");
}

TEST_CASE("HTTP automatic OPTIONS and dynamic method changes are local to the selected site")
{
    for (const bool dynamic : {false, true})
    {
        h::app app({.dynamic = dynamic, .automatic_options = true});
        app.get("/v/:id", [] { return h::text("default"); });
        auto& inherited = app.site({"one.example"}).patch("/v/:id", [] { return h::text("one"); });
        app.site({"two.example"}, {}).put("/v/:id", [] { return h::text("two"); });
        auto live = inherited.routes();
        app.listen({"127.0.0.1", 0});
        with_server(
            app,
            [&](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                h1::connection client(co_await tcp::connect(bound[0]));
                const auto fetch = [&](std::string host)
                {
                    auto req = get(std::move(host), "/v/42?q");
                    req.method = "OPTIONS";
                    return client.request(std::move(req));
                };
                const auto first = co_await fetch("localhost");
                require(first.status == 204 && first.body.empty(), "automatic OPTIONS body or status");
                require(first.header("Allow") == "GET, HEAD, OPTIONS", "default site methods");
                const auto second = co_await fetch("one.example");
                require(second.status == 204 && second.header("Allow") == "PATCH, OPTIONS", "inherited options");
                const auto third = co_await fetch("two.example");
                require(third.status == 405 && third.header("Allow") == "PUT", "site override");
                live.any("/v/{id}", [](const h::request& req) { return h::text(std::string(req.path_param("id"))); });
                const auto edited = co_await fetch("one.example");
                require(dynamic ? edited.body == "42" : edited.status == 204, "wrong route copy mode");
                require((co_await fetch("localhost")).header("Allow") == "GET, HEAD, OPTIONS", "site leaked changes");
                require(live.remove_any("/v/:id"), "remove site fallback");
                require((co_await fetch("one.example")).status == 204, "automatic OPTIONS after removing any");
            }
        );
    }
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

TEST_CASE("Only direct synchronous handlers borrowing the request can retain a parsed HTTP head")
{
    const auto borrows = [](const h::handler& handler)
    { return h::detail::handler_access::get(handler)->reads_request_sync; };

    CHECK(borrows(h::make_handler([](const h::request& req) { return h::text(req.method); })));
    CHECK(borrows(h::make_handler([](const auto& req) { return h::text(req.method); })));
    CHECK_FALSE(borrows(h::make_handler([](h::request req) { return h::text(std::move(req.method)); })));
    CHECK_FALSE(borrows(h::make_handler([](h::request&& req) { return h::text(std::move(req.method)); })));
    CHECK_FALSE(
        borrows(h::make_handler([](const h::request& req) -> task<h::response> { co_return h::text(req.method); }))
    );
    // The root router can select handlers with different ownership on each request.
    h::router routes;
    routes.get("/read", [](const h::request& req) { return h::text(req.method); });
    routes.get("/take", [](h::request req) { return h::text(std::move(req.method)); });
    CHECK_FALSE(borrows(h::make_handler(std::move(routes))));
}

TEST_CASE("HTTP route hints remember only direct calls from an immutable router")
{
    using access = h::detail::handler_access;
    using hint = h::detail::handler_base::route_hint;
    h::router first;
    first.post("/v", [](const h::request& req) { return h::text("a" + req.body); });
    first.get("/v", [](const h::request& req) { return h::text(req.target); });
    first.get("/capture/:id", [](const h::request& req) { return h::text(std::string(req.path_param("id"))); });
    first.get("/take", [](h::request req) { return h::text(std::move(req.target)); });
    first.get("/later", [](const h::request&) -> task<h::response> { co_return h::text("async"); });
    h::router second;
    second.post("/v", [](const h::request& req) { return h::text("b" + req.body); });
    h::router live({.dynamic = true});
    live.post("/v", [](const h::request&) { return h::text("live"); });
    const auto a = h::make_handler(std::move(first));
    const auto b = h::make_handler(std::move(second));
    const auto dynamic = h::make_handler(std::move(live));

    hint slot;
    h::response scratch;
    auto invoke = [&](const h::handler& router, std::string body)
    {
        h::request req{.method = "POST", .target = "/v", .body = std::move(body)};
        const auto* leaf = access::resolve(router, req, scratch, &slot);
        require(leaf && leaf->call_sync && slot.direct == leaf && slot.router == access::get(router), "wrong route");
        return leaf->call_sync(*leaf, req).body;
    };
    CHECK(invoke(a, "1") == "a1");
    CHECK(invoke(a, "2") == "a2");
    CHECK(invoke(b, "3") == "b3");

    for (const auto* path : {"/take", "/later", "/capture/42", "/missing"})
    {
        hint fresh;
        auto req = get("", path);
        (void)access::resolve(a, req, scratch, &fresh);
        CHECK_FALSE(fresh.direct);
    }
    hint fresh;
    h::request req{.method = "POST", .target = "/v"};
    CHECK(access::resolve(dynamic, req, scratch, &fresh) == access::get(dynamic));
    CHECK_FALSE(fresh.direct);

    // Unlike a repeated HTTP/1 head, another stream may name any route or site.
    h::detail::handler_base::route_key key;
    slot = {.exact = &key};
    CHECK(invoke(a, "4") == "a4");
    CHECK(invoke(b, "5") == "b5");
    CHECK(invoke(a, "6") == "a6");
    auto read = get("", "/v?query");
    const auto* chosen = access::resolve(a, read, scratch, &slot);
    REQUIRE(chosen);
    REQUIRE(chosen->call_sync);
    CHECK(chosen->call_sync(*chosen, read).body == "/v?query");
    CHECK(key.method == "GET");
    CHECK(key.path == "/v");
    for (const auto* path : {"/later", "/later", "/take", "/capture/42", "/missing"})
    {
        auto next = get("", path);
        CHECK(access::resolve(a, next, scratch, &slot) != chosen);
        CHECK(key.path == "/v");
    }
    (void)h::detail::select_stream(dynamic, req);
    REQUIRE(req.route_snapshot);
    CHECK(access::resolve(dynamic, req, scratch, &slot) == access::get(dynamic));
}

TEST_CASE("HTTP literal hints distinguish path boundaries, method and owning table")
{
    using h::detail::handler_access;
    using h::detail::handler_base;
    const auto make = [](const std::string& prefix)
    {
        h::router routes;
        for (const auto* path : {"/a", "/ab", "/a/b"})
        {
            routes.get(path, [prefix, path](const h::request& req) { return h::text(prefix + path + req.target); });
        }
        routes.post("/a", [prefix](const h::request& req) { return h::text(prefix + "post" + req.body); });
        return h::make_handler(std::move(routes));
    };
    const auto first = make("one");
    const auto second = make("two");
    handler_base::route_key key;
    handler_base::route_hint hint{.exact = &key};
    auto call = [&](const h::handler& root, std::string target, std::string method = "GET") -> std::string
    {
        h::request req{.method = std::move(method), .target = std::move(target), .body = "fresh"};
        std::optional<h::response> reply;
        const auto* selected = handler_access::resolve(root, req, reply, &hint);
        if (reply)
        {
            return std::to_string(reply->status);
        }
        require(selected && selected->call_sync, "expected a synchronous callback");
        return selected->call_sync(*selected, req).body;
    };
    CHECK(call(first, "/a") == "one/a/a");
    CHECK(call(first, "/ab") == "one/ab/ab");
    CHECK(call(first, "/a?q=1") == "one/a/a?q=1");
    CHECK(call(first, "/ab?") == "one/ab/ab?");
    CHECK(call(first, "/a/b") == "one/a/b/a/b");
    CHECK(call(first, "/a/bc") == "404");
    CHECK(call(first, "/") == "404");
    CHECK(call(first, "/a?x", "POST") == "onepostfresh");
    CHECK(call(first, "/a??x") == "one/a/a??x");
    CHECK(call(second, "/ab") == "two/ab/ab");
    CHECK(call(second, "/a?x", "POST") == "twopostfresh");
    CHECK(call(first, "/a?x") == "one/a/a?x");
}

TEST_CASE("Synchronous buffered patterns preserve borrowed and saved request parameters")
{
    using access = h::detail::handler_access;
    h::request copied;
    h::request moved;
    {
        h::router routes;
        routes.get(
            "/user/:id",
            [&](const h::request& req)
            {
                copied = req;
                return h::text(std::string(req.path_param("id")));
            }
        );
        routes.get(
            "/files/*",
            [&](h::request&& req)
            {
                moved = std::move(req);
                return h::text(std::string(moved.path_param("*")));
            }
        );
        routes.get("/error/{id}", [](const h::request&) -> h::response { throw std::runtime_error("test"); });
        routes.get(
            "/async/{id}",
            [](const h::request& req) -> task<h::response>
            {
                co_await pace::yield();
                co_return h::text(std::string(req.path_param("id")));
            }
        );
#ifdef PACE_HAS_HTTP_REGEX
        routes.get_regex(
            "/items/([0-9]+)",
            [](const h::request& req) { return h::text(std::string(req.path_capture(1))); }
        );
#endif
        const auto handler = h::make_handler(std::move(routes));
        h::response unused;
        auto invoke = [&](h::request& req)
        {
            const auto* chosen = access::resolve(handler, req, unused);
            require(chosen && chosen->call_sync, "synchronous route lost its fast path");
            return chosen->call_sync(*chosen, req).body;
        };
        auto user = get("", "/user/123?other=1");
        CHECK(invoke(user) == "123");
        CHECK_FALSE(user.matched_path);
        auto files = get("", "/files/one/two?inside=0");
        CHECK(invoke(files) == "one/two");
        auto failure = get("", "/error/45");
        CHECK_THROWS_AS(invoke(failure), std::runtime_error);
        CHECK_FALSE(failure.matched_path);
        auto pending = get("", "/async/123");
        const auto* asynchronous = access::resolve(handler, pending, unused);
        REQUIRE(asynchronous);
        CHECK_FALSE(asynchronous->call_sync);
#ifdef PACE_HAS_HTTP_REGEX
        auto captured = get("", "/items/456");
        CHECK(invoke(captured) == "456");
        CHECK(captured.path_capture(1) == "456");
#endif
    }
    CHECK(copied.path_param("id") == "123");
    CHECK(moved.path_param("*") == "one/two");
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

TEST_CASE("streaming path lengths cover all sites and stay open to dynamic publication")
{
    using selection = h::detail::routing_handler;
    const auto stream = [](h::request, h::body_reader&, h::body_writer& writer) -> task<void>
    {
        co_await writer.start({}, 3);
        co_await writer.write("yes");
    };
    h::router plain;
    plain.get("/plain", [] { return h::text("ok"); });
    h::router exact;
    exact.get("/s", stream);
    exact.route("CONNECT", "/", stream);
    CHECK_FALSE(selection::may_stream(selection::stream_lengths(plain), {.method = "GET", .target = "/plain"}));
    const auto lengths = selection::stream_lengths(plain) | selection::stream_lengths(exact);
    CHECK_FALSE(selection::may_stream(lengths, {.method = "GET", .target = "/plain"}));
    CHECK(selection::may_stream(lengths, {.method = "GET", .target = "/s?query"}));
    CHECK(selection::may_stream(lengths, {.method = "CONNECT", .target = "localhost:443"}));
    CHECK(selection::may_stream(lengths, {.method = "GET", .target = "/" + std::string(65, 'x')}));
    h::router live({.dynamic = true});
    const auto before = selection::stream_lengths(live);
    live.get("/after-publish", stream);
    CHECK(selection::may_stream(before, {.method = "GET", .target = "/after-publish"}));
    exact.get("/items/:id", stream);
    CHECK(selection::may_stream(selection::stream_lengths(exact), {.method = "GET", .target = "/items/123"}));

    h::app app;
    app.get("/plain", [] { return h::text("ok"); });
    app.site({"one.example"}).get("/s", stream);
    app.site({"two.example"}).get("/other", stream);
    app.listen({"127.0.0.1", 0});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection client(co_await tcp::connect(bound[0]));
            require((co_await client.request(get("one.example", "/s?hello"))).body == "yes", "first site");
            require((co_await client.request(get("two.example", "/other"))).body == "yes", "second site");
            require((co_await client.request(get("one.example", "/other"))).status == 404, "cross-site miss");
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(bound[0]), "one.example");
            require((co_await h2c.request({.method = "GET", .target = "/s?abc"})).body == "yes", "h2c stream");
            co_await h2c.close_gracefully();
#endif
        }
    );
}

TEST_CASE("HTTP/1 validates the authority of each single-site request before dispatch")
{
    h::app app;
    const auto echo = [](const h::request& req) { return h::text(std::string(req.header("host")) + req.body); };
    app.get("/", echo);
    app.post("/", echo);
    app.listen({"127.0.0.1", 0});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            auto reply = co_await raw_exchange(
                bound.front(),
                "GET / HTTP/1.1\r\nHost: A.Example.:00080\r\n\r\n"
                "POST / HTTP/1.1\r\nContent-Length: 1\r\nhost: b.example\r\n\r\n1"
                "POST / HTTP/1.1\r\nHost: c.example\r\nTransfer-Encoding: chunked\r\n\r\n1\r\n2\r\n0\r\n\r\n"
                "GET / HTTP/1.1\r\nHost: [::1]:80\r\n\r\n"
                "GET http://actual.example/ HTTP/1.1\r\nHost: ignored.example\r\n\r\n"
                "GET / HTTP/1.1\r\nHost: a..example\r\n\r\n"
            );
            std::string_view rest = reply;
            for (std::string_view body : {"A.Example.:00080", "b.example1", "c.example2", "[::1]:80", "actual.example"})
            {
                const auto end = rest.find("\r\n\r\n");
                require(
                    rest.starts_with("HTTP/1.1 200") && end != std::string_view::npos,
                    "single-site response missing"
                );
                rest.remove_prefix(end + 4);
                require(rest.starts_with(body), "wrong Host or body in a pipeline");
                rest.remove_prefix(body.size());
            }
            require(rest.starts_with("HTTP/1.1 400"), "bad DNS name reached the handler");
            const auto mixed = co_await raw_exchange(
                bound.front(),
                "HEAD / HTTP/1.1\r\nHost: x.example.:80\r\n\r\n"
                "GET / HTTP/1.0\r\nHost: 127.0.0.1:000000000000000000080\r\n\r\n"
            );
            require(mixed.starts_with("HTTP/1.1 200"), "HEAD rejected");
            require(mixed.find("\r\n\r\nHTTP/1.1 200") != std::string::npos, "unexpected HEAD body");
            require(mixed.ends_with("127.0.0.1:000000000000000000080"), "numeric authority changed");
            for (const char* host : {"end-.test", "a%41.test", "a_test", "a:", "a:0", "a:65536", "a:80:80"})
            {
                const auto wire = std::string("GET / HTTP/1.1\r\nHost: ") + host + "\r\n\r\n";
                require((co_await raw_exchange(bound.front(), wire)).starts_with("HTTP/1.1 400"), "invalid authority");
            }
        }
    );
}

TEST_CASE("http::app selects one authorized site per pipelined request")
{
    h::app app;
    app.get("/", [](const h::request&) { return h::text("default-body"); });
    auto& exact = app.site({"a.example"});
    exact.get("/", [](const h::request&) { return h::text("exact-body"); });
    exact.get(
        "/stream",
        [](h::request, h::body_reader&, h::body_writer& out) -> task<void>
        {
            co_await out.start({}, 11);
            co_await out.write("stream-body");
        }
    );
    app.site({"*.example"}).get("/", [](const h::request&) { return h::text("wild-body"); });
    app.listen({"127.0.0.1", 0});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            auto reply = co_await raw_exchange(
                bound.front(),
                "GET / HTTP/1.1\r\nHost: a.example\r\n\r\n"
                "GET / HTTP/1.1\r\nHost: b.example\r\n\r\n"
                "GET / HTTP/1.1\r\nHost: a.example\r\n\r\n"
                "GET /stream HTTP/1.1\r\nHost: a.example\r\n\r\n"
                "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "GET / HTTP/1.1\r\nHost: a..example\r\nConnection: close\r\n\r\n"
            );
            std::string_view remaining = reply;
            for (std::string_view expected : {"exact-body", "wild-body", "exact-body", "stream-body", "default-body"})
            {
                const auto pos = remaining.find("\r\n\r\n");
                require(remaining.starts_with("HTTP/1.1 200") && pos != remaining.npos, "missing site response");
                remaining.remove_prefix(pos + 4);
                require(remaining.starts_with(expected), "wrong site in a pipeline");
                remaining.remove_prefix(expected.size());
            }
            require(remaining.starts_with("HTTP/1.1 400"), "invalid authority reused a successful selection");
        }
    );
}

TEST_CASE("HTTP/1 site pins a buffered upload before admission publishes a streaming replacement")
{
    const auto check_upload = [](bool single)
    {
        h::app app({.dynamic = single});
        auto& site = single ? app.default_site() : app.site({"live.example"}, {.dynamic = true});
        auto live = site.routes();
        std::optional<h::request> saved;
        site.post(
            "/v/:id",
            [&](h::request incoming) -> task<h::response>
            {
                co_await pace::yield();
                saved.emplace(std::move(incoming));
                auto owner = std::make_shared<const h::request>(*saved);
                co_return h::response{.shared_body = std::shared_ptr<const std::string>(owner, &owner->body)};
            }
        );
        app.get("/", [] { return h::text("default"); });
        app.listen(
            {"127.0.0.1", 0},
            {.http1 = {
                 .admit = [&, published = false](const h1::request_head&) mutable
                 {
                     if (!std::exchange(published, true))
                     {
                         h::router next;
                         next.post(
                             "/v/:id",
                             [](const h::request& req, h::body_reader& in, h::body_writer& out) -> task<void>
                             {
                                 std::string value(req.path_param("id"));
                                 for (auto chunk = co_await in.read(); !chunk.empty(); chunk = co_await in.read())
                                 {
                                     value += chunk;
                                 }
                                 co_await out.start({}, value.size());
                                 co_await out.write(value);
                             }
                         );
                         if (single)
                         {
                             next.get("/", [] { return h::text("default"); });
                         }
                         live.publish(std::move(next));
                     }
                     return h1::admission::accept();
                 }
             }}
        );
        with_server(
            app,
            [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                const std::string head = "POST /v/42 HTTP/1.1\r\nHost: live.example\r\nContent-Length: 3\r\n\r\n";
                auto wire = co_await raw_exchange(
                    bound.front(),
                    head + "old" + head + "new" + "GET / HTTP/1.1\r\nHost: other.example\r\nConnection: close\r\n\r\n"
                );
                require(wire.find("\r\n\r\noldHTTP/1.1 200") != std::string::npos, "replaced the in-flight upload");
                require(wire.find("\r\n\r\n42newHTTP/1.1 200") != std::string::npos, "missed the new streaming route");
                require(wire.ends_with("\r\n\r\ndefault"), "previous site leaked into the last request");
            }
        );
        REQUIRE(saved);
        CHECK(saved->body == "old");
        CHECK(saved->path_param("id") == "42");
        CHECK_FALSE(saved->route_snapshot);
    };
    SUBCASE("named site")
    {
        check_upload(false);
    }
    SUBCASE("single site")
    {
        check_upload(true);
    }
}

TEST_CASE("HTTP/1 single site checks the live router's host before admitting a body")
{
    h::app app({.dynamic = true});
    h::router table;
    h::router allowed;
    allowed.post("/", [](const h::request& req) { return h::text(req.body); });
    table.host("allow.example", std::move(allowed));
    app.default_site().routes().publish(std::move(table));
    unsigned admissions = 0;
    app.listen(
        {"127.0.0.1", 0},
        {.http1 = {
             .admit = [&](const h1::request_head&)
             {
                 ++admissions;
                 return h1::admission::accept();
             }
         }}
    );
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            // Both names are valid DNS. The second must be rejected without
            // waiting for its body or reusing the first request's authority.
            const auto wire = co_await raw_exchange(
                bound.front(),
                "POST / HTTP/1.1\r\nHost: allow.example:80\r\nContent-Length: 1\r\n\r\nX"
                "POST / HTTP/1.1\r\nHost: denied.example:80\r\nContent-Length: 2\r\n\r\n"
            );
            require(wire.find("\r\n\r\nXHTTP/1.1 404") != std::string::npos, "inner Host check");
        }
    );
    CHECK(admissions == 1);
}

TEST_CASE("http::app validates repeated authorities when there is only one site")
{
    h::app app;
    app.get("/", [] { return h::text("default"); });
    app.listen({"127.0.0.1", 0});
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection client(co_await tcp::connect(bound.front()));
            for (const auto* host :
                 {"A.Example.Test.:8080",
                  "A.Example.Test.:8080",
                  "192.0.2.1:00080",
                  "[::1]:443",
                  "[2001:db8:1:2:3:4:5:6]:0443",
                  "Edge.Regional.Europe.Example.Test.:8080"})
            {
                require((co_await client.request(get(host))).body == "default", "single site lost a valid authority");
            }
            const auto invalid = co_await client.request(get("A..Example.Test.:8080"));
            require(invalid.status == 400, "single site omitted DNS name validation");
            for (const auto* host : {"192.0.2.999", "192.0.2.1:65536", "192.0.2.1:00000"})
            {
                h1::connection numeric(co_await tcp::connect(bound.front()));
                require((co_await numeric.request(get(host))).status == 400, "single site omitted numeric validation");
            }
            const auto bad_port =
                co_await raw_exchange(bound.front(), "GET / HTTP/1.1\r\nHost: [::1]:443x\r\nConnection: close\r\n\r\n");
            require(bad_port.starts_with("HTTP/1.1 400"), "cached authority omitted port validation");
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(bound.front()), "A.Example.Test.:8080");
            const auto reply = co_await h2c.request({.method = "GET", .target = "/"});
            require(reply.body == "default" && reply.version == "HTTP/2", "single site lost h2c authority");
            co_await h2c.close_gracefully();
#endif
        }
    );
}

TEST_CASE("http::app rechecks a repeated authority against each running site's table")
{
    // Sequential runs use the same thread with different indices for the same Host.
    for (bool alias : {false, true})
    {
        h::app app;
        app.get("/", [] { return h::text("default"); });
        if (alias)
        {
            app.site({"other.test"}).get("/", [] { return h::text("other"); });
        }
        app.site({"*.example.test"}).get("/", [] { return h::text("wildcard"); });
        app.site({"a.example.test"}).get("/", [] { return h::text("specific"); });
        app.listen({"127.0.0.1", 0});
        with_server(
            app,
            [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                h1::connection client(co_await tcp::connect(bound.front()));
                constexpr auto host = "A.Example.Test.:8080";
                for (int i = 0; i < 3; ++i)
                {
                    const auto reply = co_await client.request(get(host));
                    require(reply.body == "specific", "the current table chooses the exact site");
                }
                const auto long_port = "b.example.test:" + std::string(320, '0') + "80";
                const auto alternate = co_await client.request(get(long_port));
                require(alternate.body == "wildcard", "an uncached authority still selects a site");
                const auto back = co_await client.request(get(host));
                require(back.body == "specific", "the previous key must not retain another host's name");
                const auto invalid = co_await client.request(get("A.Example.Test..:8080"));
                require(invalid.status == 400, "a similar authority must still be validated");
                const auto bad_port = co_await raw_exchange(
                    bound.front(),
                    "GET / HTTP/1.1\r\nHost: A.Example.Test.:8080x\r\nConnection: close\r\n\r\n"
                );
                require(bad_port.starts_with("HTTP/1.1 400"), "a matching prefix does not validate a malformed port");
                h1::connection next(co_await tcp::connect(bound.front()));
                const auto valid = co_await next.request(get(host));
                require(valid.body == "specific", "a failed parse preserves the last valid name");
            }
        );
    }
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

namespace
{
struct write_probe final : g::observer
{
    unsigned started = 0;
    unsigned completed = 0;
    g::request_report last;
    std::size_t site_index = 0;

    struct record final : g::request_observer
    {
        write_probe& owner;

        explicit record(write_probe& probe)
            : owner(probe)
        {
        }

        void complete(const g::request_report& report) noexcept override
        {
            ++owner.completed;
            owner.last = report;
        }
    };

    std::unique_ptr<g::request_observer> start(std::size_t site, const h::request& incoming) override
    {
        site_index = site;
        ++started;
        if (incoming.target == "/skip")
        {
            return {};
        }
        if (incoming.target == "/broken-sink")
        {
            throw std::runtime_error("unavailable log sink");
        }
        return std::make_unique<record>(*this);
    }

    task<void> wait_for_completion(unsigned expected) const
    {
        // A loopback peer can finish reading before io_uring reports the server's write.
        const auto limit = deadline::after(1s);
        while (completed < expected && !limit.expired())
        {
            co_await this_context().sleep_for(1ms);
        }
        require(completed == expected, "exactly one report per observed request");
    }

    task<void> check(unsigned expected, unsigned status, std::uint64_t request_size, std::uint64_t response_size) const
    {
        co_await wait_for_completion(expected);
        require(last.outcome.status == status && !last.outcome.aborted, "complete final response");
        require(last.request_body_bytes == request_size, "request body count");
        require(last.response_body_bytes == response_size, "response body count");
        require(last.response_bytes && *last.response_bytes > response_size, "final response includes framing");
        require(
            last.started != decltype(last.started){} && last.started <= last.head_sent
                && last.head_sent <= last.finished,
            "ordered write times"
        );
    }
};

template <class Client>
task<void> check_proxy_hooks(Client& client, unsigned& replies, const write_probe& probe)
{
    for (const auto upload : {false, true})
    {
        auto req = get("localhost", "/api/object?raw=%2F");
        req.headers.append("X-Client", "drop");
        if (upload)
        {
            req.method = "POST";
            req.body = "upload";
        }
        const auto next = replies + 1;
        const auto result = co_await client.request(std::move(req));
        require(result.status == 200 && result.body == (upload ? "upload" : "object"), "forwarded body");
        require(result.header("x-edge") == std::to_string(next) && replies == next, "one response edit");
        require(!result.headers.contains("x-origin"), "origin field removed");
        co_await probe.check(next, 200, upload ? 6 : 0, 6);
    }
}
} // namespace

TEST_CASE("Proxy field hooks run on every downstream protocol and streaming upload")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            unsigned requests = 0;
            unsigned replies = 0;
            g::reverse_proxy_options options;
            options.request_headers = [&](const h::request& req, h::header_map& fields)
            {
                require(req.target == "/api/object?raw=%2F" && req.header("X-Client") == "drop", "original request");
                require(fields.remove("X-Client") == 1 && !fields.contains("content-length"), "filtered request");
                fields.set("X-Upstream", "present");
                ++requests;
            };
            options.response_headers = [&](unsigned status, h::header_map& fields)
            {
                require(status == 200 && fields.remove("X-Origin") == 1, "filtered origin response");
                require(!fields.contains("Content-Length") && fields.contains("Content-Type"), "uniform head");
                fields.set("X-Edge", std::to_string(++replies));
            };
            g::reverse_proxy proxy(
                "/api",
                {"http://127.0.0.1:" + std::to_string(origin.local_endpoint().port)},
                options
            );
            h::app app;
            const auto probe = std::make_shared<write_probe>();
            app.observe_writes(probe);
            app.get("/api/object", proxy.as_handler()).post("/api/object", proxy.as_handler());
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
            auto backend = h::make_handler(
                [](const h::request& req)
                {
                    require(req.target == "/object?raw=%2F" && req.header("x-upstream") == "present", "origin request");
                    require(!req.headers.contains("x-client"), "client field removed");
                    auto result = h::text(req.body.empty() ? "object" : req.body);
                    result.headers.append("X-Origin", "omit");
                    return result;
                }
            );
            std::vector<tcp::endpoint> bound;
            co_await with_task_group(
                {.deadline = deadline::after(15s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(origin, backend));
                    (void)group.spawn(app.serve(
                        {.on_listening = [&](std::span<const tcp::endpoint> endpoints)
                         { bound.assign(endpoints.begin(), endpoints.end()); }}
                    ));
                    while (bound.empty())
                    {
                        co_await io.sleep_for(1ms);
                    }
                    h1::connection plain(co_await tcp::connect(bound[0]));
                    co_await check_proxy_hooks(plain, replies, *probe);
#ifdef PACE_HAS_HTTP2
                    http2::connection h2c(co_await tcp::connect(bound[0]), "localhost");
                    co_await check_proxy_hooks(h2c, replies, *probe);
                    co_await h2c.close_gracefully();
#endif
#ifdef PACE_HAS_TLS
                    h1::secure_connection one(
                        co_await tls::connect(io, client_config({"http/1.1"}), bound[1], "localhost")
                    );
                    co_await check_proxy_hooks(one, replies, *probe);
#ifdef PACE_HAS_HTTP2
                    http2::connection two(
                        co_await tls::connect(io, client_config({"h2"}), bound[1], "localhost"),
                        "localhost"
                    );
                    co_await check_proxy_hooks(two, replies, *probe);
                    co_await two.close_gracefully();
#endif
#ifdef PACE_HAS_HTTP3
                    const auto& counts = probe->connections;
                    require(counts.quic_active == 0 && counts.quic_accepted == 0, "TCP leaves QUIC counters at zero");
                    auto connection = co_await quic::connect(
                        io,
                        client_config({"h3"}),
                        udp::endpoint{"127.0.0.1", bound[1].port},
                        "localhost"
                    );
                    http3::connection three(std::move(connection), "localhost");
                    co_await check_proxy_hooks(three, replies, *probe);
                    require(counts.quic_active == 1 && counts.quic_accepted == 1, "HTTP/3 reuses one connection");
                    co_await three.close_gracefully();
#endif
#endif
                    require(requests == replies, "one edit per upstream attempt");
                    group.cancel();
                }
            );
#ifdef PACE_HAS_HTTP3
            require(probe->connections.quic_active == 0, "no active QUIC connections after shutdown");
            require(probe->connections.quic_accepted == 1, "shutdown preserves the QUIC connection total");
#endif
        }
    );
}

TEST_CASE("http::app keeps stateful HTTP/1 admission private to each connection")
{
    h::app app;
    app.get("/", [] { return h::text("first"); });
    app.listen(
        {"127.0.0.1", 0},
        {.http1 = {
             .admit = [seen = false](const h1::request_head&) mutable
             {
                 if (seen)
                 {
                     return h1::admission::reject(h::text("again", 429));
                 }
                 seen = true;
                 return h1::admission::accept();
             }
         }}
    );
    with_server(
        app,
        [](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection first(co_await tcp::connect(bound[0]));
            h1::connection second(co_await tcp::connect(bound[0]));
            for (auto* peer : {&first, &second})
            {
                require((co_await peer->request(get("a.example"))).body == "first", "shared admission state");
            }
            for (auto* peer : {&first, &second})
            {
                require((co_await peer->request(get("a.example"))).status == 429, "lost admission state");
            }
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
    bool all_versions = false;
    std::size_t window = 65536;
    bool truncate = false;
    SUBCASE("HTTP/1 decorator")
    {
    }
    SUBCASE("all versions")
    {
        all_versions = true;
        window = 262144;
    }
    SUBCASE("unaligned window")
    {
        window = 65539;
    }
    SUBCASE("truncated body")
    {
        window = 262144;
        truncate = true;
    }
    run(
        [all_versions, window, truncate](io_context& io) -> task<void>
        {
            tcp::listener origin(io, {"127.0.0.1", 0});
            auto probe = std::make_shared<gateway_probe>();
            bool release = false;
            unsigned edits = 0;
            g::reverse_proxy_options options;
            options.relay_threshold = 131072;
            options.relay_window = window;
            const std::size_t sent = truncate ? 524291 : 1048579;
            auto& hook = all_versions ? options.response_headers : options.http1_response_headers;
            hook = [&](unsigned status, h::header_map& fields)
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
            (all_versions ? app.observe_writes(probe) : app.observe(probe)).listen({"127.0.0.1", 0});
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
                    "HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 1048579\r\n"
                    "X-Origin: yes\r\nX-Private: omit\r\nConnection: X-Private\r\n\r\nabc"
                );
                while (!release)
                {
                    co_await io.sleep_for(1ms);
                }
                co_await write(socket, std::string(sent - 3, 'x'));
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
                    require(wire.substr(wire.find("\r\n\r\n", pos) + 4) == "abc" + std::string(sent - 3, 'x'), "body");
                    require(probe->finished == 1 && probe->transfer && probe->transfer->relayed, "one completion");
                    require(
                        probe->transfer->bytes_sent == wire.size() - pos && probe->transfer->body_bytes_sent == sent,
                        "only the final response counts"
                    );
                    require(probe->last.status == 200 && probe->last.aborted == truncate, "transfer outcome");
                    app.stop();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 rejects invalid proxy edits before commitment")
{
    bool all_versions = false;
    SUBCASE("HTTP/1 decorator")
    {
    }
    SUBCASE("all versions")
    {
        all_versions = true;
    }
    run(
        [all_versions](io_context&) -> task<void>
        {
            auto origin = tcp::listen({"127.0.0.1", 0});
            auto gateway = tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy_options options;
            options.relay_threshold = 1;
            h::header_field edit;
            auto& hook = all_versions ? options.response_headers : options.http1_response_headers;
            hook = [&](unsigned, h::header_map& fields)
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
            auto probe = std::make_shared<write_probe>();
            app.observe_writes(probe);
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
                    co_await probe->check(1, 200, 0, reply.body.size());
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

TEST_CASE("http::app::run initializes each worker before it serves and propagates startup failures")
{
    constexpr std::size_t workers = 3;
    h::app app;
    std::mutex mutex;
    std::set<std::thread::id> initialized;
    std::set<std::size_t> indices;
    app.get(
        "/",
        [&]
        {
            const std::scoped_lock lock(mutex);
            return h::text(initialized.contains(std::this_thread::get_id()) ? "ready" : "missing");
        }
    );
    app.listen({"127.0.0.1", 0});

    bool listening = false;
    bool propagated = false;
    try
    {
        app.run(
            {.workers = workers,
             .on_listening = [&](std::span<const tcp::endpoint>) { listening = true; },
             .on_worker_start =
                 [&](std::size_t index)
             {
                 if (index == workers - 1)
                 {
                     if (!listening || !io_context::current())
                     {
                         throw std::logic_error("worker started outside its context or before binding");
                     }
                     throw std::system_error(std::make_error_code(std::errc::operation_canceled));
                 }
             }}
        );
    }
    catch (const std::system_error& error)
    {
        propagated = error.code() == std::errc::operation_canceled;
    }
    require(propagated, "a canceled worker initializer must fail run()");
    running_app server(
        app,
        {.workers = workers,
         .on_worker_start = [&](std::size_t index)
         {
             const std::scoped_lock lock(mutex);
             if (!io_context::current() || index >= workers || !indices.insert(index).second
                 || !initialized.insert(std::this_thread::get_id()).second)
             {
                 throw std::logic_error("unexpected worker initialization");
             }
         }}
    );
    pace::run(
        [&](io_context&) -> task<void>
        {
            for (int i = 0; i < 12; ++i)
            {
                h1::connection client(co_await tcp::connect(server.endpoints().front()));
                const auto response = co_await client.request(get("x"));
                require(response.body == "ready", "a handler ran before its worker was initialized");
            }
        }
    );
    app.stop();
    server.join();
    require(indices.size() == workers && initialized.size() == workers, "every worker initialized once");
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
        running_app server(app, {.workers = 3});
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
    running_app again(app, {.workers = 2});
    again.join();
}

#ifndef _WIN32
TEST_CASE("http::app distinguishes a new protocol preface from pipelined HTTP/1 when migration is enabled")
{
    h::app app;
    app.get("/first", [] { return h::text("first response"); });
    app.get("/next", [] { return h::text("next response"); });
    app.listen({"127.0.0.1", 0}, {.rebalance_http1 = true});
    running_app server(app, {.workers = 2});
    const auto endpoint = server.endpoints().front();
    pace::run(
        [&](io_context&) -> task<void>
        {
            const auto response = co_await raw_exchange(
                endpoint,
                "GET /first HTTP/1.1\r\nHost: example.test\r\n\r\n"
                "GET /next HTTP/1.1\r\nHost: example.test\r\nConnection: close\r\n\r\n"
            );
            const auto first = response.find("first response");
            const auto next = response.find("next response");
            require(first < next && next != std::string::npos, "pipelined requests retain their read-ahead and order");
#ifdef PACE_HAS_HTTP2
            http2::connection h2c(co_await tcp::connect(endpoint), "example.test");
            const auto reply = co_await h2c.request({.method = "GET", .target = "/next"});
            require(reply.body == "next response" && reply.version == "HTTP/2", "h2c stays on its original protocol");
            co_await h2c.close_gracefully();
#endif
        }
    );
    app.stop();
    server.join();
}

TEST_CASE("http::app can spread active keep-alive connections without resetting their request or listener limits")
{
    h::app app;
    std::mutex mutex;
    std::map<std::thread::id, std::size_t> ids;
    app.get(
        "/",
        [&]
        {
            const std::scoped_lock lock(mutex);
            return h::text(std::to_string(ids.try_emplace(std::this_thread::get_id(), ids.size()).first->second));
        }
    );
    constexpr unsigned requests = 56;
    auto probe = std::make_shared<g::observer>();
    h::listen_options options;
    options.max_connections = 16;
    options.http1.bounds.max_requests_per_connection = requests;
    options.rebalance_http1 = true;
    app.observe(probe).listen({"127.0.0.1", 0}, options);
    running_app server(app, {.workers = 2});
    const auto endpoint = server.endpoints().front();
    pace::run(
        [&](io_context& io) -> task<void>
        {
            std::array<std::vector<std::unique_ptr<h1::connection>>, 2> held;
            for (unsigned i = 0; i != 16; ++i)
            {
                auto client = std::make_unique<h1::connection>(co_await tcp::connect(endpoint));
                const auto result = co_await client->request(get("x"));
                held.at(std::stoul(result.body)).push_back(std::move(client));
            }
            require(held[0].size() == 8 && held[1].size() == 8, "initial distribution");
            bool moved = false;
            for (unsigned i = 1; i < requests; ++i)
            {
                for (auto& peer : held[0])
                {
                    const auto result = co_await peer->request(get("x"));
                    require(result.status == 200 && (result.body == "0" || result.body == "1"), "lost response");
                    moved = moved || result.body == "1";
                    require(result.close == (i + 1 == requests), "migration changed the connection request budget");
                }
                if (i + 1 < requests)
                {
                    require(probe->connections.active == 16, "migration lost a listener reservation");
                    co_await io.sleep_for(10ms);
                }
            }
            require(moved, "idle worker never helped with the hot connections");
            for (auto& peer : held[1])
            {
                require((co_await peer->request(get("x"))).body == "1", "unrelated idle connection changed owner");
            }
            app.stop();
            server.join();
        }
    );
    CHECK(probe->connections.active == 0);
    CHECK(probe->connections.accepted == 16);
    CHECK(probe->connections.rejected == 0);
}
#endif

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

TEST_CASE("http::app drains or cancels busy IPv4 and IPv6 connections on the second worker")
{
    const auto exercise = [](const char* host, bool timeout)
    {
        CAPTURE(host);
        CAPTURE(timeout);
        h::app app;
        auto probe = std::make_shared<g::observer>();
        bool on_second = false;
        app.get(
            "/",
            []
            {
                auto& io = this_context();
                return h::text(&io == &io.worker_runtime()->context(1) ? "second" : "first");
            }
        );
        app.get(
            "/busy",
            [&]() -> task<h::response>
            {
                auto& io = this_context();
                on_second = &io == &io.worker_runtime()->context(1);
                app.stop();
                if (timeout)
                {
                    co_await io.sleep_for(1h);
                }
                // Finish only after the drain request posted to this worker.
                channel<int> ready(io, 1);
                io.post([ready]() mutable { (void)ready.try_send(1); });
                (void)co_await ready.receive();
                co_return h::text("finished");
            }
        );
        app.observe(probe).listen({host, 0});
        running_app server(app, {.workers = 2, .drain_timeout = timeout ? std::optional{50ms} : std::nullopt});
        const auto endpoint = server.endpoints().front();
        pace::run(
            [&]() -> task<void>
            {
                h1::connection a(co_await tcp::connect(endpoint));
                h1::connection b(co_await tcp::connect(endpoint));
                // Complete a request on each socket so the other one is idle when draining starts.
                const auto worker = (co_await a.request(get("x"))).body;
                require((co_await b.request(get("x"))).body != worker, "each worker owns one connection");
                auto& second = worker == "second" ? a : b;
                std::optional<h::response> response;
                try
                {
                    response = co_await second.request(get("x", "/busy"));
                }
                catch (const std::exception&)
                {
                    if (!timeout)
                    {
                        throw;
                    }
                }
                require(
                    timeout ? !response : response && response->body == "finished" && response->close,
                    "drain outcome"
                );
                server.join();
                require(co_await refused(endpoint), "the TCP endpoint closed");
            }
        );
        CHECK(on_second);
        CHECK(probe->connections.active == 0);
    };
    for (const bool timeout : {false, true})
    {
        exercise("127.0.0.1", timeout);
        exercise("::1", timeout);
    }
}

#ifdef _WIN32
TEST_CASE("http::app preserves explicit Windows socket options with multiple workers")
{
    h::app app;
    app.listen({"127.0.0.1", 0}, {.tcp = {.reuse_port = true}});
    try
    {
        app.run({.workers = 2, .on_listening = [&](auto) { app.stop(); }});
        FAIL("explicit reuse_port must remain unsupported on Windows");
    }
    catch (const std::system_error& error)
    {
        CHECK(error.code() == std::errc::operation_not_supported);
    }
}

TEST_CASE("http1::app::run_workers serves held connections on different Windows workers")
{
    io_context probe;
    const auto endpoint = tcp::listener(probe, {"127.0.0.1", 0}).local_endpoint();
    h1::app app;
    std::atomic<io_context*> owner = nullptr;
    app.get(
        "/",
        [&]
        {
            auto& io = this_context();
            owner = &io;
            return h::text(&io == &io.worker_runtime()->context(0) ? "first" : "second");
        }
    );
    auto server = std::async(std::launch::async, [&] { app.run_workers(2, endpoint); });
    const auto replies = pace::run(
        [&](io_context& io) -> task<std::array<std::string, 3>>
        {
            // run_workers has no listening callback. Keep the first successful connection open.
            auto accepted = co_await tcp::connect(as_result, endpoint);
            while (!accepted && accepted.error() == std::errc::connection_refused)
            {
                if (server.wait_for(0s) == std::future_status::ready)
                {
                    server.get();
                    throw std::runtime_error("run_workers returned before accepting");
                }
                co_await io.sleep_for(1ms);
                accepted = co_await tcp::connect(as_result, endpoint);
            }
            h1::connection first(std::move(accepted).value());
            std::array<std::string, 3> result;
            result[0] = (co_await first.request(get("x"))).body;
            h1::connection second(co_await tcp::connect(endpoint));
            result[1] = (co_await second.request(get("x"))).body;
            result[2] = (co_await second.request(get("x"))).body;
            co_return result;
        }
    );
    // The raw HTTP/1 app runs until the worker runtime is stopped.
    owner.load()->post([] { this_context().worker_runtime()->stop(); });
    server.get();
    CHECK(replies[0] == "first");
    CHECK(replies[1] == "second");
    CHECK(replies[2] == "second");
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
TEST_CASE("shared static files preserve an in-flight response across replacement on TLS listeners")
{
    const auto directory = scratch_directory("shared-static");
    const auto path = directory / "data.bin";
    const auto next = directory / "next.bin";
    const std::string original(512 * 1024 + 7, 'a');
    std::string replacement(original.size(), 'b');
    replacement.replace(32765, 7, "updated");

    // A TTL cache gives a deterministic hit even on a newly created file. The second
    // mount revalidates on every request and is never explicitly invalidated.
    g::static_files_options options;
    options.cache = {.max_bytes = std::size_t{2} * 1024 * 1024, .shards = 1};
    options.share_cached_body = true;
    g::static_files files("/cached", directory, options);
    h::app app;
    app.get("/cached/data.bin", files);
    options.revalidate = true;
    app.mount("/live", directory, options);
    const auto root = test::certificates();
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    h::tls_listen_options listener;
#ifdef PACE_HAS_HTTP3
    listener.http3 = h::http3_listen_options{};
#endif
    app.listen_tls({"127.0.0.1", 0}, std::move(listener));
    with_server(
        app,
        [&](io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            const auto exercise = [&](auto& client) -> task<void>
            {
                files.clear_cache();
                std::ofstream(path, std::ios::binary) << original;
                std::ofstream(next, std::ios::binary) << replacement;
                std::filesystem::last_write_time(next, std::filesystem::last_write_time(path));
                const auto cached = [] { return get("localhost", "/cached/data.bin"); };
                const auto live = [] { return get("localhost", "/live/data.bin"); };
                const auto initial = co_await client.request(live());
                require(initial.body == original, "live mount before replacement");
                auto head = cached();
                head.method = "HEAD";
                const auto metadata = co_await client.request(std::move(head));
                const auto tag = header(metadata, "ETag");
                require(metadata.status == 200 && metadata.body.empty() && !tag.empty(), "static HEAD metadata");
                require(metadata.representation_length == original.size(), "HEAD representation length");

                const auto hits = files.cache_statistics().hits;
                h::request_stream stream;
                std::string received;
                stream.receive = [&](const h::response& response, h::body_reader& reader) -> task<void>
                {
                    require(response.status == 200 && header(response, "ETag") == tag, "GET after HEAD");
                    require(files.cache_statistics().hits == hits + 1, "GET used cached content");
                    // Replace the file and evict the cache before draining the old response.
                    std::filesystem::rename(next, path);
                    files.clear_cache();
                    require(files.cache_statistics().entries == 0, "empty cache with an active reader");
                    for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
                    {
                        received += chunk;
                    }
                };
                (void)co_await client.request(cached(), std::move(stream));
                require(received == original, "eviction changed an in-flight response");

                auto conditional = live();
                conditional.headers.push_back({"If-None-Match", tag});
                const auto fresh = co_await client.request(std::move(conditional));
                const auto updated = header(fresh, "ETag");
                require(fresh.status == 200 && fresh.body == replacement, "same-size replacement");
                require(!updated.empty() && updated != tag, "replacement ETag");
                const auto reloaded = co_await client.request(cached());
                require(reloaded.body == replacement, "fresh GET after eviction");
                auto range = cached();
                range.headers.push_back({"Range", "bytes=32765-32771"});
                const auto slice = co_await client.request(std::move(range));
                require(slice.status == 206 && slice.body == "updated", "range after replacement");
                require(
                    header(slice, "Content-Range") == "bytes 32765-32771/" + std::to_string(replacement.size()),
                    "range length"
                );
                std::filesystem::remove(path);
                const auto missing = co_await client.request(live());
                require(missing.status == 404, "deletion on a persistent connection");
            };

            h1::secure_connection one(co_await tls::connect(io, client_config({"http/1.1"}), bound[0], "localhost"));
            co_await exercise(one);
            one.close();
#ifdef PACE_HAS_HTTP2
            http2::connection two(co_await tls::connect(io, client_config({"h2"}), bound[0], "localhost"), "localhost");
            co_await exercise(two);
            co_await two.close_gracefully();
#endif
#ifdef PACE_HAS_HTTP3
            auto transport = co_await quic::connect(
                io,
                client_config({"h3"}),
                udp::endpoint{"127.0.0.1", bound[0].port},
                "localhost"
            );
            http3::connection three(std::move(transport), "localhost");
            co_await exercise(three);
            co_await three.close_gracefully();
#endif
        }
    );
    std::filesystem::remove_all(directory);
}

TEST_CASE("http::app selects certificates by SNI, negotiates ALPN and answers 421 to a misdirected Host")
{
    const auto root = test::certificates();
    h::app app;
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    app.get("/", [] { return h::text("default"); });
    app.site({"a.example"})
        .certificate(root / "a.example.pem", root / "a.example-key.pem")
        .get("/", [] { return h::text("a"); });
    auto& site_b = app.site({"b.example"}, {.dynamic = true});
    site_b.certificate(root / "b.example.pem", root / "b.example-key.pem")
        .get("/", [](const h::request&) { return h::text("b"); });
    // Served with the default certificate.
    app.site({"localhost"}).get("/", [](const h::request&) { return h::text("localhost"); });
    // Its own certificate does not cover the address, but the default certificate does: connection reuse.
    app.site({"127.0.0.1"})
        .certificate(root / "b.example.pem", root / "b.example-key.pem")
        .get("/", [](const h::request&) { return h::text("address"); });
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
            const auto mixed = std::string("A.Example.:443");
            const auto served = co_await a.request(get(mixed));
            require(served.body == "a", "a mixed-case authority selects the same site");
            const auto rejected = co_await misdirected("b.example", mixed);
            require(rejected == 421, "a repeated authority must still match the current certificate");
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

            h::router next;
            next.use({.head = [](unsigned, h::header_map& fields) { fields.set("X-Site", "b"); }});
            next.get("/", [](const h::request&) { return h::text("updated"); });
            site_b.routes().publish(std::move(next));
            const auto updated = co_await b.request({.method = "GET", .target = "/"});
            require(
                updated.body == "updated" && updated.header("x-site") == "b",
                "HTTP/2 lost a published route or its middleware"
            );
            co_await b.close_gracefully();

            // The pooled driver can vary :authority on one negotiated TLS connection.
            // All streams have the same method and path. A 421 must not poison later streams.
            auto shared = co_await tls::connect(io, client_config({"h2"}), bound[0], "localhost");
            struct probe
            {
                const char* authority;
                const char* body;
                std::shared_ptr<h::pool_request> job{};
            };
            probe checks[] = {
                {"localhost", "localhost"},
                {"127.0.0.1", "address"},
                {"a.example", nullptr},
                {"127.0.0.1:443", "address"},
                {"LOCALHOST.:443", "localhost"}
            };
            h::pool_connection pool(io);
            for (auto& check : checks)
            {
                check.job =
                    std::make_shared<h::pool_request>(io, h::request{.method = "GET", .target = "/"}, check.authority);
                pool.jobs.push_back(check.job);
            }
            pool.drain_requested = true;
            co_await http2::drive_pool(pool, std::move(shared), {});
            for (const auto& check : checks)
            {
                const auto result = check.job->reply.try_receive();
                require(
                    result
                        && (check.body ? result->status == 200 && result->body == check.body : result->status == 421),
                    "HTTP/2 stream used a different site's route or certificate"
                );
            }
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
                // Exercise the same batch API on raw TCP, TLS and multiplexed CONNECT.
                const std::array<ws::message, 2> batch{
                    {{std::string("batch")}, {std::vector<std::byte>(12289, std::byte{0x91})}}
                };
                co_await socket.send_batch(batch);
                std::array<ws::message, 2> responses;
                for (std::size_t received = 0; received < responses.size();)
                {
                    const auto count = co_await socket.receive_batch(std::span(responses).subspan(received));
                    require(count != 0, "batch closed early over " + text);
                    received += count;
                }
                require(
                    responses[0].payload == batch[0].payload && responses[1].payload == batch[1].payload,
                    "batch echo over " + text
                );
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

TEST_CASE("HTTP app handler error callbacks respect listener overrides and can be removed")
{
    h::app app;
    int calls = 0;
    app.on_error(
        [&](const h::handler_failure& failure)
        {
            ++calls;
            return h::text(std::string(failure.target), 502);
        }
    );
    app.get("/fail", []() -> h::response { throw std::runtime_error("private"); });
    app.listen({"127.0.0.1", 0});
    h::listen_options options;
    options.http1.on_error = [](const h::handler_failure&) { return h::text("override", 503); };
    app.listen({"127.0.0.1", 0}, options);
    auto exercise = [&](unsigned expected)
    {
        with_server(
            app,
            [&](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                h1::connection first(co_await tcp::connect(bound[0]));
                const auto response = co_await first.request(get("localhost", "/fail"));
                require(response.status == expected, "application error status");
                require(
                    response.body == (expected == 502 ? "/fail" : "Internal Server Error\n"),
                    "application error body"
                );
                h1::connection second(co_await tcp::connect(bound[1]));
                const auto other = co_await second.request(get("localhost", "/fail"));
                require(other.status == 503 && other.body == "override", "listener-specific error response");
            }
        );
    };
    exercise(502);
    app.on_error({});
    exercise(500);
    CHECK(calls == 1);
}

TEST_CASE("Write observation counts the final response, keeps saved requests independent and ignores skipped records")
{
    const auto probe = std::make_shared<write_probe>();
    h::app app;
    app.observe_writes(probe).listen({"127.0.0.1", 0});
    app.get("/skip", [] { return h::text("skip"); });
    app.get("/broken-sink", [] { return h::text("logged or not"); });
    std::optional<h::request> saved;
    auto& site = app.site({"example.org"});
    site.post(
        "/copy",
        [&](h::request incoming)
        {
            saved.emplace(std::move(incoming));
            return h::text(saved->body);
        }
    );
    site.route("HEAD", "/head", [] { return h::text("never written"); });
    site.get("/cache", [] { return h::text("also suppressed", 304); });
    site.get("/throw", []() -> h::response { throw std::runtime_error("handler failed"); });
    site.get(
        "/chunked",
        []
        {
            auto reply = h::text("payload");
            reply.chunked = true;
            reply.trailers.append("x-trailer", "ok");
            return reply;
        }
    );
    site.post(
        "/stream",
        [](h::request, h::body_reader& input, h::body_writer& output) -> task<void>
        {
            co_await output.inform({.status = 103});
            co_await output.start({});
            for (;;)
            {
                const auto part = co_await input.read();
                if (part.empty())
                {
                    break;
                }
                co_await output.write(part);
            }
        }
    );
    with_server(
        app,
        [&](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
        {
            h1::connection client(co_await tcp::connect(bound[0]));
            require((co_await client.request(get("localhost", "/skip"))).body == "skip", "skip record");
            require(
                (co_await client.request(get("localhost", "/broken-sink"))).status == 200,
                "observer failure isolated"
            );
            require(probe->completed == 0, "skipped and failed observers received no reports");
            auto upload = get("example.org", "/copy");
            upload.method = "POST";
            upload.body = "save";
            require((co_await client.request(std::move(upload))).body == "save", "saved body");
            co_await probe->check(1, 200, 4, 4);
            require(probe->site_index == 1, "report used the selected site");
            require(saved && saved->body == "save", "saved request outlived the exchange");
            auto head = get("example.org", "/head");
            head.method = "HEAD";
            require((co_await client.request(std::move(head))).body.empty(), "HEAD");
            co_await probe->check(2, 200, 0, 0);
            require((co_await client.request(get("example.org", "/cache"))).status == 304, "304");
            co_await probe->check(3, 304, 0, 0);
            const auto wire = co_await raw_exchange(
                bound[0],
                "GET /chunked HTTP/1.1\r\nHost: example.org\r\nConnection: close\r\n\r\n"
            );
            co_await probe->check(4, 200, 0, 7);
            require(probe->last.response_bytes == wire.size(), "chunk framing and trailers counted");
            const auto stream = co_await raw_exchange(
                bound[0],
                "POST /stream HTTP/1.1\r\nHost: example.org\r\nConnection: close\r\nTransfer-Encoding: "
                "chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"
            );
            co_await probe->check(5, 200, 5, 5);
            require(stream.starts_with("HTTP/1.1 103"), "informational response before final head");
            const auto pos = stream.find("HTTP/1.1 200");
            require(pos != std::string::npos, "final head");
            require(probe->last.response_bytes == stream.size() - pos, "informational bytes excluded");
            require((co_await client.request(get("example.org", "/throw"))).status == 500, "observed handler failure");
            co_await probe->check(6, 500, 0, std::string_view("Internal Server Error\n").size());
        }
    );
    saved.reset();
    CHECK(probe->completed == 6);
    CHECK(probe->started == 8);
}

TEST_CASE("Write observation counts short owned and shared HTTP/1 binary responses")
{
    for (const std::size_t size : {0U, 17U, 128U, 129U})
    {
        CAPTURE(size);
        h::response owned{
            .body = std::string(size, '\xff'),
            .content_type = "application/octet-stream",
            .headers = {{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"Set-Cookie", "a=1"}, {"Set-Cookie", "b=2"}}
        };
        if (size)
        {
            owned.body[size / 2] = '\0';
        }
        auto shared = owned;
        shared.shared_body = std::make_shared<const std::string>(std::exchange(shared.body, {}));
        const auto probe = std::make_shared<write_probe>();
        h::app app;
        app.observe_writes(probe).listen({"127.0.0.1", 0});
        app.get("/owned", [&] { return owned; });
        app.get("/shared", [&] { return shared; });
        with_server(
            app,
            [&](io_context&, std::span<const tcp::endpoint> bound) -> task<void>
            {
                unsigned completed = 0;
                for (const auto* path : {"/owned", "/shared"})
                {
                    const auto wire = co_await raw_exchange(
                        bound.front(),
                        std::string("GET ") + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
                    );
                    co_await probe->check(++completed, 200, 0, size);
                    require(probe->last.response_bytes == wire.size(), "complete HTTP/1 response byte count");
                    const auto end = wire.find("\r\n\r\n");
                    require(end != std::string::npos && wire.substr(end + 4) == owned.body, "binary body changed");
                    const auto head = std::string_view(wire).substr(0, end + 2);
                    require(
                        head.find("\r\nContent-Length: " + std::to_string(size) + "\r\n") != std::string_view::npos,
                        "incorrect binary content length"
                    );
                    require(
                        head.find("\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n") != std::string_view::npos,
                        "repeated fields lost or reordered"
                    );
                }
            }
        );
        CHECK(*shared.shared_body == owned.body);
        CHECK(probe->completed == 2);
    }
}

TEST_CASE("Write observation reports a client leaving during a large buffered response exactly once")
{
    h::app app;
    const auto probe = std::make_shared<write_probe>();
    app.observe_writes(probe).listen({"127.0.0.1", 0});
    constexpr auto size = std::size_t{16} * 1024 * 1024;
    app.get("/", [] { return h::text(std::string(size, 'x')); });
    with_server(
        app,
        [&](io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            tcp::stream client(io, address_family::ipv4);
            const int window = 32768;
            require(
                ::setsockopt(
                    client.native_handle(),
                    SOL_SOCKET,
                    SO_RCVBUF,
                    reinterpret_cast<const char*>(&window),
                    sizeof(window)
                ) == 0,
                "bound the receive window before the handshake"
            );
            co_await client.connect(bound[0]);
            co_await write(client, "GET / HTTP/1.1\r\nHost: example.org\r\n\r\n");
            std::array<std::byte, 1024> bytes{};
            co_await client.read_exact(bytes);
            require(as_string_view(bytes).find("\r\n\r\nx") != std::string_view::npos, "body write started");
            require(probe->started == 1 && !probe->completed, "a blocked response has no completion");
            client.close();
            co_await probe->wait_for_completion(1);
        }
    );
    CHECK(probe->completed == 1);
    CHECK(probe->last.outcome.aborted);
    CHECK(probe->last.outcome.status == 200);
    CHECK(probe->last.request_body_bytes == 0);
#ifndef _WIN32
    REQUIRE(probe->last.response_body_bytes.has_value());
    CHECK(*probe->last.response_body_bytes < size);
    CHECK(*probe->last.response_body_bytes > 0);
#endif
}

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
TEST_CASE("A failure after a multiplexed response head reports once and aborts only that stream")
{
    const auto probe = std::make_shared<write_probe>();
    h::app app;
    unsigned failures = 0;
    bool correct = true;
    app.observe_writes(probe).on_error(
        [&](const h::handler_failure& failure)
        {
            ++failures;
            correct = correct && failure.target == "/interrupt" && failure.response_started;
            return h::text("must not reach the client", 503);
        }
    );
    app.get(
        "/interrupt",
        [](h::request, h::body_reader&, h::body_writer& out) -> task<void>
        {
            co_await out.start({}, std::size_t{512} * 1024);
            const std::string data(std::size_t{256} * 1024, 'x');
            co_await out.write(data);
            throw std::runtime_error("application failed after data");
        }
    );
    app.get("/ok", [] { return h::text("after"); });
    app.get("/empty", [] { return h::text("", 204); });
    app.listen({"127.0.0.1", 0});
#ifdef PACE_HAS_HTTP3
    const auto root = test::certificates();
    app.certificate(root / "localhost.pem", root / "localhost-key.pem");
    app.listen_tls({"127.0.0.1", 0}, {.http3 = h::http3_listen_options{}});
#endif
    with_server(
        app,
        [&]([[maybe_unused]] io_context& io, std::span<const tcp::endpoint> bound) -> task<void>
        {
            const auto exercise = [&](auto& client) -> task<void>
            {
                const auto before = probe->completed;
                const auto errors = failures;
                bool reset = false;
                try
                {
                    (void)co_await client.request(get("localhost", "/interrupt"));
                }
                catch (const h::protocol_error&)
                {
                    reset = true;
                }
                require(reset, "a replacement followed the first response");
                co_await probe->wait_for_completion(before + 1);
                require(errors + 1 == failures && correct, "callback saw an uncommitted or repeated error");
                require(probe->last.outcome.aborted && probe->last.outcome.status == 200, "abandoned write");
                require(probe->last.response_body_bytes.value_or(0) > 0, "queued DATA missing");
                const auto sibling = co_await client.request(get("localhost", "/ok"));
                require(sibling.body == "after", "sibling did not survive");
                co_await probe->check(before + 2, 200, 0, 5);
                const auto empty = co_await client.request(get("localhost", "/empty"));
                require(empty.status == 204, "bodyless response");
                co_await probe->check(before + 3, 204, 0, 0);
                co_await client.close_gracefully();
            };
#ifdef PACE_HAS_HTTP2
            http2::connection two(co_await tcp::connect(bound[0]), "localhost");
            co_await exercise(two);
#endif
#ifdef PACE_HAS_HTTP3
            auto transport = co_await quic::connect(
                io,
                client_config({"h3"}),
                udp::endpoint{"127.0.0.1", bound[1].port},
                "localhost"
            );
            http3::connection three(std::move(transport), "localhost");
            co_await exercise(three);
#endif
        }
    );
    CHECK(probe->started == probe->completed);
}
#endif
