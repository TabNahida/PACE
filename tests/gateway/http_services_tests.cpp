#include <pace/gateway/services.hpp>
#include <pace/http1.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "gateway/content_hash.hpp"
#include "http/response_body_buffer.hpp"
#include "http/stream_exchange.hpp"
#include "http1/buffered_response.hpp"
#include "support/pace_test.hpp"

#include <atomic>
#include <barrier>
#include <fstream>
#include <thread>

#ifndef _WIN32
#include <sys/socket.h>
#endif
using namespace std::chrono_literals;
namespace g = pace::gateway;
namespace h = pace::http;
namespace h1 = pace::http1;
namespace fs = std::filesystem;

namespace
{
using pace::test::require;

// The body_writer layout from before the buffered response optimization.
struct body_writer_layout
{
    std::function<pace::task<void>(h::response, std::optional<std::size_t>)> start;
    std::function<pace::task<void>(std::string_view)> write;
    std::function<pace::task<h::tunnel>(std::optional<h::response>)> takeover;
    std::function<pace::task<void>(h::header_map)> finish;
    h::response_head_handler inform;
    std::shared_ptr<h::detail::datagram_inbox> datagrams;
    bool* datagram_protocol;
};

static_assert(sizeof(h::body_writer) == sizeof(body_writer_layout));
static_assert(alignof(h::body_writer) == alignof(body_writer_layout));

h::request request(std::string target, std::string method = "GET")
{
    return {
        .method = std::move(method),
        .target = std::move(target),
        .version = "HTTP/1.1",
        .headers = {{"Host", "example.test"}},
        .body = {}
    };
}

} // namespace

TEST_CASE("portable content hash matches xxHash XXH64 vectors")
{
    // Generated independently using upstream xxHash v0.8.3 XXH64(input, n, 0).
    // Exercise all tail lengths, block boundaries, unaligned and empty views.
    const std::pair<std::size_t, std::uint64_t> vectors[] = {
        {0, 0xef46db3751d8e999ULL},
        {1, 0xf592c0c7639c4cb6ULL},
        {3, 0x22c08528601d4f27ULL},
        {4, 0xfb1e5cf2f1ae4d95ULL},
        {7, 0x5613ac510496c04eULL},
        {8, 0x57cb2b7521f3e21aULL},
        {15, 0x90a9714eb00e8d29ULL},
        {16, 0xc6843cef99721174ULL},
        {31, 0xe4a0e629e519a4aeULL},
        {32, 0xcc6b8aaada790b2dULL},
        {33, 0x35ec49850475a832ULL},
        {63, 0xbf9f0ba3cf95b28aULL},
        {64, 0x155ccce4bf32befcULL},
        {65, 0xda5ee441a595cfb8ULL},
        {127, 0xf648961449461a69ULL},
        {255, 0x178ea4a7d2319abeULL},
        {4096, 0xdb2d21dfb1db5e57ULL},
        {8193, 0x9e399978dc9b16a7ULL}
    };
    std::string input(8194, '\0');
    for (std::size_t i = 0; i < 8193; ++i)
    {
        input[i + 1] = static_cast<char>(i * 37 + 11);
    }
    require(pace::gateway::content_hash({}) == vectors[0].second, "null empty hash");
    for (auto [size, expected] : vectors)
    {
        CAPTURE(size);
        require(
            pace::gateway::content_hash(std::string_view(input).substr(1, size)) == expected,
            "portable content hash"
        );
    }
}

TEST_CASE("HTTP/1 keeps large buffered bodies in their original storage")
{
    std::string small(h1::max_coalesced_response_body, 's');
    require(
        h1::take_large_response_body(small).empty() && small.size() == h1::max_coalesced_response_body,
        "small response can be coalesced"
    );
    std::string large(h1::max_coalesced_response_body + 1, 'x');
    const auto* storage = large.data();
    const auto split = h1::take_large_response_body(large);
    require(
        large.empty() && split.size() == h1::max_coalesced_response_body + 1 && split.data() == storage,
        "large response is sent from the original storage"
    );
}

TEST_CASE("HTTP/1 response buffers retain one small allocation after the write")
{
    h1::response_buffer first;
    first.bytes.assign(4096, 'a');
    const char* held = first.bytes.data();
    const char* returned;
    {
        h1::response_buffer second;
        second.bytes.assign(4096, 'b');
        returned = second.bytes.data();
        require(held != returned && first.bytes.front() == 'a', "concurrent writes own separate storage");
    }
    {
        h1::response_buffer next;
        require(next.bytes.empty() && next.bytes.data() == returned, "next write reuses the completed buffer");
        next.bytes.resize(h1::max_coalesced_response_body + 1);
    }
    h1::response_buffer small;
    require(small.bytes.capacity() <= h1::max_coalesced_response_body, "large writes leave no oversized spare");
}

