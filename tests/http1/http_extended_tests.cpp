#include <pace/http1.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/sync.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/date.hpp"
#include "http/multiplex_fields.hpp"
#include "http1/header_scan.hpp"
#include "support/handler_errors.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#if !defined(_WIN32)
#include <sys/socket.h>
#endif

namespace
{
const std::filesystem::path certificate_directory = pace::test::certificates();
using namespace std::chrono_literals;
using pace::http::request;
using pace::http::response;

using pace::test::require;

request message(std::string method = "GET", std::string target = "/")
{
    request value;
    value.method = std::move(method);
    value.target = std::move(target);
    value.headers.push_back({"Host", "localhost"});
    return value;
}

pace::task<response> route(request value)
{
    if (value.target == "/host")
    {
        co_return response{.body = std::string(value.header("Host"))};
    }
    if (value.target == "/chunks")
    {
        response result{.body = value.body.empty() ? "chunk response" : value.body};
        result.chunked = true;
        result.trailers.push_back({"X-Checksum", "verified"});
        co_return result;
    }
    if (value.target == "/trailers")
    {
        require(
            value.chunked && value.trailers.size() == 1 && value.trailers[0].name == "X-Check"
                && value.trailers[0].value == "yes",
            "request trailers were not parsed"
        );
        co_return response{.body = value.body};
    }
    if (value.target == "/empty")
    {
        co_return response{.status = 204, .body = "hidden"};
    }
    if (value.target == "/reset")
    {
        co_return response{.status = 205, .body = "hidden"};
    }
    if (value.target == "/cached")
    {
        co_return response{.status = 304, .body = "hidden"};
    }
    co_return response{.body = value.body.empty() ? value.target : value.body};
}

pace::task<void> server(std::shared_ptr<pace::tcp::listener> listener, pace::http1::limits bounds = {})
{
    co_await pace::http1::serve(*listener, route, {.bounds = bounds});
}

pace::task<std::string> raw_exchange(pace::io_context& io, pace::tcp::endpoint endpoint, std::string bytes)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(bytes));
    std::string result;
    std::array<char, 2048> buffer{};
    while (const auto count = co_await socket.read_some(pace::as_writable_bytes(buffer)))
    {
        result.append(buffer.data(), count);
        require(result.size() < 1024 * 1024, "raw response exceeded test bound");
    }
    co_return result;
}

pace::task<void> normal_client(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(server(listener));
    const auto address = listener->local_endpoint();
    auto simple = co_await pace::http1::async_get(io, address, "/simple");
    require(simple.status == 200 && simple.body == "/simple" && simple.close, "one-shot get failed");
    pace::tcp::stream socket(io);
    co_await socket.connect(address);
    pace::http1::connection client(std::move(socket));
    for (const auto* target : {"/", "/empty", "/reset", "/cached", "/chunks"})
    {
        auto incoming = co_await client.request(message("HEAD", target));
        require(
            incoming.body.empty() && incoming.trailers.empty() && client.is_open(),
            "HEAD must preserve reuse without consuming body"
        );
    }
    auto outgoing = message("POST", "/chunks");
    outgoing.body.assign("a\0b", 3);
    outgoing.chunked = true;
    outgoing.trailers.push_back({"X-Sent", "ok"});
    auto incoming = co_await client.request(outgoing);
    require(
        incoming.body == outgoing.body && incoming.chunked && incoming.trailers.size() == 1
            && incoming.trailers[0].value == "verified" && incoming.header("TRANSFER-ENCODING") == "chunked",
        "chunked client/server binary payload and trailers"
    );
    outgoing = message("POST", "/trailers");
    outgoing.body = "hello";
    outgoing.chunked = true;
    outgoing.trailers.push_back({"X-Check", "yes"});
    outgoing.keep_alive = false;
    incoming = co_await client.request(std::move(outgoing));
    require(incoming.body == "hello" && !client.is_open(), "request trailers/explicit close failed");
    bool rejected = false;
    try
    {
        co_await client.request(message());
    }
    catch (const std::logic_error&)
    {
        rejected = true;
    }
    require(rejected, "closed HTTP client accepted another request");
}

pace::task<void> ipv6_http_authority(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"::1", 0});
    io.spawn(server(listener));
    const auto endpoint = listener->local_endpoint();
    const auto result = co_await pace::http1::async_get(io, endpoint, "/host");
    require(result.body == "[::1]:" + std::to_string(endpoint.port), "IPv6 default Host must bracket the literal");
    auto outgoing = message("GET", "/host");
    outgoing.headers.front().value = "[::1]";
    const auto supplied = co_await pace::http1::async_fetch(io, endpoint, outgoing);
    require(supplied.body == "[::1]", "supplied IPv6 Host was not preserved");
}

pace::task<void> chunk_pipeline(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(server(listener));
    const auto request_bytes = std::string(
        "POST /trailers HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nTrailer: X-Check\r\n\r\n"
        "2;name=token;quoted=\"a\\\"b\"\r\nhe\r\n3 ; next=value\r\nllo\r\n0\r\nX-Check: yes\r\n\r\n"
        "GET /second HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
    );
    auto result = co_await raw_exchange(io, listener->local_endpoint(), request_bytes);
    const auto second = result.find("HTTP/1.1 200", 1);
    require(
        result.starts_with("HTTP/1.1 200") && second != std::string::npos && result.find("\r\n\r\nhello") < second
            && result.ends_with("\r\n\r\n/second"),
        "chunked parser lost pipelined bytes"
    );
    pace::tcp::stream fragmented(io);
    co_await fragmented.connect(listener->local_endpoint());
    const std::array<std::string_view, 5> pieces{
        "POST /trailers HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n",
        "5\r",
        "\nhello\r\n0\r\nX-Check:",
        " yes\r",
        "\n\r\n"
    };
    for (auto piece : pieces)
    {
        co_await fragmented.write_all(pace::as_bytes(piece));
        co_await io.sleep_for(1ms);
    }
    result.clear();
    std::array<char, 512> buffer{};
    while (const auto count = co_await fragmented.read_some(pace::as_writable_bytes(buffer)))
    {
        result.append(buffer.data(), count);
    }
    require(result.ends_with("\r\n\r\nhello"), "fragmented chunk/trailer parse failed");
}

pace::task<void> buffered_chunk_pipeline(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    pace::http1::limits bounds;
    bounds.max_chunks = 10;
    bounds.max_chunk_line_bytes = 10;
    bounds.max_body_bytes = 10;
    bounds.max_trailer_bytes = 2;
    io.spawn(server(listener, bounds));
    const auto address = listener->local_endpoint();
    const std::string head = "POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string next = "GET /next HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    for (const auto count : {0, 1, 2, 8, 9, 10})
    {
        auto chunks = head;
        for (int i = 0; i != count; ++i)
        {
            chunks += "1;x=part\r\na\r\n";
        }
        chunks.append("0;end\r\n\r\n").append(next);
        const auto result = co_await raw_exchange(io, address, std::move(chunks));
        if (count == 10)
        {
            require(result.starts_with("HTTP/1.1 413"), "chunk count includes final chunk");
            continue;
        }
        const auto reply = count ? std::string(static_cast<std::size_t>(count), 'a') : "/echo";
        require(result.find("\r\n\r\n" + reply + "HTTP/1.1 200") != std::string::npos, "wrong chunked body");
        require(result.ends_with("\r\n\r\n/next"), "chunked body consumed the next request");
    }
    const auto binary = std::string{"\0\r\n", 3};
    const auto result = co_await raw_exchange(io, address, head + "3\r\n" + binary + "\r\n0\r\n\r\n" + next);
    require(result.find("\r\n\r\n" + binary + "HTTP/1.1 200") != std::string::npos, "binary chunk changed");
    const auto invalid = co_await raw_exchange(io, address, head + "1\r\na\r\n0\r\nX: y\r\n\r\n" + next);
    require(invalid.starts_with("HTTP/1.1 431"), "trailer byte limit lost");
    const auto exact = co_await raw_exchange(io, address, head + "0000000A\r\n0123456789\r\n00\r\n\r\n" + next);
    require(exact.find("\r\n\r\n0123456789HTTP/1.1 200") != std::string::npos, "lost chunk at line limit");
    require(exact.ends_with("\r\n\r\n/next"), "chunk at line limit consumed the next request");
    const auto over = co_await raw_exchange(io, address, head + "000000001\r\nx\r\n0\r\n\r\n" + next);
    require(over.starts_with("HTTP/1.1 431"), "hexadecimal chunk size escaped the line limit");
    const auto prefix = co_await raw_exchange(io, address, head + "0x1\r\nx\r\n0\r\n\r\n" + next);
    require(prefix.starts_with("HTTP/1.1 400"), "partial hexadecimal chunk size accepted");
    const auto oversized = co_await raw_exchange(io, address, head + "9\r\n123456789\r\n2\r\nab\r\n0\r\n\r\n" + next);
    require(oversized.starts_with("HTTP/1.1 413"), "combined chunks exceeded the body limit");
}

pace::task<void> fixed_body_pipeline(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    pace::http1::limits bounds;
    bounds.max_body_bytes = 5;
    io.spawn(server(listener, bounds));
    const auto prefix = std::string("POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\n");
    const auto next = std::string("GET /second HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    for (bool fragmented : {false, true})
    {
        pace::tcp::stream socket(io);
        co_await socket.connect(listener->local_endpoint());
        if (fragmented)
        {
            co_await socket.write_all(pace::as_bytes(prefix + "he"));
            co_await io.sleep_for(1ms);
            co_await socket.write_all(pace::as_bytes("llo" + next));
        }
        else
        {
            co_await socket.write_all(pace::as_bytes(prefix + "hello" + next));
        }
        std::string result;
        std::array<char, 1024> buffer{};
        while (const auto count = co_await socket.read_some(pace::as_writable_bytes(buffer)))
        {
            result.append(buffer.data(), count);
        }
        const auto second = result.find("HTTP/1.1 200", 1);
        require(
            second != result.npos && result.find("\r\n\r\nhello") < second && result.ends_with("\r\n\r\n/second"),
            "fixed-length body consumed pipelined bytes"
        );
    }
    const auto rejected = co_await raw_exchange(
        io,
        listener->local_endpoint(),
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 6\r\n\r\nabcdef" + next
    );
    require(
        rejected.starts_with("HTTP/1.1 413") && rejected.find("HTTP/1.1 200") == rejected.npos,
        "fully buffered body bypassed size limit"
    );
}

pace::task<void> large_buffered_uploads(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    std::string payload(3 + 65536 + 262145, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<char>(i % 251);
    }
    pace::http1::limits bounds;
    bounds.max_body_bytes = payload.size();
    io.spawn(server(listener, bounds));
    const std::string next = "GET /last HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
    const std::string chunks =
        "POST /trailers HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\nTrailer: X-Check\r\n\r\n"
        "3\r\n"
        + payload.substr(0, 3) + "\r\n10000\r\n" + payload.substr(3, 65536) + "\r\n40001\r\n" + payload.substr(65539)
        + "\r\n";
    const std::array cases{
        "POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload,
        chunks + "0\r\nX-Check: yes\r\n\r\n"
    };
    for (const auto& wire : cases)
    {
        const auto result = co_await raw_exchange(io, listener->local_endpoint(), wire + next);
        require(result.starts_with("HTTP/1.1 200") && result.ends_with("\r\n\r\n/last"), "lost pipelined request");
        require(result.find("\r\n\r\n" + payload + "HTTP/1.1 200") != std::string::npos, "split upload changed bytes");
    }
    const auto rejected = co_await raw_exchange(io, listener->local_endpoint(), chunks + "1\r\nx\r\n0\r\n\r\n" + next);
    require(
        rejected.starts_with("HTTP/1.1 413") && rejected.find("HTTP/1.1 200") == std::string::npos,
        "cumulative chunk limit or close semantics lost"
    );
}

pace::task<void> request_head_windows(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    pace::http1::limits bounds;
    bounds.max_header_bytes = 16384;
    io.spawn(server(listener, bounds));
    const auto address = listener->local_endpoint();
    const auto head = [](std::size_t bytes)
    {
        std::string start = "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nX-Pad: ";
        start.resize(bytes - 4, 'x');
        return start + "\r\n\r\n";
    };
    // Split the header terminator at the small and large read boundaries. A body and
    // another large request can already be in the same read as the end of the head.
    for (auto size :
         {495u,
          496u,
          497u,
          499u,
          1007u,
          1008u,
          1009u,
          1011u,
          2031u,
          2032u,
          2033u,
          5103u,
          5104u,
          5105u,
          8192u,
          9201u,
          16384u})
    {
        const auto result = co_await raw_exchange(
            io,
            address,
            head(size) + "first" + head(4096) + "again"
                + "GET /last HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        );
        require(
            result.starts_with("HTTP/1.1 200") && result.find("\r\n\r\nfirstHTTP/1.1 200") != std::string::npos
                && result.find("\r\n\r\nagainHTTP/1.1 200") != std::string::npos && result.ends_with("\r\n\r\n/last"),
            "request head window lost data or consumed pipelined bytes"
        );
    }
    // One reply per request keeps the next head out of read-ahead. Alternate two
    // connections so a worker's spare buffer may be reused between any two reads.
    pace::http1::connection first(co_await pace::tcp::connect(address));
    pace::http1::connection second(co_await pace::tcp::connect(address));
    for (unsigned i = 0; i != 34; ++i)
    {
        for (auto* client : {&first, &second})
        {
            auto outgoing = message("POST", "/echo");
            const bool large = i < 2 || i >= 32;
            const auto pad = large ? 12288 : i < 12 ? 1400 : i < 22 ? 760 : 64;
            outgoing.headers.push_back({"X-Pad", std::string(pad, 'a')});
            outgoing.body.assign(large ? 65537 : 5, client == &first ? 'x' : 'y');
            outgoing.body.back() = static_cast<char>(i);
            const auto reply = co_await client->request(outgoing);
            require(reply.status == 200 && reply.body == outgoing.body, "resized receive window corrupted the upload");
        }
    }
    // A split, bodyless request can recycle its assembly storage while the
    // connection remains open. Verify every byte after another client uses it.
    for (const auto size : {12288u, 8512u, 14336u, 124u})
    {
        for (auto* client : {&first, &second})
        {
            auto outgoing = message("GET", "/");
            outgoing.target += std::string(size, client == &first ? 'p' : 'q');
            const auto reply = co_await client->request(outgoing);
            require(reply.status == 200 && reply.body == outgoing.target, "split request reused another target");
        }
    }
    auto oversized = head(bounds.max_header_bytes + 1);
    oversized.pop_back();
    const auto rejected = co_await raw_exchange(io, address, std::move(oversized));
    require(rejected.starts_with("HTTP/1.1 431"), "incomplete head at the configured limit must fail");

    // A small request, a burst, and the next small requests all use the
    // same connection. Split the new head at each side of its idle window.
    auto alternating = co_await pace::tcp::connect(address);
    const auto send_one = [&](const std::string& target) -> pace::task<void>
    {
        const auto wire = "GET " + target + " HTTP/1.1\r\nHost: local\r\n\r\n";
        co_await alternating.write_all(pace::as_bytes(wire));
        std::string result;
        std::array<char, 512> block{};
        while (!result.ends_with("\r\n\r\n" + target))
        {
            const auto n = co_await alternating.read_some(pace::as_writable_bytes(block));
            require(n && result.size() + n <= 512, "unexpected compact receive reply");
            result.append(block.data(), n);
        }
        require(result.starts_with("HTTP/1.1 200"), "wrong status after resizing a compact receive");
    };
    for (const auto window : {160u, 240u, 160u})
    {
        // Both GET heads fit the shortest window. Only the longer reply needs
        // the second window when sending from the consumed receive storage.
        const std::string target = window == 160 ? "/small" : "/" + std::string(60, 'w');
        for (unsigned i = 0; i < 10; ++i)
        {
            co_await send_one(target);
        }
        std::string batch;
        for (auto bytes : {window - 1, window, window + 1, window + 3, 4097u})
        {
            batch += head(bytes) + "first";
        }
        co_await alternating.write_all(pace::as_bytes(std::string_view(batch).substr(0, window)));
        co_await io.yield();
        co_await alternating.write_all(pace::as_bytes(std::string_view(batch).substr(window)));
        std::string input;
        std::array<char, 512> buf{};
        for (unsigned i = 0; i < 5; ++i)
        {
            while (input.find("\r\n\r\nfirst") == std::string::npos)
            {
                const auto n = co_await alternating.read_some(pace::as_writable_bytes(buf));
                require(n && input.size() < 2048, "missing reply after growing the request window");
                input.append(buf.data(), n);
            }
            require(input.starts_with("HTTP/1.1 200"), "unexpected status after a short header");
            input.erase(0, input.find("\r\n\r\nfirst") + 9);
        }
        require(input.empty(), "trailing response bytes");
    }
    alternating.close();

    // Two complete large heads on a persistent connection opt into a wider
    // receive. Cap that receive at a non-power-of-two limit. A smaller request
    // after a full one can carry both a body and the beginning of another head.
    bounds.max_header_bytes = 12517;
    auto limited = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(server(limited, bounds));
    for (const bool reject : {false, true})
    {
        auto client = co_await pace::tcp::connect(limited->local_endpoint());
        std::array<char, 1024> buffer{};
        const auto read = [&]() -> pace::task<std::string>
        {
            std::string result;
            while (const auto count = co_await client.read_some(pace::as_writable_bytes(buffer)))
            {
                result.append(buffer.data(), count);
                if (result.ends_with("\r\n\r\nfirst"))
                {
                    break;
                }
            }
            co_return result;
        };
        for (const auto size : {8193u, 12000u})
        {
            const auto warm = head(size) + "first";
            co_await client.write_all(pace::as_bytes(warm));
            const auto reply = co_await read();
            require(reply.starts_with("HTTP/1.1 200") && reply.ends_with("first"), "large head not consumed");
        }
        auto tail = head(bounds.max_header_bytes + static_cast<unsigned>(reject));
        if (reject)
        {
            tail.pop_back();
        }
        else
        {
            tail += "again" + head(496) + "finalGET /last HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        }
        co_await client.write_all(pace::as_bytes(tail));
        const auto reply = co_await read();
        if (reject)
        {
            require(reply.starts_with("HTTP/1.1 431"), "wider receive ignored the configured header limit");
        }
        else
        {
            require(
                reply.starts_with("HTTP/1.1 200") && reply.find("\r\n\r\nagainHTTP/1.1 200") != std::string::npos
                    && reply.find("\r\n\r\nfinalHTTP/1.1 200") != std::string::npos && reply.ends_with("/last"),
                "wider receive changed a body or lost a pipelined request"
            );
        }
    }
}

template <bool streaming>
pace::task<void> rejected_requests(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    pace::http1::limits bounds;
    bounds.max_body_bytes = 8;
    bounds.max_trailer_bytes = 48;
    bounds.max_trailer_fields = 1;
    bounds.max_chunk_line_bytes = 32;
    bounds.max_header_fields = 6;
    bounds.max_chunks = 3;
    pace::http::router routes;
    if constexpr (streaming)
    {
        bounds.max_streamed_body_bytes = 8;
        routes.post(
            "/",
            [](pace::http::request, pace::http::body_reader& input, pace::http::body_writer& output) -> pace::task<void>
            {
                for (;;)
                {
                    const auto chunk = co_await input.read();
                    if (chunk.empty())
                    {
                        break;
                    }
                }
                co_await output.start({}, 0);
            }
        );
    }
    else
    {
        routes.post("/", route);
    }
    auto serve = [](std::shared_ptr<pace::tcp::listener> owner,
                    pace::http::router handler,
                    pace::http1::limits limits) -> pace::task<void>
    { co_await pace::http1::serve(*owner, std::move(handler), {.bounds = limits}); };
    io.spawn(serve(listener, std::move(routes), bounds));

    struct test_case
    {
        std::string extra, body;
        unsigned status;
    };

    const test_case cases[]{
        {"Transfer-Encoding: chunked\r\nContent-Length: 0\r\n", "0\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n", "0\r\n\r\n", 400},
        {"Transfer-Encoding: chunked, chunked\r\n", "0\r\n\r\n", 501},
        {"Transfer-Encoding: gzip\r\n", "", 501},
        {"Transfer-Encoding: chunked\r\n", "+1\r\na\r\n0\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\n", "1\r\naXX0\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\n", "9\r\n123456789\r\n0\r\n\r\n", 413},
        {"Transfer-Encoding: chunked\r\n", "ffffffffffffffffffffffff\r\n", 400},
        {"Transfer-Encoding: chunked\r\n", "1;bad=\"unfinished\r\na\r\n0\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\n", "0\r\nContent-Length: 1\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\nTrailer: Host\r\n", "0\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\nConnection: X-Hidden\r\n", "0\r\nX-Hidden: yes\r\n\r\n", 400},
        {"Transfer-Encoding: chunked\r\n", "0\r\nX-A: one\r\nX-B: two\r\n\r\n", 431},
        {"Transfer-Encoding: chunked\r\n", "0\r\nX-A: " + std::string(48, 'x') + "\r\n\r\n", 431},
        {"Transfer-Encoding: chunked\r\n", "1;" + std::string(32, 'x') + "\r\na\r\n0\r\n\r\n", 431},
        {"Transfer-Encoding: chunked\r\n", "1\r\na\r\n1\r\nb\r\n1\r\nc\r\n0\r\n\r\n", 413},
        {"Content-Length: 0\r\nContent-Length: 0\r\n", "", 400},
        {"Content-Length: 0\r\nConnection: Content-Length\r\n", "", 400},
        {"Content-Length: 0\r\nTrailer: X-End\r\n", "", 400},
        {"X-A: a\r\nX-B: b\r\nX-C: c\r\nX-D: d\r\nX-E: e\r\nX-F: f\r\n", "", 431},
    };
    for (const auto& test : cases)
    {
        const auto bytes = "POST / HTTP/1.1\r\nHost: localhost\r\n" + test.extra + "\r\n" + test.body;
        const auto result = co_await raw_exchange(io, listener->local_endpoint(), bytes);
        require(
            result.starts_with("HTTP/1.1 " + std::to_string(test.status)),
            "rejected request returned wrong status"
        );
        require(result.find("Connection: close\r\n") != std::string::npos, "bad framing connection stayed alive");
    }
}

pace::task<void> raw_server(
    std::shared_ptr<pace::tcp::listener> listener,
    std::string response_bytes,
    bool fragment = false
)
{
    auto socket = co_await listener->accept();
    std::string head;
    std::array<char, 1024> buffer{};
    while (head.find("\r\n\r\n") == std::string::npos)
    {
        const auto count = co_await socket.read_some(pace::as_writable_bytes(buffer));
        if (!count)
        {
            co_return;
        }
        head.append(buffer.data(), count);
    }
    try
    {
        if (fragment)
        {
            for (std::size_t i = 0; i < response_bytes.size(); i += 3)
            {
                co_await socket.write_all(pace::as_bytes(std::string_view(response_bytes).substr(i, 3)));
                co_await socket.context().yield();
            }
        }
        else
        {
            co_await socket.write_all(pace::as_bytes(response_bytes));
        }
        co_await socket.close_gracefully();
    }
    catch (const std::system_error&)
    { /* Invalid-response client may close immediately. */
    }
}

pace::task<response> exchange_raw_response(
    pace::io_context& io,
    std::string response_bytes,
    pace::http1::limits bounds = {},
    std::string method = "GET"
)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(raw_server(listener, std::move(response_bytes), true));
    auto outgoing = message(std::move(method));
    co_return co_await pace::http1::async_fetch(io, listener->local_endpoint(), std::move(outgoing), bounds);
}

pace::task<void> response_framing(pace::io_context& io)
{
    auto result = co_await exchange_raw_response(
        io,
        "HTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\nHTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTrailer: X-End\r\n\r\n"
        "2\r\nhe\r\n3\r\nllo\r\n0\r\nX-End: yes\r\n\r\n"
    );
    require(
        result.body == "hello" && result.trailers.size() == 1 && result.trailers[0].value == "yes",
        "informational/chunked response parsing failed"
    );
    result = co_await exchange_raw_response(io, "HTTP/1.0 200 OK\r\n\r\nclose-delimited");
    require(result.close && result.body == "close-delimited", "EOF-delimited response failed");
    // Deliver both heads, the full binary body and surplus in one transport write.
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    const std::string binary("a\0b", 3);
    io.spawn(raw_server(
        listener,
        "HTTP/1.1 103 Hints\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n" + binary + "extra"
    ));
    pace::http1::connection client(co_await pace::tcp::connect(listener->local_endpoint()));
    unsigned hints = 0;
    auto fixed = co_await client.request(
        message(),
        [&](const response& head) -> pace::task<void>
        {
            hints += head.status == 103;
            co_return;
        }
    );
    require(hints == 1 && fixed.body == binary && fixed.close && !client.is_open(), "fixed response and surplus");
    pace::http1::limits bounds;
    bounds.max_body_bytes = 4;
    result = co_await exchange_raw_response(io, "HTTP/1.1 200 OK\r\nContent-Length: 99999\r\n\r\n", bounds, "HEAD");
    require(result.body.empty(), "HEAD incorrectly applied body size/read rules");
    result = co_await exchange_raw_response(io, "HTTP/1.1 304 Not Modified\r\nContent-Length: 99999\r\n\r\n", bounds);
    require(result.status == 304 && result.body.empty(), "304 consumed representation body");
    const std::string invalid[]{
        "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx",
        "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nConnection: Content-Length\r\n\r\nx",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nxx",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nx",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nHost: bad\r\n\r\n",
        "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 205 Reset Content\r\nContent-Length: 1\r\n\r\nx",
        "HTTP/1.1 101 Switching Protocols\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nlarge",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n",
        "HTTP/1.1 200 OK\r\n\r\ntoo large",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r",
        "HTTP/1.1 100 Continue\r\nContent-Length: 0\r\n\r\n",
    };
    for (const auto& bytes : invalid)
    {
        bool rejected = false;
        try
        {
            co_await exchange_raw_response(io, bytes, bounds);
        }
        catch (const pace::http::protocol_error&)
        {
            rejected = true;
        }
        require(rejected, "malformed/oversized response was accepted");
    }
    bounds.max_informational_responses = 1;
    bool rejected = false;
    try
    {
        co_await exchange_raw_response(io, "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Hint\r\n\r\n", bounds);
    }
    catch (const pace::http::protocol_error&)
    {
        rejected = true;
    }
    require(rejected, "unbounded informational responses accepted");
}

pace::task<void> duplicate_send(pace::http1::connection& client, bool& rejected)
{
    try
    {
        co_await client.request(message());
    }
    catch (const std::logic_error&)
    {
        rejected = true;
    }
}

pace::task<void> client_state(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(server(listener));
    pace::tcp::stream stream(io);
    co_await stream.connect(listener->local_endpoint());
    pace::http1::connection client(std::move(stream));
    // First give the connection a receive buffer large enough to lend to the next request head.
    const std::string target = "/" + std::string(1024, 'x');
    auto warm = co_await client.request(message("GET", target));
    require(warm.body == target, "warm persistent connection");
    auto invalid = message();
    invalid.headers.push_back({"Content-Length", "0"});
    bool rejected = false;
    try
    {
        co_await client.request(std::move(invalid));
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected && client.is_open(), "invalid local request should not poison a reusable connection");
    auto upload = message("POST");
    upload.body = "next request";
    auto echoed = co_await client.request(std::move(upload));
    require(echoed.body == "next request", "failed encoding left bytes in the receive buffer");
    rejected = false;
    io.spawn(duplicate_send(client, rejected));
    const auto result = co_await client.request(message());
    while (!rejected)
    {
        co_await io.yield();
    }
    require(result.status == 200 && client.is_open(), "overlap rejection poisoned active exchange");
    client.close();
}

pace::task<void> stalled_server(std::shared_ptr<pace::tcp::listener> listener)
{
    auto socket = co_await listener->accept();
    std::array<char, 1024> buffer{};
    co_await socket.read_some(pace::as_writable_bytes(buffer));
    co_await socket.context().sleep_for(1h);
}

pace::task<void> stop_later(pace::io_context& io)
{
    co_await io.sleep_for(5ms);
    io.stop();
}

pace::task<void> client_cancellation(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(stalled_server(listener));
    pace::tcp::stream stream(io);
    co_await stream.connect(listener->local_endpoint());
    pace::http1::connection client(std::move(stream));
    io.spawn(stop_later(io));
    bool cancelled = false;
    try
    {
        co_await client.request(message());
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled && !client.is_open(), "cancelling an HTTP exchange must poison and close its transport");
}

#ifdef PACE_HAS_TLS
std::string cert(const char* name)
{
    return (certificate_directory / name).string();
}

pace::task<void> secure_server(
    std::shared_ptr<pace::tcp::listener> listener,
    std::shared_ptr<pace::tls::config> configuration
)
{
    co_await pace::http1::serve(*listener, *configuration, route);
}

pace::task<void> https_exchange(pace::io_context& io)
{
    auto configuration = std::make_shared<pace::tls::config>();
    pace::tls::use_certificate_chain(*configuration, cert("localhost.pem"), cert("localhost-key.pem"));
    configuration->alpn = {"http/1.1"};
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(secure_server(listener, configuration));
    pace::tls::config trusted;
    pace::tls::load_verify_file(trusted, cert("ca.pem"));
    trusted.alpn = {"http/1.1"};
    const auto result =
        co_await pace::http1::async_get(io, trusted, listener->local_endpoint(), "localhost", "/chunks");
    require(
        result.body == "chunk response" && result.chunked && result.trailers.size() == 1,
        "HTTPS client/server chunked exchange failed"
    );
    const auto secure_url = "https://127.0.0.1:" + std::to_string(listener->local_endpoint().port) + "/url";
    require((co_await pace::http1::async_get(io, trusted, secure_url)).body == "/url", "verified URL HTTPS failed");
    bool untrusted = false;
    try
    {
        (void)co_await pace::http1::async_get(secure_url);
    }
    catch (const std::system_error&)
    {
        untrusted = true;
    }
    require(untrusted, "URL HTTPS trusted a private CA without configuration");
    bool rejected = false;
    try
    {
        co_await pace::http1::async_get(io, trusted, listener->local_endpoint(), "wrong.example", "/");
    }
    catch (const std::system_error&)
    {
        rejected = true;
    }
    require(rejected, "HTTPS accepted a wrong hostname");
    // A failed TLS peer must not end the server's accept task.
    const auto again = co_await pace::http1::async_get(io, trusted, listener->local_endpoint(), "localhost", "/again");
    require(again.body == "/again", "HTTPS handshake failure killed serving");

    auto h2_configuration = std::make_shared<pace::tls::config>();
    pace::tls::use_certificate_chain(*h2_configuration, cert("localhost.pem"), cert("localhost-key.pem"));
    h2_configuration->alpn = {"h2"};
    auto h2_listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(secure_server(h2_listener, h2_configuration));
    pace::tls::config wrong_protocol;
    pace::tls::load_verify_file(wrong_protocol, cert("ca.pem"));
    wrong_protocol.alpn = {"h2"};
    rejected = false;
    try
    {
        co_await pace::http1::async_get(io, wrong_protocol, h2_listener->local_endpoint(), "localhost");
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "HTTP/1.1 exchanged bytes on an h2-negotiated transport");
}
#endif

struct producer_state
{
    std::size_t admissions = 0, handled = 0, reads = 0, created = 0, destroyed = 0, largest_buffer = 0;
    std::uint64_t produced = 0;
};

constexpr auto case_timeout = 15s;
constexpr std::uint64_t large_response_bytes = 4 * 1024 * 1024 + 113;
constexpr std::uint64_t stalled_response_bytes = 128 * 1024 * 1024;

// Produces the body of a streamed test response on demand; destroyed with the handler on every path.
class body_producer
{
public:
    virtual ~body_producer() = default;
    virtual std::size_t read(std::span<char> output) = 0;
};

class generated_body final : public body_producer
{
public:
    generated_body(std::shared_ptr<producer_state> state, std::uint64_t length, unsigned failure = 0)
        : state_(std::move(state))
        , length_(length)
        , failure_(failure)
    {
        ++state_->created;
    }

    ~generated_body() override
    {
        ++state_->destroyed;
    }

    std::size_t read(std::span<char> output) override
    {
        ++state_->reads;
        state_->largest_buffer = std::max(state_->largest_buffer, output.size());
        if (failure_ == 1)
        {
            return 0;
        }
        if (failure_ == 2)
        {
            throw std::runtime_error("producer read failure");
        }
        if (failure_ == 3)
        {
            return output.size() + 1;
        }
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(output.size(), length_ - offset_));
        for (std::size_t index = 0; index < count; ++index)
        {
            output[index] = static_cast<char>((offset_ + index) % 251);
        }
        offset_ += count;
        state_->produced += count;
        return count;
    }

private:
    std::shared_ptr<producer_state> state_;
    std::uint64_t length_, offset_ = 0;
    unsigned failure_;
};

class open_file_body final : public body_producer
{
public:
    explicit open_file_body(std::shared_ptr<producer_state> state)
        : state_(std::move(state))
        , file_(std::tmpfile())
    {
        if (!file_)
        {
            throw std::runtime_error("cannot open temporary streaming test file");
        }
        std::array<char, 4096> block{};
        std::uint64_t offset = 0;
        while (offset < large_response_bytes)
        {
            const auto count =
                static_cast<std::size_t>(std::min<std::uint64_t>(block.size(), large_response_bytes - offset));
            for (std::size_t i = 0; i < count; ++i)
            {
                block[i] = static_cast<char>((offset + i) % 251);
            }
            if (std::fwrite(block.data(), 1, count, file_) != count)
            {
                std::fclose(file_);
                file_ = nullptr;
                throw std::runtime_error("cannot prepare streaming test file");
            }
            offset += count;
        }
        std::rewind(file_);
        ++state_->created;
    }

    ~open_file_body() override
    {
        std::fclose(file_);
        ++state_->destroyed;
    }

    std::size_t read(std::span<char> output) override
    {
        ++state_->reads;
        state_->largest_buffer = std::max(state_->largest_buffer, output.size());
        const auto count = std::fread(output.data(), 1, output.size(), file_);
        if (std::ferror(file_))
        {
            throw std::runtime_error("streaming test file read failed");
        }
        state_->produced += count;
        return count;
    }

private:
    std::shared_ptr<producer_state> state_;
    std::FILE* file_;
};

// A streaming route that pulls its body from a producer, 4 KiB at a time.
pace::task<void> produced_route(
    std::shared_ptr<producer_state> state,
    request value,
    pace::http::body_reader&,
    pace::http::body_writer& writer
)
{
    ++state->handled;
    const auto length = value.target == "/stalled" ? stalled_response_bytes : large_response_bytes;
    std::unique_ptr<body_producer> source;
    if (value.target == "/file")
    {
        source = std::make_unique<open_file_body>(state);
    }
    else
    {
        source = std::make_unique<generated_body>(
            state,
            length,
            value.target == "/broken"           ? 1
            : value.target == "/throw-source"   ? 2
            : value.target == "/overrun-source" ? 3
                                                : 0
        );
    }
    response head;
    if (value.target == "/bodyless")
    {
        head.status = 205;
    }
    const bool bodyless = value.method == "HEAD" || head.status == 205;
    co_await writer.start(std::move(head), static_cast<std::size_t>(length));
    if (bodyless)
    {
        co_return;
    }
    std::vector<char> buffer(4096);
    for (auto remaining = length; remaining != 0;)
    {
        const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), remaining));
        const auto count = source->read(std::span<char>(buffer.data(), wanted));
        if (count == 0 || count > wanted)
        {
            throw std::runtime_error("response producer returned an invalid byte count");
        }
        co_await writer.write(std::string_view(buffer.data(), count));
        remaining -= count;
    }
}

