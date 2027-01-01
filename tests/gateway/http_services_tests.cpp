#include <pace/gateway/services.hpp>
#include <pace/http1.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "gateway/content_hash.hpp"
#include "http/proxy_route.hpp"
#include "http/response_body_buffer.hpp"
#include "http/stream_exchange.hpp"
#include "http1/buffered_response.hpp"
#include "http1/forwarded_head.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <fstream>
#include <functional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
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

TEST_CASE("HTTP/1 partial writes count only the body bytes accepted within each chunk")
{
    h::detail::proxy_observation observation;
    auto* progress = observation.segment(90, 0);
    *progress += 90;
    progress = observation.segment(3, 5);
    *progress += 10; // 5 CRLF, five payload bytes, CRLF
    progress = observation.segment(3, 8);
    *progress += 5; // The write stopped two bytes into the next payload.
    observation.settle_body();
    require(observation.transfer.bytes_sent == 105, "include framing in the wire count");
    require(observation.transfer.body_bytes_sent == 7, "exclude framing and the unsent suffix");

    h::detail::proxy_observation partial;
    *partial.segment(90, 1024) += 40;
    partial.settle_body();
    require(partial.transfer.body_bytes_sent == 0, "partial head has no payload");
}

TEST_CASE("HTTP/1 keeps a coalesced response private until the exchange succeeds")
{
    std::string wire;
    h1::forwarded_head fields(wire);
    fields.begin();
    fields.append("X-Origin", "first");
    std::string body(1024, '\0');
    require(fields.try_append_body(body), "coalesce a complete small response");
    constexpr std::string_view error = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
    require(!fields.inline_length() && fields.finish(error) == error, "do not expose the rejected response");

    fields.begin();
    require(!fields.try_append_body({}) && !fields.try_append_body(std::string(2049, 'x')), "buffer bounds");
    fields.append("X-Origin", "second");
    require(fields.try_append_body(body), "reuse the wire buffer");
    body.assign(1024, 'x');
    fields.accepted = true;
    require(fields.inline_length() == 1024, "preserve the original length");
    const auto bytes = fields.finish("HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n");
    require(
        bytes == "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\nX-Origin: second\r\n\r\n" + std::string(1024, '\0'),
        "the downstream buffer owns the binary body"
    );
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
          "/assets/%xx",
          // Not UTF-8: a lone byte, an overlong slash, a surrogate, a truncated sequence and a value past U+10FFFF.
          "/assets/%ff",
          "/assets/%c0%af",
          "/assets/%ed%a0%80",
          "/assets/sub/%e2%82",
          "/assets/%f4%90%80%80"})
    {
        require((co_await files(request(target))).status == 400, "unsafe path rejected");
    }
    require((co_await files(request("/assets/%C3%A9t%C3%A9.txt"))).body == "summer", "UTF-8 file name");
#ifdef _WIN32
    // An 8.3 short name reaches a dotfile under a name that has no leading dot. Volumes can turn short names off;
    // then there is no alias to test.
    for (const auto* hidden : {".git", ".htaccess"})
    {
        std::wstring alias(MAX_PATH, L'\0');
        const auto length =
            GetShortPathNameW((dir.path / hidden).c_str(), alias.data(), static_cast<DWORD>(alias.size()));
        require(length < alias.size(), "short path fits");
        alias.resize(length);
        alias.erase(0, alias.find_last_of(L'\\') + 1);
        std::string name;
        for (const auto c : alias)
        {
            name.push_back(static_cast<char>(c));
        }
        if (name.empty() || name.front() == '.')
        {
            continue;
        }
        const auto target = "/assets/" + name + (name.starts_with("GIT") ? "/config" : "");
        require((co_await files(request(target))).status == 404, "short name of a dotfile stays hidden");
        g::static_files_options open_options;
        open_options.allow_dotfiles = true;
        g::static_files open_files("/assets", dir.path, open_options);
        require((co_await open_files(request(target))).body == "private", "short name served with dotfiles allowed");
    }
#endif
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
    // The file is there and the request is fine: the limit is the server's, so the answer is 500, not 413.
    const auto oversized = co_await limited(request("/hello.txt"));
    require(oversized.status == 500 && oversized.body.find("size limit") != std::string::npos, "file size bound");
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
    auto fixed_options = options;
    fixed_options.upstream_authority = "backend.example:8080";
    g::reverse_proxy fixed("/", {url(a)}, fixed_options);
    const auto before_fixed = first.calls;
    (void)co_await fixed(request("/cached"));
    (void)co_await fixed(other_host);
    (void)co_await fixed(other_host);
    require(first.calls == before_fixed + 2, "fixed upstream authority preserves downstream cache partitioning");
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
    // The same budget must allow a fresh connection for /next after /slow (200 ms) times out.
    slow.timeout = 60ms;
    slow.fail_timeout = 1s;
    g::reverse_proxy timeout("/", {url(a)}, slow);
    require((co_await timeout(request("/slow"))).status == 504, "upstream deadline");
    const auto next = co_await timeout(request("/next"));
    require(
        next.status == 200 && next.body == "a /next ",
        "one timeout keeps the upstream in rotation, got " + std::to_string(next.status) + " " + next.body
    );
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

TEST_CASE("Dynamic router preserves direct HTTP/1 proxy selection across nested replacements")
{
    h::router inner({.dynamic = true}), outer({.dynamic = true});
    inner.update([](h::router& r) { r.mount("/", g::reverse_proxy("/", {"http://127.0.0.1"})); });
    outer.update([&](h::router& r) { r.mount("/", inner); });
    h1::app app;
    app.mount_routes("/", outer);
    auto root = h::make_handler(app.routes());
    auto head = request("/test");
    auto* selected = h::detail::select_stream(root, head);
    REQUIRE(selected);
    CHECK(selected->target<h::proxy_route>() != nullptr);
    inner.publish({});
    outer.publish({});
    CHECK(h::detail::select_stream(root, request("/test")) == nullptr);
    CHECK(h::detail::select_stream(root, head) == selected);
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
    CHECK(defaults.relay_threshold == 0);
    CHECK(defaults.relay_window == 65536);
    const std::vector<std::string> upstreams{"http://127.0.0.1:1"};
    CHECK_THROWS_AS(g::reverse_proxy("/", upstreams, {.relay_window = 0}), std::invalid_argument);
    CHECK_THROWS_AS(g::reverse_proxy("/", upstreams, {.relay_window = 262145}), std::invalid_argument);
    CHECK_NOTHROW(g::reverse_proxy("/", upstreams, {.relay_window = 1}));
    CHECK_NOTHROW(g::reverse_proxy("/", upstreams, {.relay_threshold = 131072, .relay_window = 262144}));
    CHECK_THROWS_AS(g::reverse_proxy("/", upstreams, {.tunnel_idle_timeout = 0ms}), std::invalid_argument);
    CHECK_THROWS_AS(g::reverse_proxy("/", upstreams, {.stream_timeout = -1ms}), std::invalid_argument);
    CHECK_NOTHROW(g::reverse_proxy("/", upstreams, {.stream_idle_timeout = std::nullopt, .tunnel_idle_timeout = {}}));
}