TEST_CASE("HTTP/1 closes when a handler catches a buffered response write timeout")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::channel<bool> timed_out(io, 1);
            constexpr auto body_size = 8 * 1024 * 1024;
            h::router routes;
            routes.get(
                "/slow",
                [&](const h::request&, h::body_reader&, h::body_writer& writer) -> pace::task<void>
                {
                    const auto* send = h::stream_exchange::buffered_sender(writer);
                    require(send, "HTTP/1 buffered callback");
                    bool expired = false;
                    auto writing = send->send(h::text(std::string(body_size, 'x')));
                    try
                    {
                        co_await pace::with_deadline(pace::deadline::after(100ms), std::move(writing));
                    }
                    catch (const std::system_error& error)
                    {
                        expired = error.code() == std::errc::timed_out;
                    }
                    (void)timed_out.try_send(expired);
                }
            );
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto client = co_await pace::tcp::connect(listener.local_endpoint());
                    auto server = co_await listener.accept();
                    const int small_buffer = 4096;
                    require(
                        ::setsockopt(
                            server.native_handle(),
                            SOL_SOCKET,
                            SO_SNDBUF,
                            reinterpret_cast<const char*>(&small_buffer),
                            sizeof(small_buffer)
                        ) == 0,
                        "set small send buffer"
                    );
                    (void)group.spawn(h1::serve_connection(std::move(server), routes));
                    co_await pace::write(client, "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n");
                    const auto wait_for_timeout = [&]() -> pace::task<std::optional<bool>>
                    { co_return co_await timed_out.receive(); };
                    const auto expired = co_await pace::with_deadline(pace::deadline::after(2s), wait_for_timeout());
                    require(expired && *expired, "backpressure triggered the handler deadline");
                    // Read only after the handler has returned. A committed partial reply must end at EOF.
                    const auto drain = [&]() -> pace::task<std::size_t>
                    {
                        std::array<std::byte, 16384> buffer{};
                        std::size_t received = 0;
                        for (auto n = co_await client.read_some(buffer); n; n = co_await client.read_some(buffer))
                        {
                            received += n;
                        }
                        co_return received;
                    };
                    const auto received = co_await pace::with_deadline(pace::deadline::after(2s), drain());
                    require(received > 0 && received < body_size, "partial response reached EOF");
                }
            );
        }
    );
}