response echo_route(std::shared_ptr<producer_state> state, request value)
{
    ++state->handled;
    return response{.body = value.body.empty() ? value.target : value.body};
}

struct http_fixture
{
    std::shared_ptr<pace::tcp::listener> listener;
    std::shared_ptr<producer_state> state = std::make_shared<producer_state>();
#ifdef PACE_HAS_TLS
    std::shared_ptr<pace::tls::config> configuration;
    std::shared_ptr<pace::tls::config> trust;
#endif
};

pace::task<void> admitted_server(http_fixture fixture, pace::http1::server_options options)
{
    pace::http::router routes;
    routes.mount("/", [state = fixture.state](request value) { return echo_route(state, std::move(value)); });
    for (const auto* target :
         {"/generated", "/stalled", "/broken", "/file", "/bodyless", "/throw-source", "/overrun-source"})
    {
        routes.get(
            target,
            [state = fixture.state](request value, pace::http::body_reader& reader, pace::http::body_writer& writer)
            { return produced_route(state, std::move(value), reader, writer); }
        );
    }
#ifdef PACE_HAS_TLS
    if (fixture.configuration)
    {
        co_await pace::http1::serve(*fixture.listener, *fixture.configuration, routes, options);
        co_return;
    }
#endif
    co_await pace::http1::serve(*fixture.listener, routes, options);
}

template <class Transport>
http_fixture start_admitted_server(
    pace::io_context& io,
    std::optional<std::chrono::milliseconds> request_timeout = 1s,
    std::optional<std::chrono::milliseconds> send_timeout = 2s,
    std::shared_ptr<producer_state> state = {}
)
{
    http_fixture result;
    if (state)
    {
        result.state = std::move(state);
    }
    result.listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
    if constexpr (std::is_same_v<Transport, pace::tls::stream>)
    {
        result.configuration = std::make_shared<pace::tls::config>();
        pace::tls::use_certificate_chain(*result.configuration, cert("localhost.pem"), cert("localhost-key.pem"));
        result.configuration->alpn = {"http/1.1"};
        result.trust = std::make_shared<pace::tls::config>();
        pace::tls::load_verify_file(*result.trust, cert("ca.pem"));
        result.trust->alpn = {"http/1.1"};
    }
#endif
    pace::http1::server_options options;
    options.bounds.max_body_bytes = 2;
    options.request_timeout = request_timeout;
    options.send_timeout = send_timeout;
    options.admit = [state = result.state](const pace::http1::request_head& head)
    {
        ++state->admissions;
        require(head.header("HOST") == "localhost", "admission lost validated Host");
        if (head.target == "/unauthorized")
        {
            require(head.content_length == 1024 && !head.chunked, "admission lost parsed content length");
            return pace::http1::admission::reject(response{.status = 401, .body = "unauthorized\n"});
        }
        if (head.target == "/throw-admission")
        {
            throw std::runtime_error("admission failure");
        }
        if (head.target == "/small")
        {
            return pace::http1::admission::accept(4);
        }
        if (head.target == "/large")
        {
            return pace::http1::admission::accept(16);
        }
        if (head.target == "/zero")
        {
            return pace::http1::admission::accept(0);
        }
        return pace::http1::admission::accept();
    };
    io.spawn(admitted_server(result, options));
    return result;
}

template <class Transport>
pace::task<Transport> admitted_connect(pace::io_context& io, const http_fixture& fixture)
{
    if constexpr (std::is_same_v<Transport, pace::tcp::stream>)
    {
        Transport socket(io);
        co_await socket.connect(fixture.listener->local_endpoint());
        co_return socket;
    }
#ifdef PACE_HAS_TLS
    else
    {
        Transport socket(io, *fixture.trust);
        co_await socket.connect(fixture.listener->local_endpoint(), "localhost");
        co_return socket;
    }
#endif
}

struct close_probe_state
{
    bool response_written = false;
    bool client_done = false;
    bool peer_close_started = false;
    bool server_done = false;
};

template <class Transport>
http_fixture close_fixture(pace::io_context& io)
{
    http_fixture result;
    result.listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
#ifdef PACE_HAS_TLS
    if constexpr (std::is_same_v<Transport, pace::tls::stream>)
    {
        result.configuration = std::make_shared<pace::tls::config>();
        pace::tls::use_certificate_chain(*result.configuration, cert("localhost.pem"), cert("localhost-key.pem"));
        result.trust = std::make_shared<pace::tls::config>(
            pace::tls::config{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)}
        );
        pace::tls::load_verify_file(*result.trust, cert("ca.pem"));
    }
#endif
    return result;
}

template <class Transport>
pace::task<void> close_probe_peer(
    Transport socket,
    std::shared_ptr<close_probe_state> state,
    std::string wire,
    bool gate_close,
    bool abrupt
)
{
    socket.set_no_delay();
    std::string head;
    std::array<char, 2048> buffer{};
    while (head.find("\r\n\r\n") == std::string::npos)
    {
        const auto count = co_await socket.read_some(pace::as_writable_bytes(buffer));
        require(count != 0, "close policy peer received a truncated request");
        head.append(buffer.data(), count);
    }
    co_await socket.write_all(pace::as_bytes(wire));
    state->response_written = true;
    if (gate_close)
    {
        while (!state->client_done)
        {
            co_await socket.context().sleep_for(1ms);
        }
    }
    else if (!abrupt)
    {
        co_await socket.context().sleep_for(2ms);
    }
    state->peer_close_started = true;
    if (abrupt)
    {
        socket.close();
    }
    else
    {
        try
        {
            co_await socket.close_gracefully();
        }
        catch (const std::system_error&)
        { /* The completed no-wait client may have already closed. */
        }
    }
    state->server_done = true;
}

template <class Transport>
pace::task<void> close_probe_accept(
    http_fixture fixture,
    std::shared_ptr<close_probe_state> state,
    std::string wire,
    bool gate_close,
    bool abrupt
)
{
    auto socket = co_await fixture.listener->accept();
    if constexpr (std::is_same_v<Transport, pace::tcp::stream>)
    {
        co_await close_probe_peer(std::move(socket), std::move(state), std::move(wire), gate_close, abrupt);
    }
#ifdef PACE_HAS_TLS
    else
    {
        pace::tls::stream secure(std::move(socket), *fixture.configuration);
        secure.set_no_delay();
        co_await secure.handshake();
        co_await close_probe_peer(std::move(secure), std::move(state), std::move(wire), gate_close, abrupt);
    }
#endif
}

template <class Transport>
pace::task<void> client_close_policies(pace::io_context& io)
{
    auto fixture = close_fixture<Transport>(io);

    struct closing_case
    {
        const char* wire;
        const char* method;
        const char* body;
        unsigned status;
    };

    const closing_case complete[]{
        {"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok", "GET", "ok", 200},
        {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\nX-End: yes\r\n\r\n",
         "GET",
         "ok",
         200},
        {"HTTP/1.1 200 OK\r\nContent-Length: 999\r\nConnection: close\r\n\r\n", "HEAD", "", 200},
        {"HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n", "GET", "", 204},
        {"HTTP/1.1 304 Not Modified\r\nContent-Length: 999\r\nConnection: close\r\n\r\n", "GET", "", 304},
        {"HTTP/1.1 205 Reset Content\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", "GET", "", 205},
        // The request alone can end an otherwise persistent response.
        {"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok", "GET", "ok", 200},
    };
    for (const auto& test : complete)
    {
        auto state = std::make_shared<close_probe_state>();
        io.spawn(close_probe_accept<Transport>(fixture, state, test.wire, true, false));
        auto socket = co_await admitted_connect<Transport>(io, fixture);
        socket.set_no_delay();
        // A very long graceful budget must be ignored by no_wait. The peer's
        // close is gated on send() completion, not merely delayed on a timer.
        pace::http1::client_options options;
        options.close_linger = 1h;
        pace::http1::basic_connection<Transport> client(std::move(socket), {}, options);
        bool expired = false;
        // The gate below proves ordering. Give the shared CI runner time to
        // schedule both peers before treating a genuine deadlock as failure.
        auto deadline = io.call_after(
            2s,
            [&]
            {
                expired = true;
                client.close();
            }
        );
        auto outgoing = message(test.method);
        outgoing.keep_alive = std::string_view(test.wire).find("Connection: keep-alive") == std::string_view::npos;
        const auto result = co_await client.request(std::move(outgoing));
        deadline.cancel();
        require(
            !expired && state->response_written && !state->peer_close_started && result.status == test.status
                && result.body == test.body && result.close && !client.is_open(),
            "complete HTTP response waited for peer closure or lost framing"
        );
        state->client_done = true;
        while (!state->server_done)
        {
            co_await io.sleep_for(1ms);
        }
    }
    // EOF framing still needs peer closure, with either selected cleanup policy.
    for (auto policy : {pace::http1::client_close_policy::no_wait, pace::http1::client_close_policy::graceful})
    {
        auto state = std::make_shared<close_probe_state>();
        io.spawn(close_probe_accept<Transport>(fixture, state, "HTTP/1.0 200 OK\r\n\r\neof-body", false, false));
        pace::http1::basic_connection<Transport> client(
            co_await admitted_connect<Transport>(io, fixture),
            {},
            {.close_policy = policy}
        );
        const auto result = co_await client.request(message());
        require(
            state->peer_close_started && result.body == "eof-body" && !client.is_open(),
            "EOF-framed response completed without EOF"
        );
        state->client_done = true;
        while (!state->server_done)
        {
            co_await io.sleep_for(1ms);
        }
    }
    // Explicit graceful waits for a cooperative peer, or the configured budget.
    for (bool gate : {false, true})
    {
        auto state = std::make_shared<close_probe_state>();
        io.spawn(close_probe_accept<Transport>(fixture, state, complete[0].wire, gate, false));
        pace::http1::basic_connection<Transport> client(
            co_await admitted_connect<Transport>(io, fixture),
            {},
            {.close_policy = pace::http1::client_close_policy::graceful, .close_linger = gate ? 2ms : 1s}
        );
        const auto result = co_await client.request(message());
        require(
            state->peer_close_started != gate && result.body == "ok" && !client.is_open(),
            "graceful policy ignored peer close or configured budget"
        );
        state->client_done = true;
        while (!state->server_done)
        {
            co_await io.sleep_for(1ms);
        }
    }
    for (const char* wire :
         {"HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\nok",
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2\r\nok\r\n",
          "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n0\r\nContent-Length: 2\r\n\r\n"})
    {
        auto state = std::make_shared<close_probe_state>();
        io.spawn(close_probe_accept<Transport>(fixture, state, wire, false, false));
        pace::http1::basic_connection<Transport> client(co_await admitted_connect<Transport>(io, fixture));
        bool failed = false;
        try
        {
            co_await client.request(message());
        }
        catch (const pace::http::protocol_error&)
        {
            failed = true;
        }
        require(failed && !client.is_open(), "no-wait accepted an incomplete/malformed response");
        state->client_done = true;
        while (!state->server_done)
        {
            co_await io.sleep_for(1ms);
        }
    }
#ifdef PACE_HAS_TLS
    if constexpr (std::is_same_v<Transport, pace::tls::stream>)
    {
        for (bool framed : {false, true})
        {
            auto state = std::make_shared<close_probe_state>();
            io.spawn(
                close_probe_accept<Transport>(
                    fixture,
                    state,
                    framed ? complete[0].wire : "HTTP/1.0 200 OK\r\n\r\neof-body",
                    false,
                    true
                )
            );
            pace::http1::secure_connection client(co_await admitted_connect<Transport>(io, fixture));
            bool failed = false;
            try
            {
                const auto result = co_await client.request(message());
                require(framed && result.body == "ok", "TLS incomplete close changed a fully framed response");
            }
            catch (const std::system_error& error)
            {
                failed = error.code() == std::errc::protocol_error;
            }
            require(failed != framed && !client.is_open(), "TLS EOF framing did not require close_notify");
        }
    }
#endif
    // One-shot get/fetch must forward the selected policy and budget too.
    for (bool use_get : {false, true})
    {
        for (bool zero_budget : {false, true})
        {
            auto state = std::make_shared<close_probe_state>();
            io.spawn(close_probe_accept<Transport>(fixture, state, complete[0].wire, zero_budget, false));
            const pace::http1::client_options options{
                .close_policy = pace::http1::client_close_policy::graceful,
                .close_linger = zero_budget ? 0ms : 1s,
            };
            response result;
            if constexpr (std::is_same_v<Transport, pace::tcp::stream>)
            {
                if (use_get)
                {
                    result = co_await pace::http1::async_get(io, fixture.listener->local_endpoint(), "/", {}, options);
                }
                else
                {
                    result = co_await pace::http1::async_fetch(
                        io,
                        fixture.listener->local_endpoint(),
                        message(),
                        {},
                        options
                    );
                }
            }
#ifdef PACE_HAS_TLS
            else
            {
                if (use_get)
                {
                    result = co_await pace::http1::async_get(
                        io,
                        *fixture.trust,
                        fixture.listener->local_endpoint(),
                        "localhost",
                        "/",
                        {},
                        options
                    );
                }
                else
                {
                    result = co_await pace::http1::async_fetch(
                        io,
                        *fixture.trust,
                        fixture.listener->local_endpoint(),
                        "localhost",
                        message(),
                        {},
                        options
                    );
                }
            }
#endif
            require(
                result.body == "ok" && state->peer_close_started != zero_budget,
                "one-shot helper did not forward client close options"
            );
            state->client_done = true;
            while (!state->server_done)
            {
                co_await io.sleep_for(1ms);
            }
        }
    }
    bool rejected = false;
    try
    {
        auto socket = [&]
        {
            if constexpr (std::is_same_v<Transport, pace::tcp::stream>)
            {
                return Transport(io);
            }
#ifdef PACE_HAS_TLS
            else
                return Transport(io, *fixture.trust);
#endif
        }();
        pace::http1::basic_connection<Transport> bad(
            std::move(socket),
            {},
            {.close_policy = pace::http1::client_close_policy::graceful, .close_linger = -1ms}
        );
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "negative client close budget was accepted");
}

template <class Transport>
pace::task<void> stop_at_client_close(Transport socket)
{
    socket.set_no_delay();
    std::array<char, 2048> bytes{};
    std::string request;
    while (request.find("\r\n\r\n") == std::string::npos)
    {
        const auto count = co_await socket.read_some(pace::as_writable_bytes(bytes));
        require(count != 0, "graceful cancellation request was truncated");
        request.append(bytes.data(), count);
    }
    co_await socket.write_all(pace::as_bytes("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok"));
    // The client's FIN/close_notify proves it parsed the complete response and
    // entered graceful cleanup. Keep this side open, then cancel that wait.
    require(co_await socket.read_some(pace::as_writable_bytes(bytes)) == 0, "client did not begin graceful cleanup");
    socket.context().stop();
}

template <class Transport>
pace::task<void> graceful_stop_peer(http_fixture fixture)
{
    auto socket = co_await fixture.listener->accept();
    if constexpr (std::is_same_v<Transport, pace::tcp::stream>)
    {
        co_await stop_at_client_close(std::move(socket));
    }
#ifdef PACE_HAS_TLS
    else
    {
        pace::tls::stream secure(std::move(socket), *fixture.configuration);
        secure.set_no_delay();
        co_await secure.handshake();
        co_await stop_at_client_close(std::move(secure));
    }
#endif
}

template <class Transport>
pace::task<void> client_graceful_cancellation(pace::io_context& io)
{
    auto fixture = close_fixture<Transport>(io);
    io.spawn(graceful_stop_peer<Transport>(fixture));
    pace::http1::basic_connection<Transport> client(
        co_await admitted_connect<Transport>(io, fixture),
        {},
        {
            .close_policy = pace::http1::client_close_policy::graceful,
            .close_linger = 1h,
        }
    );
    bool cancelled = false;
    try
    {
        co_await client.request(message());
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled && !client.is_open(), "completed response swallowed cancellation during graceful cleanup");
}

template <class Transport>
pace::task<std::string> admitted_raw(
    pace::io_context& io,
    const http_fixture& fixture,
    std::string wire,
    bool expect_truncation = false
)
{
    auto socket = co_await admitted_connect<Transport>(io, fixture);
    co_await socket.write_all(pace::as_bytes(wire));
    std::array<char, 2048> buffer{};
    std::string result;
    try
    {
        while (const auto count = co_await socket.read_some(pace::as_writable_bytes(buffer)))
        {
            result.append(buffer.data(), count);
            require(result.size() < 16384, "small response exceeded bound");
        }
    }
    catch (const std::system_error&)
    {
        if (!expect_truncation)
        {
            throw;
        }
    }
    co_return result;
}

template <class Transport>
pace::task<void> admission_scenarios(pace::io_context& io)
{
    auto fixture = start_admitted_server<Transport>(io, 500ms);

    struct test_case
    {
        const char* wire;
        unsigned status;
        bool callback;
    };

    const test_case cases[]{
        {"POST /unauthorized HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1024\r\n\r\n", 401, true},
        {"POST /small HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\n", 413, true},
        {"POST /small HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\n", 413, true},
        {"POST /zero HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n1\r\n", 413, true},
        {"POST /default HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\n", 413, true},
        {"POST /throw-admission HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\n", 500, true},
        {"POST /small HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n", 400, false},
        {"POST /small HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nContent-Length: 1\r\n\r\n",
         400,
         false},
    };
    for (const auto& test : cases)
    {
        const auto callbacks = fixture.state->admissions;
        const auto result = co_await admitted_raw<Transport>(io, fixture, test.wire);
        require(
            result.starts_with("HTTP/1.1 " + std::to_string(test.status)),
            "head admission failed before withheld body upload"
        );
        require(result.find("Connection: close\r\n") != std::string::npos, "early rejection must close");
        require(fixture.state->admissions == callbacks + test.callback, "admission called before framing validation");
        require(fixture.state->handled == 0, "rejected body reached final handler");
    }
    pace::http1::basic_connection<Transport> client(co_await admitted_connect<Transport>(io, fixture));
    for (auto target : {"/small", "/large", "/small", "/large", "/zero"})
    {
        auto outgoing = message("POST", target);
        outgoing.body = target == std::string_view("/large")  ? "0123456789abcdef"
                        : target == std::string_view("/zero") ? ""
                                                              : "1234";
        outgoing.chunked = target == std::string_view("/large");
        const auto expected = outgoing.body.empty() ? std::string(target) : outgoing.body;
        const auto result = co_await client.request(std::move(outgoing));
        require(
            result.status == 200 && result.body == expected && client.is_open(),
            "keep-alive did not select fresh body limit"
        );
    }
    client.close();
    // The larger previous route must not raise the next request's limit, even
    // when both heads and the accepted body arrived in one transport read.
    const auto pipelined = co_await admitted_raw<Transport>(
        io,
        fixture,
        "POST /large HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16\r\n\r\n0123456789abcdef"
        "POST /small HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\n"
    );
    require(
        pipelined.starts_with("HTTP/1.1 200") && pipelined.find("HTTP/1.1 413") != std::string::npos,
        "pipelined route inherited previous body limit"
    );
}

template <class Transport>
pace::task<void> consume_large(pace::io_context& io, const http_fixture& fixture, const char* target)
{
    auto socket = co_await admitted_connect<Transport>(io, fixture);
    co_await socket.write_all(
        pace::as_bytes(std::string("GET ") + target + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
    );
    std::array<char, 8192> buffer{};
    std::string head;
    std::uint64_t received = 0;
    bool parsed_head = false;
    while (const auto count = co_await socket.read_some(pace::as_writable_bytes(buffer)))
    {
        std::string_view payload(buffer.data(), count);
        if (!parsed_head)
        {
            head.append(payload);
            const auto end = head.find("\r\n\r\n");
            require(head.size() < 16384, "streamed response head exceeded bound");
            if (end == std::string::npos)
            {
                continue;
            }
            require(
                head.starts_with("HTTP/1.1 200")
                    && head.find("Content-Length: " + std::to_string(large_response_bytes) + "\r\n")
                           != std::string::npos,
                "streamed response has wrong framing"
            );
            payload = std::string_view(head).substr(end + 4);
            parsed_head = true;
        }
        for (unsigned char byte : payload)
        {
            require(byte == received % 251, "streamed generated/file body corrupted");
            ++received;
        }
    }
    require(parsed_head && received == large_response_bytes, "streamed response was truncated");
}

template <class Transport>
pace::task<void> streaming_scenarios(pace::io_context& io)
{
    // The test watchdog bounds these transfers. Per-phase deadlines are exercised in deadline_scenarios.
    auto fixture = start_admitted_server<Transport>(io, std::nullopt, std::nullopt);
    for (const auto* target : {"/generated", "/file"})
    {
        const auto destroyed = fixture.state->destroyed;
        co_await consume_large<Transport>(io, fixture, target);
        require(
            fixture.state->destroyed == destroyed + 1 && fixture.state->largest_buffer <= 4096,
            "response source lifetime or buffering was unbounded"
        );
    }
    pace::http1::basic_connection<Transport> client(co_await admitted_connect<Transport>(io, fixture));
    auto reads = fixture.state->reads;
    auto result = co_await client.request(message("HEAD", "/generated"));
    require(
        result.status == 200 && result.body.empty() && fixture.state->reads == reads
            && result.header("Content-Length") == std::to_string(large_response_bytes),
        "HEAD pulled response producer"
    );
    result = co_await client.request(message("GET", "/bodyless"));
    require(
        result.status == 205 && result.body.empty() && fixture.state->reads == reads,
        "bodyless status pulled response producer"
    );
    for (const auto* target : {"/broken", "/throw-source", "/overrun-source"})
    {
        // A handler can finish after its response reached the client (io_uring completes the write later): let the
        // previous one release its source first.
        for (unsigned i = 0; fixture.state->destroyed != fixture.state->created && i < 200; ++i)
        {
            co_await io.sleep_for(5ms);
        }
        const auto destroyed = fixture.state->destroyed;
        const auto broken = co_await admitted_raw<Transport>(
            io,
            fixture,
            std::string("GET ") + target + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true
        );
        require(
            broken.starts_with("HTTP/1.1 200") && broken.ends_with("\r\n\r\n"),
            std::string("source failure must close without another status line: ") + target + " sent "
                + std::to_string(broken.size()) + " bytes"
        );
        require(
            fixture.state->destroyed == destroyed + 1,
            std::string("source failure must destroy the source before the close: ") + target
        );
    }
    client.close();
}

template <class Transport>
pace::task<void> disconnect_scenarios(pace::io_context& io)
{
    auto fixture = start_admitted_server<Transport>(io);
    auto socket = co_await admitted_connect<Transport>(io, fixture);
    co_await socket.write_all(pace::as_bytes("GET /stalled HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    std::array<char, 1024> buffer{};
    require(co_await socket.read_some(pace::as_writable_bytes(buffer)) != 0, "stream never began");
    socket.close();
    for (unsigned i = 0; fixture.state->destroyed == 0 && i < 100; ++i)
    {
        co_await io.sleep_for(5ms);
    }
    require(
        fixture.state->destroyed == 1 && fixture.state->produced < stalled_response_bytes
            && fixture.state->largest_buffer <= 4096,
        "disconnect did not release backpressured source"
    );
}

template <class Transport>
pace::task<void> deadline_scenarios(pace::io_context& io)
{
    auto fixture = start_admitted_server<Transport>(io, 40ms, 80ms);
    for (auto wire :
         {"POST /small HTTP/1.1\r\nHost:", "POST /small HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n\r\nx"})
    {
        auto socket = co_await admitted_connect<Transport>(io, fixture);
        co_await socket.write_all(pace::as_bytes(wire));
        std::array<char, 32> buffer{};
        bool closed = false;
        try
        {
            closed = co_await socket.read_some(pace::as_writable_bytes(buffer)) == 0;
        }
        catch (const std::system_error&)
        {
            closed = true;
        }
        require(closed && fixture.state->handled == 0, "receive deadline failed on partial head/body");
    }
    // A separate server whose request deadline cannot expire during a slow TLS handshake: only the
    // write deadline is under test here.
    auto stalled = start_admitted_server<Transport>(io, 2s, 80ms);
    auto socket = co_await admitted_connect<Transport>(io, stalled);
    co_await socket.write_all(pace::as_bytes("GET /stalled HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    // Never read: writes must reach backpressure, then the write deadline must
    // destroy the producer without waiting for the peer or retaining a timer.
    for (unsigned i = 0; stalled.state->destroyed == 0 && i < 100; ++i)
    {
        co_await io.sleep_for(5ms);
    }
    require(
        stalled.state->destroyed == 1 && stalled.state->produced < stalled_response_bytes
            && stalled.state->largest_buffer <= 4096,
        "write deadline did not cancel stalled response: destroyed " + std::to_string(stalled.state->destroyed)
            + ", produced " + std::to_string(stalled.state->produced) + ", largest buffer "
            + std::to_string(stalled.state->largest_buffer)
    );
    socket.close();
    // Completed phase timers must not close a later phase/request on this socket.
    auto normal = start_admitted_server<Transport>(io, 80ms, 80ms);
    pace::http1::basic_connection<Transport> client(co_await admitted_connect<Transport>(io, normal));
    for (unsigned i = 0; i < 5; ++i)
    {
        const auto result = co_await client.request(message("GET", "/ok"));
        require(result.status == 200 && client.is_open(), "stale deadline closed keep-alive connection");
        co_await io.sleep_for(25ms);
    }
    client.close();
}

template <class Transport>
pace::task<void> context_stop_scenario(pace::io_context& io, std::shared_ptr<producer_state> state)
{
    auto fixture = start_admitted_server<Transport>(io, 1s, 2s, std::move(state));
    auto socket = co_await admitted_connect<Transport>(io, fixture);
    co_await socket.write_all(pace::as_bytes("GET /stalled HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    std::array<char, 1024> buffer{};
    require(co_await socket.read_some(pace::as_writable_bytes(buffer)) != 0, "stream never began before context stop");
    io.stop();
    // run() drains the cancelled server write after this client task returns.
}

pace::task<void> serve_routes(std::shared_ptr<pace::tcp::listener> listener, pace::http::router routes)
{
    co_await pace::http1::serve(*listener, std::move(routes));
}

pace::task<void> router_contracts(pace::io_context& io)
{
    using pace::http::router;
    router routes;
    routes.get("/hello", [](request incoming) { return response{.body = incoming.target}; });
    routes.post(
        "/hello",
        [&io](request incoming) -> pace::task<response>
        {
            co_await io.yield();
            co_return response{.body = std::move(incoming.body)};
        }
    );
    require((co_await routes(message("GET", "/hello?name=PACE"))).body == "/hello?name=PACE", "query path routing");
    auto denied = co_await routes(message("DELETE", "/hello"));
    require(denied.status == 405 && denied.header("Allow") == "GET, HEAD, POST", "405 Allow routing");
    require((co_await routes(message("HEAD", "/hello"))).body == "/hello", "HEAD GET fallback");
    routes.add("HEAD", "/hello", [](request) { return response{.body = "explicit HEAD"}; });
    require((co_await routes(message("HEAD", "/hello"))).body == "explicit HEAD", "explicit HEAD priority");
    require((co_await routes(message("GET", "/missing"))).status == 404, "missing route status");
    require((co_await routes(message("GET", "/Hello"))).status == 404, "route case sensitivity");
    require((co_await routes(message("GET", "/%68ello"))).status == 404, "router unexpectedly decoded path");
    auto copy = routes;
    copy.get("/copy", [](request) { return response{}; });
    require((co_await copy(message("GET", "/copy"))).status == 200, "router copy failed to detach");
    require((co_await routes(message("GET", "/copy"))).status == 404, "router copy changed original table");
    auto moved = std::move(copy);
    copy.get("/new", [](request) { return response{}; });
    require(
        (co_await moved(message("GET", "/copy"))).status == 200
            && (co_await copy(message("GET", "/new"))).status == 200,
        "moved router lost routes or could not be reused"
    );
    for (const auto& [method, path] : std::vector<std::pair<std::string, std::string>>{
             {"GET", "/hello"},
             {"", "/"},
             {"BAD METHOD", "/"},
             {"GET", "relative"},
             {"GET", "/bad?query"},
             {"GET", "/bad#fragment"},
             {"GET", "/bad\n"}
         })
    {
        bool rejected = false;
        try
        {
            routes.add(method, path, [](request) { return response{}; });
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "invalid or duplicate route accepted");
    }
    auto life = std::make_shared<int>(7);
    std::weak_ptr<int> weak = life;
    pace::task<response> pending;
    {
        router temporary;
        temporary.get(
            "/owned",
            [&io, owned = std::make_unique<int>(35), life = std::move(life)](request) -> pace::task<response>
            {
                co_await io.yield();
                co_return response{.body = std::to_string(*owned + *life)};
            }
        );
        pending = temporary(message("GET", "/owned"));
    }
    require(!weak.expired(), "pending route lost its callable before starting");
    const auto owned_response = co_await std::move(pending);
    require(owned_response.body == "42" && weak.expired(), "async route callable lifetime");
    auto throwing = pace::http::make_handler([](request) -> response { throw std::runtime_error("route failure"); });
    bool threw = false;
    try
    {
        (void)co_await throwing(message());
    }
    catch (const std::runtime_error&)
    {
        threw = true;
    }
    require(threw, "adapter lost synchronous handler exception");
    // Captureless lambdas/function pointers need no shared callable,
    // but remain lazy and survive destruction of the adapter before first run.
    pace::task<response> stateless;
    {
        auto adapter = pace::http::make_handler(
            []() -> pace::task<response>
            {
                co_await pace::yield();
                co_return response{.body = "stateless"};
            }
        );
        stateless = adapter(message());
    }
    require((co_await std::move(stateless)).body == "stateless", "stateless coroutine adapter lifetime");
    auto delayed_throw = throwing(message()); // Must not throw before awaiting.
    threw = false;
    try
    {
        (void)co_await std::move(delayed_throw);
    }
    catch (const std::runtime_error&)
    {
        threw = true;
    }
    require(threw, "stateless handler exception was not lazy");

    struct convertible_handler
    {
        using pointer = response (*)(request);

        operator pointer() const
        {
            return [](request) { return response{.status = 500}; };
        }

        response operator()(request) const
        {
            return response{.body = "call operator"};
        }
    };

    auto convertible = pace::http::make_handler(convertible_handler{});
    require(
        (co_await convertible(message())).body == "call operator",
        "adapter used a conversion instead of invoking the callable"
    );
    auto counter =
        pace::http::make_handler([count = 0]() mutable { return response{.body = std::to_string(++count)}; });
    auto counter_copy = counter;
    require(
        (co_await counter(message())).body == "1" && (co_await counter_copy(message())).body == "2",
        "stateful handler copies no longer share callable state"
    );
    router indexed;
    for (int i = 127; i >= 0; --i)
    {
        indexed.get("/indexed/" + std::to_string(i), [i] { return response{.body = std::to_string(i)}; });
    }
    indexed.post("/indexed/64", [] { return response{}; });
    indexed.add("HEAD", "/indexed/64", [] { return response{.body = "head"}; });
    for (int i = 0; i < 128; ++i)
    {
        require(
            (co_await indexed(message("GET", "/indexed/" + std::to_string(i)))).body == std::to_string(i),
            "indexed route lookup lost a route"
        );
    }
    auto indexed_denied = co_await indexed(message("DELETE", "/indexed/64"));
    require(
        indexed_denied.status == 405 && indexed_denied.header("Allow") == "GET, POST, HEAD",
        "path grouping changed Allow registration order"
    );
    require((co_await indexed(message("HEAD", "/indexed/64"))).body == "head", "indexed HEAD priority");
    require((co_await indexed(message("GET", "/indexed/640"))).status == 404, "route matched a path prefix");
    routes.get("/fail", [](request) -> response { throw std::runtime_error("route failure"); });
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    io.spawn(serve_routes(listener, routes));
    auto wire = co_await pace::http1::async_fetch(io, listener->local_endpoint(), message("HEAD", "/hello"));
    require(wire.body.empty() && wire.header("Content-Length") == "13", "wire HEAD body suppression");
    wire = co_await pace::http1::async_get(io, listener->local_endpoint(), "/fail");
    require(wire.status == 500, "synchronous route exception did not become HTTP 500");
    auto post = message("POST", "/hello");
    post.body = "async echo";
    wire = co_await pace::http1::async_fetch(io, listener->local_endpoint(), std::move(post));
    require(wire.body == "async echo", "async router wire response");
    // Binding is lazy; a held listener makes failure deterministic without a
    // find-free-port race. The successful port-zero accept is cancelled on stop.
    bool bind_failed = false;
    try
    {
        co_await pace::http1::serve(io, listener->local_endpoint(), routes);
    }
    catch (const std::system_error&)
    {
        bind_failed = true;
    }
    require(bind_failed, "owned listener binding failure was lost");
    io.spawn(pace::http1::serve(io, {"127.0.0.1", 0}, routes));
    co_await io.yield();
}

pace::task<void> retain_listener(std::shared_ptr<pace::tcp::listener> listener, pace::task<void> serving)
{
    co_await std::move(serving);
    (void)listener;
}

pace::task<void> easy_http(pace::io_context& io)
{
    auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
    const auto authority = "127.0.0.1:" + std::to_string(listener->local_endpoint().port);
    const auto base = "http://" + authority;
    {
        pace::http1::app app;
        app.get("/", [] { return pace::http::text("hello"); })
            .get("/json", [] { return pace::http::json("{\"ok\":true}", 201); })
            .get("/html", [] { return pace::http::html("<b>hi</b>"); })
            .get(
                "/inspect",
                [](request req) { return pace::http::text(req.target + "|" + std::string(req.header("Host"))); }
            )
            .get(
                "/async",
                [value = std::make_unique<int>(42)]() -> pace::task<response>
                {
                    co_await pace::sleep_for(1ms);
                    co_return pace::http::text(std::to_string(*value));
                }
            )
            .post(
                "/echo",
                [](request req)
                {
                    return response{
                        .body = std::move(req.body),
                        .content_type = std::string(req.header("Content-Type"))
                    };
                }
            );
        io.spawn(retain_listener(listener, app.serve(*listener)));
        app.get("/after", [] { return pace::http::text("not in snapshot"); });
    }
    require((co_await pace::http1::async_get(base)).body == "hello", "URL empty target or destroyed app");
    const auto inspected = co_await pace::http1::async_get(io, base + "/inspect?q=%2F#ignored");
    require(inspected.body == "/inspect?q=%2F|" + authority, "URL query, fragment or Host");
    require((co_await pace::http1::async_get(base + "/async")).body == "42", "nullary coroutine handler lifetime");
    require((co_await pace::http1::async_get(base + "/after")).status == 404, "app serve did not snapshot routes");
    const auto json = co_await pace::http1::async_get(base + "/json");
    require(json.status == 201 && json.content_type == "application/json", "JSON helper metadata");
    require(
        (co_await pace::http1::async_get(base + "/html")).content_type == "text/html; charset=utf-8",
        "HTML helper metadata"
    );
    auto echoed = co_await pace::http1::async_post(base + "/echo", std::string("a\0b", 3), "application/custom");
    require(
        echoed.body == std::string("a\0b", 3) && echoed.content_type == "application/custom",
        "URL POST binary body or type"
    );
    request head;
    head.method = "HEAD";
    require((co_await pace::http1::async_fetch(base, std::move(head))).body.empty(), "URL HEAD body suppression");
    bool host_rejected = false;
    try
    {
        (void)co_await pace::http1::async_fetch(base, message());
    }
    catch (const std::invalid_argument&)
    {
        host_rejected = true;
    }
    require(host_rejected, "URL Host override accepted");
    for (const char* url :
         {"/relative",
          "ftp://127.0.0.1",
          "http://",
          "http://user@localhost/",
          "http://localhost:0/",
          "http://localhost:65536/",
          "http://localhost:/",
          "http://localhost:-1/",
          "http://[::1",
          "http://::1/",
          "http://[127.0.0.1]/",
          "http://a..b/",
          "http://-a/",
          "http://local%68ost/",
          "http://127.0.0.999/",
          "http://host/a b",
          "http://host/\r\n"})
    {
        bool rejected = false;
        try
        {
            (void)co_await pace::http1::async_get(url);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "malformed URL was not rejected before I/O");
    }
#ifdef PACE_HAS_DNS
    const auto named = co_await pace::http1::async_get(
        "http://localhost:" + std::to_string(listener->local_endpoint().port) + "/inspect"
    );
    require(
        named.body == "/inspect|localhost:" + std::to_string(listener->local_endpoint().port),
        "DNS URL lost hostname identity"
    );
#else
    bool no_dns = false;
    try
    {
        (void)co_await pace::http1::async_get("http://localhost/");
    }
    catch (const std::system_error& error)
    {
        no_dns = error.code() == std::errc::not_supported;
    }
    require(no_dns, "hostname URL did not explain missing DNS feature");
#endif
#ifndef PACE_HAS_TLS
    bool no_tls = false;
    try
    {
        (void)co_await pace::http1::async_get("https://127.0.0.1/");
    }
    catch (const std::system_error& error)
    {
        no_tls = error.code() == std::errc::not_supported;
    }
    require(no_tls, "https silently downgraded without TLS");
#endif
    auto v6 = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"::1", 0});
    io.spawn(server(v6));
    const auto v6_authority = "[::1]:" + std::to_string(v6->local_endpoint().port);
    require(
        (co_await pace::http1::async_get("http://" + v6_authority + "/host")).body == v6_authority,
        "IPv6 URL Host brackets"
    );
}

using test_body = std::function<pace::task<void>(pace::io_context&)>;

pace::task<void> run_body(pace::io_context& io, test_body body, bool& completed)
{
    co_await body(io);
    completed = true;
    io.stop();
}

void run_test(test_body body, pace::resource_profile profile = pace::default_resource_profile())
{
    pace::io_context io(pace::io_backend::automatic, profile);
    bool completed = false, finished = false;
    std::atomic<bool> timed_out{false};
    std::mutex mutex;
    std::condition_variable condition;
    std::thread watchdog(
        [&]
        {
            std::unique_lock lock(mutex);
            if (!condition.wait_for(lock, case_timeout, [&] { return finished; }))
            {
                timed_out = true;
                io.stop();
            }
        }
    );
    auto join = [&]
    {
        {
            std::lock_guard lock(mutex);
            finished = true;
        }
        condition.notify_one();
        watchdog.join();
    };
    try
    {
        io.spawn(run_body(io, body, completed));
        io.run();
    }
    catch (...)
    {
        join();
        throw;
    }
    join();
    require(completed && !timed_out, "HTTP test timed out or did not finish");
}
} // namespace

TEST_CASE("owned handlers, exact routes and owned listener")
{
    run_test(router_contracts);
}

TEST_CASE("HTTP/1 listener joins silent clients and keeps callback state per connection")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            enum class policy
            {
                plain,
                admission,
                error
            };
            for (const auto mode : {policy::plain, policy::admission, policy::error})
            {
                pace::tcp::listener listener(io, {"127.0.0.1", 0});
                const auto endpoint = listener.local_endpoint();
                const pace::http::handler handle = [mode]
                {
                    if (mode == policy::error)
                    {
                        throw std::runtime_error("intentional handler error");
                    }
                    return pace::http::text("ok");
                };
                pace::http1::server_options options;
                if (mode == policy::admission)
                {
                    options.admit = [seen = false](const pace::http1::request_head&) mutable
                    {
                        return std::exchange(seen, true)
                                   ? pace::http1::admission::reject(pace::http::text("later", 403))
                                   : pace::http1::admission::accept();
                    };
                }
                if (mode == policy::error)
                {
                    options.on_error = [calls = 0](const pace::http::handler_failure&) mutable
                    { return pace::http::text(std::to_string(++calls), 503); };
                }
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto serving = group.spawn(pace::http1::serve(listener, handle, options));
                        auto silent = co_await pace::tcp::connect(endpoint);
                        auto partial = co_await pace::tcp::connect(endpoint);
                        co_await partial.write_all(pace::as_bytes("GET / HTTP/1.1\r\n"));
                        pace::http1::connection first(co_await pace::tcp::connect(endpoint));
                        pace::http1::connection second(co_await pace::tcp::connect(endpoint));
                        for (auto* client : {&first, &second})
                        {
                            const auto reply = co_await client->request(message());
                            if (mode == policy::error)
                            {
                                require(reply.status == 503 && reply.body == "1", "shared error state");
                            }
                            else
                            {
                                require(reply.status == 200 && reply.body == "ok", "shared admission state");
                            }
                        }
                        if (mode == policy::admission)
                        {
                            const auto reply = co_await first.request(message());
                            require(reply.status == 403 && reply.body == "later", "admission state was lost");
                        }
                        listener.close();
                        co_await std::move(serving);
                        std::array<std::byte, 1> byte{};
                        require(co_await silent.read_some(byte) == 0, "listener left a silent client open");
                    }
                );
            }
        }
    );
}