TEST_CASE("static files borrow a request synchronously and share the lazy service's cache")
{
    directory dir;
    dir.write("sub/hello.txt", "hello world");
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 30s, .shards = 1};
    options.share_cached_body = true;
    g::static_files files("/assets", dir.path, options);

    auto incoming = request("/assets/sub/hel%6Co.txt?name=unchanged");
    incoming.body = "kept";
    const auto fresh = files.serve(incoming);
    CHECK(fresh.status == 200);
    CHECK(fresh.body_view() == "hello world");
    CHECK(incoming.target == "/assets/sub/hel%6Co.txt?name=unchanged");
    CHECK(incoming.body == "kept");
    CHECK(files.serve(request("/assets/sub/%2e%2e/hello.txt")).status == 400);
    CHECK(files.serve(request("/other/sub/hello.txt")).status == 404);
    CHECK(files.serve(request(incoming.target, "POST")).status == 405);

    const auto handler = h::make_handler(files);
    REQUIRE(h::detail::handler_access::get(handler)->call_sync != nullptr);
    pace::run(
        [&]() -> pace::task<void>
        {
            const auto lazy = co_await files(request("/assets/sub/hello.txt"));
            const auto mounted = co_await handler(incoming);
            require(lazy.shared_body && lazy.shared_body == mounted.shared_body, "shared snapshots");
            require(files.cache_statistics().hits == 2, "both entry points use the same cache");
        }
    );
    incoming.headers.push_back({"Range", "bytes=2-4"});
    const auto range = files.serve(incoming);
    CHECK(range.status == 206);
    CHECK(range.body_view() == "llo");
    CHECK(incoming.header("Range") == "bytes=2-4");
    incoming.method = "HEAD";
    CHECK(files.serve(incoming).body_view() == "hello world");
    incoming.headers.push_back({"If-None-Match", std::string(fresh.header("ETag"))});
    CHECK(files.serve(incoming).status == 304);
}

TEST_CASE("rotating shared file hits respect TTL, clear and outstanding replies")
{
    directory dir;
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 1s, .shards = 1};
    options.share_cached_body = true;
    dir.write("a", "old");
    dir.write("b", "other");
    g::static_files files("/", dir.path, options);
    pace::run(
        [&]() -> pace::task<void>
        {
            auto a = request("/a");
            const auto b = request("/b");
            require(files.serve(a).body_view() == "old" && files.serve(b).body_view() == "other", "populate");
            const auto saved = files.serve(a);
            std::weak_ptr<const std::string> previous;
            for (int i = 0; i != 8; ++i)
            {
                const auto reply = files.serve(b);
                require(reply.shared_body && reply.body_view() == "other", "wrong second file");
                previous = reply.shared_body;
                require(saved.shared_body && files.serve(a).shared_body == saved.shared_body, "wrong snapshot");
            }
            require(files.cache_statistics().hits == 17, "rotating hits must be counted once");
            dir.write("a", "new version");
            require(files.serve(a).body_view() == "old", "file identity");
            a.headers.push_back({"Cache-Control", "no-cache"});
            require(files.serve(a).body_view() == "new version", "cache bypass");
            a = request("/a");
            dir.write("a", "after clear");
            std::thread clearing([files] { files.clear_cache(); });
            clearing.join();
            require(files.serve(a).body_view() == "after clear", "stale hit after clear");
            require(previous.expired(), "weak file hints pinned an evicted body");
            require(saved.body_view() == "old", "clearing invalidated an in-flight reply");
            (void)files.serve(b);
            (void)files.serve(a);
            (void)files.serve(b);
            (void)files.serve(a);
            dir.write("b", "after expiry");
            co_await pace::sleep_for(1100ms);
            require(files.serve(b).body_view() == "after expiry", "file hint extended TTL");
        }
    );
}

TEST_CASE("colliding static file hints never revive an invalidated reply")
{
    // Find five keys with one initial hint slot regardless of the platform's
    // string hash. This also exercises replacement when all four probes fill.
    constexpr std::size_t slots = 8;
    std::array<std::vector<std::string>, slots> buckets;
    std::vector<std::string> names;
    for (std::size_t i = 0; i <= 4 * slots; ++i)
    {
        const auto name = "asset-" + std::to_string(i);
        auto& bucket = buckets[std::hash<std::string_view>{}(name) % slots];
        bucket.push_back(name);
        if (bucket.size() == 5)
        {
            names = std::move(bucket);
            break;
        }
    }
    REQUIRE(names.size() == 5);
    directory dir;
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = slots, .ttl = 30s, .shards = 1};
    options.share_cached_body = true;
    g::static_files files("/", dir.path, options);
    for (const auto& name : names)
    {
        dir.write(name, name);
        REQUIRE(files.serve(request("/" + name)).body_view() == name);
    }
    pace::run(
        [&]() -> pace::task<void>
        {
            const auto read_all = [&]
            {
                for (const auto& name : names)
                {
                    const auto reply = files.serve(request("/" + name));
                    require(reply.shared_body && reply.body_view() == name, "colliding hint returned a neighbor");
                }
            };
            read_all();
            read_all();
            const auto path = "/" + names[2];
            const auto held = files.serve(request(path));
            dir.write(names[2], "replacement");
            require(files.invalidate(path), "missing cached file");
            require(files.serve(request(path)).body_view() == "replacement", "invalidated hint survived");
            require(files.serve(request(path)).body_view() == "replacement", "replacement was not cached");
            require(held.shared_body && held.body_view() == names[2], "old reply changed");
            require(files.cache_statistics().hits == 12, "one hit must count once");
            co_return;
        }
    );
}

TEST_CASE("hot shared static files retain the right owner through rotation and eviction")
{
    directory dir;
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 30s, .shards = 1};
    options.share_cached_body = true;
    dir.write("a", "first");
    dir.write("b", "second");
    g::static_files files("/", dir.path, options);
    std::shared_ptr<const std::string> held;
    pace::run(
        [&]() -> pace::task<void>
        {
            const auto a = request("/a");
            const auto b = request("/b");
            (void)files.serve(a);
            (void)files.serve(b);
            for (const auto* req : {&a, &b, &a})
            {
                const auto snapshot = files.serve(*req).shared_body;
                require(snapshot && *snapshot == (req == &a ? "first" : "second"), "wrong hot file");
                for (unsigned i = 0; i != 12; ++i)
                {
                    held = files.serve(*req).shared_body;
                    require(held == snapshot, "a shared hit copied the file");
                }
            }
            require(files.cache_statistics().hits == 39, "hot hits not counted exactly once");
            dir.write("a", "changed");
            std::thread clear([files] { files.clear_cache(); });
            clear.join();
            require(files.serve(a).body_view() == "changed", "stale hot file after eviction");
            co_return;
        }
    );
    REQUIRE(held);
    CHECK(*held == "first");
}

TEST_CASE("a registered static handler owns its service and lazy reads start on await")
{
    directory dir;
    dir.write("file.txt", "before");
    const h::handler owned = g::static_files("/", dir.path);
    auto pending = g::static_files("/", dir.path)(request("/file.txt"));
    dir.write("file.txt", "after");
    pace::run(
        [&]() -> pace::task<void>
        {
            const auto first = co_await std::move(pending);
            const auto second = co_await owned(request("/file.txt"));
            require(first.body == "after" && second.body == first.body, "service lifetime or read timing");
        }
    );
}

TEST_CASE("shared static file bodies stay alive across eviction and respect validators and ranges")
{
    directory dir;
    const std::string payload(98304, 'x');
    dir.write("data.bin", payload);
    g::static_files_options options;
    options.cache = {.max_bytes = 1 << 20, .max_entries = 8, .shards = 1};
    options.share_cached_body = true;
    pace::run(
        [&]() -> pace::task<void>
        {
            g::static_files files("/", dir.path, options);
            const auto first = co_await files(request("/data.bin"));
            auto hit = co_await files(request("/data.bin"));
            auto head = co_await files(request("/data.bin", "HEAD"));
            require(first.body == payload && hit.body.empty() && hit.shared_body, "cache hit did not share");
            require(head.shared_body == hit.shared_body && head.body_view() == payload, "HEAD lost representation");
            auto conditional = request("/data.bin");
            conditional.headers.push_back({"If-None-Match", std::string(first.header("ETag"))});
            const auto same = co_await files(conditional);
            require(same.status == 304 && same.body_view().empty() && !same.shared_body, "retained 304 content");
            auto range = request("/data.bin");
            range.headers.push_back({"Range", "bytes=3-6"});
            const auto part = co_await files(range);
            require(part.status == 206 && part.body == "xxxx" && !part.shared_body, "range retained a whole file");
            range.headers.back().value = "bytes=100000-";
            const auto invalid = co_await files(range);
            require(invalid.status == 416 && invalid.body_view().empty(), "416 retained content");
            files.clear_cache();
            dir.write("data.bin", "new");
            const auto next = co_await files(request("/data.bin"));
            require(next.body_view() == "new" && hit.body_view() == payload, "eviction changed a live response");
            head.body = "override";
            require(head.body_view() == "override" && head.take_body() == "override", "owned body did not win");
            require(!head.shared_body && head.body.empty(), "take_body left stale content");
            require(hit.take_body() == payload && hit.body_view().empty(), "shared body extraction");
        }
    );
}