TEST_CASE("shared response cache bounds, eviction, snapshots and TTL")
{
    g::response_cache cache({.max_bytes = 16384, .max_entries = 8, .max_object_bytes = 2048, .ttl = 1s, .shards = 2});
    cache.put("one", h::text("snapshot"), 1s);
    auto pinned = cache.get("one");
    require(pinned && pinned->response->body == "snapshot", "cache insertion");
    std::vector<std::thread> threads;
    for (int n = 0; n < 4; ++n)
    {
        threads.emplace_back(
            [&, n]
            {
                for (int i = 0; i < 200; ++i)
                {
                    const auto key = std::to_string(n * 1000 + i);
                    cache.put(key, h::text(std::string(128, 'x')), 1s);
                    (void)cache.get(key);
                }
            }
        );
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    auto stats = cache.statistics();
    require(stats.bytes <= 16384 && stats.entries <= 8 && stats.evictions > 0, "bounded concurrent CLOCK eviction");
    cache.clear();
    require(cache.statistics().bytes == 0 && pinned->response->body == "snapshot", "snapshot survives clear/eviction");
    cache.put("ttl", h::text("short"), 1s);
    std::this_thread::sleep_for(1100ms);
    require(!cache.get("ttl"), "expired entries must not be served");
    cache.put("large", h::text(std::string(2049, 'x')), 1s);
    require(!cache.get("large"), "object size bound");
}

TEST_CASE("reactor-local cache copies follow replacement, clear, TTL and eviction")
{
    g::response_cache cache({.max_bytes = 16384, .max_entries = 8, .max_object_bytes = 2048, .ttl = 1s, .shards = 1});
    cache.put("hot", h::text("old"), 1s);
    std::barrier rendezvous(5);
    std::atomic<unsigned> failures{0};
    std::vector<std::thread> workers;
    for (int n = 0; n < 4; ++n)
    {
        workers.emplace_back(
            [&]
            {
                pace::run(
                    [&]() -> pace::task<void>
                    {
                        for (int i = 0; i < 100; ++i)
                        {
                            auto value = cache.get_copy("hot");
                            if (!value || value->response.body != "old")
                            {
                                ++failures;
                            }
                            if (value)
                            {
                                value->response.body = "private mutation";
                            }
                        }
                        rendezvous.arrive_and_wait(); // All readers have memoized the old value.
                        rendezvous.arrive_and_wait(); // Main thread replaces it.
                        for (int i = 0; i < 100; ++i)
                        {
                            auto value = cache.get_copy("hot");
                            if (!value || value->response.body != "new")
                            {
                                ++failures;
                            }
                        }
                        rendezvous.arrive_and_wait();
                        rendezvous.arrive_and_wait(); // Main thread clears the shared cache.
                        if (cache.get_copy("hot"))
                        {
                            ++failures;
                        }
                        co_return;
                    }
                );
            }
        );
    }
    rendezvous.arrive_and_wait();
    const bool live_statistics = cache.statistics().hits == 400;
    cache.put("hot", h::text("new"), 1s);
    rendezvous.arrive_and_wait();
    rendezvous.arrive_and_wait();
    cache.clear();
    rendezvous.arrive_and_wait();
    for (auto& worker : workers)
    {
        worker.join();
    }
    require(live_statistics, "live reader statistics");
    require(failures == 0, "cross-reactor replacement/clear and owned copies");
    require(cache.statistics().hits == 800 && cache.statistics().misses == 4, "retired reader statistics");
    std::barrier race_start(5);
    workers.clear();
    for (int n = 0; n < 4; ++n)
    {
        workers.emplace_back(
            [&]
            {
                pace::run(
                    [&]() -> pace::task<void>
                    {
                        race_start.arrive_and_wait();
                        for (int i = 0; i < 2000; ++i)
                        {
                            auto value = cache.get_copy("race");
                            if (value && value->response.body != std::string(1024, 'a')
                                && value->response.body != std::string(1024, 'b'))
                            {
                                ++failures;
                            }
                        }
                        co_return;
                    }
                );
            }
        );
    }
    race_start.arrive_and_wait();
    for (int i = 0; i < 1000; ++i)
    {
        cache.put("race", h::text(std::string(1024, i % 2 ? 'a' : 'b')), 1s);
        if (i % 3 == 0)
        {
            cache.clear();
        }
        (void)cache.statistics();
    }
    for (auto& worker : workers)
    {
        worker.join();
    }
    require(failures == 0, "concurrent mutation preserves immutable local snapshots");
    pace::run(
        [&]() -> pace::task<void>
        {
            cache.put("ttl", h::text("value"), 1s);
            require(cache.get_copy("ttl").has_value() && cache.get_copy("ttl").has_value(), "prime local TTL");
            co_await pace::sleep_for(1100ms);
            require(!cache.get_copy("ttl"), "local snapshot must respect TTL");
            cache.put("evicted", h::text("old"), 1s);
            require(cache.get_copy("evicted").has_value(), "prime local eviction");
            for (int i = 0; i < 100; ++i)
            {
                cache.put(std::to_string(i), h::text("other"), 1s);
            }
            require(!cache.get_copy("evicted"), "eviction must not resurrect local snapshot");
        }
    );
}

namespace
{
struct directory
{
    fs::path path = fs::temp_directory_path()
                    / ("pace-services-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    directory()
    {
        fs::create_directories(path / "sub");
    }

    ~directory()
    {
        std::error_code e;
        fs::remove_all(path, e);
    }

    void write(const std::string& name, std::string_view value)
    {
        std::ofstream out(path / name, std::ios::binary);
        out << value;
    }
};

pace::task<void> static_test(directory& dir)
{
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 30s, .shards = 1};
    g::static_files files("/assets", dir.path, options);
    auto first = co_await files(request("/assets/hello.txt?x=1"));
    require(
        first.status == 200 && first.body == "hello world" && first.content_type.starts_with("text/plain"),
        "static bytes/MIME/query"
    );
    auto head = co_await files(request("/assets/hello.txt", "HEAD"));
    require(head.body.size() == first.body.size(), "HEAD representation length retained");
    auto conditional = request("/assets/hello.txt");
    conditional.headers.push_back({"If-None-Match", "W/" + std::string(first.header("ETag"))});
    auto unchanged = co_await files(conditional);
    require(unchanged.status == 304 && unchanged.body.empty(), "weak conditional match");
    conditional.headers.back() = {"If-Modified-Since", std::string(first.header("Last-Modified"))};
    require((co_await files(conditional)).status == 304, "modification validator");
    auto range = request("/assets/hello.txt");
    range.headers.push_back({"Range", "bytes=1-4"});
    auto head_range = range;
    head_range.method = "HEAD";
    auto whole_head = co_await files(head_range);
    require(whole_head.status == 200 && whole_head.body.size() == 11, "HEAD ignores Range");
    auto slice = co_await files(range);
    require(
        slice.status == 206 && slice.body == "ello" && slice.header("Content-Range") == "bytes 1-4/11",
        "single range"
    );
    range.headers.back().value = "bytes=-5";
    require((co_await files(range)).body == "world", "suffix range");
    range.headers.back().value = "bytes=50-";
    require((co_await files(range)).status == 416, "unsatisfiable range");
    range.headers.push_back({"If-Range", "\"old\""});
    require((co_await files(range)).status == 200, "If-Range mismatch");
    require((co_await files(request("/assets/sub/"))).body == "index", "directory index");
    require((co_await files(request("/assets/hello.txt", "POST"))).status == 405, "static method restriction");
    for (const auto& target :
         {"/assets/../secret",
          "/assets/%2e%2e/secret",
          "/assets/%00",
          "/assets/%5csecret",
          "/assets/.env",
          "/assets/a:b",
          "/assets/%xx"})
    {
        require((co_await files(request(target))).status == 400, "unsafe path rejected");
    }
    auto missing = request("/assets/missing");
    missing.headers.push_back({"If-None-Match", "*"});
    require((co_await files(missing)).status == 404, "missing file must not become 304");
#ifndef _WIN32
    require((co_await files(request("/assets/link"))).status == 404, "symlink escape rejected");
    require(
        (co_await files(request("/assets/directory-link/hello.txt"))).status == 404,
        "intermediate symlink rejected"
    );
#endif
    dir.write("hello.txt", "updated");
    require((co_await files(request("/assets/hello.txt"))).body == "hello world", "explicit static TTL");
    files.clear_cache();
    require((co_await files(request("/assets/hello.txt"))).body == "updated", "explicit cache invalidation");
    g::static_files uncached("/", dir.path);
    auto before_edit = co_await uncached(request("/hello.txt"));
    const auto timestamp = fs::last_write_time(dir.path / "hello.txt");
    dir.write("hello.txt", "changed"); // Same size, same timestamp; validator must cover contents.
    fs::last_write_time(dir.path / "hello.txt", timestamp);
    auto after_edit = co_await uncached(request("/hello.txt"));
    require(before_edit.header("ETag") != after_edit.header("ETag"), "content validator sees same-size edits");
    require(before_edit.header("Last-Modified") == after_edit.header("Last-Modified"), "same mtime, same date");
    fs::last_write_time(dir.path / "hello.txt", timestamp - 48h);
    auto retimed = co_await uncached(request("/hello.txt"));
    require(retimed.header("Last-Modified") != after_edit.header("Last-Modified"), "mtime selects the date");
    require(retimed.header("ETag") == after_edit.header("ETag"), "mtime alone does not change the content tag");
    dir.write("hello.txt", "updated");
    g::static_files_options tiny;
    tiny.max_file_bytes = 2;
    g::static_files limited("/", dir.path, tiny);
    require((co_await limited(request("/hello.txt"))).status == 413, "file allocation bound");
    h1::app app;
    app.mount("/assets", dir.path).mount("/", dir.path).get("/assets/hello.txt", [] { return h::text("exact"); });
    auto snapshot = app.routes();
    app.get("/new", [] { return h::text("new"); });
    require((co_await snapshot(request("/assets/hello.txt"))).body == "exact", "exact route wins");
    require((co_await snapshot(request("/assets/sub"))).body == "index", "longest segment mount");
    require((co_await snapshot(request("/new"))).status == 404, "route snapshot lifetime");
    auto temporary = g::static_files("/", dir.path)(request("/hello.txt"));
    require((co_await std::move(temporary)).body == "updated", "lazy task owns service");
}

struct upstream
{
    std::string id;
    unsigned calls = 0;
    unsigned connections = 0;

    pace::task<h::response> handle(h::request req)
    {
        ++calls;
        if (req.target == "/slow")
        {
            co_await pace::sleep_for(200ms);
        }
        auto res = h::text(id + " " + req.target + " " + req.body);
        res.headers = {{"Cache-Control", "public, max-age=30"}};
        if (req.target == "/aged")
        {
            res.headers.push_back({"Age", "10"});
        }
        if (req.target == "/large")
        {
            res.body.assign(h1::max_coalesced_response_body + 1, 'x');
        }
        if (req.target == "/stale")
        {
            res.headers.push_back({"Age", "60"});
        }
        if (req.target == "/private")
        {
            res.headers = {{"Cache-Control", "private"}};
        }
        if (req.target == "/cookie")
        {
            res.headers.push_back({"Set-Cookie", "session=1"});
        }
        if (req.target == "/vary")
        {
            res.headers.push_back({"Vary", "Accept-Language"});
        }
        if (req.target == "/early")
        {
            res.body = std::string(req.header("Early-Data"));
        }
        if (req.target == "/headers")
        {
            require(req.header("Connection") == "keep-alive", "upstream keep-alive");
            require(
                req.header("X-Remove").empty() && req.header("Forwarded").empty()
                    && req.header("X-Forwarded-For").empty(),
                "proxy strips untrusted/hop headers"
            );
            require(req.header("Host") != "example.test", "upstream authority replaced");
        }
        co_return res;
    }
};

pace::task<void> accept_upstream(pace::tcp::listener& listener, upstream& state)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            try
            {
                for (;;)
                {
                    auto socket = co_await listener.accept();
                    ++state.connections;
                    (void)group.spawn(
                        h1::serve_connection(
                            std::move(socket),
                            [&](h::request req) { return state.handle(std::move(req)); }
                        )
                    );
                }
            }
            catch (const std::system_error& e)
            {
                if (e.code() != std::errc::operation_canceled)
                {
                    throw;
                }
            }
        }
    );
}