TEST_CASE("HTTP app, URL client, response helpers and feature bounds")
{
    run_test(easy_http);
}

TEST_CASE("HTTP client/server, binary chunks, trailers and HEAD reuse")
{
    run_test(normal_client);
}

TEST_CASE("HTTP IPv6 endpoint and bracketed Host authority")
{
    run_test(ipv6_http_authority);
}

TEST_CASE("HTTP/1 consumes buffered chunks and preserves pipelined bytes and trailer limits")
{
    run_test(buffered_chunk_pipeline);
}

TEST_CASE("chunk extensions, fragmentation and pipeline preservation")
{
    run_test(chunk_pipeline);
}

TEST_CASE("HTTP/1 streaming sends a body chunk before the request finishes and preserves the next request")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.post(
                "/echo",
                [](pace::http::request, pace::http::body_reader& in, pace::http::body_writer& out) -> pace::task<void>
                {
                    co_await out.start({});
                    for (;;)
                    {
                        const auto bytes = co_await in.read();
                        if (bytes.empty())
                        {
                            break;
                        }
                        co_await out.write(bytes);
                    }
                    co_await out.write(in.trailers().get("X-End"));
                }
            );
            routes.get("/", [] { return pace::http::text("second"); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(2s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http1::serve_connection(co_await listener.accept(), routes); }
                    );
                    auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                    co_await socket.write_all(
                        pace::as_bytes(
                            "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nping"
                        )
                    );
                    std::string wire;
                    std::array<char, 2048> bytes{};
                    while (wire.find("4\r\nping\r\n") == wire.npos)
                    {
                        auto count = co_await socket.read_some(pace::as_writable_bytes(bytes));
                        require(count != 0, "closed before first response chunk");
                        wire.append(bytes.data(), count);
                    }
                    co_await socket.write_all(
                        pace::as_bytes(
                            "\r\n0\r\nX-End: end\r\n\r\nGET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
                        )
                    );
                    while (auto count = co_await socket.read_some(pace::as_writable_bytes(bytes)))
                    {
                        wire.append(bytes.data(), count);
                    }
                    require(
                        wire.find("3\r\nend\r\n0\r\n\r\nHTTP/1.1 200") != wire.npos && wire.ends_with("second"),
                        "trailers and pipeline"
                    );
                }
            );
        }
    );
}

TEST_CASE("fixed-length buffered/fragmented bodies preserve pipeline and limits")
{
    run_test(fixed_body_pipeline);
}

TEST_CASE("large fixed and chunked uploads preserve binary data, trailers, pipelining and cumulative limits")
{
    run_test(large_buffered_uploads);
}

TEST_CASE("HTTP explicit methods and HEAD fallback precede any on the selected path")
{
    using namespace pace::http;

    struct example
    {
        std::string path, target, capture;
    };

    const example paths[] = {
        {"/literal", "/literal?query=1", ""},
        {"/items/:id", "/items/42", "42"},
        {"/files/*", "/files/a/b?c", "a/b"},
#ifdef PACE_HAS_HTTP_REGEX
        {"/numeric/{id:[0-9]+}", "/numeric/123", "123"},
#endif
    };
    for (const bool dynamic : {false, true})
    {
        for (const auto& [path, target, capture] : paths)
        {
            CAPTURE(dynamic);
            CAPTURE(path);
            router routes({.dynamic = dynamic, .automatic_options = true});
            const auto fetch = [&](std::string method)
            { return pace::run(routes(message(std::move(method), target))); };
            const auto fallback = [](const request& req)
            { return text(req.method + "/" + std::string(req.path_capture(1))); };
            routes.any(path, fallback)
                .route("GET", path, [](const request& req) { return text("get " + req.method); })
                .route("*", path, [] { return text("literal star"); });
            CHECK_THROWS_AS(routes.any(path, fallback), std::invalid_argument);
            CHECK_THROWS_AS(routes.add("", path, fallback), std::invalid_argument);
            CHECK_THROWS_AS(routes.remove("", path), std::invalid_argument);
            CHECK(fetch("GET").body == "get GET");
            CHECK(fetch("HEAD").body == "get HEAD");
            CHECK(fetch("*").body == "literal star");
            CHECK(fetch("DELETE").body == "DELETE/" + capture);
            CHECK(fetch("OPTIONS").body == "OPTIONS/" + capture);
            router host({.dynamic = dynamic});
            host.host("localhost", routes);
            const auto hosted = [&](std::string method) { return pace::run(host(message(std::move(method), target))); };
            CHECK(hosted("HEAD").body == "get HEAD");
            CHECK(hosted("OPTIONS").body == "OPTIONS/" + capture);
            routes.head(path, [] { return text("explicit head"); });
            routes.options(path, [] { return text("explicit options"); });
            CHECK(fetch("HEAD").body == "explicit head");
            CHECK(fetch("OPTIONS").body == "explicit options");
            CHECK(hosted("HEAD").body == (dynamic ? "explicit head" : "get HEAD"));
            CHECK(hosted("OPTIONS").body == (dynamic ? "explicit options" : "OPTIONS/" + capture));
            const auto saved = routes.snapshot();
            CHECK(routes.remove_any(path));
            CHECK_FALSE(routes.remove_any(path));
            CHECK(fetch("*").body == "literal star");
            CHECK(fetch("DELETE").header("Allow") == "GET, *, HEAD, OPTIONS");
            CHECK(pace::run(saved(message("DELETE", target))).body == "DELETE/" + capture);
            CHECK(routes.remove("HEAD", path));
            CHECK(routes.remove("OPTIONS", path));
            CHECK(fetch("HEAD").body == "get HEAD");
            const auto automatic = fetch("OPTIONS");
            CHECK(automatic.status == 204);
            CHECK(automatic.body.empty());
            CHECK(automatic.header("Allow") == "GET, HEAD, *, OPTIONS");
            CHECK(hosted("HEAD").body == "get HEAD");
            CHECK(hosted("OPTIONS").status == (dynamic ? 204 : 200));

            // Reinstall the fallback between explicit registrations, then detach it by shape.
            routes.any(path, fallback).put(path, [] { return text("put"); });
            CHECK(fetch("PUT").body == "put");
            CHECK(routes.remove("GET", path));
            CHECK(fetch("HEAD").body == "HEAD/" + capture);
            CHECK(routes.remove_any(path));
            CHECK(fetch("HEAD").header("Allow") == "*, PUT, OPTIONS");
        }
    }
}

TEST_CASE("HTTP automatic OPTIONS shares Allow with 405 and only applies to a matched path")
{
    using namespace pace::http;
    for (const bool dynamic : {false, true})
    {
        router defaults({.dynamic = dynamic});
        const auto action = [] { return text("route"); };
        defaults.put("/", action).patch("/", action).del("/", action);
        const auto denied = pace::run(defaults(message("OPTIONS")));
        CHECK(denied.status == 405);
        CHECK(denied.header("Allow") == "PUT, PATCH, DELETE");
        router routes({.dynamic = dynamic, .automatic_options = true});
        routes.publish(defaults);
        routes.method_not_allowed([] { return text("denied"); }).not_found([] { return text("missing"); });
        routes.any("/items/*", action).get("/items/fixed", action).mount("/mounted", action);
        const auto missing = pace::run(routes(message("OPTIONS", "/missing")));
        CHECK(missing.status == 404);
        CHECK(missing.body == "missing");
        CHECK(missing.header("Allow").empty());
        CHECK(pace::run(routes(message("OPTIONS", "*"))).status == 404);
        CHECK(pace::run(routes(message("OPTIONS", "/mounted/1"))).body == "route");
        CHECK(pace::run(routes(message("OPTIONS", "/items/other"))).body == "route");
        CHECK(pace::run(routes(message("HEAD", "/items/other"))).body == "route");
        CHECK(pace::run(routes(message("OPTIONS", "/items/fixed"))).status == 204);
        CHECK(pace::run(routes(message("DELETE", "/items/fixed"))).status == 405);
        const auto custom = pace::run(routes(message("OTHER")));
        CHECK(custom.status == 405);
        CHECK(custom.body == "denied");
        CHECK(custom.header("Allow") == "PUT, PATCH, DELETE, OPTIONS");
        const auto automatic = pace::run(routes(message("OPTIONS")));
        CHECK(automatic.status == 204);
        CHECK(automatic.header("Allow") == custom.header("Allow"));
        CHECK(automatic.headers.size() == 1);
        defaults.publish(routes);
        CHECK(pace::run(defaults(message("OPTIONS"))).status == 405);
        CHECK(pace::run(defaults(message("OPTIONS"))).header("Allow") == "PUT, PATCH, DELETE");
        routes.options("/", action).get("/", action).head("/", action);
        CHECK(pace::run(routes(message("OPTIONS"))).body == "route");
        CHECK(pace::run(routes(message("OTHER"))).header("Allow") == "PUT, PATCH, DELETE, OPTIONS, GET, HEAD");

        auto nested = routes.snapshot();
        auto root = router({.dynamic = dynamic});
        root.host("localhost", std::move(nested));
        CHECK(pace::run(root(message("OPTIONS", "/items/fixed"))).status == 204);
        CHECK(pace::run(root(message("OPTIONS", "/items/any"))).body == "route");
    }
}

TEST_CASE("custom HTTP router errors keep status, Allow and the selected snapshot")
{
    for (const bool dynamic : {false, true})
    {
        pace::http::router routes({.dynamic = dynamic});
        routes.get("/items/:id", [] { return pace::http::text("ok"); });
        routes.post("/items/{id}", [] { return pace::http::text("created", 201); });
        auto original = routes.snapshot();
        routes.not_found([](const request& req) { return pace::http::json(req.target); })
            .method_not_allowed(
                [](request req) -> pace::task<response>
                {
                    co_await pace::this_context().yield();
                    auto reply = pace::http::text(req.method + " " + req.target);
                    reply.headers = {{"allow", "DELETE"}, {"Allow", "PATCH"}, {"custom", "yes"}};
                    co_return reply;
                }
            );
        auto selected = routes(message("PATCH", "/items/3"));
        auto missing = routes(message("GET", "/unknown?x=1"));
        routes.method_not_allowed({}).not_found({});
        const auto denied = pace::run(std::move(selected));
        CHECK(denied.status == 405);
        CHECK(denied.body == "PATCH /items/3");
        CHECK(denied.header("Allow") == "GET, HEAD, POST");
        CHECK(denied.header("custom") == "yes");
        CHECK(denied.headers.size() == 2);
        const auto absent = pace::run(std::move(missing));
        CHECK(absent.status == 404);
        CHECK(absent.body == "/unknown?x=1");
        CHECK(pace::run(original(message("GET", "/absent"))).body == "Not Found\n");
        CHECK(pace::run(routes(message("GET", "/absent"))).body == "Not Found\n");
        CHECK(pace::run(routes(message("DELETE", "/items/3"))).body == "Method Not Allowed\n");
        CHECK(pace::run(routes(message("GET", "/items/3"))).body == "ok");
    }
}

TEST_CASE("HTTP/1 request field reuse isolates saved requests, names, values and indexing flags")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto& io = pace::this_context();
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<request> saved;
            const std::string long_target = "/items?q=" + std::string(2017, 'u');
            const std::string token(320, 'z');
            pace::http::handler handle = [&](request&& incoming)
            {
                if (incoming.target == "/move")
                {
                    saved.push_back(std::move(incoming));
                }
                else
                {
                    saved.push_back(incoming);
                    for (auto& field : incoming.headers)
                    {
                        field.never_index = true;
                    }
                }
                return pace::http::text("ok");
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(4s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    const auto endpoint = listener.local_endpoint();
                    (void)group.spawn(pace::http1::serve(listener, handle, {.bounds = {.max_header_fields = 5}}));
                    const auto wire =
                        "GET " + long_target + " HTTP/1.1\r\nHost: example.org\r\nX-First: " + token
                        + "\r\nX-Second: 1\r\nX-Second: 2\r\n\r\n"
                          "GET /new HTTP/1.1\r\nHost: second.test\r\nX-Empty:\r\n\r\n"
                          "GET /single HTTP/1.1\r\nHost: third.test\r\n\r\n"
                          "GET /move HTTP/1.1\r\nHost: fourth.test\r\nA: 1\r\nB: 2\r\nC: 3\r\nD: 4\r\n\r\n"
                          "GET /last HTTP/1.1\r\nHost: fifth.test\r\nConnection: close\r\n\r\n";
                    const auto result = co_await raw_exchange(io, endpoint, wire);
                    require(
                        result.ends_with("\r\n\r\nok") && saved.size() == 5,
                        "incomplete recycled request pipeline"
                    );
                    const auto rejected = co_await raw_exchange(
                        io,
                        endpoint,
                        "GET / HTTP/1.1\r\nHost: x\r\nA: 1\r\nB: 2\r\nC: 3\r\nD: 4\r\nE: 5\r\n\r\n"
                    );
                    require(rejected.starts_with("HTTP/1.1 431"), "reused storage ignored field limit");
                    const auto fresh = co_await raw_exchange(
                        io,
                        endpoint,
                        "GET /fresh HTTP/1.1\r\nHost: fresh.test\r\nConnection: close\r\n\r\n"
                    );
                    require(
                        fresh.starts_with("HTTP/1.1 200") && saved.size() == 6,
                        "failed parse affected next connection"
                    );
                    listener.close();
                }
            );
            require(saved[0].target == long_target && saved[0].header("X-First") == token, "long fields overwritten");
            require(saved[0].headers.size() == 4 && saved[0].headers[3].value == "2", "duplicate field lost");
            require(
                saved[1].headers.size() == 2 && saved[1].headers[1].value.empty()
                    && saved[1].headers[1].name == "X-Empty",
                "old header visible after shrink"
            );
            require(saved[2].headers.size() == 1 && saved[2].header("Host") == "third.test", "inline storage changed");
            require(saved[3].target == "/move" && saved[3].header("D") == "4", "moved fields were recycled");
            require(
                saved[5].headers.size() == 2 && saved[5].header("Host") == "fresh.test",
                "new connection saw old fields"
            );
            for (const auto& req : saved)
            {
                for (const auto& field : req.headers)
                {
                    require(!field.never_index, "stale indexing flag");
                }
            }
        }
    );
}

TEST_CASE("HTTP/1 suspended handlers retain their request while another connection reuses buffers")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::async_event paused(io);
            pace::async_event resume(io);
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto endpoint = listener.local_endpoint();
            const auto make_request = [](char id, std::size_t length)
            {
                auto outgoing = message("GET", "/" + std::string(length, id));
                if (length > 1)
                {
                    outgoing.headers.append("X-Item", std::string(length / 2, id));
                    outgoing.headers.append("X-Item", std::string(1, id));
                }
                return outgoing;
            };
            const std::array sent{
                make_request('a', 2017),
                make_request('b', 1536),
                make_request('c', 1),
                make_request('d', 3072),
                make_request('e', 1),
                make_request('f', 1)
            };
            std::vector<request> saved;
            pace::http::handler handle = [&](const request& incoming) -> pace::task<response>
            {
                saved.push_back(incoming);
                if (saved.size() == 1)
                {
                    paused.set();
                    co_await resume.wait();
                }
                // Read the live request after resuming, independently of its saved copy.
                response reply{.body = incoming.target};
                for (const auto value : incoming.headers.get_all("X-Item"))
                {
                    reply.headers.append("X-Item", std::string(value));
                }
                co_return reply;
            };
            const auto exchange = [](pace::http1::connection& client, const request& outgoing) -> pace::task<void>
            {
                const auto reply = co_await client.request(outgoing);
                require(reply.status == 200 && !reply.close && reply.body == outgoing.target, "wrong response body");
                require(
                    std::ranges::equal(reply.headers.get_all("X-Item"), outgoing.headers.get_all("X-Item")),
                    "response lost, reordered or retained fields"
                );
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, handle));
                    auto first = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::http1::connection client(co_await pace::tcp::connect(endpoint));
                            co_await exchange(client, sent[0]);
                            co_await exchange(client, sent[4]);
                        }
                    );
                    co_await paused.wait();
                    pace::http1::connection second(co_await pace::tcp::connect(endpoint));
                    for (std::size_t i = 1; i <= 3; ++i)
                    {
                        co_await exchange(second, sent[i]);
                    }
                    resume.set();
                    co_await std::move(first);
                    co_await exchange(second, sent[5]);
                    listener.close();
                }
            );
            require(saved.size() == sent.size(), "missing request copy");
            for (std::size_t i = 0; i < sent.size(); ++i)
            {
                require(saved[i].target == sent[i].target, "saved request target changed");
                require(
                    std::ranges::equal(saved[i].headers.get_all("X-Item"), sent[i].headers.get_all("X-Item")),
                    "saved request fields changed"
                );
            }
        }
    );
}

TEST_CASE("HTTP/1 preserves framing field order independence and error precedence")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            pace::http1::limits bounds;
            bounds.max_header_fields = 2;
            io.spawn(server(listener, bounds));
            const auto address = listener->local_endpoint();
            const std::string post = "POST /echo HTTP/1.1\r\n";
            auto wire = post + "content-length:\t2 \r\nhost: example.com\r\n\r\nab";
            wire += post + "Transfer-Encoding: chunked\r\nHost: [::1]\r\n\r\n2\r\ncd\r\n0\r\n\r\n";
            wire += "GET /host HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            const auto result = co_await raw_exchange(io, address, std::move(wire));
            require(result.find("\r\n\r\nabHTTP/1.1 200") != std::string::npos, "lost fixed body");
            require(result.find("\r\n\r\ncdHTTP/1.1 200") != std::string::npos, "lost chunked body");
            require(result.ends_with("\r\n\r\nlocalhost"), "retained previous Host");

            struct rejection
            {
                std::string_view fields;
                unsigned status;
            };
            constexpr rejection cases[]{
                {"Content-Length: 0\r\n", 400},
                {"Transfer-Encoding: chunked\r\n", 400},
                {"Host: x\r\nhost: y\r\n", 400},
                {"Host: [::1]x\r\nContent-Length: 0\r\n", 400},
                {"Host: x\r\nContent-Length: +0\r\n", 400},
                {"Host: x\r\nTransfer-Encoding: gzip\r\n", 501},
                {"Transfer-Encoding: gzip\r\nBad Name: x\r\n", 400},
                {"Host: x\r\nContent-Length: invalid\r\nX-Extra: x\r\n", 431},
            };
            for (const auto& test : cases)
            {
                const auto reply = co_await raw_exchange(io, address, post + std::string(test.fields) + "\r\n");
                require(reply.starts_with("HTTP/1.1 " + std::to_string(test.status)), "wrong framing error");
                require(reply.find("Connection: close\r\n") != std::string::npos, "accepted invalid framing");
            }
        }
    );
}

TEST_CASE("HTTP/1 pipelined extension fields preserve equal-width changes and framing decisions")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<request> saved;
            const auto capture = [&](const request& incoming)
            {
                saved.push_back(incoming);
                return pace::http::text(incoming.target);
            };
            pace::http1::app app;
            app.get("/items", capture).post("/items", capture);
            app.get(
                "/defer",
                [&](request incoming) -> pace::task<response>
                {
                    co_await io.yield();
                    saved.push_back(std::move(incoming));
                    co_return pace::http::text("deferred");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(app.serve(listener, {.bounds = {.max_header_fields = 5}}));
                    const auto address = listener.local_endpoint();
                    const auto wire = co_await raw_exchange(
                        io,
                        address,
                        "GET /items?a HTTP/1.1\r\nX-Key: red\r\nHost: a.test\r\nConnection: Keep-Alive\r\n\r\n"
                        "GET /items?b HTTP/1.1\r\nY-Key: sky\r\nhOsT: b.test\r\nconnection: keep-alive\r\n\r\n"
                        "POST /items?c HTTP/1.1\r\nX-ID: 1\r\nContent-Length: 2\r\nHost: c.test\r\nX-ID: 2\r\n\r\nab"
                        "POST /items?d HTTP/1.1\r\nx-id: 3\r\ncOnTeNt-LeNgTh: 1\r\nHost: d.test\r\nX-ID: 4\r\n\r\nc"
                        "POST /items?e HTTP/1.1\r\nAccept: */*\r\nHost: e.test\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "2\r\nde\r\n0\r\n\r\n"
                        "GET /defer HTTP/1.1\r\nX-Empty:\r\nHost: f.test\r\n\r\n"
                        "GET /items?g HTTP/1.1\r\nX-Empty:\r\nHost: g.test\r\neXpEcT: another\r\n\r\n"
                    );
                    require(saved.size() == 6, "lost or dispatched an invalid request");
                    require(saved[0].target == "/items?a" && saved[0].header("X-Key") == "red", "first copy changed");
                    require(
                        saved[1].target == "/items?b" && saved[1].headers[0].name == "Y-Key"
                            && saved[1].header("Y-Key") == "sky" && saved[1].header("host") == "b.test",
                        "same length reused stale bytes"
                    );
                    require(saved[2].body == "ab" && saved[2].headers[3].value == "2", "lost duplicate field");
                    require(saved[3].body == "c" && saved[3].headers[0].name == "x-id", "changed length or case");
                    require(saved[4].chunked && saved[4].body == "de", "lost chunked body");
                    require(
                        !saved[5].chunked && saved[5].body.empty() && saved[5].headers.size() == 2
                            && saved[5].header("Host") == "f.test",
                        "stale fields on async dispatch"
                    );
                    require(wire.find("\r\n\r\n/items?eHTTP/1.1 200") != std::string::npos, "wrong reply order");
                    require(wire.find("\r\n\r\ndeferredHTTP/1.1 417") != std::string::npos, "lost Expect error");
                    const auto nominated = co_await raw_exchange(
                        io,
                        address,
                        "POST /items HTTP/1.1\r\nX-ID: x\r\nHost: h.test\r\nConnection: keep-alive\r\n"
                        "Transfer-Encoding: chunked\r\nTrailer: Keep-Alive\r\n\r\n0\r\n\r\n"
                    );
                    require(nominated.starts_with("HTTP/1.1 400"), "allowed a connection-specific trailer");
                    const auto over_limit = co_await raw_exchange(
                        io,
                        address,
                        "GET /items HTTP/1.1\r\nX-ID: x\r\nHost: h.test\r\nExpect: another\r\n"
                        "Accept: */*\r\nUser-Agent: agent\r\nX-Extra: over\r\n\r\n"
                    );
                    require(over_limit.starts_with("HTTP/1.1 431"), "Expect error took priority over the field limit");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 pipelined heads preserve each method, body and final parse error")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = std::make_shared<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0});
            io.spawn(server(listener));
            std::string pipeline;
            for (unsigned i = 0; i < 16; ++i)
            {
                pipeline += "HEAD /skip HTTP/1.1\r\nHost: test\r\n\r\n";
                pipeline += "POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 3\r\n\r\n";
                pipeline += std::to_string(100 + i);
            }
            pipeline += "HEAD /bad HTTP/1.1\r\nMissing-Colon\r\n\r\n";
            const auto wire = co_await raw_exchange(io, listener->local_endpoint(), std::move(pipeline));
            auto rest = std::string_view(wire);
            const auto consume = [&](std::string_view status)
            {
                const auto end = rest.find("\r\n\r\n");
                require(
                    rest.starts_with(status) && end != std::string_view::npos,
                    "missing or reordered pipelined head"
                );
                rest.remove_prefix(end + 4);
            };
            for (unsigned i = 0; i < 16; ++i)
            {
                consume("HTTP/1.1 200");
                consume("HTTP/1.1 200");
                require(rest.starts_with(std::to_string(100 + i)), "wrong pipelined body");
                rest.remove_prefix(3);
            }
            consume("HTTP/1.1 400");
            require(rest.empty(), "a rejected HEAD leaked a body");
        }
    );
}

TEST_CASE("request head windows preserve pipelined bodies and enforce the header limit")
{
    run_test(request_head_windows);
}

TEST_CASE("request smuggling and resource-limit rejection")
{
    run_test(rejected_requests<false>);
    run_test(rejected_requests<true>);
}

TEST_CASE("client informational, EOF framing and malformed responses")
{
    run_test(response_framing);
}

TEST_CASE("client validation and overlapping exchange protection")
{
    run_test(client_state);
}

TEST_CASE("cancellation closes pending HTTP exchange")
{
    run_test(client_cancellation);
}

TEST_CASE("TCP validated admission, early rejection and per-route body limits")
{
    run_test(admission_scenarios<pace::tcp::stream>);
}

TEST_CASE("TCP framed completion, EOF and configurable client close policy")
{
    run_test(client_close_policies<pace::tcp::stream>);
}

TEST_CASE("TCP context stop cancels graceful client cleanup")
{
    run_test(client_graceful_cancellation<pace::tcp::stream>);
}

TEST_CASE("TCP bounded generated/file response and bodyless producer handling")
{
    run_test(streaming_scenarios<pace::tcp::stream>);
}

TEST_CASE("TCP disconnect cancels and releases response producer")
{
    run_test(disconnect_scenarios<pace::tcp::stream>);
}

TEST_CASE("TCP request/write deadlines and keep-alive timer cancellation")
{
    run_test(deadline_scenarios<pace::tcp::stream>);
}

TEST_CASE("HTTP/1 keeps independent deadlines after an earlier connection leaves")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            using stream = pace::tcp::stream;
            auto patient = start_admitted_server<stream>(io, 5s);
            auto short_lived = start_admitted_server<stream>(io, 25ms);
            auto waiting = start_admitted_server<stream>(io, 120ms);

            // Arm the latest deadline first, then insert an earlier one.
            auto kept = co_await admitted_connect<stream>(io, patient);
            co_await kept.write_all(pace::as_bytes("GET /ok HTTP/1.1\r\nHo"));
            auto first = co_await admitted_connect<stream>(io, short_lived);
            co_await first.write_all(pace::as_bytes("GET /ok HTTP/1.1\r\n"));
            std::vector<stream> stalled;
            for (unsigned i = 0; i < 4; ++i)
            {
                auto peer = co_await admitted_connect<stream>(io, waiting);
                co_await peer.write_all(pace::as_bytes("GET /ok HTTP/1.1\r\n"));
                stalled.push_back(std::move(peer));
            }
            // Remove the front and one interior entry. Their old wakeups
            // must neither close the survivor nor lose another deadline.
            first.close();
            stalled[1].close();
            std::array<char, 128> block{};
            for (auto& peer : stalled)
            {
                if (!peer.is_open())
                {
                    continue;
                }
                bool closed = false;
                try
                {
                    closed = co_await peer.read_some(pace::as_writable_bytes(block)) == 0;
                }
                catch (const std::system_error&)
                {
                    closed = true;
                }
                require(closed, "a stalled HTTP connection lost its deadline");
            }
            co_await kept.write_all(pace::as_bytes("st: localhost\r\nConnection: close\r\n\r\n"));
            std::string reply;
            while (const auto count = co_await kept.read_some(pace::as_writable_bytes(block)))
            {
                reply.append(block.data(), count);
            }
            require(
                reply.starts_with("HTTP/1.1 200 ") && waiting.state->handled == 0,
                "a departed connection changed another HTTP deadline"
            );
        }
    );
}

TEST_CASE("TCP context stop cancels streamed response")
{
    auto stopped = std::make_shared<producer_state>();
    run_test([stopped](pace::io_context& io) { return context_stop_scenario<pace::tcp::stream>(io, stopped); });
    require(
        stopped->destroyed == 1 && stopped->produced < stalled_response_bytes,
        "TCP context stop retained producer"
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("HTTPS verified HTTP/1.1 with chunked trailers")
{
    run_test(https_exchange);
}

TEST_CASE("HTTPS preserves fragmented and pipelined heads when reusing the response buffer")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto fixture = close_fixture<pace::tls::stream>(io);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto secure =
                                co_await pace::tls::accept(co_await fixture.listener->accept(), *fixture.configuration);
                            co_await pace::http1::serve_connection(
                                std::move(secure),
                                [](request value)
                                {
                                    response result{.body = value.target};
                                    if (value.target == "/invalid")
                                    {
                                        result.headers.push_back({"X-Partial", "discard"});
                                        result.headers.push_back({"Content-Length", "123"});
                                    }
                                    return result;
                                }
                            );
                        }
                    );
                    auto client = co_await admitted_connect<pace::tls::stream>(io, fixture);
                    co_await client.write_all(pace::as_bytes("GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n"));
                    co_await client.write_all(pace::as_bytes("GET /two HTTP/1.1\r\nHo"));
                    co_await client.write_all(
                        pace::as_bytes("st: localhost\r\n\r\nGET /invalid HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    );
                    std::string replies;
                    std::array<char, 1024> buffer{};
                    while (const auto n = co_await client.read_some(pace::as_writable_bytes(buffer)))
                    {
                        replies.append(buffer.data(), n);
                    }
                    require(replies.find("\r\n\r\n/firstHTTP/1.1 200") != replies.npos, "first response boundary");
                    require(replies.find("\r\n\r\n/twoHTTP/1.1 500") != replies.npos, "pipelined response boundary");
                    require(replies.ends_with("\r\n\r\nInternal Server Error\n"), "replacement response body");
                    require(replies.find("X-Partial") == replies.npos, "invalid response prefix reached the transport");
                    co_await client.shutdown_write();
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("HTTPS retains split and pipelined requests around complete TLS record bodies")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto fixture = close_fixture<pace::tls::stream>(io);
            std::string body(10237, 'x');
            body.replace(8180, 4, "\r\n\r\n");
            std::vector<request> replies;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto secure =
                                co_await pace::tls::accept(co_await fixture.listener->accept(), *fixture.configuration);
                            pace::http1::server_options options;
                            options.bounds.max_body_bytes = body.size();
                            co_await pace::http1::serve_connection(
                                std::move(secure),
                                [&](request value) -> pace::task<response>
                                {
                                    co_await io.yield();
                                    replies.push_back(std::move(value));
                                    co_return response{.body = replies.back().target};
                                },
                                options
                            );
                        }
                    );
                    auto client = co_await admitted_connect<pace::tls::stream>(io, fixture);
                    const auto fixed = "POST /whole HTTP/1.1\r\nHost: localhost\r\nContent-Length: "
                                       + std::to_string(body.size()) + "\r\n\r\n" + body;
                    const auto first = fixed + "GET /next HTTP/1.1\r\nHo";
                    const auto second =
                        "st: localhost\r\n\r\nPOST /split HTTP/1.1\r\nHost: localhost\r\nContent-Length: "
                        + std::to_string(body.size()) + "\r\n\r\n" + body.substr(0, 9000);
                    const auto last =
                        body.substr(9000)
                        + "POST /chunks HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n27fd\r\n"
                        + body + "\r\n0\r\n\r\nPOST /limit HTTP/1.1\r\nHost: localhost\r\nContent-Length: "
                        + std::to_string(body.size() + 1) + "\r\n\r\n";
                    for (const auto* part : {&first, &second, &last})
                    {
                        co_await client.write_all(pace::as_bytes(*part));
                    }
                    std::string wire;
                    std::array<char, 1024> block{};
                    while (const auto n = co_await client.read_some(pace::as_writable_bytes(block)))
                    {
                        wire.append(block.data(), n);
                    }
                    require(
                        wire.find("\r\n\r\n/chunksHTTP/1.1 413") != std::string::npos,
                        "TLS read-ahead bypassed the body limit or changed response order"
                    );
                }
            );
            require(
                replies.size() == 4 && replies[0].body == body && replies[1].target == "/next"
                    && replies[1].body.empty() && replies[2].body == body && replies[3].body == body,
                "TLS record reuse changed an earlier body or the next head"
            );
        }
    );
}