TEST_CASE("static files invalidate decoded paths and directory indexes across service copies")
{
    directory dir;
    dir.write("index.html", "root");
    dir.write("sub/index.html", "first");
    dir.write("other.txt", "other");
    g::static_files_options options;
    options.cache = {.max_bytes = 1 << 20, .max_entries = 32, .shards = 4};
    options.share_cached_body = true;
    options.revalidate_interval = 1ms; // TTL-only mode ignores the interval.
    g::static_files files("/assets", dir.path, options);
    const auto copy = files;
    CHECK_FALSE(copy.invalidate("/assets/not-cached"));
    CHECK_THROWS_AS(copy.invalidate("sub/"), std::invalid_argument);
    CHECK_THROWS_AS(copy.invalidate("/assets2/index.html"), std::invalid_argument);
    CHECK_THROWS_AS(copy.invalidate("/assets/sub/%2E%2e"), std::invalid_argument);
    CHECK_THROWS_AS(copy.invalidate("/assets/file%"), std::invalid_argument);
    CHECK_THROWS_AS(copy.invalidate("/assets/sub#x"), std::invalid_argument);
    CHECK_THROWS_AS(copy.invalidate("/assets/.cache"), std::invalid_argument);
    options.revalidate_interval = -1ms;
    CHECK_THROWS_AS(g::static_files("/assets", dir.path, options), std::invalid_argument);

    const auto get = [&](std::string path) { return files.serve(request(std::move(path))); };
    CHECK(get("/assets/").body_view() == "root");
    CHECK(get("/assets/index.html").body_view() == "root");
    CHECK(get("/assets/sub").body_view() == "first");
    CHECK(get("/assets/sub/index.html").body_view() == "first");
    CHECK(get("/assets/other.txt").body_view() == "other");
    const auto pinned = get("/assets/sub/");
    REQUIRE(pinned.shared_body);
    dir.write("sub/index.html", "second");
    dir.write("other.txt", "edited");
    CHECK(copy.invalidate("/assets//s%75b%2findex.html?rev=1"));
    CHECK_FALSE(files.invalidate("/assets/sub/"));
    CHECK(get("/assets/sub/").body_view() == "second");
    CHECK(get("/assets/sub/index.html").body_view() == "second");
    CHECK(get("/assets/other.txt").body_view() == "other");
    CHECK(pinned.body_view() == "first");
    fs::remove(dir.path / "sub/index.html");
    CHECK(copy.invalidate("/assets/sub/"));
    CHECK(get("/assets/sub").status == 404);
    CHECK(get("/assets/sub/index.html").status == 404);
    fs::remove(dir.path / "index.html");
    CHECK(copy.invalidate("/assets"));
    CHECK(get("/assets/index.html").status == 404);
    CHECK(get("/assets/").status == 404);
    CHECK(files.cache_statistics().entries == 1);
}

TEST_CASE("file invalidation reaches worker snapshots and rotating file hints")
{
    directory dir;
    dir.write("one", "first");
    dir.write("two", "other");
    g::static_files_options options;
    options.cache = {.max_bytes = 1 << 20, .max_entries = 32, .shards = 1};
    options.share_cached_body = true;
    const g::static_files files("/", dir.path, options);
    const auto one = request("/one");
    const auto two = request("/two");
    REQUIRE(files.serve(one).body == "first");
    REQUIRE(files.serve(two).body == "other");

    constexpr std::uint64_t rounds = 32;
    const auto before = files.cache_statistics();
    std::array<std::shared_ptr<const std::string>, 2> held;
    std::barrier ready(3);
    std::atomic<unsigned> correct{};
    const auto work = [&, service = files](std::size_t worker)
    {
        pace::run(
            [&]() -> pace::task<void>
            {
                for (unsigned i = 0; i < rounds; ++i)
                {
                    (void)service.serve(one);
                    (void)service.serve(two);
                }
                auto& pinned = held[worker];
                pinned = service.serve(one).shared_body;
                std::weak_ptr<const std::string> idle = service.serve(two).shared_body;
                const bool resident = !idle.expired();
                ready.arrive_and_wait();
                ready.arrive_and_wait();
                if (resident && idle.expired() && pinned && *pinned == "first"
                    && service.serve(one).body_view() == "fresh" && service.serve(two).status == 404)
                {
                    ++correct;
                }
                co_return;
            }
        );
    };
    std::thread first(work, 0u);
    std::thread second(work, 1u);
    ready.arrive_and_wait();
    const auto hot = files.cache_statistics();
    dir.write("one", "fresh");
    fs::remove(dir.path / "two");
    const bool erased_one = files.invalidate("/one");
    const bool erased_two = files.invalidate("/two");
    ready.arrive_and_wait();
    first.join();
    second.join();
    // Both workers pin the same bytes through separate control blocks.
    CHECK(held[0] == held[1]);
    CHECK((held[0].owner_before(held[1]) || held[1].owner_before(held[0])));
    CHECK(hot.entries == before.entries);
    CHECK(hot.bytes == before.bytes);
    CHECK(hot.hits == before.hits + 2 * (2 * rounds + 2));
    CHECK(hot.misses == before.misses);
    CHECK(erased_one);
    CHECK(erased_two);
    CHECK(correct.load() == 2);
}

TEST_CASE("invalidation fences file reads that already missed the cache")
{
    directory dir;
    const std::string original(std::size_t{2} * 1024 * 1024, 'a');
    g::static_files_options options;
    options.cache = {.max_bytes = 4 << 20, .max_entries = 8, .max_object_bytes = 3 << 20, .shards = 1};
    const g::static_files files("/", dir.path, options);
    const auto resource = request("/large");
    for (unsigned round = 0; round < 4; ++round)
    {
        files.clear_cache();
        dir.write("large", original);
        dir.write("new", "updated");
        const auto misses = files.cache_statistics().misses;
        std::atomic<bool> done{};
        std::thread reader(
            [&]
            {
                (void)files.serve(resource);
                done = true;
            }
        );
        while (!done && files.cache_statistics().misses == misses)
        {
            std::this_thread::yield();
        }
        std::error_code error;
#ifdef _WIN32
        // Windows can reject replacement of an open destination. Move the old file aside first.
        // The racing reader may see a gap, but the request after invalidation must see the new file.
        fs::rename(dir.path / "large", dir.path / ("old-" + std::to_string(round)), error);
#endif
        if (!error)
        {
            fs::rename(dir.path / "new", dir.path / "large", error);
        }
        if (round % 2)
        {
            files.clear_cache();
        }
        else
        {
            (void)files.invalidate("/large");
        }
        reader.join();
        REQUIRE_FALSE(error);
        CHECK(files.serve(resource).body_view() == "updated");
    }
}