std::string url(const pace::tcp::listener& listener)
{
    return "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port);
}

pace::task<void> proxy_test(
    pace::io_context& io,
    pace::tcp::listener& a,
    pace::tcp::listener& b,
    upstream& first,
    upstream& second
)
{
    g::reverse_proxy proxy("/api", {url(a), url(b)});
    require((co_await proxy(request("/api/one?q=1"))).body == "a /one?q=1 ", "proxy prefix/query/round robin first");
    require((co_await proxy(request("/api/two"))).body == "b /two ", "round robin second");
    auto post = request("/api/echo", "POST");
    post.body = "body";
    require((co_await proxy(post)).body == "a /echo body", "proxy method/body");
    require(first.connections == 1 && second.connections == 1, "worker-local connection reuse");
    g::reverse_proxy nested("/mount", {url(a) + "/base/"});
    require((co_await nested(request("/mount?q=1"))).body == "a /base/?q=1 ", "query at the exact mount");
    require((co_await nested(request("/mount//path"))).body == "a /base//path ", "preserve repeated slashes");
    auto headers = request("/api/headers");
    headers.headers.push_back({"Connection", "keep-alive, X-Remove"});
    headers.headers.push_back({"X-Remove", "secret"});
    headers.headers.push_back({"Forwarded", "spoofed"});
    headers.headers.push_back({"X-Forwarded-For", "spoofed"});
    require((co_await proxy(headers)).status == 200, "forwarded header sanitization");
    auto early = request("/api/early");
    early.early_data = true;
    require((co_await proxy(early)).body == "1", "proxy marks early TLS requests");
    early.early_data = false;
    early.headers.push_back({"Connection", "Early-Data"});
    early.headers.push_back({"Early-Data", "1"});
    require((co_await proxy(early)).body == "1", "intermediate proxies preserve Early-Data");
    g::reverse_proxy_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 16, .ttl = 30s, .shards = 1};
    g::reverse_proxy cached("/", {url(a)}, options);
    const auto before = first.calls;
    auto r = co_await cached(request("/cached"));
    require(
        (co_await cached(request("/cached"))).body == r.body && first.calls == before + 1,
        "public proxy cache hit"
    );
    auto other_host = request("/cached");
    other_host.headers.front().value = "another.test";
    (void)co_await cached(other_host);
    require(first.calls == before + 2, "cache separates downstream hosts");
    cached.clear_cache();
    (void)co_await cached(request("/cached"));
    require(first.calls == before + 3, "explicit proxy invalidation");
    (void)co_await cached(request("/aged"));
    auto aged = co_await cached(request("/aged"));
    require(
        !aged.header("Age").empty() && std::stoul(std::string(aged.header("Age"))) >= 10,
        "cache preserves upstream Age"
    );
    const auto authenticated_before = first.calls;
    auto auth = request("/cached");
    auth.headers.push_back({"Authorization", "Bearer private"});
    (void)co_await cached(auth);
    require(first.calls == authenticated_before + 1, "authorization cache bypass");
    for (const auto& path : {"/private", "/cookie", "/vary", "/stale"})
    {
        const auto n = first.calls;
        (void)co_await cached(request(path));
        (void)co_await cached(request(path));
        require(first.calls == n + 2, "private/cookie/vary response must not enter shared cache");
    }
    auto upgrade = request("/");
    upgrade.headers.push_back({"Upgrade", "websocket"});
    require((co_await cached(upgrade)).status == 501, "no accidental websocket upgrade");
    g::reverse_proxy_options slow;
    slow.timeout = 10ms;
    slow.fail_timeout = 1s;
    g::reverse_proxy timeout("/", {url(a)}, slow);
    require((co_await timeout(request("/slow"))).status == 504, "upstream deadline");
    require((co_await timeout(request("/next"))).status == 503, "passive failure cooldown");
    g::reverse_proxy_options least;
    least.balance = g::load_balance::least_connections;
    least.max_connections = 1;
    least.max_idle_connections = 1;
    g::reverse_proxy balanced("/", {url(a), url(b)}, least);
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto long_request = group.spawn(balanced(request("/slow")));
            co_await pace::sleep_for(10ms);
            auto quick = co_await balanced(request("/fast"));
            require(quick.body == "b /fast ", "least-connections bypasses busy upstream");
            require((co_await std::move(long_request)).status == 200, "active request lifecycle");
        }
    );
    g::reverse_proxy bound("/", {url(a)}, least);
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto long_request = group.spawn(bound(request("/slow")));
            co_await pace::sleep_for(10ms);
            require((co_await bound(request("/fast"))).status == 503, "per-upstream admission limit");
            (void)co_await std::move(long_request);
        }
    );
    {
        // The HTTP/1 adapter can accept the final buffered reply in one operation.
        const auto route = proxy.as_handler();
        auto request = ::request("/api/wire");
        const auto* stream = h::detail::select_stream(route, request);
        require(stream, "reverse proxy stream handler");
        const h::header_map trailers;
        auto reader =
            h::detail::body_access::reader([]() -> pace::task<std::string> { co_return std::string{}; }, trailers);
        unsigned writes = 0;
        auto start = [&](h::response reply, std::optional<std::size_t> size, bool buffered) -> pace::task<void>
        {
            ++writes;
            require(
                buffered && size == 8 && reply.status == 200 && reply.body.size() == 8 && !reply.chunked
                    && reply.trailers.empty(),
                "complete buffered proxy reply"
            );
            co_return;
        };
        auto writer = h::detail::body_access::writer(
            h::buffered_response_start{start},
            [](std::string_view) -> pace::task<void>
            {
                throw std::logic_error("buffered reply sent a separate body");
                co_return;
            }
        );
        co_await (*stream)(std::move(request), reader, writer);
        require(writes == 1, "one buffered send");
    }
    // HEAD must preserve the upstream representation size without leaking body
    // bytes into the next response on the downstream persistent connection.
    pace::tcp::listener gateway(io, {"127.0.0.1", 0});
    const auto route = proxy.as_handler();
    h::router wrapped;
    const auto finish = [&](h::request req, h::body_reader& reader, h::body_writer& writer) -> pace::task<void>
    {
        const auto* handle = h::detail::select_stream(route, req);
        require(handle, "reverse proxy stream handler");
        co_await (*handle)(std::move(req), reader, writer);
        co_await writer.finish();
        bool repeated = false;
        try
        {
            co_await writer.finish();
        }
        catch (const std::logic_error&)
        {
            repeated = true;
        }
        require(repeated, "second explicit finish rejected");
    };
    wrapped.get("/api/wire", finish);
    wrapped.get("/api/large", finish);
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(h1::serve(gateway, wrapped));
            auto socket = co_await pace::tcp::connect(gateway.local_endpoint());
            h1::connection client(std::move(socket));
            auto head = co_await client.request(request("/api/wire", "HEAD"));
            require(head.body.empty() && head.header("Content-Length") == "8", "proxied HEAD wire length");
            auto get = co_await client.request(request("/api/wire"));
            require(get.status == 200 && get.body.size() == 8, "HEAD must not corrupt next response");
            auto large = co_await client.request(request("/api/large"));
            require(large.body == std::string(h1::max_coalesced_response_body + 1, 'x'), "split response bytes");
            require(client.is_open(), "middleware finish preserves the persistent connection");
            client.close();
            gateway.close();
        }
    );
    g::reverse_proxy scoped("/", {url(a)});
    bool expired = false;
    try
    {
        (void)co_await pace::with_deadline(pace::deadline::after(10ms), scoped(request("/slow")));
    }
    catch (const std::system_error& e)
    {
        expired = e.code() == std::errc::timed_out;
    }
    require(
        expired && (co_await scoped(request("/fast"))).status == 200,
        "parent deadline must propagate without marking upstream unhealthy"
    );
    io.stop();
}
} // namespace