TEST_CASE("HTTPS echoes across record boundaries and returns to buffered writes")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto fixture = close_fixture<pace::tls::stream>(io);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto secure =
                                co_await pace::tls::accept(co_await fixture.listener->accept(), *fixture.configuration);
                            co_await pace::http1::serve_connection(
                                std::move(secure),
                                [](request value)
                                {
                                    return response{
                                        .body = std::move(value.body),
                                        .content_type = "application/octet-stream"
                                    };
                                }
                            );
                        }
                    );
                    pace::http1::secure_connection client(co_await admitted_connect<pace::tls::stream>(io, fixture));
                    for (auto size : {1, 10240, 16383, 16384, 65537, 8193, 0})
                    {
                        auto outgoing = message("POST", "/echo");
                        const std::string bytes(static_cast<std::size_t>(size), static_cast<char>(size % 251));
                        outgoing.body = bytes;
                        outgoing.keep_alive = size != 0;
                        const auto result = co_await client.request(std::move(outgoing));
                        require(
                            result.status == 200 && result.body == bytes && client.is_open() == (size != 0)
                                && result.header("Content-Length") == std::to_string(size),
                            "a watched TLS write changed a body, length or connection lifetime"
                        );
                    }
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("HTTPS observes cancellation queued by the handler before writing a buffered response")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto fixture = close_fixture<pace::tls::stream>(io);
            pace::cancellation_source stop;
            auto cancel = [&]() -> pace::task<void>
            {
                stop.request_cancellation();
                co_return;
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<bool>
                        {
                            auto secure =
                                co_await pace::tls::accept(co_await fixture.listener->accept(), *fixture.configuration);
                            auto work = pace::http1::serve_connection(
                                std::move(secure),
                                [&](request)
                                {
                                    io.spawn(cancel());
                                    return response{.body = "cancelled response"};
                                }
                            );
                            try
                            {
                                co_await pace::task_access::bind(std::move(work), stop.token());
                            }
                            catch (const std::system_error& error)
                            {
                                co_return error.code() == std::errc::operation_canceled;
                            }
                            co_return false;
                        }
                    );
                    auto client = co_await admitted_connect<pace::tls::stream>(io, fixture);
                    co_await client.write_all(pace::as_bytes("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"));
                    require(co_await std::move(server), "connection did not report cancellation");
                    std::array<std::byte, 128> received{};
                    std::size_t count = 0;
                    try
                    {
                        count = co_await client.read_some(received);
                    }
                    catch (const std::system_error&)
                    {
                        // A cancelled connection can end before close_notify.
                    }
                    require(count == 0, "cancelled response reached the peer");
                }
            );
        }
    );
}

TEST_CASE("TLS validated admission, early rejection and per-route body limits")
{
    run_test(admission_scenarios<pace::tls::stream>);
}

TEST_CASE("TLS framed completion, authenticated EOF and configurable client close policy")
{
    run_test(client_close_policies<pace::tls::stream>);
}

TEST_CASE("TLS context stop cancels graceful client cleanup")
{
    run_test(client_graceful_cancellation<pace::tls::stream>);
}

TEST_CASE("TLS bounded generated/file response and bodyless producer handling")
{
    run_test(streaming_scenarios<pace::tls::stream>);
}

TEST_CASE("TLS disconnect cancels and releases response producer")
{
    run_test(disconnect_scenarios<pace::tls::stream>);
}

TEST_CASE("TLS request/write deadlines and keep-alive timer cancellation")
{
    run_test(deadline_scenarios<pace::tls::stream>);
}

TEST_CASE("TLS context stop cancels streamed response")
{
    auto stopped = std::make_shared<producer_state>();
    run_test([stopped](pace::io_context& io) { return context_stop_scenario<pace::tls::stream>(io, stopped); });
    require(
        stopped->destroyed == 1 && stopped->produced < stalled_response_bytes,
        "TLS context stop retained producer"
    );
}
#endif

TEST_CASE("HTTP router retains a plain coroutine handler after destruction")
{
    pace::run(
        []() -> pace::task<void>
        {
            pace::task<response> buffered;
            std::weak_ptr<std::string> capture;
            {
                auto state = std::make_shared<std::string>("owned target");
                capture = state;
                pace::http::handler plain = [state](request) -> pace::task<response>
                {
                    co_await pace::yield();
                    co_return response{.body = *state};
                };
                pace::http::router routes;
                routes.get("/", std::move(plain));
                buffered = routes(message());
            }
            require(!capture.expired(), "plain handler lost its coroutine lambda");
            const auto result = co_await std::move(buffered);
            require(result.body == "owned target", "plain handler target did not survive the router");
        }
    );
}

TEST_CASE("HTTP handler around a router retains its routes after destruction")
{
    pace::run(
        []() -> pace::task<void>
        {
            for (const bool hosts : {false, true})
            {
                pace::task<response> buffered;
                {
                    pace::http::router routes;
                    routes.get(
                        "/",
                        [](request incoming) -> pace::task<response>
                        {
                            co_await pace::yield();
                            co_return response{.body = incoming.target};
                        }
                    );
                    pace::http::router outer;
                    if (hosts)
                    {
                        outer.host("example.com", routes);
                    }
                    const pace::http::handler handle = hosts ? std::move(outer) : std::move(routes);
                    request incoming;
                    incoming.method = "GET";
                    incoming.target = "/";
                    incoming.headers.push_back({"Host", "example.com"});
                    buffered = handle(std::move(incoming));
                }
                const auto result = co_await std::move(buffered);
                require(result.body == "/", "a handler's router did not survive the handler");
            }
        }
    );
}

TEST_CASE("HTTP handlers prefer a const request and preserve ownership for explicit value and rvalue arguments")
{
    struct overloaded
    {
        response operator()(const request&) const
        {
            return response{.body = "read"};
        }

        response operator()(request&& req) const
        {
            return response{.body = std::move(req).target};
        }
    };

    pace::http::router routes;
    routes.get("/either", overloaded{});
    // MSVC can instantiate a discarded specialization while probing the value
    // signature. Check the adapter's decision and the type actually delivered.
    auto generic = [](auto&& req)
    {
        require(std::is_same_v<decltype(req), const request&>, "generic handler received a mutable request");
        return response{.body = req.target};
    };
    static_assert(pace::http::detail::handler_access::reads_request<decltype(generic)>());
    routes.get("/generic", generic);
    routes.get(
        "/stream",
        [](auto&& req, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            require(std::is_same_v<decltype(req), const request&>, "stream handler received a mutable request");
            co_await pace::yield();
            co_await writer.start({}, req.target.size());
            co_await writer.write(req.target);
        }
    );
    CHECK(pace::run(routes(message("GET", "/either"))).body == "read");
    CHECK(pace::run(routes(message("GET", "/generic"))).body == "/generic");
    CHECK(pace::run(routes(message("GET", "/stream"))).body == "/stream");

    routes.post("/auto-value", [](auto req) { return response{.body = std::move(req.body)}; });
    routes.post("/value", [](request req) { return response{.body = std::move(req.body)}; });
    routes.post("/rvalue", [](request&& req) { return response{.body = std::move(req).body}; });
    for (const auto* path : {"/value", "/auto-value", "/rvalue"})
    {
        auto req = message("POST", path);
        constexpr std::size_t body_size = 1U << 20;
        req.body.assign(body_size, 'a');
        const auto* data = req.body.data();
        const auto reply = pace::run(routes(std::move(req)));
        CHECK(reply.body.data() == data);
        CHECK(reply.body.size() == body_size);
    }
}

TEST_CASE("HTTP streaming any keeps its selected method and captures across dynamic removal")
{
    using namespace pace::http;
    const auto stream = [](request req, body_reader&, body_writer& writer) -> pace::task<void>
    {
        const auto data = req.method + "/" + std::string(req.path_param("id"));
        co_await writer.start({}, data.size());
        co_await writer.write(data);
    };
    for (const bool dynamic : {false, true})
    {
        router routes({.dynamic = dynamic, .automatic_options = true});
        routes.any("/raw", stream).get("/raw", [] { return text("buffered"); });
        const auto literal = make_handler(routes);
        CHECK(detail::select_stream(literal, message("OPTIONS", "/raw?x")));
        CHECK_FALSE(detail::select_stream(literal, message("GET", "/raw")));
        CHECK_FALSE(detail::select_stream(literal, message("HEAD", "/raw")));
        routes.any("/items/:id", stream).get("/items/{name}", [] { return text("buffered"); });
        const auto handle = make_handler(routes);
        auto saved = message("OPTIONS", "/items/42");
        const auto* selected = detail::select_stream(handle, saved);
        REQUIRE(selected);
        routes.update([](router& next) { require(next.remove_any("/items/{key}"), "remove fallback by shape"); });
        CHECK(detail::select_stream(handle, saved) == selected);
        const auto work = pace::run(detail::invoke_buffered_stream(*selected, std::move(saved)));
        CHECK(work.body == "OPTIONS/42");
        auto fresh = message("OPTIONS", "/items/43");
        CHECK((detail::select_stream(handle, fresh) != nullptr) == !dynamic);
        CHECK(pace::run(handle(std::move(fresh))).status == (dynamic ? 204 : 200));
        CHECK(routes.remove("GET", "/items/:id"));
        CHECK(pace::run(routes(message("OPTIONS", "/items/44"))).status == 404);
    }
}

TEST_CASE("HTTP streaming selection skips only impossible exact path lengths")
{
    const auto stream = [](const request&, pace::http::body_reader&, pace::http::body_writer&) -> pace::task<void>
    { co_return; };
    const auto long_path = "/" + std::string(66, 'x');
    for (bool dynamic : {false, true})
    {
        pace::http::router routes({.dynamic = dynamic});
        routes.get("/ws", stream);
        routes.get(long_path, stream);
        routes.add("CONNECT", "/", stream);
        routes.get("/ordinary", [] { return response{}; });
        auto handle = pace::http::make_handler(routes);
        auto matches = [&](std::string method, std::string target)
        {
            auto incoming = message(std::move(method), std::move(target));
            return pace::http::detail::select_stream(handle, incoming) != nullptr;
        };
        CHECK(matches("GET", "/ws?name=more"));
        CHECK(matches("HEAD", "/ws"));
        CHECK(matches("CONNECT", "localhost:443"));
        CHECK(matches("GET", long_path));
        CHECK_FALSE(matches("POST", "/ws"));
        CHECK_FALSE(matches("GET", "/xx"));
        CHECK_FALSE(matches("GET", "/ordinary"));
        REQUIRE(routes.remove("GET", "/ws"));
        CHECK(matches("GET", "/ws") == !dynamic);
        handle = pace::http::make_handler(routes);
        CHECK_FALSE(matches("GET", "/ws"));
        CHECK(matches("GET", long_path + "?short"));
        routes.post("/files/{name}", stream);
        handle = pace::http::make_handler(routes);
        CHECK(matches("POST", "/files/abc?token=x"));
        CHECK(matches("POST", "/files/" + std::string(120, 'f')));
    }

    pace::http::router mounted;
    mounted.mount("/download", stream);
    const auto handle = pace::http::make_handler(mounted);
    CHECK(pace::http::detail::select_stream(handle, message("GET", "/download/a/b/c?query")));
}

TEST_CASE("HTTP streaming adapters retain a request passed by reference")
{
    pace::run(
        []() -> pace::task<void>
        {
            const auto check = []<class Request>() -> pace::task<void>
            {
                const auto target = "/" + std::string(150, 'r');
                pace::task<response> streamed;
                {
                    auto handle = pace::http::make_handler(
                        [expected = target](Request incoming, pace::http::body_reader&, pace::http::body_writer& writer)
                            -> pace::task<void>
                        {
                            co_await pace::yield();
                            require(incoming.target == expected, "streaming handler lost the request head");
                            co_await writer.start({}, incoming.target.size());
                            co_await writer.write(incoming.target);
                        }
                    );
                    auto wrapped = pace::http::make_handler(std::move(handle));
                    require(
                        pace::http::detail::select_stream(wrapped, message("GET", target)) != nullptr,
                        "stream adapter was hidden"
                    );
                    streamed = wrapped(message("GET", target));
                }
                const auto reply = co_await std::move(streamed);
                require(reply.body == target, "stream invocation did not retain the head");
            };
            co_await check.template operator()<const request&>();
            co_await check.template operator()<request&&>();
        }
    );
}

TEST_CASE("HTTP/1 route deadlines apply to the request reads and response writes")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get(
                "/long",
                [](const request&, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({}, 4);
                    co_await pace::sleep_for(150ms);
                    co_await writer.write("long");
                }
            );
            // A response the client never reads: the send timeout closes the connection under the handler's write.
            pace::channel<bool> write_failed(pace::this_context(), 1);
            routes.get(
                "/write",
                [&](const request&, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({});
                    const std::string block(std::size_t{1024} * 1024, 'x');
                    try
                    {
                        for (;;)
                        {
                            co_await writer.write(block);
                        }
                    }
                    catch (const std::system_error&)
                    {
                        (void)write_failed.try_send(true);
                        throw;
                    }
                }
            );
            routes.post(
                "/read",
                [](const request&, pace::http::body_reader& reader, pace::http::body_writer& writer) -> pace::task<void>
                {
                    const auto body = co_await reader.read();
                    co_await writer.start({}, body.size());
                    co_await writer.write(body);
                }
            );
            unsigned admitted = 0;
            pace::http1::server_options options{
                .admit =
                    [&](const pace::http1::request_head&)
                {
                    ++admitted;
                    return pace::http1::admission{.max_body_bytes = 8};
                },
                .request_timeout = 100ms,
                .send_timeout = 200ms
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes, options));

                    const auto wire = [&](std::string_view request) -> pace::task<std::string>
                    {
                        auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await socket.write_all(pace::as_bytes(request));
                        std::string reply;
                        std::array<std::byte, 1024> bytes{};
                        while (const auto size = co_await socket.read_some(bytes))
                        {
                            reply.append(pace::as_string_view(std::span(bytes).first(size)));
                        }
                        co_return reply;
                    };
                    const auto streamed =
                        co_await wire("GET /long HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
                    require(streamed.ends_with("long"), "request timeout cut off response writes");
                    {
                        auto idle_reader = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await idle_reader.write_all(pace::as_bytes("GET /write HTTP/1.1\r\nHost: test\r\n\r\n"));
                        const auto failed = co_await write_failed.receive();
                        require(failed.value_or(false), "send timeout left the handler writing to a stalled client");
                    }
                    const auto stalled =
                        co_await wire("POST /read HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\n\r\n");
                    require(stalled.empty(), "streamed body did not time out");
                    const auto oversized =
                        co_await wire("POST /read HTTP/1.1\r\nHost: test\r\nContent-Length: 9\r\n\r\n");
                    require(oversized.starts_with("HTTP/1.1 413"), "streaming route skipped the admission body limit");
                    require(admitted == 4, "streaming listener skipped admission");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 early streaming rejection closes gracefully with an unfinished upload")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.post(
                "/",
                [](request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({.status = 413}, 4);
                    co_await writer.write("stop");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(2s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes));
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    co_await peer.write_all(
                        pace::as_bytes("POST / HTTP/1.1\r\nHost: test\r\nContent-Length: 32768\r\n\r\n")
                    );
                    std::string wire;
                    std::array<std::byte, 256> bytes{};
                    while (wire.find("\r\n\r\n") == wire.npos)
                    {
                        const auto count = co_await peer.read_some(bytes);
                        require(count != 0, "connection closed before rejection");
                        wire.append(pace::as_string_view(std::span(bytes).first(count)));
                    }
                    require(wire.find("Connection: close\r\n") != wire.npos, "rejection advertised keep-alive");
                    const std::string tail(32768, 'x');
                    co_await peer.write_all(pace::as_bytes(tail));
                    co_await peer.shutdown_write();
                    while (const auto count = co_await peer.read_some(bytes))
                    {
                        wire.append(pace::as_string_view(std::span(bytes).first(count)));
                    }
                    require(wire.ends_with("stop"), "peer did not receive a complete rejection followed by EOF");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 reads a large streaming echo while uploading and stops on an early final response")
{
    pace::run(
        []() -> pace::task<void>
        {
            constexpr std::size_t size = 8 * 1024 * 1024;
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.post(
                "/echo",
                [size](request, pace::http::body_reader& reader, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({}, size);
                    while (true)
                    {
                        const auto data = co_await reader.read();
                        if (data.empty())
                        {
                            break;
                        }
                        co_await writer.write(data);
                    }
                }
            );
            routes.post(
                "/stop",
                [](request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({.status = 413}, 3);
                    co_await writer.write("sto");
                }
            );
            const pace::http1::limits limits{.max_body_bytes = size};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes, {.bounds = {.max_body_bytes = 8}}));
                    auto stream = co_await pace::tcp::connect(listener.local_endpoint());
                    pace::http1::connection client(std::move(stream), limits);
                    auto outgoing = message("POST", "/echo");
                    outgoing.body.assign(size, 'x');
                    outgoing.chunked = true;
                    const auto echo = co_await client.request(outgoing);
                    require(
                        echo.body == outgoing.body && client.is_open(),
                        "upload and response stalled under backpressure"
                    );
                    outgoing.target = "/stop";
                    const auto rejected = co_await client.request(std::move(outgoing));
                    require(
                        rejected.status == 413 && rejected.body == "sto" && !client.is_open(),
                        "early final response lost"
                    );
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 field boundaries preserve the first complete separator and the resume offset")
{
    using namespace pace::http1::header_scan;
    for (std::size_t offset = 0; offset < 64; ++offset)
    {
        std::string bytes(offset, 'x');
        bytes.append("\r\n\r\n\r\nNext: ");
        bytes.append(35, '\r');
        bytes.append("\n\r\n");
        for (std::size_t length = offset; length <= offset + 8; ++length)
        {
            const auto input = std::string_view(bytes).substr(0, length);
            CHECK(find_fields_end(input) == input.find("\r\n\r\n"));
            CHECK(find_crlf(input) == input.find("\r\n"));
        }
        for (std::size_t start = 0; start <= bytes.size() + 1; ++start)
        {
            CHECK(find_fields_end(bytes, start) == bytes.find("\r\n\r\n", start));
        }
        bytes[offset + 1] = '\0';
        CHECK(find_crlf(bytes) == bytes.find("\r\n"));
        CHECK(find_fields_end(bytes) == bytes.find("\r\n\r\n"));
    }
    CHECK(find_fields_end("\r\n\r\n", std::string_view::npos) == std::string_view::npos);
}

TEST_CASE("HTTP/1 field delimiters survive overlapping unaligned windows without using bytes beyond the view")
{
    using namespace pace::http1::header_scan;
    for (std::size_t padding = 0; padding < 32; ++padding)
    {
        for (std::size_t boundary = 57; boundary < 99; ++boundary)
        {
            std::string bytes(padding + boundary, 'u');
            bytes.replace(padding + 28, 4, "\r\n\r\0", 4);
            bytes.replace(padding + 47, 4, "\r\r\n\n");
            bytes.append("\r\n\r\n\r\n");
            const auto text = std::string_view(bytes).substr(padding);
            for (std::size_t length = boundary; length <= text.size(); ++length)
            {
                const auto input = text.substr(0, length);
                CHECK(find_fields_end(input) == input.find("\r\n\r\n"));
                CHECK(find_fields_end(input, boundary + 1) == input.find("\r\n\r\n", boundary + 1));
                CHECK(find_crlf(input.substr(50)) == input.substr(50).find("\r\n"));
            }
        }
    }
}

TEST_CASE("HTTP/1 header scanning agrees with the scalar grammar at vector boundaries")
{
    using namespace pace::http1::header_scan;
    CHECK_FALSE(valid_target({}));
    const auto valid_multiplexed = [](std::string_view value)
    {
        return valid_value_scalar(value)
               && (value.empty()
                   || (value.front() != ' ' && value.front() != '\t' && value.back() != ' ' && value.back() != '\t'));
    };
    for (std::size_t offset = 0; offset < 48; ++offset)
    {
        for (unsigned byte = 0; byte < 256; ++byte)
        {
            std::string value(64, 'x');
            value[offset] = static_cast<char>(byte);
            CHECK(valid_value(value) == valid_value_scalar(value));
            CHECK(pace::http::multiplex_fields::valid_field_value(value) == valid_multiplexed(value));
            CHECK(valid_target(value) == (byte > 0x20 && byte != 0x7f));
            const bool target_byte = byte > 0x20 && byte != 0x7f;
            const bool field_byte = byte == '\t' || (byte >= 0x20 && byte != 0x7f);
            CHECK(pace::http::field_scan::valid_prefix<true>(value) == (target_byte ? value.size() : offset));
            CHECK(pace::http::field_scan::valid_prefix<false>(value) == (field_byte ? value.size() : offset));
            value.resize(offset + 1);
            CHECK(pace::http::field_scan::valid_prefix<true>(value) == (target_byte ? value.size() : offset));
            CHECK(pace::http::field_scan::valid_prefix<false>(value) == (field_byte ? value.size() : offset));
            CHECK(valid_value(value) == valid_value_scalar(value));
            CHECK(pace::http::multiplex_fields::valid_field_value(value) == valid_multiplexed(value));
            CHECK(valid_target(value) == (byte > 0x20 && byte != 0x7f));
        }
        std::string head(offset, '\r');
        head.append("\r\n");
        CHECK(find_crlf(head) == head.find("\r\n"));
        head.append(64, 'x');
        head.append("\r\n");
        CHECK(find_crlf(head) == head.find("\r\n"));
        head[offset + 1] = ' ';
        CHECK(find_crlf(head) == head.find("\r\n"));
    }
    CHECK(find_crlf(std::string(64, '\r')) == std::string_view::npos);
    for (unsigned byte = 0; byte < 256; ++byte)
    {
        const std::string name(1, static_cast<char>(byte));
        const bool token = (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9')
                           || std::string_view("!#$%&'*+-.^_`|~").find(name.front()) != std::string_view::npos;
        CHECK(pace::http::multiplex_fields::valid_regular_field(name, "x") == token);
        const bool uri = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9')
                         || std::string_view("-._~!$&'()*+,;=").find(name.front()) != std::string_view::npos;
        const bool path = uri || std::string_view(":@/?").find(name.front()) != std::string_view::npos;
        CHECK(pace::http::multiplex_fields::valid_path("/" + name, "GET") == path);
        CHECK(pace::http::multiplex_fields::valid_authority("a" + name + "b") == uri);
        CHECK(pace::http::multiplex_fields::valid_authority("a" + name + "b:42") == uri);
        CHECK(pace::http::multiplex_fields::valid_authority("host:" + name) == (byte >= '0' && byte <= '9'));
        CHECK(pace::http::multiplex_fields::valid_host_field("a" + name + "b:42") == (uri && byte != ','));
        CHECK(pace::http::multiplex_fields::valid_host_field("host:" + name) == (byte >= '0' && byte <= '9'));
        CHECK(pace::http::multiplex_fields::valid_authority("[v1." + name + "]") == (uri || byte == ':'));
    }
}

TEST_CASE("HTTP Host fields retain authority syntax and reject combined names")
{
    using namespace pace::http::multiplex_fields;
    for (const auto* value :
         {"site:",
          "site:8443",
          "one,two",
          "host%2Cname",
          "site%20:80",
          "site%3a:443",
          "[::1]:443",
          "[v1.x]:7",
          "[v1.x,y]:7"})
    {
        const std::string_view host = value;
        CHECK(valid_authority(host));
        CHECK(valid_host_field(host) == (host.find(',') == std::string_view::npos));
    }
    for (const auto* value :
         {"", ":", ":80", "site:1:2", "site:xx", "site%2", "%:a", "site:%31", "site%2:80", "site%20@:80", "[::1]bad"})
    {
        CHECK_FALSE(valid_authority(value));
        CHECK_FALSE(valid_host_field(value));
    }
}

TEST_CASE("multiplexed path validation agrees with URI grammar across whole and overlapping blocks")
{
    namespace fields = pace::http::multiplex_fields;
    for (const auto width : {15U, 16U, 17U, 30U, 31U, 32U, 33U, 49U, 80U})
    {
        std::string data(width + 3, '/');
        const std::string_view path(data.data() + 3, width);
        for (unsigned pos = 1; pos < width; ++pos)
        {
            for (unsigned c = 0; c < 256; ++c)
            {
                data[3 + pos] = static_cast<char>(c);
                CHECK(fields::valid_path(path, "GET") == fields::valid_uri_chars(path, fields::path_characters));
            }
            data[3 + pos] = '/';
            for (const auto* suffix : {"%0f", "%ff?q=x", "%", "%0", "%zz", "%aZ"})
            {
                const std::string escaped = std::string(path.substr(0, pos)) + suffix;
                CHECK(fields::valid_path(escaped, "GET") == fields::valid_uri_chars(escaped, fields::path_characters));
            }
        }
    }
}

TEST_CASE("HTTP/1 header_timeout closes idle connections and fails a slow head")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            const auto handle = pace::http::make_handler([] { return pace::http::text("ok"); });
            const pace::http1::server_options options{.header_timeout = 50ms};
            for (const bool partial : {false, true})
            {
                pace::tcp::stream client(io);
                co_await client.connect(listener.local_endpoint());
                if (partial)
                {
                    co_await client.write_all(pace::as_bytes("GET / HTTP/1.1\r\nHost: local"));
                }
                bool timed_out = false;
                try
                {
                    co_await pace::http1::serve_connection(co_await listener.accept(), handle, options);
                }
                catch (const std::system_error& error)
                {
                    timed_out = error.code() == std::errc::timed_out;
                }
                require(timed_out == partial, "header_timeout: idle closes, a partial head fails");
            }
            bool rejected = false;
            try
            {
                co_await pace::http1::serve(listener, handle, {.header_timeout = 0ms});
            }
            catch (const std::invalid_argument&)
            {
                rejected = true;
            }
            require(rejected, "a zero header_timeout was accepted");
        }
    );
}

TEST_CASE("HTTP datagram tunnels drop and count datagrams beyond the receive queue")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::tcp::stream client(io);
            co_await client.connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            pace::http::datagram_tunnel sender(pace::http::tunnel::own(std::move(client)));
            pace::http::datagram_tunnel receiver(pace::http::tunnel::own(std::move(server)));
            const std::array<std::byte, 1> payload{std::byte{7}};
            for (int i = 0; i < 40; ++i)
            {
                require(co_await sender.send(payload), "a sequential capsule datagram was dropped");
            }
            co_await io.sleep_for(50ms);
            const auto first = co_await receiver.receive();
            require(first && first->size() == 1, "first datagram");
            require(receiver.dropped_incoming() > 0, "an overflowing receive queue did not count its drops");
            bool oversized = false;
            try
            {
                const std::vector<std::byte> huge(sender.max_payload_size() + 1);
                (void)co_await sender.send(huge);
            }
            catch (const std::system_error& error)
            {
                oversized = error.code() == std::errc::message_size;
            }
            require(oversized, "an oversized datagram did not fail with message_size");
        }
    );
}

namespace
{
// Reads from `socket` into `wire` until it holds `mark`.
pace::task<void> read_until(pace::tcp::stream& socket, std::string& wire, std::string_view mark)
{
    std::array<std::byte, 4096> bytes{};
    while (wire.find(mark) == std::string::npos)
    {
        const auto count = co_await socket.read_some(bytes);
        require(count != 0, "connection closed before the expected bytes");
        wire.append(pace::as_string_view(std::span(bytes).first(count)));
    }
}

// Everything the server sends until it closes the connection.
pace::task<std::string> read_to_end(pace::tcp::stream& socket)
{
    std::string wire;
    std::array<std::byte, 4096> bytes{};
    while (const auto count = co_await socket.read_some(bytes))
    {
        wire.append(pace::as_string_view(std::span(bytes).first(count)));
    }
    co_return wire;
}

std::size_t occurrences(std::string_view text, std::string_view part)
{
    std::size_t count = 0;
    for (auto at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
    {
        ++count;
    }
    return count;
}
} // namespace

TEST_CASE("HTTP/1 receives isolated keep-alive heads and resumes a fragmented upload with read-ahead")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::vector<request> calls;
            const auto handle = pace::http::handler(
                [&](const request& req)
                {
                    calls.push_back(req);
                    return pace::http::text(req.target + "=" + req.body);
                }
            );
            pace::http1::server_options options;
            options.bounds.max_header_bytes = 1024;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, options));
                    // Wait for each reply so the next head cannot already be in read-ahead.
                    std::string wire;
                    co_await client.write_all(pace::as_bytes("GET /first HTTP/1.1\r\nHost: test\r\n\r\n"));
                    co_await read_until(client, wire, "\r\n\r\n/first=");
                    wire.clear();
                    co_await client.write_all(pace::as_bytes("HEAD /next HTTP/1.1\r\nHost: test\r\n\r\n"));
                    co_await read_until(client, wire, "\r\n\r\n");
                    require(
                        wire.find("Content-Length: 6\r\n") != std::string::npos && wire.ends_with("\r\n\r\n"),
                        "HEAD"
                    );
                    wire.clear();
                    co_await client.write_all(
                        pace::as_bytes("POST /fixed HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\n\r\nabc")
                    );
                    co_await read_until(client, wire, "\r\n\r\n/fixed=abc");
                    require(wire.starts_with("HTTP/1.1 200"), "surplus bytes after HEAD");
                    const std::string prefix =
                        "POST /chunk HTTP/1.1\r\nHost: b\r\nTransfer-Encoding: chunked\r\nX-Pad: ";
                    const std::string head = prefix + std::string(1024 - prefix.size() - 4, 'x') + "\r\n\r\n";
                    const auto rest =
                        head
                        + "2\r\nde\r\n1\r\nf\r\n0\r\n\r\nGET /last HTTP/1.1\r\nHost: c\r\nConnection: close\r\n\r\n";
                    co_await client.write_all(pace::as_bytes(rest));
                    wire = co_await read_to_end(client);
                    require(
                        wire.find("\r\n\r\n/chunk=defHTTP/1.1 200") != std::string::npos,
                        "wrong body or read-ahead"
                    );
                    require(wire.ends_with("\r\n\r\n/last="), "missing final request");
                }
            );
            require(calls.size() == 5 && calls[1].method == "HEAD", "wrong request count or method");
            require(calls[2].header("Host") == "a" && calls[2].body == "abc", "changed saved request");
            require(calls[3].chunked && calls[3].header("Host") == "b", "fragmented head");
        }
    );
}

TEST_CASE("HTTP/1 field scans stop at the first delimiter and keep only complete field values")
{
    using pace::http1::header_scan::parse_fields;
    for (const auto length : {0U, 1U, 14U, 15U, 16U, 17U, 31U, 32U, 33U})
    {
        const std::string value(length, 'x');
        pace::http::header_map headers;
        parse_fields(headers, "X: \t" + value + "a\tb \t\r\nY:\r\n", 2);
        REQUIRE(headers.size() == 2);
        CHECK(headers[0].value == value + "a\tb");
        CHECK(headers[1].value.empty());
        for (const auto* suffix : {"\nY: z\r\n", "\rX: z\r\n", "\r", "\x7f\r\n"})
        {
            pace::http::header_map invalid;
            CHECK_THROWS_AS(parse_fields(invalid, "X: " + value + suffix, 2), pace::http::protocol_error);
        }
    }
}

TEST_CASE("HTTP/1 validates request-line separators and applies Early-Data per method on reused fields")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<request> calls;
            const auto handle = pace::http::handler(
                [&](const request& req)
                {
                    calls.push_back(req);
                    return pace::http::text("ok");
                }
            );
            const auto exchange = [&](std::string pending, std::size_t count = 1) -> pace::task<std::string>
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                pace::http1::server_options options;
                options.bounds.max_requests_per_connection = count;
                co_await pace::http1::serve_connection(std::move(server), handle, options, pace::as_bytes(pending));
                co_return co_await read_to_end(client);
            };
            for (const auto* line :
                 {"GET",
                  "GET HTTP/1.1",
                  "GET  HTTP/1.1",
                  "GET /a b HTTP/1.1",
                  "GET /  HTTP/1.0",
                  "GET /abcdefghijklmno\t HTTP/1.1",
                  "GET /1234567890123456\x7f HTTP/1.1"})
            {
                const auto wire = co_await exchange(std::string(line) + "\r\nHost: test\r\n\r\n");
                CHECK(wire.starts_with("HTTP/1.1 400 "));
            }
            const auto unsupported = co_await exchange("GET / HTTP/1.2\r\nHost: test\r\n\r\n");
            CHECK(unsupported.starts_with("HTTP/1.1 505 "));
            CHECK(calls.empty());
            const auto legacy = co_await exchange("GET /old HTTP/1.0\r\n\r\n");
            CHECK(legacy.find(" 200 ") != std::string::npos);
            REQUIRE(calls.size() == 1);
            CHECK(calls.front().version == "HTTP/1.0");
            calls.clear();
            const std::string fields = " HTTP/1.1\r\nHost: test\r\neArLy-DaTa: 1\r\n\r\n";
            const auto wire = co_await exchange(
                "GET /warm HTTP/1.1\r\nHost: test\r\n\r\nGET /safe" + fields + "GET /safe" + fields
                    + "POST /plain HTTP/1.1\r\nHost: test\r\n\r\nPATCH /blocked" + fields,
                5
            );
            CHECK(occurrences(wire, "HTTP/1.1 200 ") == 4);
            CHECK(occurrences(wire, "HTTP/1.1 425 ") == 1);
            REQUIRE(calls.size() == 4);
            CHECK(calls[2].header("Early-Data") == "1");
            CHECK_FALSE(calls[2].early_data);
            CHECK(calls.back().target == "/plain");

            // Match header_map::get even on conflicting duplicates. Repeat
            // a full head, then share another field section across methods.
            calls.clear();
            const std::string plain = " HTTP/1.1\r\nHost: test\r\nEarly-Data: 0\r\nearly-data: 1\r\n\r\n";
            const std::string marked = " HTTP/1.1\r\nHost: test\r\nearly-data: 1\r\nEarly-Data: 0\r\n\r\n";
            const auto duplicates = co_await exchange(
                "GET /warm HTTP/1.1\r\nHost: test\r\n\r\nPOST /ok" + plain + "POST /ok" + plain + "POST /ok" + plain
                    + "GET /safe" + marked + "GET /safe" + marked + "PATCH /blocked" + marked,
                7
            );
            CHECK(occurrences(duplicates, "HTTP/1.1 200 ") == 6);
            CHECK(occurrences(duplicates, "HTTP/1.1 425 ") == 1);
            REQUIRE(calls.size() == 6);
            REQUIRE(calls[3].headers.size() == 3);
            CHECK(calls[3].header("Early-Data") == "0");
            CHECK(calls[3].headers[2].value == "1");
            REQUIRE(calls.back().headers.size() == 3);
            CHECK(calls.back().header("Early-Data") == "1");
            CHECK(calls.back().headers[2].value == "0");
        }
    );
}