TEST_CASE("static file validation windows are fixed, bounded by TTL and bypassed explicitly")
{
    directory dir;
    dir.write("asset", "old file");
    dir.write("same", "unchanged");
    g::static_files_options options;
    options.cache = {.max_bytes = 1 << 20, .max_entries = 16, .shards = 1};
    options.revalidate = true;
    options.share_cached_body = true;
    options.revalidate_interval = 300ms;
    const g::static_files timed("/s", dir.path, options);
    const auto resource = request("/s/asset");
#ifndef _WIN32
    options.revalidate_interval = std::chrono::milliseconds::max();
    const g::static_files manual("/s", dir.path, options);
    options.cache.ttl = 1s;
    const g::static_files short_ttl("/s", dir.path, options);
    const auto stable = request("/s/same");
    // The strict mode deliberately never publishes a snapshot from the current timestamp tick.
    std::this_thread::sleep_for(2100ms);
    // Warm a real worker's hot entry and a rotating hint under a positive
    // interval. Both must observe invalidation on another thread.
    const g::static_files shared("/s", dir.path, options);
    pace::run(
        [&]() -> pace::task<void>
        {
            for (unsigned i = 0; i < 6; ++i)
            {
                (void)shared.serve(stable);
                (void)shared.serve(resource);
            }
            const auto pinned = shared.serve(resource);
            require(pinned.shared_body && pinned.body_view() == "old file", "missing worker snapshot");
            const auto before_reset = shared.cache_statistics();
            std::thread reset([shared] { shared.invalidate("/s/%61sset"); });
            reset.join();
            const auto reloaded = shared.serve(resource);
            const auto after_reset = shared.cache_statistics();
            require(!reloaded.shared_body && reloaded.body_view() == "old file", "stale worker snapshot");
            require(after_reset.misses == before_reset.misses + 1, "interval probe changed miss count");
            require(shared.serve(stable).body_view() == "unchanged", "unrelated entry invalidated");
            co_return;
        }
    );
    const auto original = manual.serve(resource);
    const auto tag = std::string(original.header("ETag"));
    REQUIRE_FALSE(tag.empty());
    REQUIRE(manual.serve(resource).shared_body);
    REQUIRE(short_ttl.serve(resource).body_view() == "old file");
    (void)timed.serve(stable);
    const auto before = timed.serve(stable);
    REQUIRE(before.shared_body);
    REQUIRE(timed.serve(resource).body_view() == "old file");
    const auto start = std::chrono::steady_clock::now();
    const auto timestamp = fs::last_write_time(dir.path / "asset");
    dir.write("next", "new file");
    fs::last_write_time(dir.path / "next", timestamp);
    fs::rename(dir.path / "next", dir.path / "asset");
    auto conditional = resource;
    conditional.headers.push_back({"If-None-Match", tag});
    CHECK(manual.serve(conditional).status == 304);
    auto range = resource;
    range.headers.push_back({"Range", "bytes=0-2"});
    CHECK(manual.serve(range).body_view() == "old");
    for (const auto* name : {"Cache-Control", "Pragma"})
    {
        auto fresh = resource;
        fresh.headers.push_back({name, "no-cache"});
        CHECK(manual.serve(fresh).body_view() == "new file");
    }
    CHECK(manual.serve(resource).body_view() == "old file");
    CHECK(manual.invalidate("/s/asset"));
    CHECK(manual.serve(conditional).status == 200);
    CHECK(manual.serve(range).body_view() == "new");
    CHECK(manual.serve(resource).header("ETag") != tag);
    bool changed = false;
    while (std::chrono::steady_clock::now() - start < 800ms)
    {
        if (timed.serve(resource).body_view() == "new file")
        {
            changed = true;
            break;
        }
        std::this_thread::sleep_for(20ms);
    }
    CHECK(changed);
    CHECK(timed.serve(stable).shared_body == before.shared_body);
    std::this_thread::sleep_until(start + 1100ms);
    CHECK(short_ttl.serve(resource).body_view() == "new file");
    (void)manual.serve(stable);
    REQUIRE(manual.serve(stable).shared_body);
    fs::remove(dir.path / "same");
    CHECK(manual.serve(stable).body_view() == "unchanged");
    CHECK(manual.invalidate("/s/same"));
    CHECK(manual.serve(stable).status == 404);
#else
    CHECK(timed.serve(resource).body_view() == "old file");
    dir.write("asset", "new file");
    CHECK(timed.serve(resource).body_view() == "new file");
    CHECK_FALSE(timed.invalidate("/s/asset"));
    CHECK(timed.cache_statistics().entries == 0);
#endif
}

TEST_CASE("static response controls use the first field even with mixed case and empty duplicates")
{
    directory dir;
    dir.write("asset", "original");
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 30s, .shards = 1};
    options.share_cached_body = true;
    const g::static_files files("/s", dir.path, options);
    auto incoming = request("/s/asset");
    const auto original = files.serve(incoming);
    REQUIRE(original.status == 200);
    const std::string tag(original.header("etag"));
    REQUIRE_FALSE(tag.empty());
    dir.write("asset", "changed");

    incoming.headers = {{"cAche-CoNtrol", ""}, {"Cache-Control", "no-store"}, {"Pragma", ""}, {"pragma", "no-cache"}};
    CHECK(files.serve(incoming).body_view() == "original");
    incoming.headers.front().value = "no-cache";
    CHECK(files.serve(incoming).body_view() == "changed");
    incoming.headers = {{"PrAgMa", "no-cache"}, {"pragma", ""}};
    CHECK(files.serve(incoming).body_view() == "changed");

    incoming.headers = {{"iF-nOnE-mAtCh", ""}, {"If-None-Match", "*"}, {"rAnGe", "bytes=1-3"}, {"Range", "bytes=5-"}};
    incoming.headers.push_back({"if-range", tag});
    incoming.headers.push_back({"If-Range", "ignored"});
    const auto part = files.serve(incoming);
    CHECK(part.status == 206);
    CHECK(part.body_view() == "rig");
    incoming.headers.front().value = tag;
    CHECK(files.serve(incoming).status == 304);

    const std::string modified(original.header("last-modified"));
    REQUIRE_FALSE(modified.empty());
    incoming.headers = {{"If-Modified-Since", modified}, {"if-modified-since", "ignored"}};
    CHECK(files.serve(incoming).status == 304);
}

TEST_CASE("revalidated file misses never hide a newly created representation or directory index")
{
    directory dir;
    g::static_files_options options;
    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 30s, .shards = 1};
    options.revalidate = true;
    options.share_cached_body = true;
    options.revalidate_interval = 30s;
    const g::static_files files("/s", dir.path, options);
    const auto asset = request("/s/style.css.br?revision=2");
    const auto index = request("/s/sub/");
    CHECK(files.serve(asset).status == 404);
    CHECK(files.serve(index).status == 404);
    dir.write("style.css.br", "new");
    dir.write("sub/index.html", "index");
    const auto first = files.serve(asset);
    const auto second = files.serve(index);
    CHECK(first.status == 200);
    CHECK(first.body_view() == "new");
    CHECK(second.status == 200);
    CHECK(second.body_view() == "index");
}