TEST_CASE("reverse proxy strips connection-nominated Content-Type from the response and cache")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .ttl = 30s, .shards = 1};
            g::reverse_proxy proxy("/", {url(origin)}, options);
            const auto serve_origin = [&]() -> pace::task<void>
            {
                auto socket = co_await origin.accept();
                std::array<char, 4096> bytes{};
                std::string input;
                while (input.find("\r\n\r\n") == std::string::npos)
                {
                    const auto n = co_await socket.read_some(pace::as_writable_bytes(bytes));
                    require(n && input.size() < bytes.size(), "complete origin request head");
                    input.append(bytes.data(), n);
                }
                co_await pace::write(
                    socket,
                    "HTTP/1.1 200 OK\r\n"
                    "Connection: keep-alive, CoNtEnT-TyPe, X-Origin-Only\r\n"
                    "Content-Type: application/octet-stream\r\nX-Origin-Only: private\r\n"
                    "Cache-Control: public, max-age=30\r\nContent-Length: 2\r\n\r\nok"
                );
                origin.close();
            };
            const auto check = [](const h::response& reply)
            {
                require(
                    reply.status == 200 && reply.body == "ok",
                    "origin response: " + std::to_string(reply.status) + " " + reply.body
                );
                require(reply.content_type.empty(), "proxy retained the content type: " + reply.content_type);
                require(
                    reply.header("Content-Type").empty() && reply.header("X-Origin-Only").empty(),
                    "proxy retained connection-nominated headers"
                );
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_origin());
                    (void)group.spawn(h1::serve(gateway, proxy));
                    h1::connection client(co_await pace::tcp::connect(gateway.local_endpoint()));
                    check(co_await client.request(request("/")));
                    check(co_await proxy(request("/")));
                    client.close();
                    gateway.close();
                }
            );
        }
    );
}