TEST_CASE("HTTP/1 rebases a validated field section when a new pipeline starts")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<std::string> calls;
            const auto handle = pace::http::make_handler(
                [&](const request& req)
                {
                    calls.push_back(req.method + req.target + "@" + std::string(req.header("Host")) + "=" + req.body);
                    return pace::http::text("ok");
                }
            );
            const auto exchange =
                [&](std::string pending, std::size_t limit, std::size_t count) -> pace::task<std::string>
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                pace::http1::server_options options;
                options.bounds.max_header_fields = limit;
                options.bounds.max_requests_per_connection = count;
                co_await pace::http1::serve_connection(std::move(server), handle, options, pace::as_bytes(pending));
                co_return co_await read_to_end(client);
            };
            const std::string first = "GET /first HTTP/1.1\r\nHost: edge\r\n\r\n";
            const std::string fields = " HTTP/1.1\r\nHost: other.test\r\nContent-Length: 2\r\n\r\n";
            // Populate distinct locations on this worker before the batch
            // looks up the second section and shares it with a new target.
            (void)co_await exchange(first, 2, 1);
            (void)co_await exchange("POST /a" + fields + "ab", 2, 1);
            calls.clear();
            const auto batch = first + "POST /a" + fields + "cd" + "PUT /b" + fields + "ef" + "POST /a" + fields + "gh";
            const auto wire = co_await exchange(batch, 2, 4);
            CHECK(occurrences(wire, "HTTP/1.1 200") == 4);
            const std::vector<std::string>
                expected{"GET/first@edge=", "POST/a@other.test=cd", "PUT/b@other.test=ef", "POST/a@other.test=gh"};
            CHECK(calls == expected);
            calls.clear();
            const auto strict = co_await exchange(batch, 1, 4);
            CHECK(occurrences(strict, "HTTP/1.1 200") == 1);
            CHECK(occurrences(strict, "HTTP/1.1 431") == 1);
            REQUIRE(calls.size() == 1);
            CHECK(calls.front() == expected.front());
        }
    );
}

TEST_CASE("HTTP/1 short framing fields keep each request independent and respect a stricter listener")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::handler(
                [&](request req) -> pace::task<response>
                {
                    co_await io.yield();
                    auto body = req.method + req.target + "=" + req.body + "@" + std::string(req.header("Host"));
                    req.headers[0].value = "changed";
                    co_return pace::http::text(std::move(body));
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto client = co_await pace::tcp::connect(listener.local_endpoint());
                    auto server = co_await listener.accept();
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    const std::string fields = "Host: a\r\nContent-Length: 2\r\n\r\n";
                    const std::string chunks = "Host: b\r\nTransfer-Encoding: chunked\r\n\r\n";
                    const auto exchange = [&](std::string input, std::string expected) -> pace::task<void>
                    {
                        co_await client.write_all(pace::as_bytes(input));
                        std::string wire;
                        co_await read_until(client, wire, expected);
                        require(wire.ends_with(expected), "stale framing, field or body");
                    };
                    co_await exchange("POST /a HTTP/1.1\r\n" + fields + "xy", "\r\n\r\nPOST/a=xy@a");
                    co_await exchange("PUT /b HTTP/1.1\r\n" + chunks + "1\r\nx\r\n0\r\n\r\n", "\r\n\r\nPUT/b=x@b");
                    co_await exchange("PATCH /c HTTP/1.1\r\n" + fields + "ab", "\r\n\r\nPATCH/c=ab@a");
                    co_await exchange("POST /d HTTP/1.1\r\n" + chunks + "2\r\nyz\r\n0\r\n\r\n", "\r\n\r\nPOST/d=yz@b");
                    client.close();

                    auto limited = co_await pace::tcp::connect(listener.local_endpoint());
                    auto peer = co_await listener.accept();
                    (void)group.spawn(
                        pace::http1::serve_connection(std::move(peer), handle, {.bounds = {.max_header_fields = 1}})
                    );
                    const auto input = "POST /a HTTP/1.1\r\n" + fields + "xy";
                    co_await limited.write_all(pace::as_bytes(input));
                    const auto rejected = co_await read_to_end(limited);
                    require(rejected.starts_with("HTTP/1.1 431 "), "reused fields bypassed the current limit");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 distinguishes an exhausted head budget, partial EOF and clean EOF")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http1::server_options options;
            options.bounds.max_header_bytes = 256;
            options.bounds.max_requests_per_connection = 1;
            unsigned calls = 0;
            const auto handle = pace::http::make_handler(
                [&]
                {
                    ++calls;
                    return pace::http::text("ready");
                }
            );
            auto exchange = [&](std::string head, std::size_t prefix) -> pace::task<std::string>
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                const auto bytes = pace::as_bytes(head);
                if (prefix < bytes.size())
                {
                    co_await client.write_all(bytes.subspan(prefix));
                }
                co_await client.shutdown_write();
                co_await pace::http1::serve_connection(std::move(server), handle, options, bytes.first(prefix));
                co_return co_await read_to_end(client);
            };
            std::string head = "GET / HTTP/1.1\r\nHost: test\r\nX-Pad: ";
            head.resize(252, 'x');
            const auto exact = co_await exchange(head + "\r\n\r\n", 254);
            CHECK(exact.starts_with("HTTP/1.1 200 "));
            CHECK(exact.ends_with("\r\n\r\nready"));
            const auto full = co_await exchange(head + "xxxx", 0);
            CHECK(full.starts_with("HTTP/1.1 431 "));
            CHECK(full.find("Connection: close\r\n") != std::string::npos);
            const auto over = co_await exchange(head + "x\r\n\r\n", 257);
            CHECK(over.starts_with("HTTP/1.1 431 "));
            const auto partial = co_await exchange(head, 1);
            CHECK(partial.starts_with("HTTP/1.1 400 "));
            const auto idle = co_await exchange({}, 0);
            CHECK(idle.empty());
            CHECK(calls == 1);

            std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX-Pad: ";
            reply.resize(256, 'x');
            std::error_code error;
            try
            {
                (void)co_await exchange_raw_response(io, reply, options.bounds);
            }
            catch (const pace::http::protocol_error& failure)
            {
                error = failure.code();
            }
            CHECK(error == std::errc::message_size);
        }
    );
}

TEST_CASE("HTTP/1 suppresses the body of a fragmented HEAD at the header limit and on rejection")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            const auto handle = pace::http::make_handler([] { return pace::http::text("ready"); });
            pace::http1::server_options options;
            options.bounds.max_header_bytes = 1024;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, options));
                    std::string wire;
                    co_await client.write_all(pace::as_bytes("GET / HTTP/1.1\r\nHost: test\r\n\r\n"));
                    co_await read_until(client, wire, "\r\n\r\nready");
                    // The compact posted receive after this short GET cannot hold the entire next head.
                    std::string head = "HEAD / HTTP/1.1\r\nHost: test\r\nX-Pad: ";
                    head.resize(options.bounds.max_header_bytes - 4, 'x');
                    head += "\r\n\r\n";
                    wire.clear();
                    co_await client.write_all(pace::as_bytes(head));
                    co_await read_until(client, wire, "\r\n\r\n");
                    require(
                        wire.starts_with("HTTP/1.1 200") && wire.find("Content-Length: 5\r\n") != std::string::npos,
                        "HEAD at limit"
                    );
                    require(wire.ends_with("\r\n\r\n"), "body sent for HEAD");
                    head.replace(head.size() - 4, 4, "xxxx");
                    co_await client.write_all(pace::as_bytes(head));
                    wire = co_await read_to_end(client);
                    require(
                        wire.starts_with("HTTP/1.1 431") && wire.ends_with("\r\n\r\n"),
                        "body or wrong status for rejected HEAD"
                    );
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 keeps the next receive cancellable and distinguishes idle from partial head timeout")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            enum class ending
            {
                idle,
                partial,
                partial_request,
                cancelled,
                after_handler
            };
            for (const auto finish :
                 {ending::idle, ending::partial, ending::partial_request, ending::cancelled, ending::after_handler})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto socket = co_await listener.accept();
                pace::cancellation_source stop;
                pace::async_event handled(io);
                unsigned calls = 0;
                const auto handle = pace::http::make_handler(
                    [&]
                    {
                        if (++calls == 2)
                        {
                            handled.set();
                        }
                        return pace::http::text("ready");
                    }
                );
                const pace::http1::server_options options{
                    .header_timeout = finish == ending::idle || finish == ending::partial ? 100ms : 2s,
                    .request_timeout = finish == ending::partial_request ? 100ms : 3s
                };
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto server = group.spawn(
                            [&]() -> pace::task<std::error_code>
                            {
                                auto work = pace::http1::serve_connection(std::move(socket), handle, options);
                                try
                                {
                                    co_await pace::task_access::bind(std::move(work), stop.token());
                                }
                                catch (const std::system_error& error)
                                {
                                    co_return error.code();
                                }
                                co_return std::error_code{};
                            }
                        );
                        co_await client.write_all(pace::as_bytes("GET / HTTP/1.1\r\nHost: test\r\n\r\n"));
                        std::string wire;
                        co_await read_until(client, wire, "\r\n\r\nready");
                        std::error_code expected;
                        if (finish == ending::after_handler)
                        {
                            // The first response primed the wire prefix. Cancel as
                            // soon as the second handler returns, before reading
                            // its reply. Either the send or the next read may wait.
                            co_await client.write_all(pace::as_bytes("GET /next HTTP/1.1\r\nHost: test\r\n\r\n"));
                            co_await handled.wait();
                            stop.request_cancellation();
                            const auto result = co_await std::move(server);
                            require(result == std::errc::operation_canceled && calls == 2, "lost send cancellation");
                            co_return;
                        }
                        if (finish == ending::partial || finish == ending::partial_request)
                        {
                            co_await client.write_all(pace::as_bytes("GET /next HTTP/1.1\r\nHost: test\r\n\r"));
                            expected = std::make_error_code(std::errc::timed_out);
                        }
                        else if (finish == ending::cancelled)
                        {
                            stop.request_cancellation();
                            expected = std::make_error_code(std::errc::operation_canceled);
                        }
                        require(co_await std::move(server) == expected, "wrong end of keep-alive read");
                        require((co_await read_to_end(client)).empty(), "answered an unfinished request");
                    }
                );
            }
        }
    );
}

TEST_CASE("HTTP/1 flushes pipelined replies before waiting for a handler, a body or a partial head")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            pace::async_event paused(io);
            pace::async_event resume(io);
            pace::http::router routes;
            routes.get("/first", [] { return pace::http::text("first"); });
            routes.get("/body", [](const request& req) { return pace::http::text(req.body); });
            routes.get(
                "/wait",
                [&]() -> pace::task<response>
                {
                    paused.set();
                    co_await resume.wait();
                    co_return pace::http::text("second");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        pace::http1::serve_connection(std::move(server), pace::http::handler(std::move(routes)))
                    );
                    co_await client.write_all(
                        pace::as_bytes(
                            "GET /first HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /wait HTTP/1.1\r\nHost: test\r\n\r\n"
                            "HEAD /first HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /first HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /body HTTP/1.1\r\nHost: test\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\n"
                        )
                    );
                    std::string wire;
                    co_await read_until(client, wire, "\r\n\r\nfirst");
                    require(occurrences(wire, "HTTP/1.1 ") == 1, "handler did not wait for the client");
                    // A readiness worker can lend its receive window to another connection
                    // while /wait is suspended. Its pipelined suffix must already be owned.
                    co_await paused.wait();
                    auto other = co_await pace::tcp::connect(listener.local_endpoint());
                    auto peer = co_await listener.accept();
                    (void)group.spawn(
                        pace::http1::serve_connection(
                            std::move(peer),
                            [](const request&) { return pace::http::text("other"); }
                        )
                    );
                    const auto overwrite = "GET / HTTP/1.1\r\nHost: test\r\nX-Pad: " + std::string(512, 'x')
                                           + "\r\nConnection: close\r\n\r\n";
                    co_await other.write_all(pace::as_bytes(overwrite));
                    require((co_await read_to_end(other)).ends_with("\r\n\r\nother"), "interleaved request");
                    resume.set();
                    co_await read_until(client, wire, "100 Continue\r\n\r\n");
                    require(occurrences(wire, "HTTP/1.1 200") == 4, "interim response overtook the batch");
                    require(occurrences(wire, "\r\n\r\nfirst") == 2, "unexpected body on HEAD");
                    require(
                        wire.find("\r\n\r\nsecondHTTP/1.1 200") != std::string::npos,
                        "asynchronous handler reply out of order"
                    );
                    require(
                        wire.find("\r\n\r\nfirstHTTP/1.1 100") != std::string::npos,
                        "response missing before Continue"
                    );
                    wire.clear();
                    co_await client.write_all(
                        pace::as_bytes("abcGET /first HTTP/1.1\r\nHost: test\r\n\r\nGET /first HT")
                    );
                    co_await read_until(client, wire, "\r\n\r\nfirst");
                    require(
                        wire.find("\r\n\r\nabcHTTP/1.1 200") != std::string::npos
                            && occurrences(wire, "HTTP/1.1 200") == 2,
                        "batch stuck behind a partial head"
                    );
                    co_await client.write_all(pace::as_bytes("TP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"));
                    const auto last = co_await read_to_end(client);
                    require(last.starts_with("HTTP/1.1 200") && last.ends_with("\r\n\r\nfirst"), "lost closing reply");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 observes cancellation from a synchronous handler inside a buffered pipeline")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            pace::cancellation_source stop;
            unsigned calls = 0;
            auto work = pace::http1::serve_connection(
                std::move(server),
                [&](const request&)
                {
                    if (++calls == 5)
                    {
                        stop.request_cancellation();
                    }
                    return response{.body = "ok"};
                }
            );
            const std::string input = "GET / HTTP/1.1\r\nHost: test\r\n\r\n"
                                      "GET / HTTP/1.1\r\nHost: test\r\n\r\n"
                                      "GET / HTTP/1.1\r\nHost: test\r\n\r\n"
                                      "GET / HTTP/1.1\r\nHost: test\r\n\r\n"
                                      "GET / HTTP/1.1\r\nHost: test\r\n\r\n"
                                      "GET / HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
            co_await client.write_all(pace::as_bytes(input));
            bool cancelled = false;
            try
            {
                co_await pace::task_access::bind(std::move(work), stop.token());
            }
            catch (const std::system_error& error)
            {
                cancelled = error.code() == std::errc::operation_canceled;
            }
            require(cancelled && calls == 5, "processed another buffered request after cancellation");
        }
    );
}

TEST_CASE("HTTP/1 counts each buffered pipeline request towards the keep-alive limit")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            unsigned calls = 0;
            auto handle = pace::http::handler(
                [&](const request& req)
                {
                    ++calls;
                    return response{.body = req.target};
                }
            );
            pace::http1::server_options options;
            options.bounds.max_requests_per_connection = 3;
            options.header_timeout = 2s;
            options.request_timeout = 4s;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, options));
                    const std::string input = "GET /first HTTP/1.1\r\nHost: test\r\n\r\n"
                                              "HEAD /second HTTP/1.1\r\nHost: test\r\n\r\n"
                                              "GET /last HTTP/1.1\r\nHost: test\r\n\r\n"
                                              "GET /extra HTTP/1.1\r\nHost: test\r\n\r\n";
                    co_await client.write_all(pace::as_bytes(input));
                    const auto wire = co_await read_to_end(client);
                    require(occurrences(wire, "HTTP/1.1 200") == 3, "wrong pipeline length");
                    require(wire.find("\r\n\r\n/firstHTTP/1.1") != std::string::npos, "lost first response");
                    require(wire.find("/second") == std::string::npos, "HEAD must not send a body");
                    require(wire.ends_with("\r\n\r\n/last"), "wrong final response");
                }
            );
            require(calls == 3, "handled a request beyond the connection limit");
        }
    );
}

TEST_CASE("HTTP/1 isolated keep-alive replies refresh the body and preserve response fields")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            const auto handle = pace::http::handler(
                [](const request& req)
                {
                    response out{.body = req.target, .content_type = "text/plain"};
                    if (req.target == "/c")
                    {
                        out.headers.push_back({"Date", "Sun, 06 Nov 1994 08:49:37 GMT"});
                    }
                    if (req.target == "/d")
                    {
                        out.representation_length = 73;
                    }
                    return out;
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, {.send_timeout = 2s}));
                    // Start with isolated replies, including a pair whose head and body together
                    // exceed the compact window. Finish with a batch and one more isolated reply.
                    for (const auto suffix : std::string_view("abcdefghi"))
                    {
                        const auto path = "/" + std::string(suffix == 'f' || suffix == 'g' ? 127 : 1, suffix);
                        const auto head = suffix == 'd';
                        const auto input = (head ? "HEAD " : "GET ") + path + " HTTP/1.1\r\nHost: test\r\n\r\n";
                        co_await client.write_all(pace::as_bytes(input));
                        std::string wire;
                        const auto end = "\r\n\r\n" + (head ? std::string{} : path);
                        co_await read_until(client, wire, end);
                        require(wire.starts_with("HTTP/1.1 200 ") && wire.ends_with(end), "reply boundary");
                        require(occurrences(wire, "Date: ") == 1, "missing or duplicate Date");
                        require(
                            (wire.find("Sun, 06 Nov 1994 08:49:37 GMT") != std::string::npos) == (suffix == 'c'),
                            "stale Date"
                        );
                        const auto length = "Content-Length: " + std::to_string(head ? 73 : path.size()) + "\r\n";
                        require(wire.find(length) != std::string::npos, "response length");
                        if (suffix == 'h')
                        {
                            // Switch to a complete batch, then back to an isolated reply of the same size.
                            co_await client.write_all(
                                pace::as_bytes(
                                    "GET /x HTTP/1.1\r\nHost: test\r\n\r\n"
                                    "HEAD /d HTTP/1.1\r\nHost: test\r\n\r\n"
                                    "GET /z HTTP/1.1\r\nHost: test\r\n\r\n"
                                )
                            );
                            wire.clear();
                            co_await read_until(client, wire, "\r\n\r\n/z");
                            require(
                                occurrences(wire, "HTTP/1.1 200 ") == 3 && occurrences(wire, "Date: ") == 3
                                    && wire.find("\r\n\r\n/xHTTP/1.1") != std::string::npos
                                    && wire.find("Content-Length: 73\r\n") != std::string::npos
                                    && wire.find("\r\n\r\nHTTP/1.1") != std::string::npos
                                    && wire.ends_with("\r\n\r\n/z"),
                                "batch boundary or HEAD changed between isolated writes"
                            );
                        }
                    }
                    client.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 isolated asynchronous replies alternate owned and shared bodies after a yield")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            const auto handle = pace::http::make_handler(
                [](request req) -> pace::task<response>
                {
                    co_await pace::this_context().yield();
                    if (req.target == "/shared")
                    {
                        co_return response{.shared_body = std::make_shared<const std::string>(std::move(req.body))};
                    }
                    co_return response{.body = std::move(req.body)};
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    for (const char value : std::string_view("abcdef"))
                    {
                        const std::string body(value == 'b' ? 9U : value == 'd' ? 129U : 10U, value);
                        std::string input = value == 'c' ? "POST /shared" : "POST /owned";
                        input.append(" HTTP/1.1\r\nHost: test\r\nContent-Length: ").append(std::to_string(body.size()));
                        input.append("\r\n\r\n").append(body);
                        co_await client.write_all(pace::as_bytes(input));
                        const auto suffix = "\r\n\r\n" + body;
                        std::string wire;
                        co_await read_until(client, wire, suffix);
                        require(wire.ends_with(suffix) && occurrences(wire, "Date: ") == 1, "stale isolated payload");
                        require(occurrences(wire, "Content-Length: ") == 1, "bad framing");
                    }
                    client.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 pipelined response prefixes distinguish status, type, length, and HEAD")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            auto handle = pace::http::handler(
                [](const request& req)
                {
                    response out{.body = req.target, .content_type = req.target == "/c" ? "text/b" : "text/a"};
                    if (req.target == "/d")
                    {
                        out.representation_length = 42;
                    }
                    if (req.target == "/e")
                    {
                        out.headers.push_back({"X-Extra", "one"});
                    }
                    if (req.target == "/g")
                    {
                        out.status = 202;
                    }
                    return out;
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    constexpr std::array<std::string_view, 8> paths{"/a", "/b", "/c", "/d", "/e", "/ff", "/g", "/h"};
                    std::string input;
                    for (const auto path : paths)
                    {
                        input.append(path == "/d" ? "HEAD " : "GET ")
                            .append(path)
                            .append(" HTTP/1.1\r\nHost: test\r\n");
                        if (path == "/h")
                        {
                            input += "Connection: close\r\n";
                        }
                        input += "\r\n";
                    }
                    co_await client.write_all(pace::as_bytes(input));
                    const auto wire = co_await read_to_end(client);
                    auto rest = std::string_view(wire);
                    for (const auto path : paths)
                    {
                        const auto end = rest.find("\r\n\r\n");
                        require(end != std::string_view::npos, "missing response head");
                        const auto head = rest.substr(0, end + 2);
                        require(head.starts_with(path == "/g" ? "HTTP/1.1 202 " : "HTTP/1.1 200 "), "status");
                        const auto length = path == "/d" ? 42 : path.size();
                        require(
                            head.find("Content-Length: " + std::to_string(length) + "\r\n") != std::string_view::npos,
                            "length"
                        );
                        require(
                            head.find(path == "/c" ? "Content-Type: text/b\r\n" : "Content-Type: text/a\r\n")
                                != std::string_view::npos,
                            "type"
                        );
                        require(occurrences(head, "X-Extra: one\r\n") == (path == "/e" ? 1U : 0U), "custom field");
                        require(occurrences(head, "Date: ") == 1, "date");
                        rest.remove_prefix(end + 4);
                        if (path != "/d")
                        {
                            require(rest.starts_with(path), "body from another request");
                            rest.remove_prefix(path.size());
                        }
                    }
                    require(rest.empty(), "surplus pipeline bytes");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 short replies grow and shrink Content-Length without shifting the next response")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            constexpr std::array<std::size_t, 18>
                lengths{1, 1, 9, 10, 99, 100, 127, 128, 128, 0, 193, 1000, 999, 11, 8, 0, 12, 12};
            std::string requests;
            char symbol = 'a';
            for (const auto length : lengths)
            {
                requests.append("GET /").append(length, symbol++).append(" HTTP/1.1\r\nHost: test\r\n\r\n");
            }
            const auto handle = pace::http::make_handler(
                [](const request& req)
                { return response{.body = req.target.substr(1), .content_type = "text/x-example"}; }
            );
            pace::http1::server_options options;
            options.bounds.max_requests_per_connection = lengths.size();
            co_await pace::http1::serve_connection(std::move(server), handle, options, pace::as_bytes(requests));
            const auto wire = co_await read_to_end(client);
            auto rest = std::string_view(wire);
            symbol = 'a';
            for (const auto length : lengths)
            {
                const auto end = rest.find("\r\n\r\n");
                require(end != std::string_view::npos, "missing response header");
                const auto head = rest.substr(0, end + 2);
                const auto field = "Content-Length: " + std::to_string(length) + "\r\n";
                require(
                    occurrences(head, "Content-Length: ") == 1 && head.find(field) != std::string_view::npos,
                    "wrong length"
                );
                require(occurrences(head, "Content-Type: text/x-example\r\n") == 1, "wrong type");
                require(occurrences(head, "\r\nDate: ") == 1, "missing Date");
                rest.remove_prefix(end + 4);
                require(rest.starts_with(std::string(length, symbol++)), "wrong body");
                rest.remove_prefix(length);
            }
            require(rest.empty(), "trailing response bytes");
        }
    );
}

TEST_CASE("HTTP/1 pipelines preserve per-response field overrides and flush before an invalid field")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            auto handle = pace::http::handler(
                [](const request& req)
                {
                    response out{.body = req.target, .content_type = "text/plain"};
                    if (req.target == "/plain")
                    {
                        return out;
                    }
                    out.headers.push_back({"X-Path", req.target});
                    if (req.target == "/wide")
                    {
                        out.headers.push_back({"X-Wide", std::string(4096, 'w')});
                    }
                    else if (req.target == "/bad")
                    {
                        out.headers.push_back({"Content-Length", "13"});
                    }
                    else
                    {
                        out.headers.push_back({"Content-Type", "text/html"});
                        out.headers.push_back({"Date", "Sun, 06 Nov 1994 08:49:37 GMT"});
                        out.headers.push_back({"Set-Cookie", "a=1"});
                        out.headers.push_back({"Set-Cookie", "b=2"});
                    }
                    return out;
                }
            );
            constexpr std::array paths{"/plain", "/one", "/two", "/wide", "/three", "/plain", "/bad"};
            std::string input;
            for (const std::string_view path : paths)
            {
                input.append(path == "/two" ? "HEAD " : "GET ").append(path).append(" HTTP/1.1\r\nHost: test\r\n\r\n");
            }
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        pace::http1::serve_connection(std::move(server), handle, {}, pace::as_bytes(input))
                    );
                    const auto wire = co_await read_to_end(client);
                    constexpr auto missing = std::string_view::npos;
                    auto rest = std::string_view(wire);
                    for (const std::string_view path : paths)
                    {
                        if (path == "/bad")
                        {
                            require(rest.starts_with("HTTP/1.1 500 ") && rest.find("/bad") == missing, "bad field");
                            break;
                        }
                        const auto end = rest.find("\r\n\r\n");
                        require(rest.starts_with("HTTP/1.1 200 ") && end != missing, "missing head");
                        const auto head = rest.substr(0, end + 2);
                        const bool custom = path != "/plain" && path != "/wide";
                        require(
                            occurrences(head, "Date: ") == 1 && occurrences(head, "Content-Type: ") == 1,
                            "override"
                        );
                        require((head.find("Date: Sun, 06 Nov 1994") != missing) == custom, "wrong date");
                        require((head.find("Content-Type: text/html") != missing) == custom, "wrong type");
                        require((head.find("Set-Cookie: a=1\r\nSet-Cookie: b=2\r\n") != missing) == custom, "cookies");
                        require(
                            (head.find("X-Path: " + std::string(path) + "\r\n") != missing) == (path != "/plain"),
                            "field"
                        );
                        require(
                            (head.find("X-Wide: " + std::string(4096, 'w')) != missing) == (path == "/wide"),
                            "large field"
                        );
                        rest.remove_prefix(end + 4);
                        if (path != "/two")
                        {
                            require(rest.starts_with(path), "body order");
                            rest.remove_prefix(path.size());
                        }
                    }
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 interleaved pipelines retain their own output across window reuse and growth")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::handler(
                [](const request& req)
                {
                    auto body = std::string(req.header("Host")) + req.target;
                    if (req.target.starts_with("/c"))
                    {
                        body.append(170, 'x');
                    }
                    return pace::http::text(std::move(body));
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto a = co_await pace::tcp::connect(listener.local_endpoint());
                    auto first = co_await listener.accept();
                    auto b = co_await pace::tcp::connect(listener.local_endpoint());
                    auto second = co_await listener.accept();
                    (void)group.spawn(pace::http1::serve_connection(std::move(first), handle));
                    (void)group.spawn(pace::http1::serve_connection(std::move(second), handle));
                    // Warm both windows, grow beyond the compact batch, then split
                    // the next head across a write that can exchange buffers.
                    constexpr std::string_view paths = "0123456789ab";
                    constexpr std::string_view start = "GET /";
                    for (const char round : std::string_view("abcdef"))
                    {
                        for (auto* client : {&a, &b})
                        {
                            std::string input;
                            for (const char path : paths)
                            {
                                input.append(start).push_back(round);
                                input.push_back(path);
                                input.append(" HTTP/1.1\r\nHost: ")
                                    .append(client == &a ? "one" : "two")
                                    .append("\r\n\r\n");
                            }
                            if (round == 'e')
                            {
                                input += start;
                            }
                            const auto offset = round == 'f' ? start.size() : 0;
                            co_await client->write_all(pace::as_bytes(std::string_view(input).substr(offset)));
                        }
                        for (auto* client : {&b, &a})
                        {
                            const auto prefix = std::string(client == &a ? "one/" : "two/") + round;
                            const std::string padding(round == 'c' ? 170 : 0, 'x');
                            std::string wire;
                            const auto body = [&](char path)
                            {
                                std::string value{"\r\n\r\n"};
                                value.append(prefix).push_back(path);
                                value.append(padding);
                                return value;
                            };
                            const auto last = body('b');
                            co_await read_until(*client, wire, last);
                            require(
                                occurrences(wire, "HTTP/1.1 200 ") == paths.size() && wire.ends_with(last),
                                "batch boundary"
                            );
                            auto rest = std::string_view(wire);
                            for (const char path : paths)
                            {
                                const auto expected = body(path);
                                const auto at = rest.find(expected);
                                require(at != std::string_view::npos, "stale or out-of-order response");
                                rest.remove_prefix(at + expected.size());
                            }
                        }
                    }
                    a.close();
                    b.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 batch fields preserve order across size and field count boundaries")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::vector<request> saved;
            auto handle = pace::http::handler(
                [&](request req)
                {
                    saved.push_back(std::move(req));
                    return pace::http::text("ok");
                }
            );
            std::string fields = "Host: test\r\nX-Empty:\t \r\n";
            for (unsigned i = 0; i < 13; ++i)
            {
                fields += "X-Meta: " + std::to_string(i) + "\r\n";
            }
            fields += "X-Pad: ";
            fields.append(318 - fields.size(), 'p');
            fields += "\r\n";
            auto changed = fields + "X-Last: changed\r\n";
            auto extra = fields.substr(0, fields.find("X-Pad")) + "X-Pad: 0\r\nX-End: e\r\n";
            std::string requests = "GET /start HTTP/1.1\r\nHost: test\r\n\r\n";
            for (const auto* section : {&fields, &fields, &changed, &extra, &fields})
            {
                requests += "GET /next HTTP/1.1\r\n" + *section + "\r\n";
            }
            requests += "GET /end HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    co_await client.write_all(pace::as_bytes(requests));
                    const auto wire = co_await read_to_end(client);
                    require(occurrences(wire, " 200 ") == 7 && saved.size() == 7, "dropped field section");
                }
            );
            for (auto index : {1U, 2U, 5U})
            {
                const auto& headers = saved[index].headers;
                require(headers.size() == 16 && headers[1].value.empty(), "trimmed value");
                require(headers[2].value == "0" && headers[14].value == "12", "duplicate order");
                require(headers[15].value.size() > 100 && headers[15].value.back() == 'p', "long value");
            }
            require(saved[3].header("X-Last") == "changed", "long section");
            require(saved[4].headers.size() == 17 && saved[4].headers[15].value == "0", "extra field");
        }
    );
}

TEST_CASE("HTTP/1 preserves mixed read-ahead across batch limits and a split chunk")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            auto handle =
                pace::http::handler([](const request& req) { return pace::http::text(req.target + "=" + req.body); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    std::string requests;
                    for (int i = 0; i < 35; ++i)
                    {
                        requests += "POST /" + std::to_string(i) + " HTTP/1.1\r\nHost: test\r\n";
                        requests += i % 2 ? "Transfer-Encoding: chunked\r\n\r\n1\r\nb\r\n0\r\n\r\n"
                                          : "Content-Length: 1\r\n\r\na";
                    }
                    requests += "POST /split HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nxy";
                    co_await client.write_all(pace::as_bytes(requests));
                    std::string wire;
                    co_await read_until(client, wire, "\r\n\r\n/34=a");
                    require(occurrences(wire, "HTTP/1.1 200") == 35, "lost a reply before the incomplete chunk");
                    co_await client.write_all(
                        pace::as_bytes("z\r\n0\r\n\r\nGET /done HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")
                    );
                    wire += co_await read_to_end(client);
                    require(occurrences(wire, "HTTP/1.1 200") == 37, "wrong reply count after resuming a split body");
                    std::size_t pos = 0;
                    for (int i = 0; i < 35; ++i)
                    {
                        const auto expected = "\r\n\r\n/" + std::to_string(i) + (i % 2 ? "=b" : "=a");
                        pos = wire.find(expected, pos);
                        require(pos != std::string::npos, "wrong buffered body or response order");
                        pos += expected.size();
                    }
                    require(
                        wire.find("\r\n\r\n/split=xyzHTTP/1.1", pos) != std::string::npos
                            && wire.ends_with("\r\n\r\n/done="),
                        "lost the split chunk or trailing request"
                    );
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 repeated pipeline heads require a complete empty line and fresh fields on reuse")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    for (const auto* const host : {"first.test", "second.test"})
                    {
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        auto server = co_await listener.accept();
                        unsigned calls = 0;
                        auto handle = pace::http::handler(
                            [&](const request& req)
                            {
                                ++calls;
                                return pace::http::text(
                                    std::string(req.header("Host")) + "/" + std::string(req.header("X-Tag")) + "/"
                                    + std::to_string(calls)
                                );
                            }
                        );
                        auto serving = group.spawn(pace::http1::serve_connection(std::move(server), handle));
                        const auto head = std::string("GET /repeat HTTP/1.1\r\nHost: ") + host + "\r\n";
                        const auto complete = head + "\r\n";
                        std::string prefix;
                        prefix.append(complete)
                            .append(complete)
                            .append(complete)
                            .append(head)
                            .append("X-Tag: next\r\n\r\n")
                            .append(head)
                            .append("\r");
                        co_await client.write_all(pace::as_bytes(prefix));
                        std::string wire;
                        co_await read_until(client, wire, "/next/4");
                        require(calls == 4, "partial empty line reached the handler");
                        require(occurrences(wire, "HTTP/1.1 200") == 4, "wrong number of flushed responses");
                        require(occurrences(wire, host) == 4, "stale fields during reuse");
                        std::string ending{"\n"};
                        ending.append(complete).append(head).append("Connection: close\r\n\r\n");
                        co_await client.write_all(pace::as_bytes(ending));
                        const auto tail = co_await read_to_end(client);
                        require(occurrences(tail, host) == 3, "wrong host in final responses");
                        require(tail.ends_with("//7") && calls == 7, "wrong final response");
                        co_await std::move(serving);
                    }
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 identical pipeline heads keep copied and moved uploads independent")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            for (const bool borrow : {true, false})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                std::vector<request> saved;
                auto save = [&](request req)
                {
                    saved.push_back(std::move(req));
                    return pace::http::text("reply-" + std::to_string(saved.size()));
                };
                const auto handle = borrow ? pace::http::handler([&](const request& req) { return save(req); })
                                           : pace::http::handler(save);
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                        const std::string head = "POST /items?view=complete HTTP/1.1\r\nHost: test\r\n"
                                                 "X-Tag: one\r\nX-Tag: two\r\nContent-Length: 2\r\n\r\n";
                        std::string requests;
                        for (int i = 10; i < 16; ++i)
                        {
                            requests += head + std::to_string(i);
                        }
                        requests += head + "1";
                        co_await client.write_all(pace::as_bytes(requests));
                        std::string wire;
                        co_await read_until(client, wire, "reply-6");
                        require(saved.size() == 6, "handled a split body as a complete upload");
                        requests = "6";
                        const std::string chunks = "POST /chunk HTTP/1.1\r\nHost: test\r\n"
                                                   "Transfer-Encoding: chunked\r\nTrailer: X-End\r\n\r\n";
                        for (int i = 0; i < 5; ++i)
                        {
                            requests += chunks + "1\r\n" + std::to_string(i) + "\r\n0\r\n\r\n";
                        }
                        requests += chunks + "1\r\nz\r\n0\r\nX-End: done\r\n\r\n";
                        requests += "GET /done HTTP/1.1\r\nHost: next\r\nConnection: close\r\n\r\n";
                        co_await client.write_all(pace::as_bytes(requests));
                        wire += co_await read_to_end(client);
                        require(occurrences(wire, "HTTP/1.1 200") == 14 && saved.size() == 14, "lost an upload");
                    }
                );
                for (std::size_t i = 0; i < 7; ++i)
                {
                    const auto& req = saved[i];
                    require(req.target == "/items?view=complete" && req.body == std::to_string(10 + i), "stale body");
                    require(
                        req.headers.size() == 4 && req.headers[1].value == "one" && req.headers[2].value == "two",
                        "lost duplicate fields"
                    );
                    require(!req.chunked && req.trailers.empty() && req.connection, "lost request metadata");
                }
                for (std::size_t i = 7; i < 12; ++i)
                {
                    require(saved[i].body == std::to_string(i - 7) && saved[i].trailers.empty(), "mixed chunks");
                }
                require(saved[12].body == "z" && saved[12].trailers.get("X-End") == "done", "missing trailer");
                require(saved[13].header("Host") == "next" && saved[13].body.empty(), "stale final request");
            }
        }
    );
}