TEST_CASE("static file cache revalidation follows edits, replacement, directory indexes and removal")
{
    directory dir;
    dir.write("plain.txt", "first");
    dir.write("sub/index.html", "index");
    dir.write("sub/logo.txt", "image");
    g::static_files_options options;
    options.cache = {.max_bytes = 1 << 20, .max_entries = 32, .shards = 1};
    options.revalidate = true;
    g::static_files files("/static", dir.path, options);
    pace::run(
        [&]() -> pace::task<void>
        {
#ifndef _WIN32
            // Let the files leave the interval in which two writes can share
            // a timestamp. The test must exercise actual cache hits.
            co_await pace::sleep_for(2100ms);
#endif
            const auto saved = co_await files(request("/static/plain.txt"));
            require(saved.body == "first", "initial file");
            auto part = request("/static/pl%61in.txt?v=1");
            part.headers.push_back({"Range", "bytes=1-3"});
            const auto slice = co_await files(part);
            require(slice.status == 206 && slice.body == "irs", "range on cached version");
            auto validator = request("/static/plain.txt");
            validator.headers.push_back({"If-None-Match", std::string(saved.header("ETag"))});
            require((co_await files(validator)).status == 304, "cached file validator");
            for (unsigned i = 0; i != 2; ++i)
            {
                require((co_await files(request("/static/sub/"))).body == "index", "directory index");
                require((co_await files(request("/static/sub/logo.txt"))).body == "image", "nested file");
            }
#ifndef _WIN32
            require(files.cache_statistics().hits >= 4, "stable files must produce revalidated cache hits");
            auto sharing = options;
            sharing.share_cached_body = true;
            g::static_files rotating("/static", dir.path, sharing);
            for (unsigned i = 0; i != 4; ++i)
            {
                require(rotating.serve(request("/static/plain.txt")).body_view() == "first", "plain snapshot");
                require(rotating.serve(request("/static/sub/logo.txt")).body_view() == "image", "second snapshot");
            }
            require(rotating.cache_statistics().hits == 6, "rotating revalidated hits");
#endif
            const auto path = dir.path / "plain.txt";
            const auto timestamp = fs::last_write_time(path);
            dir.write("plain.txt", "other");
            fs::last_write_time(path, timestamp);
            const auto edited = co_await files(validator);
            require(edited.status == 200 && edited.body == "other", "same-size edit with restored mtime");
#ifndef _WIN32
            require(rotating.serve(validator).body_view() == "other", "stale shared snapshot after edit");
#endif
            require(edited.header("ETag") != saved.header("ETag") && saved.body == "first", "immutable old response");
            dir.write("replacement", "newer");
            fs::last_write_time(dir.path / "replacement", timestamp);
            fs::rename(dir.path / "replacement", path);
            require((co_await files(validator)).body == "newer", "renamed replacement");
            fs::remove(path);
            require((co_await files(validator)).status == 404, "deleted file");
            fs::remove(dir.path / "sub/index.html");
            require((co_await files(request("/static/sub/"))).status == 404, "deleted index");
#ifndef _WIN32
            fs::rename(dir.path / "sub", dir.path / "other");
            fs::create_directory_symlink(dir.path / "other", dir.path / "sub");
            fs::create_symlink(dir.path / "other/logo.txt", path);
            require((co_await files(request("/static/sub/logo.txt"))).status == 404, "replaced parent");
            require((co_await files(validator)).status == 404, "replaced leaf");
#endif
            files.clear_cache();
            require(files.cache_statistics().entries == 0, "clear versioned entries");
        }
    );
}

TEST_CASE("static files, mounts and service lifetime")
{
    directory dir;
    dir.write("hello.txt", "hello world");
    dir.write("sub/index.html", "index");
    dir.write(".env", "private");
    dir.write(".htaccess", "private");
    fs::create_directories(dir.path / ".git");
    dir.write(".git/config", "private");
    std::ofstream(dir.path / fs::path(u8"\u00e9t\u00e9.txt"), std::ios::binary) << "summer";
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

TEST_CASE("stream wakeups survive early signals, backpressure and a peer close")
{
    for (const bool borrow : {false, true})
    {
        pace::run(
            [borrow](pace::io_context& io) -> pace::task<void>
            {
                h::stream_exchange flow(io, {}, [] {}, {});
                flow.borrow_output = borrow;
                const std::uint8_t bytes[]{'a', 'b'};
                flow.append(bytes, 1);
                flow.append(bytes + 1, 1);
                require((co_await flow.read()) == "ab", "coalesced input");
                const std::size_t window = borrow ? 65536 : 16384;
                flow.start_output(h::text(""), window + 1, false);
                const std::string body(window + 1, 'x');
                auto write_until_closed = [&]() -> pace::task<bool>
                {
                    try
                    {
                        co_await flow.write(body);
                        co_return false;
                    }
                    catch (const std::system_error& error)
                    {
                        co_return error.code() == std::errc::operation_canceled;
                    }
                };
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto writing = group.spawn(write_until_closed());
                        auto reading = group.spawn(flow.read());
                        while (flow.output.empty())
                        {
                            co_await io.yield();
                        }
                        require(flow.output.size() == window, "first output window");
                        require(
                            (flow.output.data() == body.data()) == borrow,
                            "only a borrowed write aliases its source"
                        );
                        require(
                            !borrow || flow.output_storage.empty(),
                            "borrowed writes need no per-stream staging buffer"
                        );
                        flow.release_output();
                        flow.end_input();
                        require((co_await std::move(reading)).empty(), "EOF wakes the waiting reader");
                        while (flow.output.empty())
                        {
                            co_await io.yield();
                        }
                        require(flow.output == "x", "writer resumed exactly once");
                        flow.close();
                        require(co_await std::move(writing), "close wakes the waiting writer");
                        require(!borrow || flow.output.empty(), "cancelled write withdraws the borrowed slice");
                    }
                );
            }
        );
    }
}

TEST_CASE("buffered reverse proxy overwrites reused response storage and rejects truncated bodies")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener origin(io, {"127.0.0.1", 0}), gateway(io, {"127.0.0.1", 0});
            g::reverse_proxy proxy("/", {url(origin)});
            const std::array<std::size_t, 11>
                sizes{65536, 65535, 65537, 4096, 65536, 4096, 65536, 1048575, 1048576, 1048577, 1048576};
            // Split the last CRLF at the compact first read on a reused connection.
            const auto padded = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(sizes[1]) + "\r\nX-Pad: ";
            const std::string padding(1025 - padded.size() - 4, 'z');
            auto serve = [&]() -> pace::task<void>
            {
                auto socket = co_await origin.accept();
                for (std::size_t i = 0; i < sizes.size(); ++i)
                {
                    std::string wire;
                    std::array<char, 2048> block{};
                    while (wire.find("\r\n\r\n") == std::string::npos)
                    {
                        const auto n = co_await socket.read_some(pace::as_writable_bytes(block));
                        require(n > 0 && wire.size() < block.size(), "origin received request");
                        wire.append(block.data(), n);
                    }
                    auto head = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(sizes[i]) + "\r\n\r\n";
                    if (i == 1)
                    {
                        head = padded + padding + "\r\n\r\n";
                    }
                    if (i == 5)
                    {
                        head.insert(0, "HTTP/1.1 103 Early Hints\r\n\r\n");
                    }
                    const std::string body(sizes[i], static_cast<char>('a' + i));
                    const auto prefix = head + body.substr(0, i + 1 == sizes.size() ? 150000 : 1024);
                    co_await pace::write(socket, prefix);
                    if (i + 1 == sizes.size())
                    {
                        socket.close();
                        co_return;
                    }
                    co_await io.yield();
                    co_await pace::write(socket, body.substr(1024));
                }
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(serve());
                    (void)group.spawn(h1::serve(gateway, proxy));
                    h1::connection client(
                        co_await pace::tcp::connect(gateway.local_endpoint()),
                        {.max_body_bytes = 1048577}
                    );
                    for (std::size_t i = 0; i + 1 < sizes.size(); ++i)
                    {
                        auto reply = co_await client.request(request("/"));
                        require(reply.header("X-Pad") == (i == 1 ? padding : ""), "split or stale forwarded header");
                        require(reply.body == std::string(sizes[i], static_cast<char>('a' + i)), "exact split body");
                    }
                    auto failed = co_await client.request(request("/"));
                    require(failed.status == 502 && failed.body.size() < 1024, "no stale bytes after short read");
                    client.close();
                    group.cancel();
                }
            );
        }
    );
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