TEST_CASE("uncached HTTP/1 forwarding applies late Connection nominations in both directions")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy proxy("/", {url(origin)});
            const auto serve_origin = [&]() -> pace::task<void>
            {
                auto socket = co_await origin.accept();
                for (const auto fields : {0, 12})
                {
                    std::array<char, 4096> block{};
                    std::string input;
                    while (input.find("\r\n\r\n") == std::string::npos)
                    {
                        const auto n = co_await socket.read_some(pace::as_writable_bytes(block));
                        require(n > 0 && input.size() < block.size(), "upstream received the complete head");
                        input.append(block.data(), n);
                    }
                    require(
                        input.find("private-request") == std::string::npos
                            && input.find("X-End: keep") != std::string::npos,
                        "request forwarding kept only end-to-end fields"
                    );
                    std::string head =
                        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Type: text/plain\r\nX-Private: secret\r\n";
                    for (int i = 0; i < fields; ++i)
                    {
                        head.append("X-Keep: yes\r\n");
                    }
                    head.append("Connection: X-Private, CONTENT-type\r\n\r");
                    co_await pace::write(socket, head);
                    co_await socket.context().yield();
                    co_await pace::write(socket, std::string("\nA\0B", 4));
                }
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_origin());
                    (void)group.spawn(h1::serve(gateway, proxy));
                    auto client = co_await pace::tcp::connect(gateway.local_endpoint());
                    for (const auto fields : {0, 12})
                    {
                        co_await pace::write(
                            client,
                            "GET / HTTP/1.1\r\nHost: local\r\nX-Secret: private-request\r\n"
                            "X-End: keep\r\nConnection: keep-alive, X-Secret\r\n\r\n"
                        );
                        std::string wire;
                        std::array<char, 4096> block{};
                        std::size_t end;
                        do
                        {
                            const auto n = co_await client.read_some(pace::as_writable_bytes(block));
                            require(n > 0 && wire.size() < block.size(), "complete downstream reply");
                            wire.append(block.data(), n);
                            end = wire.find("\r\n\r\n");
                        } while (end == std::string::npos || wire.size() < end + 7);
                        require(
                            wire.starts_with("HTTP/1.1 200") && wire.find("X-Private") == wire.npos
                                && wire.find("Content-Type") == wire.npos,
                            "discarded late-nominated fields"
                        );
                        require((wire.find("X-Keep: yes") != wire.npos) == (fields != 0), "end-to-end fields survived");
                        require(std::string_view(wire).substr(end + 4) == std::string_view("A\0B", 3), "binary body");
                    }
                    client.close();
                    gateway.close();
                }
            );
        }
    );
}

TEST_CASE("cancelling an HTTP/1 proxy exchange closes the active upstream socket")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy proxy("/", {url(origin)});
            auto client = co_await pace::tcp::connect(gateway.local_endpoint());
            auto downstream = co_await gateway.accept();
            pace::cancellation_source stop;
            bool cancelled = false;
            const auto serving = [&]() -> pace::task<void>
            {
                try
                {
                    co_await pace::with_cancellation(stop.token(), h1::serve_connection(std::move(downstream), proxy));
                }
                catch (const std::system_error& error)
                {
                    if (error.code() != std::errc::operation_canceled)
                    {
                        throw;
                    }
                    cancelled = true;
                }
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serving());
                    co_await pace::write(client, "GET / HTTP/1.1\r\nHost: local\r\n\r\n");
                    auto upstream = co_await origin.accept();
                    std::array<char, 512> block{};
                    std::string wire;
                    while (wire.find("\r\n\r\n") == wire.npos)
                    {
                        const auto n = co_await upstream.read_some(pace::as_writable_bytes(block));
                        require(n && wire.size() < block.size(), "forwarded request arrived");
                        wire.append(block.data(), n);
                    }
                    stop.request_cancellation();
                    const auto until = pace::deadline::after(2s);
                    require(
                        co_await pace::with_deadline(until, upstream.read_some(pace::as_writable_bytes(block))) == 0,
                        "cancelled upstream reached EOF"
                    );
                    require(
                        co_await pace::with_deadline(until, client.read_some(pace::as_writable_bytes(block))) == 0,
                        "downstream closed without a replacement response"
                    );
                }
            );
            require(cancelled, "connection preserved the caller's cancellation reason");
        }
    );
}