TEST_CASE("HTTP/1 independent requests recheck the owning table and follow published routes")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router live({.dynamic = true});
            const auto dynamic = pace::http::make_handler(live);
            for (const bool update : {false, true})
            {
                for (int generation = 0; generation < 3; ++generation)
                {
                    std::weak_ptr<std::string> callback;
                    {
                        pace::http::router routes;
                        const auto name = std::make_shared<std::string>("table-" + std::to_string(generation));
                        callback = name;
                        routes.get(
                            "/orders",
                            [name](const request& req)
                            { return pace::http::text(*name + req.target + std::string(req.header("X-Tag"))); }
                        );
                        routes.get(
                            "/orders/:id",
                            [](const request& req)
                            { return pace::http::text("item-" + std::string(req.path_param("id"))); }
                        );
                        if (update)
                        {
                            live.publish(routes);
                        }
                        const auto handle = update ? dynamic : pace::http::make_handler(std::move(routes));
                        for (const auto* suffix : {"?a", "?b", "/42", "?c"})
                        {
                            auto client = co_await pace::tcp::connect(listener.local_endpoint());
                            auto server = co_await listener.accept();
                            std::string input = "GET /orders";
                            input.append(suffix).append(" HTTP/1.1\r\nHost: test\r\nX-Tag: ").append(suffix);
                            input.append("\r\nConnection: close\r\n\r\n");
                            co_await pace::http1::serve_connection(
                                std::move(server),
                                handle,
                                {},
                                pace::as_bytes(input)
                            );
                            const auto wire = co_await read_to_end(client);
                            const auto body = *suffix == '/' ? "item-42" : *name + "/orders" + suffix + suffix;
                            require(
                                wire.ends_with("\r\n\r\n" + body),
                                "wrong callback, capture, query or request field"
                            );
                        }
                    }
                    if (!update)
                    {
                        require(callback.expired(), "worker kept a retired static handler alive");
                    }
                }
            }
        }
    );
}

TEST_CASE("HTTP/1 buffered routing checks each method and path and resets derived request state")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::vector<request> saved;
            std::string calls;
            const auto record = [&](char route)
            {
                return [&, route](const request& req)
                {
                    calls += route;
                    saved.push_back(req);
                    return pace::http::text("answer-" + std::to_string(saved.size()));
                };
            };
            pace::http::router routes;
            routes.get("/items", record('g'));
            routes.post("/items", record('p'));
            routes.get("/items/:id", record('i'));
            routes.get("/end", record('e'));
            const auto handle = pace::http::make_handler(std::move(routes));
            constexpr std::string_view input = "GET /items?a HTTP/1.1\r\nHost: one\r\n\r\n"
                                               "GET /items?b HTTP/1.1\r\nhOsT:\ttwo \t\r\n\r\n"
                                               "GET /items?c HTTP/1.1\r\nHost: three\r\n\r\n"
                                               "POST /items HTTP/1.1\r\nHost: four\r\nContent-Length: 2\r\n\r\nxy"
                                               "GET /items/42 HTTP/1.1\r\nHost: five\r\n\r\n"
                                               "HEAD /items HTTP/1.1\r\nHost: six\r\n\r\n"
                                               "GET http://seven/items HTTP/1.1\r\nHost: proxy\r\n\r\n"
                                               "GET /items HTTP/1.1\r\nHost: eight\r\n\r\n"
                                               "GET /end HTTP/1.0\r\n\r\n";
            co_await pace::http1::serve_connection(std::move(server), handle, {}, pace::as_bytes(input));
            const auto wire = co_await read_to_end(client);
            require(calls == "gggpiggge" && saved.size() == 9, "a route hint selected the wrong handler");
            require(occurrences(wire, " 200 ") == 9 && wire.find("answer-6") == std::string::npos, "HEAD body");
            require(saved[1].query() == "b" && saved[1].header("Host") == "two", "lost query or trimmed field");
            require(saved[2].query() == "c" && saved[2].header("Host") == "three", "retained request fields");
            require(saved[3].body == "xy" && saved[4].body.empty() && saved[4].path_param("id") == "42", "payload");
            require(saved[5].method == "HEAD" && !saved[5].matched_path, "stale capture after parameter route");
            require(saved[6].target_authority == "seven" && saved[6].header("Host") == "seven", "absolute target");
            require(
                saved[7].form == pace::http::target_form::origin && saved[7].target_authority.empty()
                    && saved[7].target_scheme.empty() && saved[7].header("Host") == "eight",
                "an absolute target leaked into the next request"
            );
            require(saved[8].headers.empty() && saved[8].version == "HTTP/1.0", "stale final fields");
        }
    );
}

TEST_CASE("HTTP/1 alternating literal routes preserve owned requests and resume the full dispatcher once")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::vector<request> saved;
            std::string calls;
            pace::http::router routes;
            routes.get(
                "/data",
                [&](const request& item)
                {
                    calls += 'g';
                    saved.push_back(item);
                    return pace::http::text(std::string(item.query()));
                }
            );
            routes.post(
                "/data",
                [&](const request& item)
                {
                    calls += 'p';
                    saved.push_back(item);
                    return pace::http::text(item.body);
                }
            );
            routes.post(
                "/take",
                [&](request item)
                {
                    calls += 'm';
                    saved.push_back(std::move(item));
                    return pace::http::text(saved.back().body);
                }
            );
            routes.get(
                "/wait/:id",
                [&](const request& item) -> pace::task<response>
                {
                    co_await io.yield();
                    calls += 'a';
                    co_return pace::http::text(std::string(item.path_param("id")));
                }
            );
            const auto handle = pace::http::make_handler(std::move(routes));
            constexpr std::string_view input =
                "GET /data?a HTTP/1.1\r\nHost: one\r\n\r\n"
                "POST /data HTTP/1.1\r\nHost: two\r\nContent-Length: 1\r\n\r\nb"
                "GET /data?c HTTP/1.1\r\nHost: three\r\n\r\n"
                "POST /data HTTP/1.1\r\nHost: four\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nd\r\n0\r\n\r\n"
                "GET /data?e HTTP/1.1\r\nHost: five\r\nX-Tag: here\r\n\r\n"
                "POST /data HTTP/1.1\r\nHost: six\r\nContent-Length: 1\r\n\r\nf"
                "POST /take HTTP/1.1\r\nHost: seven\r\nContent-Length: 1\r\n\r\ng"
                "GET /data?h HTTP/1.1\r\nHost: eight\r\n\r\n"
                "GET /wait/i HTTP/1.1\r\nHost: nine\r\n\r\n"
                "GET /data?j HTTP/1.1\r\nHost: ten\r\nConnection: close\r\n\r\n";
            co_await pace::http1::serve_connection(std::move(server), handle, {}, pace::as_bytes(input));
            const auto wire = co_await read_to_end(client);
            require(calls == "gpgpgpmgag" && saved.size() == 9, "wrong dispatch or duplicate invocation");
            require(occurrences(wire, " 200 ") == 10 && wire.ends_with("\r\n\r\nj"), "incomplete pipeline");
            std::string_view rest = wire;
            for (char c : std::string_view("abcdefghi"))
            {
                const auto offset = rest.find(std::string("\r\n\r\n") + c + "HTTP/1.1 200");
                require(offset != std::string_view::npos, "response order");
                rest.remove_prefix(offset + 5);
            }
            require(saved[1].body == "b" && !saved[1].chunked && saved[1].header("Host") == "two", "first upload");
            require(saved[3].body == "d" && saved[3].chunked && saved[3].header("Host") == "four", "chunked upload");
            require(saved[4].query() == "e" && saved[4].header("X-Tag") == "here" && saved[4].body.empty(), "copy");
            require(saved[5].body == "f" && !saved[5].chunked && saved[5].header("X-Tag").empty(), "field reuse");
            require(saved[6].body == "g" && saved[6].target == "/take" && saved[7].body.empty(), "moved upload");
        }
    );
}

TEST_CASE("HTTP/1 a repeated synchronous route writes or replaces its last response exactly once")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            unsigned calls = 0;
            pace::http::router routes;
            routes.get(
                "/data",
                [&](const request& item)
                {
                    ++calls;
                    if (item.query() == "throw")
                    {
                        throw std::runtime_error("handler failure");
                    }
                    if (item.query() == "system")
                    {
                        throw std::system_error(std::make_error_code(std::errc::io_error));
                    }
                    if (item.query() == "large")
                    {
                        return pace::http::text(std::string(512, 'x'));
                    }
                    auto result = pace::http::text(std::string(item.query()));
                    result.close = item.query() == "close";
                    return result;
                }
            );
            const auto handle = pace::http::make_handler(std::move(routes));
            for (const std::string_view mode : {"large", "close", "throw", "system"})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                calls = 0;
                std::string input = "GET /data?first HTTP/1.1\r\nHost: test\r\n\r\n"
                                    "GET /data?second HTTP/1.1\r\nHost: test\r\n\r\n"
                                    "GET /data?third HTTP/1.1\r\nHost: test\r\n\r\nGET /data?";
                input.append(mode).append(
                    " HTTP/1.1\r\nHost: test\r\n\r\n"
                    "GET /data?tail HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
                );
                co_await pace::http1::serve_connection(std::move(server), handle, {}, pace::as_bytes(input));
                const auto wire = co_await read_to_end(client);
                require(wire.find("\r\n\r\nthirdHTTP/1.1 ") != std::string::npos, "earlier response missing");
                require(calls == (mode == "large" ? 5U : 4U), "repeated handler or dispatch after close");
                if (mode == "large")
                {
                    require(
                        wire.find(std::string(512, 'x')) != std::string::npos && wire.ends_with("\r\n\r\ntail"),
                        "ordinary writer did not resume after the large response"
                    );
                }
                else if (mode == "close")
                {
                    require(wire.ends_with("\r\n\r\nclose"), "handler close");
                }
                else
                {
                    require(
                        wire.find("\r\n\r\nthirdHTTP/1.1 500 ") != std::string::npos
                            && wire.ends_with("\r\n\r\nInternal Server Error\n"),
                        "handler error"
                    );
                }
            }
        }
    );
}

TEST_CASE("HTTP/1 alternating validated heads restore every field and keep saved requests independent")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::string seen;
            std::vector<request> saved;
            auto handle = pace::http::handler(
                [&](const request& req)
                {
                    saved.push_back(req);
                    seen += req.method + req.target + "=" + req.body + ";";
                    return pace::http::text("ok");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    const std::string first = "GET /a HTTP/1.1\r\nHost: test\r\n\r\n";
                    const std::string second = "GET /b HTTP/1.1\r\nHost: test\r\n\r\n";
                    const std::string fixed = "POST /p HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\n";
                    const std::string chunk = "POST /c HTTP/1.1\r\nHost: next\r\nTransfer-Encoding: chunked\r\n\r\n";
                    const std::string input = first + first + second + fixed + "1" + chunk + "1\r\nx\r\n0\r\n\r\n"
                                              + second + first + fixed + "2" + fixed + "3" + chunk
                                              + "1\r\ny\r\n0\r\n\r\n" + first + second + second
                                              + "GET /end HTTP/1.0\r\n\r\n";
                    co_await client.write_all(pace::as_bytes(input));
                    const auto wire = co_await read_to_end(client);
                    require(occurrences(wire, " 200 ") == 14, "lost an alternating request");
                }
            );
            require(
                seen
                    == "GET/a=;GET/a=;GET/b=;POST/p=1;POST/c=x;GET/b=;GET/a=;POST/p=2;POST/p=3;"
                       "POST/c=y;GET/a=;GET/b=;GET/b=;GET/end=;",
                "restored a different head or used stale framing"
            );
            require(saved.size() == 14, "missing saved request");
            for (const auto& req : saved)
            {
                const bool chunked = req.target == "/c";
                const bool fixed = req.target == "/p";
                const auto host = req.target == "/end" ? "" : chunked ? "next" : "test";
                require(req.header("Host") == host, "incorrect saved authority");
                require(req.chunked == chunked && req.trailers.empty(), "stale chunk state");
                require(req.header("Transfer-Encoding") == (chunked ? "chunked" : ""), "incorrect transfer coding");
                require(req.header("Content-Length") == (fixed ? "1" : ""), "incorrect saved length");
                require(req.headers.size() == (req.target == "/end" ? 0U : fixed || chunked ? 2U : 1U), "field count");
            }
            require(saved[7].body == "2" && saved[8].body == "3" && saved[9].body == "y", "saved payload changed");
        }
    );
}

TEST_CASE("HTTP/1 identical request heads retain distinct bodies and never mask a changed target")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::vector<request> saved;
            auto handle = pace::http::handler(
                [&](request req)
                {
                    saved.push_back(std::move(req));
                    return pace::http::text("ok");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    co_await client.write_all(
                        pace::as_bytes(
                            "GET /start HTTP/1.1\r\nHost: test\r\n\r\n"
                            "POST /longer-than-a-short-string?i=1 HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\n\r\nab"
                            "GET /a HTTP/1.1\r\nHost: a.net\r\n\r\n"
                            "PUT /b HTTP/1.1\r\nHost: b.net\r\nContent-Length: 1\r\n\r\nj"
                            "GET /c HTTP/1.1\r\nHost: c.net\r\nX-Tag: c\r\n\r\n"
                            "POST /longer-than-a-short-string?i=1 HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\n\r\ncd"
                            "GET /a HTTP/1.1\r\nHost: a.net\r\n\r\n"
                            "PUT /b HTTP/1.1\r\nHost: b.net\r\nContent-Length: 1\r\n\r\nm"
                            "GET /c HTTP/1.1\r\nHost: c.net\r\nX-Tag: c\r\n\r\n"
                            "POST /longer-than-a-short-string?i=2 HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\n\r\nef"
                            "POST /longer-than-a-short-string?i=1 HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\n\r\ngh"
                            "POST /longer-than-a-short-string?i=1 HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\n\r\nkl"
                            "GET /end HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
                        )
                    );
                    const auto wire = co_await read_to_end(client);
                    require(occurrences(wire, " 200 ") == 13 && saved.size() == 13, "missing pipelined message");
                }
            );
            std::string_view remaining = "abcdefghkl";
            for (auto i : {1U, 5U, 9U, 10U, 11U})
            {
                const auto& req = saved[i];
                require(
                    req.method == "POST" && req.version == "HTTP/1.1" && req.keep_alive && !req.chunked,
                    "changed framing"
                );
                require(
                    req.target == std::string("/longer-than-a-short-string?i=") + (i == 9 ? "2" : "1"),
                    "changed target"
                );
                require(req.body == remaining.substr(0, 2), "reused body");
                remaining.remove_prefix(2);
            }
            for (auto i : {2U, 6U})
            {
                require(
                    saved[i].header("Host") == "a.net" && saved[i].headers.size() == 1 && saved[i].target == "/a",
                    "single field"
                );
                require(
                    saved[i + 1].header("Host") == "b.net" && saved[i + 1].method == "PUT"
                        && saved[i + 1].body == (i == 2 ? "j" : "m"),
                    "rotated upload"
                );
                require(
                    saved[i + 2].header("Host") == "c.net" && saved[i + 2].header("X-Tag") == "c"
                        && saved[i + 2].target == "/c",
                    "rotated section"
                );
            }
        }
    );
}

TEST_CASE("HTTP/1 repeated fields in a batch preserve each request, method and body length")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            std::vector<request> saved;
            auto handle = pace::http::handler(
                [&](request req)
                {
                    saved.push_back(std::move(req));
                    return pace::http::text("ok");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    co_await client.write_all(
                        pace::as_bytes(
                            "GET /one HTTP/1.1\r\nHost: test\r\n\r\n"
                            "POST /two HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\na"
                            "PUT /three HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\nb"
                            "PUT /four HTTP/1.1\r\nHost: next\r\nContent-Length: 1\r\n\r\nc"
                            "PUT /five HTTP/1.1\r\nHost: next\r\nContent-Length: 2\r\n\r\nde"
                            "POST /six HTTP/1.1\r\nHost: next\r\nContent-Length: 2\r\n\r\nfg"
                            "GET /seven HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /eight HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /many HTTP/1.1\r\nHost: test\r\nA: a\r\nB: b\r\nC: c\r\nD: d\r\nE: e\r\nF: f\r\n\r\n"
                            "GET /many2 HTTP/1.1\r\nHost: test\r\nA: a\r\nB: b\r\nC: c\r\nD: d\r\nE: e\r\nF: f\r\n\r\n"
                            "GET /one-field HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /last HTTP/1.0\r\nHost: test\r\n\r\n"
                        )
                    );
                    const auto wire = co_await read_to_end(client);
                    require(occurrences(wire, " 200 ") == 12 && saved.size() == 12, "dropped pipelined requests");
                }
            );
            require(saved[1].method == "POST" && saved[1].body == "a", "first upload");
            require(saved[2].method == "PUT" && saved[2].target == "/three" && saved[2].body == "b", "second upload");
            require(saved[2].header("Host") == "test" && saved[3].header("Host") == "next", "authority changed");
            require(saved[3].body == "c" && saved[4].body == "de" && saved[5].body == "fg", "body boundary changed");
            require(saved[8].header("F") == "f" && saved[9].header("F") == "f", "truncated longer field section");
            require(saved[10].headers.size() == 1 && saved[10].header("Host") == "test", "leftover fields");
            require(saved[10].keep_alive && !saved[11].keep_alive, "version changed");
        }
    );
}

TEST_CASE("HTTP/1 serializes pipelined mutations and flushes before a split body or an error")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            unsigned calls = 0;
            auto handle = pace::http::handler(
                [&](const request& req)
                {
                    ++calls;
                    return pace::http::text(std::to_string(calls) + req.method + req.body);
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                    co_await client.write_all(
                        pace::as_bytes(
                            "POST / HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\na"
                            "PUT / HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n"
                            "1\r\nb\r\n1\r\nc\r\n0\r\n\r\n"
                            "PATCH / HTTP/1.1\r\nHost: test\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n"
                        )
                    );
                    std::string wire;
                    co_await read_until(client, wire, "100 Continue\r\n\r\n");
                    require(calls == 2 && occurrences(wire, "HTTP/1.1 200") == 2, "early mutation or missing reply");
                    require(wire.find("\r\n\r\n1POSTaHTTP/1.1 200") != std::string::npos, "reordered POST");
                    require(wire.find("\r\n\r\n2PUTbcHTTP/1.1 100") != std::string::npos, "reordered PUT");
                    wire.clear();
                    co_await client.write_all(
                        pace::as_bytes("dePOST / HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nf")
                    );
                    co_await read_until(client, wire, "\r\n\r\n3PATCHde");
                    require(calls == 3, "handled incomplete chunk before all bytes arrived");
                    co_await client.write_all(
                        pace::as_bytes(
                            "gh\r\n0\r\n\r\n"
                            "GET / HTTP/1.1\r\nHost: test\r\n\r\n"
                            "POST / HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\nZ\r\n"
                        )
                    );
                    const auto tail = co_await read_to_end(client);
                    require(calls == 5 && occurrences(tail, "HTTP/1.1 ") == 3, "incorrect handler count");
                    require(tail.find("\r\n\r\n4POSTfghHTTP/1.1 200") != std::string::npos, "lost POST");
                    require(tail.find("\r\n\r\n5GETHTTP/1.1 400") != std::string::npos, "error overtook a response");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 burst reads keep body boundaries and enforce the limit on each following head")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            const auto handle =
                pace::http::handler([](const request& req) { return pace::http::text(req.target + req.body); });
            pace::http1::server_options options;
            options.bounds.max_header_bytes = 2032;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, options));
                    std::string input;
                    for (unsigned i = 0; i != 64; ++i)
                    {
                        input += "GET /" + std::to_string(i) + " HTTP/1.1\r\nHost: test\r\n\r\n";
                    }
                    std::string head = "POST /at-limit HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\nX-Pad: ";
                    head.resize(options.bounds.max_header_bytes - 4, 'x');
                    input += head + "\r\n\r\nhelloGET /next HTTP/1.1\r\nHost: test\r\n\r\n";
                    input += head + "x\r\n\r\n";
                    co_await client.write_all(pace::as_bytes(input));
                    const auto wire = co_await read_to_end(client);
                    require(occurrences(wire, "HTTP/1.1 200") == 66, "missing or extra pipelined reply");
                    require(wire.find("\r\n\r\n/63HTTP/1.1 200") != std::string::npos, "burst lost its final reply");
                    require(wire.find("\r\n\r\n/at-limithelloHTTP/1.1 200") != std::string::npos, "lost split body");
                    require(wire.find("\r\n\r\n/nextHTTP/1.1 431") != std::string::npos, "wrong per-head limit");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 bounded pipelines keep response order across flushes and final errors")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto handle = pace::http::handler(
                [](const request& req)
                {
                    if (req.target == "/invalid")
                    {
                        return response{.body = "hidden", .content_type = "bad\nvalue"};
                    }
                    return response{.body = req.target + std::string(150, 'x')};
                }
            );
            for (const bool invalid : {false, true})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::http1::serve_connection(std::move(server), handle));
                        std::string input;
                        for (unsigned i = 0; i < 49; ++i)
                        {
                            input += "GET /" + std::to_string(i) + " HTTP/1.1\r\nHost: test\r\n\r\n";
                        }
                        input += invalid ? "GET /invalid HTTP/1.1\r\nHost: test\r\n\r\n"
                                         : "GET /bad HTTP/1.1\r\nMissing-Colon\r\n\r\n";
                        co_await client.write_all(pace::as_bytes(input));
                        const auto wire = co_await read_to_end(client);
                        auto rest = std::string_view(wire);
                        for (unsigned i = 0; i < 49; ++i)
                        {
                            const auto end = rest.find("\r\n\r\n");
                            require(
                                rest.starts_with("HTTP/1.1 200") && end != std::string_view::npos,
                                "missing batched head"
                            );
                            rest.remove_prefix(end + 4);
                            const auto expected = "/" + std::to_string(i) + std::string(150, 'x');
                            require(rest.starts_with(expected), "wrong batched response order");
                            rest.remove_prefix(expected.size());
                        }
                        require(rest.starts_with(invalid ? "HTTP/1.1 500" : "HTTP/1.1 400"), "wrong final status");
                        require(
                            occurrences(rest, "HTTP/1.1 ") == 1 && rest.find("hidden") == std::string_view::npos,
                            "unexpected final response"
                        );
                    }
                );
            }
        }
    );
}

TEST_CASE("HTTP/1 uses the first deadline while reading a head and the request deadline during the body")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            const auto handle = pace::http::make_handler(route);
            for (const bool partial_head : {false, true})
            {
                auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                co_await peer.write_all(
                    pace::as_bytes(
                        partial_head ? "GET / HTTP/1.1\r\nHost: local"
                                     : "POST / HTTP/1.1\r\nHost: local\r\nContent-Length: 1\r\n\r\n"
                    )
                );
                const pace::http1::server_options options{.header_timeout = 2s, .request_timeout = 50ms};
                const auto started = std::chrono::steady_clock::now();
                std::error_code ended;
                try
                {
                    co_await pace::http1::serve_connection(co_await listener.accept(), handle, options);
                }
                catch (const std::system_error& error)
                {
                    ended = error.code();
                }
                const auto elapsed = std::chrono::steady_clock::now() - started;
                require(elapsed >= 50ms && elapsed < 2s, "request deadline must win over the longer head deadline");
                // A partial head reports timed_out. During a body read the deadline
                // closes the socket and the pending read can report cancellation.
                require(!partial_head || ended == std::errc::timed_out, "partial head did not time out");
                require((co_await read_to_end(peer)).empty(), "incomplete request received a response");
            }
            for (const bool limit_body : {true, false})
            {
                auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                pace::http1::server_options options{.header_timeout = 50ms, .request_timeout = 2s};
                if (!limit_body)
                {
                    options.request_timeout.reset();
                }
                co_await peer.write_all(
                    pace::as_bytes(
                        "POST /echo HTTP/1.1\r\nHost: local\r\nContent-Length: 5\r\nExpect: "
                        "100-continue\r\nConnection: close\r\n\r\n"
                    )
                );
                io.spawn(pace::http1::serve_connection(co_await listener.accept(), handle, options));
                std::string interim;
                co_await read_until(peer, interim, "\r\n\r\n");
                require(interim.starts_with("HTTP/1.1 100"), "server did not accept the head");
                co_await io.sleep_for(100ms);
                co_await peer.write_all(pace::as_bytes("later"));
                require((co_await read_to_end(peer)).ends_with("\r\n\r\nlater"), "header timeout cut off the body");
            }
        }
    );
}

TEST_CASE("HTTP/1 accepts an absent send timeout but rejects zero before serving a batch")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            constexpr std::string_view batch = "GET /a HTTP/1.1\r\nHost: test\r\n\r\n"
                                               "GET /b HTTP/1.1\r\nHost: test\r\n\r\n"
                                               "GET /c HTTP/1.1\r\nHost: test\r\n\r\n";
            for (const bool zero : {true, false})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                pace::http1::server_options options;
                options.bounds.max_requests_per_connection = 3;
                options.send_timeout.reset();
                if (zero)
                {
                    options.send_timeout = 0ms;
                }
                unsigned calls = 0;
                const auto handle = pace::http::make_handler(
                    [&]
                    {
                        ++calls;
                        return pace::http::text("ok");
                    }
                );
                bool rejected = false;
                try
                {
                    co_await pace::http1::serve_connection(std::move(server), handle, options, pace::as_bytes(batch));
                }
                catch (const std::invalid_argument&)
                {
                    rejected = true;
                }
                CHECK(rejected == zero);
                CHECK(calls == (zero ? 0U : 3U));
                const auto wire = co_await read_to_end(client);
                CHECK(occurrences(wire, "HTTP/1.1 200 ") == calls);
            }
        }
    );
}

TEST_CASE("HTTP/1 send timeout closes a connection whose client stops reading a buffered response")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get("/large", [] { return response{.body = std::string(std::size_t{64} * 1024 * 1024, 'x')}; });
            routes.get("/small", [] { return response{.body = "ok"}; });
            pace::channel<std::errc> ended(pace::this_context(), 1);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto accepted = co_await listener.accept();
                            try
                            {
                                co_await pace::http1::serve_connection(
                                    std::move(accepted),
                                    routes,
                                    {.send_timeout = 200ms}
                                );
                                (void)ended.try_send(std::errc{});
                            }
                            catch (const std::system_error& error)
                            {
                                (void)ended.try_send(static_cast<std::errc>(error.code().value()));
                            }
                        }
                    );
                    auto client = co_await pace::tcp::connect(listener.local_endpoint());
                    // The second request can reuse the first wire prefix. Its write
                    // budget must stop before the connection waits for another head.
                    for (int i = 0; i < 2; ++i)
                    {
                        co_await client.write_all(pace::as_bytes("GET /small HTTP/1.1\r\nHost: test\r\n\r\n"));
                        std::string wire;
                        co_await read_until(client, wire, "\r\n\r\nok");
                    }
                    co_await pace::sleep_for(400ms);
                    co_await client.write_all(pace::as_bytes("GET /large HTTP/1.1\r\nHost: test\r\n\r\n"));
                    const auto started = std::chrono::steady_clock::now();
                    const auto result = co_await ended.receive();
                    const auto elapsed = std::chrono::steady_clock::now() - started;
                    require(result == std::errc::timed_out, "a stalled reader did not end with timed_out");
                    require(elapsed >= 200ms, "the send timeout fired early");
                    require(elapsed < 5s, "the send timeout fired late");
                }
            );
        }
    );
}

#if !defined(_WIN32)
TEST_CASE("HTTP/1 reports send timeout for a stalled batch and an early batch flush")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            for (const auto& [size, read_timeouts] :
                 {std::pair{96U, true}, std::pair{96U, false}, std::pair{192U, true}})
            {
                auto client = co_await pace::tcp::connect(listener.local_endpoint());
                auto server = co_await listener.accept();
                const int capacity = 4096;
                require(
                    ::setsockopt(client.native_handle(), SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity)) == 0
                        && ::setsockopt(server.native_handle(), SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity))
                               == 0,
                    "small loopback buffers for HTTP/1 batches"
                );
                // Supply complete heads up front. Small replies fill the
                // request count, larger ones hit the byte cap first.
                std::string pending;
                constexpr unsigned requests = 8192;
                for (unsigned i = 0; i < requests; ++i)
                {
                    pending.append("GET / HTTP/1.1\r\nHost: test\r\n\r\n");
                }
                std::size_t calls = 0;
                const auto handle = pace::http::make_handler(
                    [&]
                    {
                        ++calls;
                        return pace::http::text(std::string(size, 'x'));
                    }
                );
                pace::http1::server_options options;
                options.bounds.max_requests_per_connection = requests;
                options.send_timeout = 100ms;
                if (!read_timeouts)
                {
                    options.header_timeout.reset();
                    options.request_timeout.reset();
                }
                std::error_code result;
                try
                {
                    co_await pace::http1::serve_connection(std::move(server), handle, options, pace::as_bytes(pending));
                }
                catch (const std::system_error& error)
                {
                    result = error.code();
                }
                CAPTURE(size);
                CAPTURE(read_timeouts);
                CAPTURE(calls);
                require(calls >= 2 && calls < requests, "the loopback writer did not stall inside the pipeline");
                CHECK(result == std::errc::timed_out);
            }
        }
    );
}
#endif

#if defined(__linux__)
TEST_CASE("HTTP/1 drains a buffered pipeline against a full socket before accepting the next request")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            const int capacity = 4096;
            require(
                ::setsockopt(client.native_handle(), SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity)) == 0,
                "receive buffer"
            );
            const auto fd = server.native_handle();
            require(::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) == 0, "send buffer");
            // Fill the kernel queue before handing the socket and the complete
            // next request group to the server. No reader drains it yet.
            const std::string block(8192, 'x');
            std::size_t prefix = 0;
            for (;;)
            {
                const auto sent = ::send(fd, block.data(), block.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
                if (sent < 0 && errno == EINTR)
                {
                    continue;
                }
                if (sent < 0 && (errno == EWOULDBLOCK || errno == EAGAIN))
                {
                    break;
                }
                require(sent > 0 && prefix < std::size_t{16} * 1024 * 1024, "failed to fill loopback send buffer");
                prefix += static_cast<std::size_t>(sent);
            }
            std::string requests;
            for (unsigned i = 0; i < 16; ++i)
            {
                requests += "GET /" + std::to_string(i) + " HTTP/1.1\r\nHost: test\r\n\r\n";
            }
            auto handle = pace::http::handler([](const request& req)
                                              { return response{.body = req.target + std::string(96, '!')}; });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        pace::http1::serve_connection(std::move(server), handle, {}, pace::as_bytes(requests))
                    );
                    std::string wire;
                    co_await pace::sleep_for(5ms);
                    co_await read_until(client, wire, "/15" + std::string(96, '!'));
                    co_await client.write_all(
                        pace::as_bytes("GET /16 HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")
                    );
                    wire += co_await read_to_end(client);
                    require(wire.find_first_not_of('x') == prefix, "lost send queue bytes");
                    auto rest = std::string_view(wire).substr(prefix);
                    for (unsigned i = 0; i < 17; ++i)
                    {
                        const auto end = rest.find("\r\n\r\n");
                        require(rest.starts_with("HTTP/1.1 200 ") && end != std::string_view::npos, "response head");
                        rest.remove_prefix(end + 4);
                        const auto body = "/" + std::to_string(i) + std::string(96, '!');
                        require(rest.starts_with(body), "lost or duplicated batch suffix");
                        rest.remove_prefix(body.size());
                    }
                    require(rest.empty(), "extra response");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 completes each coalesced response once under send backpressure")
{
    run_test(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            const int capacity = 4096;
            require(
                ::setsockopt(server.native_handle(), SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) == 0,
                "set small HTTP send buffer"
            );
            const std::string padding(std::size_t{48} * 1024, 'p');
            auto handle =
                pace::http::handler([&](const request& req)
                                    { return response{.body = req.target, .headers = {{"X-Pad", padding}}}; });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, {.send_timeout = 5s}));
                    std::string requests;
                    for (unsigned i = 0; i < 8; ++i)
                    {
                        requests += "GET /" + std::to_string(i) + " HTTP/1.1\r\nHost: test\r\n";
                        if (i == 7)
                        {
                            requests += "Connection: close\r\n";
                        }
                        requests += "\r\n";
                    }
                    co_await client.write_all(pace::as_bytes(requests));
                    co_await pace::sleep_for(25ms);
                    const auto wire = co_await read_to_end(client);
                    auto rest = std::string_view(wire);
                    for (unsigned i = 0; i < 8; ++i)
                    {
                        const auto end = rest.find("\r\n\r\n");
                        require(
                            rest.starts_with("HTTP/1.1 200") && end != std::string_view::npos,
                            "missing pipelined response"
                        );
                        const auto field = rest.find("X-Pad: ");
                        require(
                            field < end && rest.substr(field + 7, padding.size()) == padding,
                            "truncated header after partial write"
                        );
                        rest.remove_prefix(end + 4);
                        const auto path = "/" + std::to_string(i);
                        require(rest.starts_with(path), "duplicated or missing pipelined payload");
                        rest.remove_prefix(path.size());
                    }
                    require(rest.empty(), "unexpected bytes after last response");
                }
            );
        }
    );
}
#endif

TEST_CASE("HTTP/1 yields during a large TCP response and preserves the next pipelined response")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            // Even a socket that accepts the whole response must give queued work a turn.
            auto posted = std::make_shared<bool>(false);
            std::string body(1024 * 1024 + 137, 'x');
            for (std::size_t i = 0; i < body.size(); ++i)
            {
                body[i] = static_cast<char>('a' + i % 23);
            }
            const auto handle = pace::http::make_handler(
                [&](const request& incoming)
                {
                    if (incoming.target == "/large")
                    {
                        io.post([posted] { *posted = true; });
                        return response{.body = body};
                    }
                    return response{.body = *posted ? "after" : "early"};
                }
            );
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, {.send_timeout = 2s}));
                    co_await client.write_all(
                        pace::as_bytes(
                            "GET /large HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /next HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
                        )
                    );
                    const auto wire = co_await read_to_end(client);
                    const auto end = wire.find("\r\n\r\n");
                    require(wire.starts_with("HTTP/1.1 200") && end != wire.npos, "missing first response head");
                    auto rest = std::string_view(wire).substr(end + 4);
                    require(rest.starts_with(body), "corrupted response across TCP write turns");
                    rest.remove_prefix(body.size());
                    require(rest.starts_with("HTTP/1.1 200"), "incorrect end of large response");
                    require(rest.ends_with("\r\n\r\nafter"), "large TCP write starved queued work");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 low CPU resumes short pipelined TCP writes without repeating a prefix")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            auto server = co_await listener.accept();
            constexpr std::size_t count = 96;
            const std::string body(60 * 1024, 'x');
            const auto handle = pace::http::make_handler([&] { return response{.body = body}; });
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve_connection(std::move(server), handle, {.send_timeout = 2s}));
                    std::string requests;
                    for (std::size_t i = 1; i < count; ++i)
                    {
                        requests += "GET / HTTP/1.1\r\nHost: test\r\n\r\n";
                    }
                    requests += "GET / HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n";
                    co_await client.write_all(pace::as_bytes(requests));
                    // Give the sender time to fill its window, then verify every header/body boundary.
                    co_await io.sleep_for(20ms);
                    const auto wire = co_await read_to_end(client);
                    client.close();
                    std::string_view rest = wire;
                    for (std::size_t i = 0; i < count; ++i)
                    {
                        const auto end = rest.find("\r\n\r\n");
                        require(rest.starts_with("HTTP/1.1 200") && end != rest.npos, "invalid response boundary");
                        require(rest.find("HTTP/1.1", 1) >= end, "repeated part of the response head");
                        rest.remove_prefix(end + 4);
                        require(rest.starts_with(body), "partial TCP write lost body bytes");
                        rest.remove_prefix(body.size());
                    }
                    require(rest.empty(), "extra bytes after pipelined responses");
                }
            );
        },
        pace::resource_profile::low_cpu
    );
}