namespace
{
pace::task<std::string> read_origin_request(pace::tcp::stream& socket, std::size_t body_bytes = 0)
{
    std::array<char, 4096> block{};
    std::string wire;
    for (;;)
    {
        const auto n = co_await socket.read_some(pace::as_writable_bytes(block));
        require(n > 0 && wire.size() < block.size(), "origin received a request");
        wire.append(block.data(), n);
        const auto head = wire.find("\r\n\r\n");
        if (head != std::string::npos && wire.size() >= head + 4 + body_bytes)
        {
            co_return wire;
        }
    }
}

// An HTTP/1.1 origin that answers one request per connection as if it would keep the connection alive, then
// closes it: at once, or (`on_next_request`) only when the next request arrives on it.
pace::task<void> closing_origin(pace::tcp::listener& listener, unsigned& connections, bool on_next_request)
{
    for (;;)
    {
        auto socket = co_await listener.accept();
        ++connections;
        (void)co_await read_origin_request(socket);
        co_await pace::write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
        if (on_next_request)
        {
            std::array<char, 4096> block{};
            (void)co_await socket.read_some(pace::as_writable_bytes(block));
        }
    }
}
} // namespace

TEST_CASE("Routed HTTP/1 recovery uses the authorized factory once and never retries a POST")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            unsigned connections = 0, decisions = 0, dials = 0;
            g::reverse_proxy_options options;
            options.route = [&](const pace::http::request&) -> pace::task<g::upstream_route>
            {
                ++decisions;
                g::upstream_route route;
                route.reuse_scope = "session";
                route.connect = [&](const g::upstream_target&) -> pace::task<pace::any_stream>
                {
                    ++dials;
                    auto stream = co_await pace::tcp::connect(origin.local_endpoint());
                    co_return pace::any_stream(std::move(stream));
                };
                co_return route;
            };
            g::reverse_proxy proxy("/", {"http://routed.invalid"}, options);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(closing_origin(origin, connections, true));
                    for (int i = 0; i < 2; ++i)
                    {
                        const auto reply = co_await proxy(request("/"));
                        require(reply.body == "ok", "GET failed after idle closure");
                    }
                    const auto post = co_await proxy(request("/", "POST"));
                    require(
                        post.status == 502 && decisions == 3 && connections == 2 && dials == 2,
                        "unsafe replay or route bypass"
                    );
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy redials when the origin closed a pooled connection")
{
    pace::run(
        []() -> pace::task<void>
        {
            // The origin closes while the connection is idle: the pool sees the FIN before reusing it.
            auto idle = pace::tcp::listen({"127.0.0.1", 0});
            // The origin closes as the next request arrives: the request fails and is sent again.
            auto racing = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            unsigned idle_connections = 0;
            unsigned racing_connections = 0;
            g::reverse_proxy_options options;
            options.fail_timeout = 30s;
            g::reverse_proxy proxy("/", {url(idle)}, options);
            g::reverse_proxy replayed("/", {url(racing)}, options);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(closing_origin(idle, idle_connections, false));
                    (void)group.spawn(closing_origin(racing, racing_connections, true));
                    (void)group.spawn(h1::serve(gateway, replayed));
                    for (int i = 0; i < 3; ++i)
                    {
                        const auto reply = co_await proxy(request("/"));
                        require(reply.status == 200 && reply.body == "ok", "request after an idle close");
                    }
                    require(idle_connections == 3, "one origin connection per request");
                    for (int i = 0; i < 3; ++i)
                    {
                        const auto reply = co_await replayed(request("/"));
                        require(reply.status == 200 && reply.body == "ok", "replayed on a fresh connection");
                    }
                    require(racing_connections == 3, "each stale connection was replaced once");
                    // A request that is not safe to repeat is not replayed, and the failure starts no cooldown.
                    const auto post = co_await replayed(request("/", "POST"));
                    require(
                        post.status == 502 && post.body == "Upstream closed the connection\n",
                        "POST is not replayed"
                    );
                    require(racing_connections == 3, "no redial for POST");
                    require((co_await replayed(request("/"))).status == 200, "the upstream stays in rotation");
                    // The same through the HTTP/1 forwarding route of a served gateway.
                    h1::connection client(co_await pace::tcp::connect(gateway.local_endpoint()));
                    for (int i = 0; i < 3; ++i)
                    {
                        const auto reply = co_await client.request(request("/"));
                        require(reply.status == 200 && reply.body == "ok", "forwarded after a stale connection");
                    }
                    client.close();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy checks each pooled connection before concurrent POSTs")
{
    pace::run(
        []() -> pace::task<void>
        {
            for (unsigned count : {1U, 6U})
            {
                auto origin = pace::tcp::listen({"127.0.0.1", 0});
                g::reverse_proxy proxy("/", {url(origin)});
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        std::vector<pace::join_handle<h::response>> calls;
                        std::vector<pace::tcp::stream> peers;
                        calls.reserve(count);
                        peers.reserve(count);
                        for (unsigned i = 0; i < count; ++i)
                        {
                            calls.push_back(group.spawn(proxy(request("/"))));
                        }
                        // Hold all responses until the pool has opened distinct connections.
                        for (unsigned i = 0; i < count; ++i)
                        {
                            peers.push_back(co_await origin.accept());
                            peers.back().set_no_delay();
                            (void)co_await read_origin_request(peers.back());
                        }
                        for (auto& peer : peers)
                        {
                            co_await pace::write(peer, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
                        }
                        for (auto& call : calls)
                        {
                            require((co_await std::move(call)).body == "ok", "returned to pool");
                        }

                        // Unsolicited response without FIN, idle FIN, and healthy peers in one batch.
                        co_await pace::write(peers[0], "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nold");
                        if (count > 1)
                        {
                            peers[1].close();
                        }
                        co_await pace::sleep_for(10ms);
                        calls.clear();
                        for (unsigned i = 0; i < count; ++i)
                        {
                            auto post = request("/pay", "POST");
                            post.body = "once";
                            calls.push_back(group.spawn(proxy(std::move(post))));
                        }

                        // Only the dirty and closed connections should need replacing.
                        peers[0] = co_await origin.accept();
                        if (count > 1)
                        {
                            peers[1] = co_await origin.accept();
                        }
                        for (auto& peer : peers)
                        {
                            const auto wire = co_await read_origin_request(peer, 4);
                            require(
                                wire.starts_with("POST ") && wire.ends_with("\r\n\r\nonce"),
                                "POST on a valid connection"
                            );
                            co_await pace::write(peer, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nnew");
                        }
                        for (auto& call : calls)
                        {
                            require((co_await std::move(call)).body == "new", "idle input never answers the POST");
                        }
                    }
                );
            }
        }
    );
}

TEST_CASE("Proxy request header edits restart from clean fields on an idle connection retry")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy_options options;
            unsigned attempts = 0;
            unsigned replies = 0;
            options.request_headers = [&](const pace::http::request& original, pace::http::header_map& fields)
            {
                require(original.target == "/api/retry" && !fields.contains("x-attempt"), "fresh request head");
                fields.append("X-Attempt", std::to_string(++attempts));
            };
            options.response_headers = [&](unsigned, pace::http::header_map&) { ++replies; };
            g::reverse_proxy proxy("/api", {url(origin)}, std::move(options));
            const auto check_attempt = [](std::string_view wire, unsigned number)
            {
                constexpr std::string_view field = "\r\nX-Attempt: ";
                const auto pos = wire.find(field);
                require(pos != std::string_view::npos && pos == wire.rfind(field), "one attempt field on the wire");
                require(
                    wire.substr(pos + field.size()).starts_with(std::to_string(number) + "\r\n"),
                    "current attempt"
                );
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto first = group.spawn(proxy(request("/api/retry")));
                    auto socket = co_await origin.accept();
                    check_attempt(co_await read_origin_request(socket), 1);
                    co_await pace::write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
                    require((co_await std::move(first)).body == "ok", "primed pool");

                    auto second = group.spawn(proxy(request("/api/retry")));
                    check_attempt(co_await read_origin_request(socket), 2);
                    socket.close();
                    auto fresh = co_await origin.accept();
                    check_attempt(co_await read_origin_request(fresh), 3);
                    co_await pace::write(fresh, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
                    require((co_await std::move(second)).body == "ok", "retry completed");
                    require(attempts == 3 && replies == 2, "one edit per send and final reply");
                }
            );
        }
    );
}