TEST_CASE("an uncached proxy times out an incomplete pooled reply without forwarding its fields")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy proxy("/", {url(origin)}, {.timeout = 150ms, .fail_timeout = 0ms});
            const auto serve_origin = [&]() -> pace::task<void>
            {
                auto socket = co_await origin.accept();
                std::array<char, 512> block{};
                for (bool partial : {false, true})
                {
                    std::string wire;
                    while (wire.find("\r\n\r\n") == wire.npos)
                    {
                        const auto n = co_await socket.read_some(pace::as_writable_bytes(block));
                        require(n && wire.size() < block.size(), "pooled request arrived");
                        wire.append(block.data(), n);
                    }
                    co_await pace::write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nX-Origin: yes\r\n\r\na");
                    if (!partial)
                    {
                        co_await pace::write(socket, "b");
                    }
                }
                require(co_await socket.read_some(pace::as_writable_bytes(block)) == 0, "deadline closed the upstream");
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve_origin());
                    (void)group.spawn(h1::serve(gateway, proxy));
                    h1::connection client(co_await pace::tcp::connect(gateway.local_endpoint()));
                    const auto good = co_await client.request(request("/"));
                    require(good.body == "ab" && good.header("X-Origin") == "yes", "initial complete reply");
                    co_await pace::sleep_for(175ms);
                    const auto timeout = co_await client.request(request("/"));
                    require(
                        timeout.status == 504 && timeout.header("X-Origin").empty(),
                        "no fields from the partial reply"
                    );
                    client.close();
                    gateway.close();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy answers a fresh cache hit buffered, with the same response, and counts one hit")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            unsigned calls = 0;
            const auto handle_origin = [&](h::request req) -> h::response
            {
                ++calls;
                auto reply = h::text("body of " + req.target);
                reply.headers = {{"Cache-Control", "public, max-age=30"}, {"X-Origin", "1"}};
                if (req.target == "/trailers")
                {
                    reply.trailers = {{"X-Checksum", "1"}};
                    reply.chunked = true;
                }
                return reply;
            };
            g::reverse_proxy_options options;
            options.cache = {.max_bytes = 65536, .ttl = 30s, .shards = 1};
            g::reverse_proxy proxy("/", {url(origin)}, options);
            const auto route = proxy.as_handler();
            const auto without_age = [](h::response reply)
            {
                reply.headers.erase_if([](const h::header_field& field) { return field.name == "Age"; });
                return reply;
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(h1::serve(origin, handle_origin));
                    (void)group.spawn(h1::serve(gateway, proxy));
                    require(h::detail::select_stream(route, request("/hit")), "a miss streams");
                    h1::connection client(co_await pace::tcp::connect(gateway.local_endpoint()));
                    auto missed = co_await client.request(request("/hit"));
                    require(!h::detail::select_stream(route, request("/hit")), "a fresh hit is read buffered");
                    auto hit = co_await client.request(request("/hit"));
                    require(calls == 1 && hit.status == 200 && hit.body == "body of /hit", "cache hit");
                    require(!hit.header("Age").empty() && hit.header("X-Origin") == "1", "hit keeps Age and fields");
                    const auto first = without_age(std::move(missed));
                    const auto second = without_age(std::move(hit));
                    require(
                        first.headers.size() == second.headers.size()
                            && std::equal(
                                first.headers.begin(),
                                first.headers.end(),
                                second.headers.begin(),
                                [](const auto& a, const auto& b) { return a.name == b.name && a.value == b.value; }
                            )
                            && first.content_type == second.content_type,
                        "the buffered hit and the streamed miss carry the same fields"
                    );
                    const auto statistics = proxy.cache_statistics();
                    require(statistics.hits == 1 && statistics.misses == 1, "the head check counts no hit or miss");

                    // Requests that a hit cannot answer, or that carry a body, still stream.
                    auto head = request("/hit", "HEAD");
                    auto with_body = request("/hit");
                    with_body.headers.push_back({"Content-Length", "0"});
                    auto conditional = request("/hit");
                    conditional.headers.push_back({"If-None-Match", "\"x\""});
                    auto multiplexed = request("/hit");
                    multiplexed.version = "HTTP/2";
                    for (const auto* streamed : {&head, &with_body, &conditional, &multiplexed})
                    {
                        require(h::detail::select_stream(route, *streamed), "only body-less HTTP/1 GET hits buffer");
                    }

                    // An entry with trailers keeps the streamed path.
                    auto first_trailers = co_await client.request(request("/trailers"));
                    require(
                        first_trailers.status == 200 && first_trailers.trailers.get("X-Checksum") == "1",
                        "miss with trailers: " + std::to_string(first_trailers.status)
                    );
                    require(h::detail::select_stream(route, request("/trailers")), "a hit with trailers streams");
                    auto trailers = co_await client.request(request("/trailers"));
                    require(
                        trailers.body == "body of /trailers" && trailers.trailers.get("X-Checksum") == "1",
                        "hit with trailers"
                    );

                    // HTTP/1.0 hits are answered buffered with a length.
                    auto old = request("/hit");
                    old.version = "HTTP/1.0";
                    require(!h::detail::select_stream(route, old), "an HTTP/1.0 hit is read buffered");
                    client.close();
                    origin.close();
                    gateway.close();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy defaults bound tunnels and idle streams, and reject non-positive limits")
{
    using namespace std::chrono_literals;
    const g::reverse_proxy_options defaults;
    CHECK(defaults.max_tunnels == 32);
    CHECK(defaults.tunnel_idle_timeout == std::optional<std::chrono::milliseconds>(5min));
    CHECK(defaults.stream_idle_timeout == std::optional<std::chrono::milliseconds>(60s));
    CHECK_FALSE(defaults.tunnel_timeout);
    CHECK_FALSE(defaults.stream_timeout);
    CHECK(defaults.idle_timeout == 30s);
    const std::vector<std::string> upstreams{"http://127.0.0.1:1"};
    CHECK_THROWS_AS(g::reverse_proxy("/", upstreams, {.tunnel_idle_timeout = 0ms}), std::invalid_argument);
    CHECK_THROWS_AS(g::reverse_proxy("/", upstreams, {.stream_timeout = -1ms}), std::invalid_argument);
    CHECK_NOTHROW(g::reverse_proxy("/", upstreams, {.stream_idle_timeout = std::nullopt, .tunnel_idle_timeout = {}}));
}

TEST_CASE("static files, mounts and service lifetime")
{
    directory dir;
    dir.write("hello.txt", "hello world");
    dir.write("sub/index.html", "index");
    dir.write(".env", "private");
#ifndef _WIN32
    fs::create_symlink("/etc/passwd", dir.path / "link");
    fs::create_directory_symlink(dir.path, dir.path / "directory-link");
#endif
    pace::run([&] { return static_test(dir); });
    pace::task<h::response> retained;
    pace::run(
        [&]() -> pace::task<void>
        {
            g::static_files temporary("/", dir.path);
            retained = temporary(request("/hello.txt"));
            co_return;
        }
    );
    require(
        pace::run(std::move(retained)).body == "updated",
        "local task ownership survives service/context destruction"
    );
}

TEST_CASE("a static file edit during a backpressured response preserves the content ETag")
{
    directory dir;
    const std::string original(2 * 1024 * 1024, 'a');
    const std::string replacement(original.size(), 'b');
    dir.write("large.bin", original);
    pace::run(
        [&]() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            g::static_files files("/", dir.path);
            const auto before = co_await files(request("/large.bin"));
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    pace::tcp::stream client(listener.context(), pace::address_family::ipv4);
                    const int receive_size = 32768;
                    require(
                        ::setsockopt(
                            client.native_handle(),
                            SOL_SOCKET,
                            SO_RCVBUF,
                            reinterpret_cast<const char*>(&receive_size),
                            sizeof(receive_size)
                        ) == 0,
                        "bound the client receive window before the handshake"
                    );
                    co_await client.connect(listener.local_endpoint());
                    auto server = co_await listener.accept();
                    const int small = 4096;
                    require(
                        ::setsockopt(
                            server.native_handle(),
                            SOL_SOCKET,
                            SO_SNDBUF,
                            reinterpret_cast<const char*>(&small),
                            sizeof(small)
                        ) == 0,
                        "bound the socket send queue"
                    );
                    (void)group.spawn(h1::serve_connection(std::move(server), files));
                    co_await pace::write(client, "GET /large.bin HTTP/1.1\r\nHost: local\r\nConnection: close\r\n\r\n");
                    std::array<char, 8192> block{};
                    std::string wire;
                    while (wire.find("\r\n\r\n") == std::string::npos)
                    {
                        const auto n = co_await client.read_some(pace::as_writable_bytes(block));
                        require(n > 0, "static head arrived");
                        wire.append(block.data(), n);
                    }
                    dir.write("large.bin", replacement);
                    for (auto n = co_await client.read_some(pace::as_writable_bytes(block)); n;
                         n = co_await client.read_some(pace::as_writable_bytes(block)))
                    {
                        wire.append(block.data(), n);
                    }
                    const auto end = wire.find("\r\n\r\n");
                    require(
                        wire.substr(0, end).find("ETag: " + std::string(before.header("ETag"))) != std::string::npos,
                        "head identifies the original bytes"
                    );
                    require(
                        std::string_view(wire).substr(end + 4) == original,
                        "complete original body across partial writes"
                    );
                    const auto after = co_await files(request("/large.bin"));
                    require(
                        after.body == replacement && after.header("ETag") != before.header("ETag"),
                        "next request sees the edit"
                    );
                }
            );
        }
    );
}

TEST_CASE("HTTP response body storage reuses a bounded allocation only after release")
{
    std::string previous;
    h::response_body_buffer::acquire(previous, 64);
    std::string completed(4096, 'a');
    auto* storage = completed.data();
    h::response_body_buffer::release(completed);
    std::string first;
    h::response_body_buffer::acquire(first, 4096);
    require(first.empty() && first.data() == storage, "a producer borrows the empty allocation");
    first.assign(4096, 'b');
    std::string second;
    h::response_body_buffer::acquire(second, 4096);
    second.assign(4096, 'c');
    require(first.data() != second.data() && first.front() == 'b', "in-flight bodies do not alias");
    std::string large(h::response_body_buffer::maximum + 1, 'x');
    h::response_body_buffer::release(large);
    require(!large.empty(), "oversized allocation stays with the caller");
}

TEST_CASE("reverse proxy pooling, caching, balancing and deadlines")
{
    pace::io_context io;
    pace::tcp::listener a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
    upstream first{"a"}, second{"b"};
    io.spawn(accept_upstream(a, first));
    io.spawn(accept_upstream(b, second));
    io.spawn(proxy_test(io, a, b, first, second));
    io.run();
}