TEST_CASE("HTTP/1 low CPU rearms after idle and keeps watching other stalled writes")
{
    run_test(
        [](pace::io_context& io) -> pace::task<void>
        {
            constexpr auto timeout = 200ms;
            auto fixture = start_admitted_server<pace::tcp::stream>(io, 5s, timeout);
            pace::http1::connection quick(co_await admitted_connect<pace::tcp::stream>(io, fixture));
            const auto first = co_await quick.request(message("GET", "/ok"));
            require(first.body == "/ok", "first short response");
            co_await io.sleep_for(timeout / 2); // Past the tick a short write would otherwise leave behind.

            auto blocked = co_await admitted_connect<pace::tcp::stream>(io, fixture);
            const auto started = std::chrono::steady_clock::now();
            co_await blocked.write_all(pace::as_bytes("GET /stalled HTTP/1.1\r\nHost: localhost\r\n\r\n"));
            std::string head;
            co_await read_until(blocked, head, "\r\n\r\n");
            // Let the large response reach backpressure, then finish another write on the same context.
            co_await io.sleep_for(timeout / 4);
            const auto second = co_await quick.request(message("GET", "/ok"));
            require(second.body == "/ok" && fixture.state->destroyed == 0, "short write ran alongside the large one");
            while (!fixture.state->destroyed && std::chrono::steady_clock::now() - started < 5s)
            {
                co_await io.sleep_for(10ms);
            }
            require(std::chrono::steady_clock::now() - started >= timeout, "send timeout fired early");
            require(
                fixture.state->destroyed == 1 && fixture.state->produced < stalled_response_bytes,
                "finishing a short write disabled the stalled writer's timeout"
            );
        },
        pace::resource_profile::low_cpu
    );
}

TEST_CASE("HTTP/1 send timeout leaves a slow reader that keeps reading alone")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            static constexpr std::size_t size = std::size_t{8} * 1024 * 1024;
            routes.get("/large", [] { return response{.body = std::string(size, 'x')}; });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(20s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes, {.send_timeout = 200ms}));
                    auto client = co_await pace::tcp::connect(listener.local_endpoint());
                    co_await client.write_all(
                        pace::as_bytes("GET /large HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n")
                    );
                    // The whole response takes several timeouts, but the reader never stops for one.
                    std::size_t total = 0;
                    std::vector<std::byte> bytes(std::size_t{1024} * 1024);
                    const auto started = std::chrono::steady_clock::now();
                    while (const auto count = co_await client.read_some(bytes))
                    {
                        total += count;
                        if (std::chrono::steady_clock::now() - started < 700ms)
                        {
                            co_await pace::sleep_for(50ms);
                        }
                    }
                    require(total > size, "a slow but live reader lost part of the response");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 answers an Upgrade request on a buffered route over HTTP/1.1 and closes the connection")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get("/", [] { return response{.body = "plain"}; });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes));
                    auto client = co_await pace::tcp::connect(listener.local_endpoint());
                    // What curl --http2 sends to a cleartext server.
                    co_await client.write_all(
                        pace::as_bytes(
                            "GET / HTTP/1.1\r\nHost: test\r\nConnection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\n"
                            "HTTP2-Settings: AAMAAABkAAQAoAAAAAIAAAAA\r\n\r\n"
                        )
                    );
                    // The server closes after the response: a front proxy that started to tunnel on the Upgrade
                    // request must not find a server that still parses requests behind it.
                    const auto wire = co_await read_to_end(client);
                    require(wire.starts_with("HTTP/1.1 200 OK\r\n"), "an Upgrade request was not answered normally");
                    require(wire.ends_with("\r\n\r\nplain"), "the response to an Upgrade request is incomplete");
                    require(wire.find("Connection: close\r\n") != std::string::npos, "Upgrade kept the connection");
                    // Without Upgrade the same route keeps the connection.
                    auto plain = co_await pace::tcp::connect(listener.local_endpoint());
                    co_await plain.write_all(pace::as_bytes("GET / HTTP/1.1\r\nHost: test\r\n\r\n"));
                    std::string kept;
                    co_await read_until(plain, kept, "\r\n\r\nplain");
                    require(kept.find("Connection: keep-alive\r\n") != std::string::npos, "plain request closed");
                    auto tunnel = co_await pace::tcp::connect(listener.local_endpoint());
                    co_await tunnel.write_all(pace::as_bytes("CONNECT test:443 HTTP/1.1\r\nHost: test:443\r\n\r\n"));
                    const auto refused = co_await read_to_end(tunnel);
                    require(refused.starts_with("HTTP/1.1 501 "), "CONNECT on a buffered route was not refused");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 sends 100 Continue before it reads the body of a request that expects it")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.post("/buffered", [](const request& incoming) { return response{.body = incoming.body}; });
            routes.post(
                "/streamed",
                [](const request&, pace::http::body_reader& reader, pace::http::body_writer& writer) -> pace::task<void>
                {
                    std::string body;
                    for (auto part = co_await reader.read(); !part.empty(); part = co_await reader.read())
                    {
                        body += part;
                    }
                    co_await writer.start({}, body.size());
                    co_await writer.write(body);
                }
            );
            routes.post(
                "/refused",
                [](const request&, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({.status = 403}, 2);
                    co_await writer.write("no");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes));
                    for (const std::string_view target : {"/buffered", "/streamed"})
                    {
                        // Like curl: send the head, wait for 100 Continue, then send the body.
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await client.write_all(
                            pace::as_bytes(
                                "POST " + std::string(target)
                                + " HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n"
                            )
                        );
                        std::string wire;
                        co_await read_until(client, wire, "\r\n\r\n");
                        require(wire == "HTTP/1.1 100 Continue\r\n\r\n", "no 100 Continue before the body");
                        co_await client.write_all(pace::as_bytes("hello"));
                        wire.clear();
                        co_await read_until(client, wire, "\r\n\r\nhello");
                        require(wire.starts_with("HTTP/1.1 200 OK\r\n"), "the expected request was not served");
                        require(wire.find("Connection: keep-alive\r\n") != std::string::npos, "Expect closed it");
                    }
                    {
                        // A body that came with the head needs no interim response.
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await client.write_all(
                            pace::as_bytes(
                                "POST /buffered HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\nExpect: 100-continue\r\n"
                                "Connection: close\r\n\r\nhello"
                            )
                        );
                        const auto wire = co_await read_to_end(client);
                        require(
                            wire.starts_with("HTTP/1.1 200 OK\r\n"),
                            "a complete request was not answered directly"
                        );
                    }
                    {
                        // A handler that answers without reading the body sends no 100 Continue.
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await client.write_all(
                            pace::as_bytes(
                                "POST /refused HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\nExpect: "
                                "100-continue\r\n\r\n"
                            )
                        );
                        const auto wire = co_await read_to_end(client);
                        require(wire.starts_with("HTTP/1.1 403 "), "a refusal was preceded by 100 Continue");
                    }
                    {
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await client.write_all(
                            pace::as_bytes(
                                "POST /buffered HTTP/1.1\r\nHost: test\r\nContent-Length: 5\r\nExpect: 200-ok\r\n\r\n"
                            )
                        );
                        const auto wire = co_await read_to_end(client);
                        require(wire.starts_with("HTTP/1.1 417 "), "an unknown expectation was not refused");
                    }
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 cached Date follows wall time in both directions without changing queued replies")
{
    using pace::http::date_field;
    const std::string prefix = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n";
    const auto before = prefix + "Date: Mon, 28 Feb 2000 23:59:59 GMT\r\n\r\n";
    const auto after = prefix + "Date: Tue, 29 Feb 2000 00:00:00 GMT\r\n\r\n";
    auto head = prefix;
    auto second = date_field::append(head, 951782399);
    head += "\r\n";
    CHECK(head == before);
    std::string batch;
    batch.append(date_field::refresh_http1(head, second, 951782399)).append("ab");
    batch.append(date_field::refresh_http1(head, second, 951782400)).append("cd");
    CHECK(second == 951782400);
    CHECK(head == after);
    batch.append(date_field::refresh_http1(head, second, 951782399)).append("ef");
    CHECK(second == 951782399);
    CHECK(head == before);
    CHECK(batch == before + "ab" + after + "cd" + before + "ef");
}