TEST_CASE("reverse proxy does not retry a pooled GET after partial input or replay a POST body")
{
    pace::run(
        []() -> pace::task<void>
        {
            for (bool partial : {true, false})
            {
                auto origin = pace::tcp::listen({"127.0.0.1", 0});
                g::reverse_proxy proxy("/", {url(origin)});
                unsigned retries = 0;
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto first = group.spawn(proxy(request("/")));
                        auto socket = co_await origin.accept();
                        (void)co_await read_origin_request(socket);
                        co_await pace::write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
                        require((co_await std::move(first)).body == "ok", "primed origin pool");
                        (void)group.spawn(closing_origin(origin, retries, false));
                        auto next = request("/", partial ? "GET" : "POST");
                        if (!partial)
                        {
                            next.body = "once";
                        }
                        auto second = group.spawn(proxy(std::move(next)));
                        const auto wire = co_await read_origin_request(socket, partial ? 0 : 4);
                        if (partial)
                        {
                            co_await pace::write(socket, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nx");
                        }
                        else
                        {
                            require(wire.ends_with("\r\n\r\nonce"), "origin received the entire POST");
                        }
                        socket.close();
                        const auto reply = co_await std::move(second);
                        require(reply.status == 502 && retries == 0, "no replay after a partial reply or a POST");
                        group.cancel();
                    }
                );
            }
        }
    );
}

TEST_CASE("reverse proxy passive ejection spares healthy upstreams and the last one")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            upstream first{"a"}, second{"b"};
            // A port nothing listens on.
            std::string dead;
            {
                const pace::tcp::listener closed(io, {"127.0.0.1", 0});
                dead = url(closed);
            }
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(accept_upstream(a, first));
                    (void)group.spawn(accept_upstream(b, second));
                    const auto body = [](g::reverse_proxy& proxy, std::string target) -> pace::task<std::string>
                    { co_return (co_await proxy(request(std::move(target)))).body; };

                    // A response over max_response_bytes is the origin answering: no cooldown.
                    g::reverse_proxy_options small;
                    small.max_response_bytes = 64;
                    small.fail_timeout = 30s;
                    g::reverse_proxy bounded("/", {url(a), url(b)}, small);
                    require((co_await bounded(request("/large"))).status == 502, "oversized upstream response");
                    require(co_await body(bounded, "/1") == "b /1 ", "round robin continues");
                    require(co_await body(bounded, "/2") == "a /2 ", "an oversized response does not eject");

                    // A refused connection starts the cooldown at once.
                    g::reverse_proxy_options options;
                    options.fail_timeout = 30s;
                    g::reverse_proxy failing("/", {dead, url(b)}, options);
                    require((co_await failing(request("/1"))).status == 502, "refused connection");
                    for (const auto* target : {"/2", "/3", "/4"})
                    {
                        require(co_await body(failing, target) == std::string("b ") + target + " ", "cooldown");
                    }

                    // The only upstream is tried even while it cools down.
                    g::reverse_proxy lonely("/", {dead}, options);
                    for (int i = 0; i < 3; ++i)
                    {
                        require((co_await lonely(request("/"))).status == 502, "the last upstream is still tried");
                    }

                    // One timeout does not eject; three in a row with no response between them do.
                    g::reverse_proxy_options slow;
                    slow.timeout = 60ms;
                    slow.fail_timeout = 30s;
                    g::reverse_proxy timed("/", {url(a), url(b)}, slow);
                    require((co_await timed(request("/slow"))).status == 504, "first timeout on a");
                    require(co_await body(timed, "/1") == "b /1 ", "b follows");
                    require(co_await body(timed, "/2") == "a /2 ", "a single timeout does not eject");
                    for (int i = 0; i < 3; ++i)
                    {
                        require(co_await body(timed, "/b") == "b /b ", "b between the timeouts");
                        require((co_await timed(request("/slow"))).status == 504, "consecutive timeout on a");
                    }
                    for (const auto* target : {"/3", "/4", "/5"})
                    {
                        require(co_await body(timed, target) == std::string("b ") + target + " ", "a is cooling");
                    }
                    // A cooling upstream is not a fallback for a healthy one that is only busy: the overflow gets
                    // 503 at once, as it did before cooldowns were bypassed for the last upstream.
                    g::reverse_proxy_options single;
                    single.fail_timeout = 30s;
                    single.max_connections = 1;
                    single.max_idle_connections = 1;
                    g::reverse_proxy busy("/", {dead, url(b)}, single);
                    require((co_await busy(request("/1"))).status == 502, "the dead upstream starts cooling");
                    {
                        auto long_request = group.spawn(busy(request("/slow")));
                        co_await pace::sleep_for(10ms);
                        require(
                            (co_await busy(request("/2"))).status == 503,
                            "a busy healthy upstream is not bypassed for a cooling one"
                        );
                        require((co_await std::move(long_request)).body == "b /slow ", "the busy upstream answered");
                    }
                    g::reverse_proxy alone("/", {url(a)}, slow);
                    for (int i = 0; i < 4; ++i)
                    {
                        require((co_await alone(request("/slow"))).status == 504, "timeouts on the only upstream");
                    }
                    require(co_await body(alone, "/6") == "a /6 ", "the only upstream is never ejected");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy refuses paths that could leave the mount and requests it cannot encode")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener a(io, {"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            upstream first{"a"};
            g::reverse_proxy proxy("/api", {url(a) + "/v1"});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(accept_upstream(a, first));
                    (void)group.spawn(h1::serve(gateway, proxy));
                    for (const auto* target :
                         {"/api/../admin",
                          "/api/%2e%2e/admin",
                          "/api/%2E%2e/admin",
                          "/api/.%2E/admin",
                          "/api/x/../../admin?q=1",
                          "/api/./x",
                          "/api/%2e/x",
                          "/api/.",
                          "/api/..",
                          "/api/x/..",
                          "/api/..;v=1/admin",
                          "/api/a%2fb",
                          "/api/a%2Fb",
                          "/api/a%5cb",
                          "/api/a%5C..%5Cb",
                          "/api/a\\b",
                          "/api/a%00b",
                          "/api/%u002e%u002e/admin",
                          "/api/%U002E/x",
                          // Escapes that are not UTF-8: the overlong dot, a lone byte and a truncated sequence.
                          "/api/%c0%ae%c0%ae/admin",
                          "/api/%ff",
                          "/api/a%e2%82"})
                    {
                        CAPTURE(target);
                        const auto reply = co_await proxy(request(target));
                        require(reply.status == 400 && reply.body == "Invalid path\n", "ambiguous path refused");
                    }
                    require(first.calls == 0, "nothing reached the upstream");
                    for (const auto* target :
                         {"/api/.well-known/x",
                          "/api/a..b",
                          "/api/.../x",
                          "/api/a.b/",
                          "/api/%C3%A9t%c3%a9",
                          "/api/x?next=../y%2f.."})
                    {
                        CAPTURE(target);
                        const auto reply = co_await proxy(request(target));
                        require(
                            reply.body == "a /v1" + std::string(target).substr(4) + " ",
                            "dots inside a segment and in the query pass"
                        );
                    }
                    // The HTTP/1 forwarding route of a served gateway applies the same check.
                    const auto calls = first.calls;
                    auto client = co_await pace::tcp::connect(gateway.local_endpoint());
                    co_await pace::write(client, "GET /api/%2e%2e/admin HTTP/1.1\r\nHost: local\r\n\r\n");
                    std::array<char, 512> block{};
                    std::string wire;
                    while (wire.find("\r\n\r\n") == std::string::npos)
                    {
                        const auto n = co_await client.read_some(pace::as_writable_bytes(block));
                        require(n > 0 && wire.size() < block.size(), "gateway replied");
                        wire.append(block.data(), n);
                    }
                    require(wire.starts_with("HTTP/1.1 400"), "forwarding route refuses the path");
                    require(first.calls == calls, "the forwarding route sent nothing upstream");
                    client.close();

                    // A request that cannot be written as HTTP/1.1 is the client's error, not an exception.
                    const auto unencodable = co_await proxy(request("/api/a b"));
                    require(
                        unencodable.status == 400 && unencodable.body == "Invalid request\n",
                        "unencodable request"
                    );
                    require(first.calls == calls, "the unencodable request was not sent");
                    require((co_await proxy(request("/api/ok"))).body == "a /v1/ok ", "the upstream stays usable");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("reverse proxy blames the upstream for an invalid interim response")
{
    // The HTTP/1 forwarding route, and the streaming route a cache-enabled proxy uses.
    for (const bool streamed : {false, true})
    {
        CAPTURE(streamed);
        pace::run(
            [streamed](pace::io_context& io) -> pace::task<void>
            {
                auto hinting = pace::tcp::listen({"127.0.0.1", 0});
                pace::tcp::listener b(io, {"127.0.0.1", 0});
                auto gateway = pace::tcp::listen({"127.0.0.1", 0});
                upstream second{"b"};
                g::reverse_proxy_options options;
                options.fail_timeout = 30s;
                if (streamed)
                {
                    options.cache = {.max_bytes = 65536, .max_entries = 8, .ttl = 30s, .shards = 1};
                }
                g::reverse_proxy proxy("/", {url(hinting), url(b)}, options);
                const auto serve_hints = [&]() -> pace::task<void>
                {
                    auto socket = co_await hinting.accept();
                    std::array<char, 4096> block{};
                    std::string wire;
                    while (wire.find("\r\n\r\n") == std::string::npos)
                    {
                        const auto n = co_await socket.read_some(pace::as_writable_bytes(block));
                        require(n > 0 && wire.size() < block.size(), "origin received a request head");
                        wire.append(block.data(), n);
                    }
                    // A framing field has no place in an interim response. The failure is the upstream's, never a 400.
                    std::string reply = "HTTP/1.1 103 Early Hints\r\nContent-Length: 0\r\n\r\n";
                    reply += "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
                    co_await pace::write(socket, reply);
                    (void)co_await socket.read_some(pace::as_writable_bytes(block));
                };
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(serve_hints());
                        (void)group.spawn(accept_upstream(b, second));
                        (void)group.spawn(h1::serve(gateway, proxy));
                        h1::connection client(co_await pace::tcp::connect(gateway.local_endpoint()));
                        unsigned hints = 0;
                        const auto count = [&](const h::response&) -> pace::task<void>
                        {
                            ++hints;
                            co_return;
                        };
                        const auto failed = co_await client.request(request("/"), count);
                        require(
                            failed.status == 502 && hints == 0,
                            "the invalid interim response is the upstream's fault"
                        );
                        // The failure counted against the upstream: it is cooling and the other one serves.
                        for (const auto* target : {"/1", "/2", "/3"})
                        {
                            const auto reply = co_await client.request(request(target));
                            require(
                                reply.body == std::string("b ") + target + " ",
                                "the misbehaving upstream is cooling"
                            );
                        }
                        client.close();
                        group.cancel();
                    }
                );
            }
        );
    }
}