TEST_CASE("HTTP/1 responses carry one Content-Type and a Date")
{
    char stamp[29];
    pace::http::date_field::format(784111777, stamp);
    CHECK(std::string_view(stamp, sizeof stamp) == "Sun, 06 Nov 1994 08:49:37 GMT");
    pace::http::date_field::format(951782400, stamp);
    CHECK(std::string_view(stamp, sizeof stamp) == "Tue, 29 Feb 2000 00:00:00 GMT");
    pace::http::date_field::format(0, stamp);
    CHECK(std::string_view(stamp, sizeof stamp) == "Thu, 01 Jan 1970 00:00:00 GMT");
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get("/default", [] { return response{.body = "{}"}; });
            routes.get("/same", [] { return response{.body = "[]"}; });
            routes.get("/longer", [] { return response{.body = "123"}; });
            routes.get("/other", [] { return response{.body = "123", .content_type = "text/csv"}; });
            routes.get("/created", [] { return response{.status = 201, .body = "123", .content_type = "text/csv"}; });
            routes.get(
                "/override",
                []
                {
                    return response{
                        .body = "{}",
                        .headers = {{"content-type", "application/json"}, {"Content-Type", "text/html"}}
                    };
                }
            );
            routes.get(
                "/dated",
                []
                {
                    return response{
                        .body = "{}",
                        .headers =
                            {{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"date", "Mon, 07 Nov 1994 08:49:37 GMT"}}
                    };
                }
            );
            routes.get(
                "/streamed",
                [](const request&, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    // Built before the co_await: GCC 13 to 15 fail with an internal compiler error on a braced
                    // header list inside the awaited call.
                    response head;
                    head.headers.push_back({"Content-Type", "application/json"});
                    co_await writer.start(std::move(head), 2);
                    co_await writer.write("{}");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes));
                    const auto fetch = [&](std::string_view target) -> pace::task<std::string>
                    {
                        auto client = co_await pace::tcp::connect(listener.local_endpoint());
                        co_await client.write_all(
                            pace::as_bytes(
                                "GET " + std::string(target) + " HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
                            )
                        );
                        co_return co_await read_to_end(client);
                    };
                    const auto plain = co_await fetch("/default");
                    const auto same = co_await fetch("/same");
                    require(same.ends_with("\r\n\r\n[]") && occurrences(same, "Date: ") == 1, "reused body or date");
                    const auto longer = co_await fetch("/longer");
                    require(occurrences(longer, "Content-Length: 3\r\n") == 1, "stale length");
                    const auto other = co_await fetch("/other");
                    require(occurrences(other, "Content-Type: text/csv\r\n") == 1, "stale media type");
                    const auto created = co_await fetch("/created");
                    require(created.starts_with("HTTP/1.1 201 "), "stale status");
                    auto pipeline = co_await pace::tcp::connect(listener.local_endpoint());
                    co_await pipeline.write_all(
                        pace::as_bytes(
                            "GET /created HTTP/1.1\r\nHost: test\r\n\r\n"
                            "GET /created HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
                        )
                    );
                    const auto replies = co_await read_to_end(pipeline);
                    require(occurrences(replies, "Connection: keep-alive\r\n") == 1, "lost keep-alive");
                    require(occurrences(replies, "Connection: close\r\n") == 1, "stale connection policy");
                    require(plain.starts_with("HTTP/1.1 200 OK\r\n"), "default response failed");
                    require(occurrences(plain, "Content-Type: text/plain; charset=utf-8\r\n") == 1, "default type");
                    const auto date = plain.find("\r\nDate: ");
                    require(date != std::string::npos && occurrences(plain, "Date: ") == 1, "no single Date field");
                    const auto value = plain.substr(date + 8, 29);
                    require(
                        value[3] == ',' && value.ends_with(" GMT") && plain.substr(date + 37, 2) == "\r\n",
                        "Date is not an IMF-fixdate"
                    );
                    for (const std::string_view target : {"/override", "/streamed"})
                    {
                        const auto reply = co_await fetch(target);
                        require(
                            reply.starts_with("HTTP/1.1 200 OK\r\n"),
                            "a Content-Type header field failed the response"
                        );
                        require(occurrences(reply, "ontent-") == 2, "more than one Content-Type was sent");
                        require(reply.find("ype: application/json\r\n") != std::string::npos, "override lost");
                        require(reply.find("text/") == std::string::npos, "the replaced Content-Type was sent");
                    }
                    const auto dated = co_await fetch("/dated");
                    require(occurrences(dated, "Date: ") == 1, "a handler's Date was duplicated");
                    require(dated.find("date: ") == std::string::npos, "a second Date of the handler was sent");
                    require(dated.find("Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n") != std::string::npos, "handler Date");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("Router copies detach by default and share updates only when configured")
{
    using namespace pace::http;
    const auto ok = [] { return text("ok"); };
    router plain;
    plain.get("/", ok);
    auto copy = plain;
    auto bound = make_handler(plain);
    plain.remove("GET", "/");
    CHECK(pace::run(plain(message())).status == 404);
    CHECK(pace::run(copy(message())).body == "ok");
    CHECK(pace::run(bound(message())).body == "ok");

    router dynamic({.dynamic = true});
    auto peer = dynamic;
    auto server = make_handler(dynamic);
    dynamic.get("/", [value = std::make_unique<std::string>("shared")] { return text(*value); }).post("/", ok);
    CHECK(pace::run(peer(message())).body == "shared");
    CHECK(pace::run(server(message("POST"))).body == "ok");
    auto pending = peer(message());
    auto frozen = peer.snapshot();
    CHECK_THROWS_AS(peer.get("/", ok), std::invalid_argument);
    CHECK(peer.remove("GET", "/"));
    CHECK_FALSE(peer.remove("GET", "/"));
    CHECK(pace::run(dynamic(message())).status == 405);
    CHECK(pace::run(server(message())).status == 405);
    CHECK(pace::run(std::move(pending)).body == "shared");
    CHECK(pace::run(frozen(message())).body == "shared");
    CHECK_THROWS_AS(dynamic.update([&](router&) { peer.remove("POST", "/"); }), std::logic_error);
    CHECK(pace::run(server(message("POST"))).body == "ok");

    // Whole-table publication copies the source's contents, preserving the destination's mode.
    plain.publish(dynamic);
    dynamic.publish(copy);
    CHECK(pace::run(plain(message())).status == 405);
    CHECK(pace::run(peer(message())).body == "ok");
    CHECK(peer.remove("GET", "/"));
    CHECK(pace::run(server(message())).status == 404);
    CHECK(pace::run(copy(message())).body == "ok");
    auto isolated = plain;
    plain.update([](router& r) { r.remove("POST", "/"); });
    CHECK(pace::run(isolated(message("POST"))).status == 200);
    CHECK(pace::run(plain(message("POST"))).status == 404);
}

TEST_CASE("Dynamic router publishes direct pattern, mount and host changes to a bound handler")
{
    using namespace pace::http;
    router routes({.dynamic = true});
    auto bound = make_handler(routes);
    auto fetch = [&](std::string target) { return pace::run(bound(message("GET", std::move(target)))); };
    routes.mount("/a", [] { return text("mount"); });
    routes.get("/a/*", [] { return text("tail"); });
    routes.get("/a/:id", [](const request& req) { return text(std::string(req.path_param("id"))); });
    CHECK(fetch("/a/42").body == "42");
    CHECK(routes.remove("GET", "/a/{name}"));
    CHECK(fetch("/a/42").body == "tail");
    CHECK(routes.remove("GET", "/a/*"));
    CHECK(fetch("/a/42").body == "mount");
    CHECK(routes.unmount("/a/"));
    CHECK(fetch("/a/42").status == 404);
    router site({.dynamic = true});
    routes.host("localhost", site);
    site.get("/", [] { return text("site"); });
    CHECK(fetch("/").body == "site");
    CHECK(routes.remove_host("LOCALHOST"));
    CHECK(fetch("/").status == 404);
#ifdef PACE_HAS_HTTP_REGEX
    routes.get_regex("/r/", "[0-9]+", ".png", [] { return text("regex"); });
    CHECK(fetch("/r/42.png").body == "regex");
    CHECK(routes.remove_regex("GET", "/r/", "[0-9]+", ".png"));
    CHECK_FALSE(routes.remove_regex("GET", "/r/", "[0-9]+", ".png"));
    CHECK(fetch("/r/42.png").status == 404);
#endif
}

TEST_CASE("Dynamic router publishes edits together and preserves detached snapshots")
{
    using namespace pace::http;
    router live({.dynamic = true});
    const auto handle = make_handler(live);
    const auto reply = [](unsigned status) { return [status] { return response{.status = status}; }; };
    live.update(
        [&](router& routes)
        {
            routes.get("/files/a", reply(201)).post("/files/a", reply(202));
            routes.get("/files/:id", reply(203)).get("/files/*", reply(204));
            routes.mount("/files/", reply(205));
            router site;
            site.get("/", reply(206));
            routes.host("EXAMPLE.com", std::move(site));
        }
    );
    auto frozen = live.snapshot();
    CHECK_THROWS_AS(live.update([&](router&) { live.publish({}); }), std::logic_error);
    auto pending = handle(message("GET", "/files/a"));
    const auto status = [&](std::string method)
    { return pace::run(handle(message(std::move(method), "/files/a"))).status; };
    live.update(
        [](router& routes)
        {
            require(!routes.remove("HEAD", "/files/a"), "implicit HEAD is not a registration");
            require(routes.remove("GET", "/files/a"), "remove GET");
        }
    );
    CHECK(status("GET") == 405);
    CHECK(status("POST") == 202);
    CHECK(pace::run(std::move(pending)).status == 201);
    CHECK(pace::run(frozen(message("GET", "/files/a"))).status == 201);
    CHECK_THROWS_AS(
        live.update(
            [&](router& routes)
            {
                routes.remove("POST", "/files/a");
                routes.get("/files/{other}", reply(207));
            }
        ),
        std::invalid_argument
    );
    CHECK(status("POST") == 202);
    live.update([](router& r) { r.remove("POST", "/files/a"); });
    CHECK(status("GET") == 203);
    live.update([](router& r) { require(r.remove("GET", "/files/{name}"), "remove by shape"); });
    CHECK(status("GET") == 204);
    live.update([](router& r) { r.remove("GET", "/files/*"); });
    CHECK(status("GET") == 205);
    live.update(
        [](router& r)
        {
            require(r.unmount("/files///") && !r.unmount("/files"), "remove mount");
            require(r.remove_host("example.com") && !r.remove_host("example.com"), "remove host");
        }
    );
    CHECK(status("GET") == 404);
    live.publish(frozen);
    CHECK(status("HEAD") == 201);
#ifdef PACE_HAS_HTTP_REGEX
    router expressions;
    expressions.get_regex("/v/", "[0-9]+", ".txt", reply(207));
    expressions.get("/v/{id:[0-9]+}", reply(208));
    live.publish(expressions);
    live.update(
        [](router& r)
        {
            require(r.remove_regex("GET", "/v/", "[0-9]+", ".txt"), "remove explicit regex");
            require(r.remove("GET", "/v/{id:[0-9]+}"), "remove constraint");
        }
    );
    CHECK(pace::run(handle(message("GET", "/v/12.txt"))).status == 404);
    CHECK(pace::run(handle(message("GET", "/v/12"))).status == 404);
    CHECK(pace::run(expressions(message("GET", "/v/12.txt"))).status == 207);
#endif
}

TEST_CASE("Dynamic router reuses pins only within the same worker and generation")
{
    using namespace pace::http;
    router live({.dynamic = true});
    router other({.dynamic = true});
    live.get("/", [] { return text("old"); });
    other.get("/", [] { return text("other"); });
    const auto handle = make_handler(live);
    const auto second = make_handler(other);
    request saved;
    const auto fetch = [](const handler& target) -> pace::task<response>
    {
        auto req = message();
        require(!detail::select_stream(target, req), "buffered");
        co_return co_await detail::handler_access::run(target, req, true);
    };
    pace::run(
        [&]() -> pace::task<void>
        {
            for (int i = 0; i < 3; ++i)
            {
                require((co_await fetch(handle)).body == "old", "warm up");
            }
            saved = message();
            require(!detail::select_stream(handle, saved), "pinned before replacement");
            auto overlap = message();
            auto pending = detail::handler_access::run(handle, overlap, true);
            require((co_await fetch(second)).body == "other", "different dynamic router");
            router replacement;
            replacement.get("/", [] { return text("new"); });
            live.publish(std::move(replacement));
            require((co_await fetch(handle)).body == "new", "refreshed");
            require((co_await std::move(pending)).body == "old", "overlapping request lost its pin");
            require((co_await fetch(handle)).body == "new", "obsolete pin recycled");
        }
    );
    pace::run(
        [&]() -> pace::task<void>
        {
            require((co_await fetch(handle)).body == "new", "new context");
            require((co_await fetch(handle)).body == "new", "new context cache");
            require((co_await detail::handler_access::run(handle, saved, true)).body == "old", "saved request");
            require((co_await fetch(handle)).body == "new", "foreign pin recycled");
        }
    );
}

TEST_CASE("Dynamic router pins buffered headers through replacement and releases cancelled handlers")
{
    using namespace pace::http;
    router live({.dynamic = true});
    const auto handle = make_handler(live);
    auto owner = std::make_shared<std::string>("old");
    std::weak_ptr<std::string> retained = owner;
    live.update(
        [&](router& r)
        {
            r.post(
                "/item/:id",
                [owner](const request& req) -> pace::task<response>
                {
                    co_await pace::yield();
                    co_return text(*owner + std::string(req.path_param("id")) + req.body);
                }
            );
        }
    );
    owner.reset();
    pace::run(
        [&]() -> pace::task<void>
        {
            auto old = message("POST", "/item/7");
            auto cancelled = old;
            require(
                !detail::select_stream(handle, old) && !detail::select_stream(handle, cancelled),
                "buffered at head"
            );
            live.publish({});
            require((co_await handle(message("POST", "/item/7"))).status == 404, "worker refreshed");
            old.body = "body";
            auto pending = detail::handler_access::run(handle, cancelled, true);
            require(
                (co_await detail::handler_access::run(handle, old, true)).body == "old7body",
                "same table after upload"
            );
            require(!retained.expired(), "pending invocation lost its table");
        }
    );
    CHECK(retained.expired());
}

TEST_CASE("Dynamic router keeps suspended handlers alive without retaining the table in saved requests")
{
    using namespace pace::http;
    for (const bool matched : {false, true})
    {
        router routes({.dynamic = true});
        auto handle = make_handler(routes);
        auto owner = std::make_shared<std::string>("old");
        std::weak_ptr<std::string> retained = owner;
        request saved;
        routes.get(
            matched ? "/a/:id" : "/a/42",
            [owner, &saved, &routes, &handle](request req) -> pace::task<response>
            {
                saved = std::move(req);
                routes.publish({});
                require((co_await handle(message("GET", "/a/42"))).status == 404, "worker switched during handler");
                co_await pace::yield();
                co_return text(*owner);
            }
        );
        owner.reset();
        pace::run(
            [&]() -> pace::task<void>
            {
                auto req = message("GET", "/a/42");
                require(!detail::select_stream(handle, req), "buffered");
                auto response = co_await detail::handler_access::run(handle, req, true);
                require(response.body == "old", "moved request released a running handler");
                require(retained.expired(), "saved request retained an obsolete table");
            }
        );
        CHECK(saved.target == "/a/42");
        if (matched)
        {
            CHECK(saved.path_param("id") == "42");
        }
    }
}

TEST_CASE("Dynamic router concurrent writers preserve all transactions across worker contexts")
{
    pace::http::router live({.dynamic = true});
    live.update([](auto& r) { r.get("/", [] { return response{}; }); });
    std::array<std::thread, 4> threads;
    std::atomic<unsigned> ready{0}, errors{0};
    for (std::size_t i = 0; i < threads.size(); ++i)
    {
        threads[i] = std::thread(
            [&, i, table = live]() mutable
            {
                try
                {
                    pace::run(
                        [&]() -> pace::task<void>
                        {
                            auto handle = make_handler(table);
                            if ((co_await handle(message())).status != 200)
                            {
                                ++errors;
                            }
                            ++ready;
                            while (ready.load() < threads.size())
                            {
                                co_await pace::yield();
                            }
                            for (int j = 0; j < 12; ++j)
                            {
                                const auto path = "/" + std::to_string(i) + "/" + std::to_string(j);
                                if (j % 2 == 0)
                                {
                                    table.get(path, [path] { return response{.body = path}; });
                                }
                                else
                                {
                                    table.update([&](auto& r)
                                                 { r.get(path, [path] { return response{.body = path}; }); });
                                }
                                if ((co_await handle(message("GET", path))).body != path)
                                {
                                    ++errors;
                                }
                            }
                        }
                    );
                }
                catch (...)
                {
                    ++errors;
                    ready.store(4);
                }
            }
        );
    }
    for (auto& t : threads)
    {
        t.join();
    }
    CHECK(errors == 0);
    auto all = live.snapshot();
    for (std::size_t i = 0; i < threads.size(); ++i)
    {
        for (int j = 0; j < 12; ++j)
        {
            CHECK(all.remove("GET", "/" + std::to_string(i) + "/" + std::to_string(j)));
        }
    }
}

TEST_CASE("HTTP route parameters match whole segments, preserve methods and bind per request")
{
    using pace::http::router;
    const auto handle = [] { return response{}; };
    router routes;
    for (const char* path : {"/users/{id}", "/users/:id", "/:x", "/files/*", "/*", "/:a/{b}"})
    {
        CHECK_THROWS_AS(routes.mount(path, handle), std::invalid_argument);
    }
    for (const char* path :
         {"/a{b",
          "/a}b",
          "/{}",
          "/:",
          "/:x/{x}",
          "/:0",
          "/{a}b",
          "/:a:b",
          "/files/*/x",
          "/files/*name",
          "/files/**",
          "/*/*",
          "/files/*/"})
    {
        CHECK_THROWS_AS(routes.get(path, handle), std::invalid_argument);
    }
    routes.mount("/users", [] { return response{.status = 418}; });
    routes.get(
        "/users/:id",
        [](request req) -> pace::task<response>
        {
            co_await pace::yield();
            auto copy = req;
            copy.target.reserve(128); // Force the copy out of the short-string buffer.
            require(copy.path_param("id") == copy.path_capture(1), "capture order");
            require(copy.path_param("other").empty() && copy.path_capture(2).empty(), "absent captures");
            co_return response{.body = std::string(copy.path_param("id"))};
        }
    );
    CHECK_THROWS_AS(routes.get("/users/{other}", handle), std::invalid_argument);
    routes.post(
        "/users/{other}",
        [](const request& req) { return response{.body = std::string(req.path_param("other"))}; }
    );
    routes.get("/users/me", [] { return response{.body = "literal"}; });
    routes.get("/:domain/:id/p", [] { return response{.body = "generic"}; });
    routes.get(
        "/users/:id/:page",
        [](const request& req)
        { return response{.body = std::string(req.path_param("id")) + "/" + std::string(req.path_param("page"))}; }
    );
    routes.get(
        "/users/fixed/:page",
        [](const request& req) { return response{.body = std::string(req.path_param("page"))}; }
    );
    CHECK(pace::run(routes(message("GET", "/users/me"))).body == "literal");
    CHECK(pace::run(routes(message("POST", "/users/me"))).status == 405);
    CHECK(pace::run(routes(message("GET", "/users/fixed/p"))).body == "p");
    CHECK(pace::run(routes(message("GET", "/users/42/p"))).body == "42/p");
    CHECK(pace::run(routes(message("GET", "/other/42/p"))).body == "generic");
    CHECK(pace::run(routes(message("GET", "/users/"))).status == 418);
    CHECK(pace::run(routes(message("GET", "/users/42/"))).status == 418);
    CHECK(pace::run(routes(message("HEAD", "/users/a%2Fb?skip=1"))).body == "a%2Fb");
    CHECK(pace::run(routes(message("POST", "/users/73"))).body == "73");
    auto denied = pace::run(routes(message("DELETE", "/users/42")));
    CHECK(denied.status == 405);
    CHECK(denied.header("Allow") == "GET, HEAD, POST");
    auto original = routes;
    routes.add("DELETE", "/users/{x}", handle);
    CHECK(pace::run(original(message("DELETE", "/users/42"))).status == 405);
    CHECK(pace::run(routes(message("DELETE", "/users/42"))).status == 200);
    auto moved = std::move(routes);
    // Re-registering on the moved-from router is the behavior under test.
    routes.get("/again/:id", handle); // NOLINT(bugprone-use-after-move)
    CHECK(pace::run(routes(message("GET", "/again/2"))).status == 200);
    CHECK_NOTHROW(moved.get("/v1/items:batchGet", handle));
    CHECK_NOTHROW(moved.get("/a*b/c:d", handle));
    CHECK_NOTHROW(moved.mount("/files:v2", handle));
    auto pending = moved(message("GET", "/users/short"));
    moved = {};
    CHECK(pace::run(std::move(pending)).body == "short");
}

TEST_CASE("HTTP prefix index skips long prefixes and preserves equal lengths and detached copies")
{
    pace::http::router routes;
    const auto echo = [](const request& req) { return response{.body = std::string(req.path_param("id"))}; };
    routes.get("/aa/:id", echo);
    routes.get("/:id", echo);
    routes.get("/bb/:id", echo);
    for (std::size_t length = 2; length < 80; ++length)
    {
        routes.get("/" + std::string(length, 'x') + "/:id", echo);
    }
    auto copy = routes;
    copy.get("/z/:id", echo);
    CHECK(pace::run(routes(message("GET", "/aa/3"))).body == "3");
    CHECK(pace::run(routes(message("GET", "/bb/4"))).body == "4");
    CHECK(pace::run(routes(message("GET", "/5"))).body == "5");
    CHECK(pace::run(routes(message("GET", "/"))).status == 404);
    CHECK(pace::run(routes(message("GET", "/z/6"))).status == 404);
    CHECK(pace::run(copy(message("GET", "/z/6"))).body == "6");
    CHECK(pace::run(copy(message("GET", "/" + std::string(79, 'x') + "/7"))).body == "7");

    // Gaps can leave an overlong prefix in the narrowed search range.
    pace::http::router sparse;
    sparse.any("/a/:id", echo).get("/xyz/:id", echo).get("/longer/:id", echo).get("/very-long-prefix/:id", echo);
    CHECK(pace::run(sparse(message("PATCH", "/a/x"))).body == "x");
    CHECK(pace::run(sparse(message("GET", "/xyz/ok"))).body == "ok");
    CHECK(pace::run(sparse(message("GET", "/a"))).status == 404);
    CHECK(sparse.remove_any("/a/{name}"));
    CHECK(pace::run(sparse(message("PATCH", "/a/x"))).status == 404);
}

TEST_CASE("HTTP terminal wildcards capture raw tails and preserve method and path priority")
{
    pace::http::router routes;
    const auto tail = [](const request& req)
    {
        require(req.path_capture(1) == req.path_param("*"), "wildcard ordinal");
        return response{.body = "tail=" + std::string(req.path_param("*"))};
    };
    routes.get("/files/*", tail);
    CHECK_THROWS_AS(routes.get("/files/*", tail), std::invalid_argument);
    CHECK(pace::run(routes(message("GET", "/files"))).status == 404);
    CHECK(pace::run(routes(message("GET", "/filesx/a"))).status == 404);
    CHECK(pace::run(routes(message("GET", "/files/?skip=1"))).body == "tail=");
    CHECK(pace::run(routes(message("GET", "/files//a%2Fb/c/?q=1"))).body == "tail=/a%2Fb/c/");
    CHECK(pace::run(routes(message("HEAD", "/files/a/b"))).body == "tail=a/b");
    auto original = routes;
    routes.add("HEAD", "/files/*", [] { return response{.body = "head"}; });
    routes.post("/files/*", tail);
    CHECK(pace::run(routes(message("HEAD", "/files/a/b"))).body == "head");
    CHECK(pace::run(original(message("HEAD", "/files/a/b"))).body == "tail=a/b");
    const auto denied = pace::run(routes(message("DELETE", "/files/a/b")));
    CHECK(denied.status == 405);
    CHECK(denied.header("Allow") == "GET, HEAD, POST");

    routes.get("/*", tail);
    routes.mount("/files", [] { return response{.status = 418}; });
    routes.get("/files/{id}", [] { return response{.body = "parameter"}; });
    routes.get("/files/index", [] { return response{.body = "literal"}; });
    routes.get("/files/images/*", [] { return response{.body = "images"}; });
    CHECK(pace::run(routes(message("GET", "/"))).body == "tail=");
    CHECK(pace::run(routes(message("GET", "/files"))).body == "tail=files");
    CHECK(pace::run(routes(message("GET", "/files/a/b"))).body == "tail=a/b");
    CHECK(pace::run(routes(message("GET", "/files/images/a/b"))).body == "images");
    CHECK(pace::run(routes(message("GET", "/files/a"))).body == "parameter");
    CHECK(pace::run(routes(message("GET", "/files/index"))).body == "literal");
    CHECK(pace::run(routes(message("POST", "/files/a"))).status == 405);
    CHECK(pace::run(routes(message("POST", "/files/index"))).status == 405);
}

TEST_CASE("HTTP wildcard routes combine with names and work as the only default host route")
{
    pace::http::router routes;
    routes.host("other.example", {});
    routes.get("/users/:id/*", [] { return response{.body = "fallback"}; });
    routes.get("/users/:id/:category/*", [] { return response{.body = "generic"}; });
    routes.get(
        "/users/{id}/files/*",
        [](const request& req)
        {
            require(req.path_param("id") == req.path_capture(1), "user");
            require(req.path_param("*") == req.path_capture(2), "tail");
            require(req.path_capture(0) == "/users/42/files/a/b", "whole path");
            return response{.body = std::string(req.path_param("id")) + ":" + std::string(req.path_param("*"))};
        }
    );
    CHECK_THROWS_AS(routes.get("/users/:other/files/*", [] { return response{}; }), std::invalid_argument);
    CHECK(pace::run(routes(message("GET", "/users/42/files/a/b?x"))).body == "42:a/b");
    CHECK(pace::run(routes(message("GET", "/users/42/links/a"))).body == "generic");
    CHECK(pace::run(routes(message("GET", "/users/42/files"))).body == "fallback");
    CHECK(pace::run(routes(message("GET", "/users//files/a"))).status == 404);
}

TEST_CASE("HTTP route captures survive handler and router destruction, copies and moves")
{
    request saved;
    request copy;
    {
        pace::http::router routes;
        routes.get(
            "/u/{id}/*",
            [&](request req) -> pace::task<response>
            {
                co_await pace::yield();
                saved = req;
                copy = std::move(req);
                co_return response{};
            }
        );
        auto pending = routes(message("GET", "/u/42/a/b?q"));
        routes = {};
        CHECK(pace::run(std::move(pending)).status == 200);
    }
    REQUIRE(saved.path_param("id") == "42");
    REQUIRE(copy.path_param("*") == "a/b");
    auto moved = std::move(copy);
    saved = {};
    CHECK(saved.path_param("id").empty());
    CHECK(moved.path_capture(2) == "a/b");

    // Both threads independently copy and drop references to the same binding.
    std::string result;
    auto worker = std::thread(
        [req = moved, &result]
        {
            auto retained = req;
            retained.target.reserve(128);
            result = retained.path_param("id");
        }
    );
    moved = {};
    worker.join();
    CHECK(result == "42");
}

TEST_CASE("HTTP server scopes a borrowed path to the running handler and retains escaping requests")
{
    using pace::http::detail::handler_access;
    request copy;
    request moved;
    request by_value;
    static_assert(sizeof(pace::http::detail::path_match) == sizeof(void*));
    auto source = message("GET", "/u/42/a/b");
    {
        pace::http::router routes;
        routes.get(
            "/u/:id/*",
            [&](const request& req) -> pace::task<response>
            {
                require(&req == &source, "server copied the request");
                require(req.path_param("id") == "42", "missing borrowed parameter");
                co_await pace::yield();
                copy = req;
                co_return response{.body = std::string(req.path_param("*"))};
            }
        );
        routes.get(
            "/move/:id",
            [&](request&& req) -> pace::task<response>
            {
                co_await pace::yield();
                moved = std::move(req);
                co_return response{};
            }
        );
        routes.get(
            "/value/:id",
            [&](request req)
            {
                by_value = std::move(req);
                return response{};
            }
        );
        const auto handle = pace::http::make_handler(std::move(routes));
        auto work = handler_access::run(handle, source, true);
        CHECK_FALSE(source.matched_path);
        CHECK(pace::run(std::move(work)).body == "a/b");
        CHECK_FALSE(source.matched_path);
        auto first = message("GET", "/move/7");
        auto second = message("GET", "/value/999999999999999999999");
        CHECK(pace::run(handler_access::run(handle, first, true)).status == 200);
        CHECK(pace::run(handler_access::run(handle, second, true)).status == 200);
        CHECK_FALSE(first.matched_path);
        CHECK_FALSE(second.matched_path);
    }
    source = {};
    CHECK(copy.path_param("id") == "42");
    CHECK(copy.path_param("*") == "a/b");
    CHECK(moved.path_param("id") == "7");
    CHECK(by_value.path_param("id") == "999999999999999999999");
}

TEST_CASE("HTTP borrowed path cleanup covers exceptions and abandoned tasks")
{
    using pace::http::detail::handler_access;
    pace::http::router routes;
    routes.get("/error/:id", [](const request&) -> response { throw std::runtime_error("failure"); });
    routes.get(
        "/pause/:id",
        [](const request&) -> pace::task<response>
        {
            co_await std::suspend_always{};
            co_return response{};
        }
    );
    const auto handle = pace::http::make_handler(std::move(routes));
    auto req = message("GET", "/error/1");
    CHECK_THROWS_AS(pace::run(handler_access::run(handle, req, true)), std::runtime_error);
    CHECK_FALSE(req.matched_path);
    req.target = "/pause/2";
    {
        const auto unused = handler_access::run(handle, req, true);
        CHECK_FALSE(req.matched_path);
    }
    auto suspended = handler_access::run(handle, req, true).release();
    suspended.resume();
    CHECK_FALSE(suspended.done());
    CHECK(req.path_param("id") == "2");
    suspended.destroy();
    CHECK_FALSE(req.matched_path);
}

TEST_CASE("HTTP workers can retain distinct requests matched by one shared rule")
{
    std::array<request, 4> saved;
    {
        pace::http::router routes;
        routes.get(
            "/worker/:id",
            [&](const request& req)
            {
                const auto index = static_cast<std::size_t>(req.target.back() - '0');
                saved.at(index) = req;
                return response{};
            }
        );
        const auto handle = pace::http::make_handler(std::move(routes));
        std::array<std::thread, 4> workers;
        for (std::size_t i = 0; i < workers.size(); ++i)
        {
            workers[i] = std::thread(
                [&, i]
                {
                    auto req = message("GET", "/worker/" + std::to_string(i));
                    (void)pace::run(pace::http::detail::handler_access::run(handle, req, true));
                }
            );
        }
        for (auto& worker : workers)
        {
            worker.join();
        }
    }
    for (std::size_t i = 0; i < saved.size(); ++i)
    {
        CHECK(saved[i].path_param("id") == std::to_string(i));
    }
}

TEST_CASE("HTTP route parameters reach a streamed handler through a virtual host")
{
    pace::http::router site;
    site.get(
        "/files/{name}",
        [](request req, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            co_await pace::yield();
            auto value = std::string(req.path_param("name"));
            co_await writer.start({}, value.size());
            co_await writer.write(value);
        }
    );
    pace::http::router routes;
    routes.host("localhost", std::move(site));
    auto req = message("GET", "/files/abc?x=y");
    auto handle = pace::http::make_handler(std::move(routes));
    const auto* selected = pace::http::detail::select_stream(handle, req);
    REQUIRE(selected != nullptr);
    auto work = pace::http::detail::invoke_buffered_stream(*selected, std::move(req));
    handle = {};
    CHECK(pace::run(std::move(work)).body == "abc");
}

TEST_CASE("HTTP inline regex constraints reject malformed registration and require RE2")
{
    pace::http::router routes;
    const auto ok = [] { return response{}; };
    for (const char* pattern :
         {"/{id:}",
          "/{:a}",
          "/{id:(}",
          "/{id:[abc}",
          "/{id:[0-9]{2,4}",
          R"(/{id:\Q})",
          "/{name:[a-z]+}/{name}",
          "/:id/{id:.+}",
          "/{id:a}{x:b}",
          "/{id:[0-9]+}?",
          "/bad?/{id:x}",
          "/{id:[0-9]+}/a#b",
          "/{id:x}}"})
    {
        CHECK_THROWS_AS(routes.get(pattern, ok), std::invalid_argument);
    }
#ifndef PACE_HAS_HTTP_REGEX
    CHECK_THROWS_AS(routes.get("/users/{id:[0-9]{2,4}}", ok), std::invalid_argument);
    CHECK_THROWS_AS(routes.get("/files/{name:[^/]+}.json", ok), std::invalid_argument);
#endif
    routes.get("/users/{id}", ok);
    CHECK(pace::run(routes(message("GET", "/users/a"))).status == 200);
}

#ifdef PACE_HAS_HTTP_REGEX
TEST_CASE("HTTP inline constraints compile once and capture one raw segment per name")
{
    request saved;
    {
        pace::http::router routes;
        const auto echo = [](const request& req) { return response{.body = std::string(req.path_param("id"))}; };
        routes.get("/users/{id:[0-9]{2,4}}", echo);
        CHECK_THROWS_AS(routes.get("/users/{other:[0-9]{2,4}}", echo), std::invalid_argument);
        routes.post(
            "/users/{other:[0-9]{2,4}}",
            [](const request& req) { return response{.body = std::string(req.path_param("other"))}; }
        );
        CHECK(pace::run(routes(message("GET", "/users/7"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/users/12345"))).status == 404);
        CHECK(pace::run(routes(message("HEAD", "/users/1234?x=2"))).body == "1234");
        CHECK(pace::run(routes(message("POST", "/users/01"))).body == "01");
        const auto denied = pace::run(routes(message("DELETE", "/users/42")));
        CHECK(denied.status == 405);
        CHECK(denied.header("Allow") == "GET, HEAD, POST");
        routes.get(R"(/braces/{id:\{[0-9]{2}\}})", echo);
        routes.get(R"(/quote/{id:\Q}x{\E})", echo);
        routes.get(R"(/class/{id:[^{}]+})", echo);
        routes.get(R"(/posix/{id:[[:digit:]}]+})", echo);
        routes.get(R"(/opt/{id:(?:ab)?\d+})", echo);
        CHECK(pace::run(routes(message("GET", "/braces/{42}"))).body == "{42}");
        CHECK(pace::run(routes(message("GET", "/quote/}x{"))).body == "}x{");
        CHECK(pace::run(routes(message("GET", "/class/a%2Fb"))).body == "a%2Fb");
        CHECK(pace::run(routes(message("GET", "/class/a}b"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/class/a/b"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/posix/}1"))).body == "}1");
        CHECK(pace::run(routes(message("GET", "/opt/ab7"))).body == "ab7");
        routes.get(
            R"(/:org/v{ver:[0-9]{1,2}}/file-{name:([^/]+)}.json/*)",
            [&](const request& req)
            {
                saved = req;
                return response{};
            }
        );
        CHECK(pace::run(routes(message("GET", "/ac/v2/file-.json/m"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/ac/v2/file-x.json/m/n?q=1"))).status == 200);
    }
    CHECK(saved.path_capture(0) == "/ac/v2/file-x.json/m/n");
    CHECK(saved.path_param("org") == "ac");
    CHECK(saved.path_capture(2) == "2");
    CHECK(saved.path_param("name") == "x");
    CHECK(saved.path_capture(3) == "x");
    CHECK(saved.path_param("*") == "m/n");
}

TEST_CASE("HTTP inline constraints share regex fallback order with explicit regex routes")
{
    pace::http::router routes;
    const auto constrained = [] { return response{.status = 201}; };
    const auto plain = [] { return response{.status = 202}; };
    routes.get("/u/{id:[0-9]+}", constrained);
    routes.get_regex("/u/.*", plain);
    CHECK(pace::run(routes(message("GET", "/u/42"))).status == 201);
    CHECK(pace::run(routes(message("GET", "/u/a"))).status == 202);
    routes.get("/u/:id", plain);
    CHECK(pace::run(routes(message("GET", "/u/42"))).status == 202);
    routes.get_regex("/b/.*", plain);
    routes.get("/b/{id:.+}", constrained);
    CHECK(pace::run(routes(message("GET", "/b/a"))).status == 202);
    routes.get("/c/{id:.+}", constrained);
    routes.get("/c/*", plain);
    CHECK(pace::run(routes(message("GET", "/c/a"))).status == 202);
}

TEST_CASE("HTTP server retains named RE2 captures independently of the selected rule")
{
    request saved;
    {
        pace::http::router routes;
        routes.get_regex(
            "/r/([a-z]+)-(?P<identifier_longer_than_sso>[0-9]+)",
            [&](const request& req)
            {
                saved = req;
                return response{};
            }
        );
        const auto handle = pace::http::make_handler(std::move(routes));
        auto req = message("GET", "/r/abc-123?x");
        CHECK(pace::run(pace::http::detail::handler_access::run(handle, req, true)).status == 200);
    }
    CHECK(saved.path_capture(1) == "abc");
    CHECK(saved.path_param("").empty());
    CHECK(saved.path_param("identifier_longer_than_sso") == "123");
}

TEST_CASE("HTTP regex captures stay request-local after copying and replacing a saved request")
{
    request first;
    request last;
    {
        pace::http::router routes;
        routes.get_regex(
            "/r/(?P<id>[0-9]+)",
            [&](const request& req)
            {
                last = req;
                return response{};
            }
        );
        CHECK(pace::run(routes(message("GET", "/r/7"))).status == 200);
        first = last;
        CHECK(pace::run(routes(message("GET", "/r/1234567890123456789012345"))).status == 200);
    }
    CHECK(first.path_param("id") == "7");
    CHECK(last.path_param("id") == "1234567890123456789012345");
    first = std::move(last);
    CHECK(first.path_capture(1) == "1234567890123456789012345");
}

TEST_CASE("HTTP regex middle matches literal ends and binds captures to the copied full target")
{
    request saved;
    {
        pace::http::router routes;
        const auto save = [&](const request& req)
        {
            saved = req;
            return response{.body = std::string(req.path_param("id"))};
        };
        const auto ok = [] { return response{}; };
        constexpr std::string_view pattern = R"(^(?P<id>[0-9]+)$)";
        CHECK_THROWS_AS(routes.get_regex("relative", pattern, ".txt", ok), std::invalid_argument);
        CHECK_THROWS_AS(routes.get_regex("/u/", pattern, "?x", ok), std::invalid_argument);
        CHECK_THROWS_AS(routes.get_regex("/u/", "(", ".txt", ok), std::invalid_argument);
        routes.get_regex("/u/", pattern, ".txt", save);
        routes.add_regex("PUT", "/u/", pattern, ".txt", save);
        CHECK_THROWS_AS(routes.get_regex("/u/", pattern, ".txt", ok), std::invalid_argument);
        routes.get_regex("/u/", pattern, ".raw", ok);
        CHECK(pace::run(routes(message("GET", "/u/42.raw"))).status == 200);
        CHECK(pace::run(routes(message("GET", "/u/42xtxt"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/u/4/2.txt"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/v/42.txt"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/u/.txt"))).status == 404);
        const auto denied = pace::run(routes(message("POST", "/u/42.txt")));
        CHECK(denied.status == 405);
        CHECK(denied.header("Allow") == "GET, HEAD, PUT");
        CHECK(pace::run(routes(message("PUT", "/u/9.txt"))).body == "9");
        routes.get_regex("/overlap", ".*", "lap", ok);
        CHECK(pace::run(routes(message("GET", "/overlap"))).status == 404);
        CHECK(pace::run(routes(message("GET", "/overlaplap"))).status == 200);
        routes.get_regex("", "/short", ".bin", ok);
        CHECK(pace::run(routes(message("GET", "/short.bin"))).status == 200);
        routes.get_regex("/empty", "^$", "", ok);
        CHECK(pace::run(routes(message("GET", "/empty"))).status == 200);
        CHECK(pace::run(routes(message("HEAD", "/u/42.txt?x"))).body == "42");
    }
    CHECK(saved.path_capture(0) == "/u/42.txt");
    CHECK(saved.path_capture(1) == "42");
    CHECK(saved.path_param("id") == "42");
}

TEST_CASE("HTTP wildcard and method selection precede regex fallback")
{
    pace::http::router routes;
    routes.get_regex("/files/", "(.*)", ".txt", [] { return response{.status = 201}; });
    routes.add_regex("POST", "/files/.*", [] { return response{.status = 202}; });
    routes.get(
        "/files/*",
        [](const request& req)
        {
            require(req.path_param("*") == "42.txt", "wildcard capture");
            return response{.status = 203};
        }
    );
    CHECK(pace::run(routes(message("GET", "/files/42.txt"))).status == 203);
    const auto denied = pace::run(routes(message("POST", "/files/42.txt")));
    CHECK(denied.status == 405);
    CHECK(denied.header("Allow") == "GET, HEAD");
    routes.get_regex("/(a|b)/.*", [] { return response{.status = 204}; });
    routes.get_regex("/a/long/", ".*", ".txt", [] { return response{.status = 205}; });
    CHECK(pace::run(routes(message("GET", "/a/long/test.txt"))).status == 204);
}

TEST_CASE("HTTP regex routes use explicit full matches after literal and parameter routes")
{
    const auto ok = [] { return response{}; };
    pace::http::router routes;
    CHECK_THROWS_AS(routes.get_regex("/(", ok), std::invalid_argument);
    CHECK_THROWS_AS(routes.add_regex("BAD METHOD", "/x", ok), std::invalid_argument);
    routes.mount("/", [] { return response{.status = 418}; });
    routes.get_regex(
        R"(^/v([12])/items/(?P<id>[0-9]+)$)",
        [](const request& req)
        { return response{.body = std::string(req.path_capture(1)) + ":" + std::string(req.path_param("id"))}; }
    );
    CHECK_THROWS_AS(routes.get_regex(R"(^/v([12])/items/(?P<id>[0-9]+)$)", ok), std::invalid_argument);
    routes.add_regex(
        "PUT",
        R"(^/v([12])/items/(?P<id>[0-9]+)$)",
        [](const request& req)
        {
            auto copy = req;
            copy.target.reserve(128);
            return response{.body = std::string(copy.path_param("id"))};
        }
    );
    routes.get_regex(
        "/many/(a)(b)(c)(d)(e)(f)(g)(h)(i)?",
        [](const request& req)
        { return response{.body = std::string(req.path_capture(8)) + std::string(req.path_capture(9))}; }
    );
    CHECK(pace::run(routes(message("PUT", "/v2/items/8"))).body == "8");
    CHECK(pace::run(routes(message("GET", "/many/abcdefgh"))).body == "h");
    CHECK(pace::run(routes(message("GET", "/many/abcdefghi"))).body == "hi");
    routes.get_regex(
        "/alt/(a|b)/(.+)",
        [](const request& req) { return response{.body = std::string(req.path_capture(2))}; }
    );
    routes.get_regex("/alt/a/([0-9]+)", ok);
    CHECK(pace::run(routes(message("GET", "/alt/a/123"))).body == "123");
    routes.get_regex("/v1/items/.*", [] { return response{.status = 201}; });
    routes.get_regex("/users/.*", [] { return response{.status = 202}; });
    routes.get("/users/{id}", ok);
    routes.get("/v1/items/12", ok);
    CHECK(pace::run(routes(message("GET", "/v1/items/12"))).status == 200);
    CHECK(pace::run(routes(message("GET", "/users/42"))).status == 200);
    CHECK(pace::run(routes(message("GET", "/v1/items/23?x=1"))).body == "1:23");
    CHECK(pace::run(routes(message("GET", "/v2/items/01"))).body == "2:01");
    CHECK(pace::run(routes(message("HEAD", "/v1/items/abc"))).status == 201);
    CHECK(pace::run(routes(message("POST", "/v1/items/23"))).status == 405);
    CHECK(pace::run(routes(message("GET", "/v2/items/23/"))).status == 418);
}
#endif

TEST_CASE("HTTP/1 request_stream forwards chunks in both directions before EOF")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            bool first_upload = false, first_download = false, informed = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto peer = co_await listener.accept();
                            std::string wire;
                            co_await read_until(peer, wire, "3\r\none\r\n");
                            require(wire.find("Transfer-Encoding: chunked") != std::string::npos, "chunked upload");
                            first_upload = true;
                            co_await read_until(peer, wire, "3\r\ntwo\r\n0\r\nX-Check: done\r\n\r\n");
                            co_await peer.write_all(
                                pace::as_bytes(
                                    "HTTP/1.1 103 Early Hints\r\n\r\nHTTP/1.1 200 OK\r\nTransfer-Encoding: "
                                    "chunked\r\n\r\n3\r\nabc\r\n"
                                )
                            );
                            while (!first_download)
                            {
                                co_await pace::sleep_for(1ms);
                            }
                            co_await peer.write_all(pace::as_bytes("3\r\ndef\r\n0\r\nX-Final: yes\r\n\r\n"));
                            wire.clear();
                            co_await read_until(peer, wire, "\r\n\r\n123");
                            require(wire.find("Content-Length: 3") != std::string::npos, "fixed upload");
                            co_await peer.write_all(pace::as_bytes("HTTP/1.1 200 OK\r\n\r\nbye"));
                            co_await peer.shutdown_write();
                        }
                    );
                    pace::http1::basic_connection<pace::any_stream> client(
                        pace::any_stream(co_await pace::tcp::connect(listener.local_endpoint())),
                        {.max_body_bytes = 1}
                    );
                    int calls = 0;
                    std::string received;
                    pace::http::request_stream flow;
                    flow.upload = [&]() -> pace::task<std::string>
                    {
                        if (++calls == 1)
                        {
                            co_return "one";
                        }
                        while (!first_upload)
                        {
                            co_await pace::sleep_for(1ms);
                        }
                        co_return calls == 2 ? "two" : "";
                    };
                    flow.trailers = [] { return pace::http::header_map{{"X-Check", "done"}}; };
                    flow.informational = [&](const response& head) -> pace::task<void>
                    {
                        informed = head.status == 103;
                        co_return;
                    };
                    flow.receive = [&](const response& head, pace::http::body_reader& reader) -> pace::task<void>
                    {
                        require(informed && head.status == 200, "informational ordering");
                        for (auto data = co_await reader.read(); !data.empty(); data = co_await reader.read())
                        {
                            received += data;
                            first_download = true;
                        }
                    };
                    auto result = co_await client.request(message("POST"), flow);
                    require(
                        result.body.empty() && received == "abcdef" && result.trailers.get("X-Final") == "yes"
                            && client.is_open(),
                        "chunked reuse"
                    );
                    received.clear();
                    flow.upload = [done = false]() mutable -> pace::task<std::string>
                    { co_return std::exchange(done, true) ? "" : "123"; };
                    flow.trailers = {};
                    flow.content_length = 3;
                    result = co_await client.request(message("POST"), flow);
                    require(received == "bye" && result.close && !client.is_open(), "EOF-delimited response");
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 request_stream stops a suspended upload at the final head and retires partial exchanges")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            bool stopped = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto peer = co_await listener.accept();
                            std::string wire;
                            co_await read_until(peer, wire, "\r\nfirst\r\n");
                            co_await peer.write_all(
                                pace::as_bytes("HTTP/1.1 413 Rejected\r\nContent-Length: 2\r\n\r\n")
                            );
                            while (!stopped)
                            {
                                co_await pace::sleep_for(1ms);
                            }
                            co_await peer.write_all(pace::as_bytes("no"));
                        }
                    );
                    pace::http1::connection client(co_await pace::tcp::connect(listener.local_endpoint()));
                    std::string received;
                    auto result = co_await client.request(
                        message("POST"),
                        {.upload = [&, sent = false]() mutable -> pace::task<std::string>
                         {
                             if (!std::exchange(sent, true))
                             {
                                 co_return "first";
                             }
                             try
                             {
                                 co_await pace::sleep_for(30s);
                             }
                             catch (const std::system_error&)
                             {
                                 stopped = true;
                                 throw;
                             }
                             co_return "";
                         },
                         .receive = [&](const response&, pace::http::body_reader& reader) -> pace::task<void>
                         {
                             for (auto data = co_await reader.read(); !data.empty(); data = co_await reader.read())
                             {
                                 received += data;
                             }
                         }}
                    );
                    require(
                        result.status == 413 && received == "no" && stopped && !client.is_open(),
                        "early final response"
                    );
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 request_stream handles bodyless responses and never pools an unread response")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, route));
                    pace::http1::connection client(co_await pace::tcp::connect(listener.local_endpoint()));
                    int count = 0;
                    pace::http::request_stream flow{
                        .receive = [&](const response&, pace::http::body_reader& reader) -> pace::task<void>
                        {
                            require((co_await reader.read()).empty(), "unexpected body");
                            ++count;
                        }
                    };
                    for (auto req : {message("HEAD"), message("GET", "/empty"), message("GET", "/cached")})
                    {
                        (void)co_await client.request(req, flow);
                        require(client.is_open(), "bodyless reuse");
                    }
                    require(count == 3, "all heads delivered");
                    flow.receive = [](const response&, pace::http::body_reader&) -> pace::task<void> { co_return; };
                    auto result = co_await client.request(message(), flow);
                    require(result.close && !client.is_open(), "unread response");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 streaming closes on upload errors, length mismatch and caller timeout")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            for (int mode : {0, 1, 2, 3})
            {
                pace::http1::connection client(co_await pace::tcp::connect(listener.local_endpoint()));
                auto peer = co_await listener.accept();
                pace::http::request_stream flow;
                flow.receive = [](const response&, pace::http::body_reader&) -> pace::task<void> { co_return; };
                flow.content_length = 1;
                flow.upload = [mode]() -> pace::task<std::string>
                {
                    if (mode == 0)
                    {
                        co_return "";
                    }
                    if (mode == 1)
                    {
                        co_return "long";
                    }
                    if (mode == 2)
                    {
                        throw std::system_error(std::make_error_code(std::errc::broken_pipe));
                    }
                    co_await pace::sleep_for(30s);
                    co_return "";
                };
                bool rejected = false;
                try
                {
                    (void)co_await pace::with_deadline(
                        pace::deadline::after(250ms),
                        client.request(message("POST"), flow)
                    );
                }
                catch (const std::invalid_argument&)
                {
                    rejected = mode < 2;
                }
                catch (const std::system_error& error)
                {
                    rejected = (mode == 2 && error.code() == std::errc::broken_pipe)
                               || (mode == 3 && error.code() == std::errc::timed_out);
                }
                require(rejected && !client.is_open(), "partial upload failure or cancellation");
            }
        }
    );
}

TEST_CASE("HTTP route resolution materializes only a fallback reply")
{
    using namespace pace::http::detail;
    pace::http::router routes;
    routes.get("/path", [](const request&) { return pace::http::text("ok"); });
    const auto handle = pace::http::make_handler(std::move(routes));
    handler_base::route_key key;
    handler_base::route_hint hint{.exact = &key};
    for (const auto& [method, target, status] :
         {std::tuple{"GET", "/path", 0U},
          std::tuple{"GET", "/path?x=2", 0U},
          std::tuple{"POST", "/path", 405U},
          std::tuple{"GET", "/missing", 404U},
          std::tuple{"GET", "/path", 0U}})
    {
        auto incoming = message(method, target);
        std::optional<response> reply;
        const auto* selected = handler_access::resolve(handle, incoming, reply, &hint);
        if (status)
        {
            CHECK((reply && reply->status == status));
            CHECK(selected == nullptr);
        }
        else
        {
            REQUIRE(selected != nullptr);
            CHECK(selected->reads_request_sync);
            CHECK_FALSE(reply.has_value());
        }
    }
}

TEST_CASE("HTTP/1 starts a buffered task with a live request and orders factory errors behind earlier replies")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            unsigned calls = 0;
            const auto delay = [&](const request& incoming) -> pace::task<response>
            {
                co_await io.yield();
                co_return pace::http::text(std::string(incoming.path_param("id")) + incoming.body);
            };
            pace::http::router routes;
            routes.get("/first", [] { return pace::http::text("one"); });
            routes.post(
                "/wait/:id",
                [&](const request& incoming)
                {
                    ++calls;
                    if (incoming.path_param("id") == "fail")
                    {
                        throw std::runtime_error("handler factory failed");
                    }
                    return delay(incoming);
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, std::move(routes)));
                    const auto wire = co_await raw_exchange(
                        io,
                        listener.local_endpoint(),
                        "GET /first HTTP/1.1\r\nHost: test\r\n\r\n"
                        "POST /wait/two HTTP/1.1\r\nHost: test\r\nContent-Length: 2\r\n\r\n42"
                        "POST /wait/fail HTTP/1.1\r\nHost: test\r\nContent-Length: 0\r\n\r\n"
                        "POST /wait/unused HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n"
                    );
                    require(wire.starts_with("HTTP/1.1 200 "), "first reply");
                    require(wire.find("\r\n\r\noneHTTP/1.1 200 ") != std::string::npos, "late first reply");
                    require(wire.find("\r\n\r\ntwo42HTTP/1.1 500 ") != std::string::npos, "request lost across await");
                    require(wire.ends_with("\r\n\r\nInternal Server Error\n"), "factory error reply");
                    require(calls == 2, "handler ran after failed factory");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 a live router can add its first streaming route during a buffered request")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes({.dynamic = true});
            routes.get(
                "/start",
                [&]
                {
                    routes.post(
                        "/new",
                        [](const request&,
                           pace::http::body_reader& reader,
                           pace::http::body_writer& writer) -> pace::task<void>
                        {
                            std::string body;
                            for (;;)
                            {
                                auto chunk = co_await reader.read();
                                if (chunk.empty())
                                {
                                    break;
                                }
                                body += chunk;
                            }
                            co_await writer.start({}, body.size());
                            co_await writer.write(body);
                        }
                    );
                    return pace::http::text("start");
                }
            );
            pace::http1::server_options options;
            options.bounds.max_body_bytes = 1;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, pace::http::make_handler(routes), options));
                    const auto wire = co_await raw_exchange(
                        io,
                        listener.local_endpoint(),
                        "GET /start HTTP/1.1\r\nHost: example.test\r\n\r\n"
                        "POST /new HTTP/1.1\r\nHost: example.test\r\nConnection: close\r\nContent-Length: "
                        "5\r\n\r\nfresh"
                    );
                    require(wire.find("\r\n\r\nstartHTTP/1.1 200") != std::string::npos, "first streamed route");
                    require(wire.ends_with("\r\n\r\nfresh"), "stream must bypass the buffered request limit");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 short fields stop at the head boundary and pipelined methods match whole tokens")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<request> saved;
            pace::http::handler handle = [&](const request& incoming)
            {
                saved.push_back(incoming);
                return pace::http::text(incoming.method);
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, handle));
                    const std::string body("\0\r\n\r\n", 5);
                    const auto wire = co_await raw_exchange(
                        io,
                        listener.local_endpoint(),
                        "HEAD / HTTP/1.1\r\nHost: x\r\n\r\n"
                        "HEADING / HTTP/1.1\r\nHost: y\r\n\r\n"
                        "PUT / HTTP/1.1\r\nContent-Length: 5\r\nHost: z\r\n\r\n"
                            + body
                            + "get / HTTP/1.1\r\nHost: followed\r\n\r\n"
                              "GET-X / HTTP/1.1\r\nHost: x\r\n\r\n"
                              "POST / HTTP/1.1\r\nHost: bad\x7f\r\n\r\n"
                              "GET /ignored HTTP/1.1\r\nHost: x\r\n\r\n"
                    );
                    require(saved.size() == 5, "a malformed field must end the pipeline");
                    require(saved[0].method == "HEAD" && saved[0].header("Host") == "x", "short first field");
                    require(wire.find("\r\n\r\nHTTP/1.1 200") != std::string::npos, "HEAD sent a body");
                    require(wire.find("\r\n\r\nHEADINGHTTP/1.1 200") != std::string::npos, "extension lost its body");
                    require(saved[2].method == "PUT" && saved[2].body == body, "binary body changed");
                    require(saved[3].method == "get" && saved[3].header("Host") == "followed", "case changed");
                    require(wire.find("\r\n\r\nGET-XHTTP/1.1 400") != std::string::npos, "wrong method or status");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 read-only pipeline handlers see only the current field slots and framing")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<request> saved;
            pace::http::handler handle = [&](const request& incoming)
            {
                saved.push_back(incoming);
                return pace::http::text(incoming.target);
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, handle));
                    const auto wire = co_await raw_exchange(
                        io,
                        listener.local_endpoint(),
                        "GET /one HTTP/1.1\r\nHost: first\r\n\r\n"
                        "GET /two HTTP/1.1\r\nHost: second.staging.example.test\r\n\r\n"
                        "POST /three HTTP/1.1\r\nHost: third\r\nX-Only: before\r\nX-Only: after\r\nContent-Length: "
                        "3\r\n\r\nxyz"
                        "GET /four HTTP/1.1\r\nX-Now: ok\r\nHost: fourth\r\n\r\n"
                        "GET /five HTTP/1.1\r\nHost: fifth\r\n\r\n"
                        "POST /six HTTP/1.1\r\nHost: sixth\r\nContent-Length: 2\r\n\r\nxy"
                        "POST /seven HTTP/1.1\r\nTransfer-Encoding: chunked\r\nHost: seventh\r\n\r\n1\r\nz\r\n0\r\n\r\n"
                        "POST /eight HTTP/1.1\r\nHost: eighth\r\nX-Empty:\r\nContent-Length: 0\r\n\r\n"
                        "GET /empty HTTP/1.0\r\n\r\n"
                    );
                    require(wire.ends_with("/empty"), "pipeline response order");
                    require(saved.size() == 9, "one call per pipeline head");
                    require(saved[0].headers.size() == 1 && saved[0].header("Host") == "first", "first copy");
                    require(
                        saved[1].headers.size() == 1 && saved[1].header("Host") == "second.staging.example.test",
                        "long host"
                    );
                    require(
                        saved[2].headers.size() == 4 && saved[2].headers[2].value == "after" && saved[2].body == "xyz",
                        "duplicate fields and upload retained"
                    );
                    require(
                        saved[3].headers.size() == 2 && saved[3].body.empty() && saved[3].header("X-Only").empty()
                            && saved[3].header("Host") == "fourth",
                        "no stale fields"
                    );
                    require(saved[4].headers.size() == 1 && saved[4].header("Host") == "fifth", "shrink to one");
                    require(!saved[5].chunked && saved[5].body == "xy", "fixed length upload");
                    require(
                        saved[6].chunked && saved[6].body == "z" && saved[6].headers.size() == 2
                            && saved[6].headers[0].name == "Transfer-Encoding" && saved[6].header("Host") == "seventh",
                        "same count, different order and framing"
                    );
                    require(
                        !saved[7].chunked && saved[7].body.empty() && saved[7].headers.size() == 3
                            && saved[7].headers[1].name == "X-Empty" && saved[7].headers[1].value.empty()
                            && saved[7].header("Content-Length") == "0",
                        "grown field section"
                    );
                    require(saved[8].headers.empty() && saved[8].version == "HTTP/1.0", "shrink to zero");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 synchronous handler errors follow complete earlier replies in a pipeline")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            unsigned calls = 0;
            pace::http::handler handle = [&](const request& incoming)
            {
                ++calls;
                if (incoming.target == "/fail")
                {
                    throw std::runtime_error("failed handler");
                }
                if (incoming.target == "/system")
                {
                    throw std::system_error(std::make_error_code(std::errc::io_error));
                }
                return pace::http::text(incoming.target);
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, handle));
                    for (const auto* target : {"/fail", "/system"})
                    {
                        const auto wire = co_await raw_exchange(
                            io,
                            listener.local_endpoint(),
                            std::string(
                                "GET /first HTTP/1.1\r\nHost: test\r\n\r\nGET /next HTTP/1.1\r\nHost: test\r\n\r\nGET "
                            ) + target
                                + " HTTP/1.1\r\nHost: test\r\n\r\nGET /unused HTTP/1.1\r\nHost: test\r\n\r\n"
                        );
                        require(wire.starts_with("HTTP/1.1 200"), "first status");
                        require(wire.find("\r\n\r\n/firstHTTP/1.1 200") != std::string::npos, "first reply");
                        require(wire.find("\r\n\r\n/nextHTTP/1.1 500") != std::string::npos, "second reply");
                        require(wire.ends_with("\r\n\r\nInternal Server Error\n"), "handler failure reply");
                    }
                    require(calls == 6, "pipelined request reached handler after a failure");
                    listener.close();
                }
            );
        }
    );
}

TEST_CASE("HTTP/1 handler failures report the original request and cannot replace a committed response")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::test::handler_failures probe;
            auto routes = pace::test::handler_failures::routes(io);
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    const auto batch = pace::test::handler_failures::batch();
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            for (std::size_t i = 0; i <= batch.size(); ++i)
                            {
                                co_await pace::http1::serve_connection(
                                    co_await listener.accept(),
                                    routes,
                                    {.on_error = std::ref(probe)}
                                );
                            }
                        }
                    );
                    std::vector<pace::http::response> replies;
                    for (const auto& item : batch)
                    {
                        pace::http1::connection client(co_await pace::tcp::connect(listener.local_endpoint()));
                        replies.push_back(co_await client.request(message("GET", item.target)));
                    }
                    probe.check(replies);
                    const auto raw = co_await raw_exchange(
                        io,
                        listener.local_endpoint(),
                        "GET /late HTTP/1.1\r\nHost: localhost\r\n\r\n"
                    );
                    CHECK(raw.starts_with("HTTP/1.1 200"));
                    CHECK(raw.ends_with("\r\n\r\npart"));
                    co_await std::move(server);
                    CHECK(probe.correct);
                    CHECK(probe.calls == 6);
                }
            );
        }
    );
}