TEST_CASE("reverse proxy ejects an upstream whose connection cannot be established in time")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener b(io, {"127.0.0.1", 0});
            upstream second{"b"};
            g::reverse_proxy_options options;
            options.timeout = 150ms;
            options.fail_timeout = 30s;
            // TEST-NET-1 is not routed: the connect hangs, or fails at once on a host without a default route.
            // Either way one failed connection, unlike one slow response, starts the cooldown.
            g::reverse_proxy proxy("/", {"http://192.0.2.1:9", url(b)}, options);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(accept_upstream(b, second));
                    const auto first = co_await proxy(request("/0"));
                    if (first.status != 504 && first.status != 502)
                    {
                        MESSAGE("Skipping: this network answers for 192.0.2.1.");
                        group.cancel();
                        co_return;
                    }
                    for (const auto* target : {"/1", "/2", "/3"})
                    {
                        const auto reply = co_await proxy(request(target));
                        require(reply.body == std::string("b ") + target + " ", "the unreachable upstream is cooling");
                    }
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("mounted HTTP/1 proxy streams an upload and an event response before either ends")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto origin = pace::tcp::listen({"127.0.0.1", 0});
            auto gateway = pace::tcp::listen({"127.0.0.1", 0});
            g::reverse_proxy proxy("/", {url(origin)});
            bool uploaded = false, received = false;
            h::router routes;
            routes.post(
                "/",
                [&](h::request, h::body_reader& input, h::body_writer& output) -> pace::task<void>
                {
                    std::string body;
                    for (auto data = co_await input.read(); !data.empty(); data = co_await input.read())
                    {
                        body += data;
                        uploaded = true;
                    }
                    require(
                        body == "firstsecond" && input.trailers().get("X-Check") == "ok",
                        "forwarded upload and trailers"
                    );
                    co_await output.start({}, 2);
                    co_await output.write("ok");
                }
            );
            routes.get(
                "/",
                [&](h::request, h::body_reader&, h::body_writer& output) -> pace::task<void>
                {
                    co_await output.start({.content_type = "text/event-stream"});
                    co_await output.write("data: first\n\n");
                    while (!received)
                    {
                        co_await pace::sleep_for(1ms);
                    }
                    co_await output.write("data: second\n\n");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(h1::serve(origin, routes));
                    (void)group.spawn(h1::serve(gateway, proxy, {.bounds = {.max_body_bytes = 1}}));
                    h1::connection client(co_await pace::tcp::connect(gateway.local_endpoint()));
                    h::request_stream flow;
                    int step = 0;
                    flow.upload = [&]() -> pace::task<std::string>
                    {
                        if (++step == 1)
                        {
                            co_return "first";
                        }
                        while (!uploaded)
                        {
                            co_await pace::sleep_for(1ms);
                        }
                        co_return step == 2 ? "second" : "";
                    };
                    flow.trailers = [] { return h::header_map{{"X-Check", "ok"}}; };
                    std::string bytes;
                    flow.receive = [&](const h::response&, h::body_reader& input) -> pace::task<void>
                    {
                        for (auto data = co_await input.read(); !data.empty(); data = co_await input.read())
                        {
                            bytes += data;
                            if (bytes.starts_with("data:"))
                            {
                                received = true;
                            }
                        }
                    };
                    auto post = request("/");
                    post.method = "POST";
                    auto result = co_await client.request(std::move(post), flow);
                    require(result.status == 200 && bytes == "ok", "streaming past the gateway buffer limit");
                    bytes.clear();
                    auto get = request("/");
                    get.headers.push_back({"Accept", "text/event-stream"});
                    result = co_await client.request(std::move(get), {.receive = flow.receive});
                    require(result.status == 200 && bytes == "data: first\n\ndata: second\n\n", "SSE through proxy");
                    client.close();
                    gateway.close();
                    origin.close();
                }
            );
        }
    );
}
