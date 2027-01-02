#include <pace/http/router.hpp>
#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_TLS)
#include <pace/http1/protocol.hpp>
#endif
#include <pace/http2/protocol.hpp>
#include <pace/http_client/client.hpp>
#include <pace/net/relay.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/sync.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/dispatch.hpp"
#include "http/stream_exchange.hpp"
#include "http2/serve.hpp"
#include "http2_diagnostics.hpp"
#include "net/socket_address.hpp"
#include "support/handler_errors.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <utility>
#if !defined(_WIN32)
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace
{
using namespace std::chrono_literals;
using pace::test::require;

void reset_on_close(pace::native_socket_type handle)
{
    const ::linger reset{1, 0};
    require(
        ::setsockopt(handle, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset)) == 0,
        "configure a TCP reset after GOAWAY"
    );
}

struct completion
{
    pace::io_context& io;
    unsigned count = 0;

    void arrive()
    {
        if (++count == 2)
        {
            io.stop();
        }
    }
};

std::string payload()
{
    std::string value(130 * 1024 + 7, '\0');
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        value[i] = static_cast<char>(i % 251);
    }
    return value;
}

pace::task<pace::http::response> echo(pace::http::request request)
{
    require(request.version == "HTTP/2", "request version");
    pace::http::response result;
    if (request.target == "/fail")
    {
        throw std::runtime_error("application failure");
    }
    if (request.target == "/reset")
    {
        result.status = 205;
        result.body = "must be suppressed";
    }
    else if (request.target == "/head")
    {
        result.body = "HEAD metadata";
    }
    else if (request.target == "/large")
    {
        require(request.body == payload(), "large request flow control");
        require(request.trailers.size() == 1 && request.trailers[0].value == "request", "request trailers");
        result.body = request.body;
        result.trailers.push_back({"X-Trailer", "response"});
        result.trailers.push_back({"X-Trailer", std::string(128, 'T'), true});
        result.trailers.push_back({"X-Space", "a \tb"});
        result.trailers.push_back({"X-Empty", ""});
    }
    else
    {
        result.body = "ok";
    }
    co_return result;
}

std::vector<pace::http::request> requests()
{
    std::vector<pace::http::request> batch;
    pace::http::request large;
    large.method = "POST";
    large.target = "/large";
    large.body = payload();
    large.headers.push_back({"content-type", "application/octet-stream"});
    large.trailers.push_back({"x-trailer", "request"});
    batch.push_back(std::move(large));
    for (const auto* path : {"/head", "/reset", "/fail", "/"})
    {
        pace::http::request request;
        request.method = std::string_view(path) == "/head" ? "HEAD" : "GET";
        request.target = path;
        batch.push_back(std::move(request));
    }
    return batch;
}

void check_responses(const std::vector<pace::http::response>& replies)
{
    require(replies.size() == 5, "batch result count");
    for (const auto& response : replies)
    {
        require(response.version == "HTTP/2", "response version");
    }
    require(replies[0].body == payload(), "large response flow control");
    const auto& trailers = replies[0].trailers;
    require(
        trailers.size() == 4 && trailers[0].name == "x-trailer" && trailers[0].value == "response",
        "response trailers"
    );
    require(
        trailers[1].name == "x-trailer" && trailers[1].value == std::string(128, 'T') && trailers[1].never_index,
        "trailer order, ownership and indexing"
    );
    require(trailers[2].value == "a \tb" && trailers[3].value.empty(), "interior whitespace and empty fields");
    require(
        replies[1].status == 200 && replies[1].body.empty() && replies[1].header("content-length") == "13",
        "HEAD response"
    );
    require(replies[2].status == 205 && replies[2].body.empty(), "205 body suppression");
    require(replies[3].status == 500, "handler failure isolation");
    require(replies[4].body == "ok", "batch input ordering");
}

// Check the accepted socket at dispatch, before any response is written.
// A wall-clock test would depend on the peer's delayed ACK timer.
auto checked_echo(pace::native_socket_type socket)
{
    return [socket](pace::http::request request)
    {
        int enabled = 0;
        pace::net::socket_address_length length = sizeof(enabled);
        CHECK(::getsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&enabled), &length) == 0);
        CHECK(enabled != 0);
        return echo(std::move(request));
    };
}

pace::task<void> server(pace::tcp::listener& listener, completion& done)
{
    auto stream = co_await listener.accept();
    auto handle = checked_echo(stream.native_handle());
    co_await pace::http2::serve_connection(std::move(stream), handle);
    done.arrive();
}

pace::task<void> client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream stream(io);
    co_await stream.connect(endpoint);
    check_responses(co_await pace::http2::async_exchange(std::move(stream), "localhost", requests()));
    done.arrive();
}

pace::task<void> single_get(pace::tcp::endpoint endpoint, completion& done)
{
    auto transport = co_await pace::tcp::connect(std::move(endpoint));
    const auto reply = co_await pace::http2::async_get(std::move(transport), "localhost");
    require(reply.status == 200 && reply.body == "ok" && reply.version == "HTTP/2", "HTTP2 single GET");
    done.arrive();
}

void roundtrip(pace::resource_profile profile)
{
    for (bool single : {false, true})
    {
        CAPTURE(single);
        pace::io_context io(pace::io_backend::automatic, profile);
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        io.spawn(server(listener, done));
        io.spawn(single ? single_get(listener.local_endpoint(), done) : client(io, listener.local_endpoint(), done));
        io.run();
        require(done.count == 2, "roundtrip incomplete");
    }
}

// Independent RFC 9113 frames and RFC 7541 static-table HPACK: no nghttp2
// encoder/decoder on the raw peer. This catches shared-wrapper assumptions.
std::string frame(unsigned type, unsigned flags, unsigned id, std::string_view body = {})
{
    std::string bytes(9, '\0');
    bytes[0] = static_cast<char>(body.size() >> 16);
    bytes[1] = static_cast<char>(body.size() >> 8);
    bytes[2] = static_cast<char>(body.size());
    bytes[3] = static_cast<char>(type);
    bytes[4] = static_cast<char>(flags);
    for (unsigned i = 0; i < 4; ++i)
    {
        bytes[5 + i] = static_cast<char>(id >> (24 - i * 8));
    }
    bytes.append(body);
    return bytes;
}

template <class Stream>
pace::task<std::string> read_exact(Stream& stream, std::size_t size)
{
    std::string bytes(size, '\0');
    std::size_t offset = 0;
    while (offset < size)
    {
        const auto count =
            co_await stream.read_some(pace::as_writable_bytes(std::span<char>(bytes.data() + offset, size - offset)));
        require(count != 0, "raw peer early EOF");
        offset += count;
    }
    co_return bytes;
}

pace::task<void> raw_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream stream(io);
    co_await stream.connect(endpoint);
    std::string headers("\x82\x86\x84\x01\x09", 5);
    headers += "localhost";
    const auto request = std::string("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") + frame(4, 0, 0) + frame(1, 5, 1, headers);
    // Deliberately fragment every preface and frame byte across write calls.
    for (const char& byte : request)
    {
        co_await stream.write_all(pace::as_bytes(std::string_view(&byte, 1)));
    }
    std::string body;
    bool ended = false;
    while (!ended)
    {
        const auto head = co_await read_exact(stream, 9);
        const auto size = (static_cast<unsigned char>(head[0]) << 16) | (static_cast<unsigned char>(head[1]) << 8)
                          | static_cast<unsigned char>(head[2]);
        const auto data = co_await read_exact(stream, size);
        if (head[3] == 4 && head[4] == 0)
        {
            co_await stream.write_all(pace::as_bytes(frame(4, 1, 0)));
        }
        if (head[3] == 0)
        {
            body += data;
        }
        if ((head[3] == 0 || head[3] == 1) && (head[4] & 1))
        {
            ended = true;
        }
    }
    require(body == "ok", "independent client body");
    const std::string goaway(8, '\0');
    co_await stream.write_all(pace::as_bytes(frame(7, 0, 0, goaway)));
    co_await stream.close_gracefully();
    done.arrive();
}

pace::task<void> raw_server(pace::tcp::listener& listener, completion& done, unsigned variant)
{
    auto stream = co_await listener.accept();
    require(co_await read_exact(stream, 24) == "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", "client preface");
    if (variant == 1)
    {
        co_await stream.write_all(pace::as_bytes(std::string_view("\0\0", 2)));
        stream.close();
        done.arrive();
        co_return;
    }
    bool request = false;
    while (!request)
    {
        const auto head = co_await read_exact(stream, 9);
        const auto size = (static_cast<unsigned char>(head[0]) << 16) | (static_cast<unsigned char>(head[1]) << 8)
                          | static_cast<unsigned char>(head[2]);
        (void)co_await read_exact(stream, size);
        request = (head[3] == 1 && (head[4] & 1));
    }
    std::string reply = frame(4, 0, 0);
    if (variant == 3)
    {
        reply += frame(3, 0, 1, std::string("\0\0\0\x08", 4)); // RST_STREAM(CANCEL)
    }
    else
    {
        if (variant == 4 || variant == 5)
        {
            std::string goaway(8, '\0');
            goaway[3] = variant == 4 ? 1 : 0;
            reply += frame(7, 0, 0, goaway); // Graceful vs refused active stream.
        }
        if (variant == 6)
        {
            reply += frame(
                1,
                4,
                1,
                std::string(
                    "\x08\x03"
                    "103",
                    5
                )
            );
        }
        std::string headers = variant == 8 ? std::string(
                                                 "\x08\x03"
                                                 "205",
                                                 5
                                             )
                                           : std::string("\x88", 1);
        if (variant == 7)
        {
            headers += std::string("\0\x01x\x7f\x49", 5) + std::string(200, 'y');
        }
        reply += frame(1, 4, 1, headers) + frame(0, 1, 1, variant == 2 ? "too large" : "ok");
    }
    co_await stream.write_all(pace::as_bytes(reply));
    if (variant == 9)
    {
        for (;;)
        {
            const auto head = co_await read_exact(stream, 9);
            const auto size = (static_cast<unsigned char>(head[0]) << 16) | (static_cast<unsigned char>(head[1]) << 8)
                              | static_cast<unsigned char>(head[2]);
            (void)co_await read_exact(stream, size);
            if (head[3] == 7)
            {
                break;
            }
        }
        reset_on_close(stream.native_handle());
        stream.close();
        done.arrive();
        co_return;
    }

    std::array<char, 1024> bytes{};
    try
    {
        while (co_await stream.read_some(pace::as_writable_bytes(bytes)))
        {
        }
    }
    catch (const std::system_error&)
    {
    }
    co_await stream.close_gracefully();
    done.arrive();
}

pace::task<void> simple_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done, unsigned variant)
{
    pace::tcp::stream stream(io);
    co_await stream.connect(endpoint);
    std::vector<pace::http::request> batch(1);
    batch[0].method = "GET";
    batch[0].target = "/";
    pace::http2::limits limits;
    if (variant == 2)
    {
        limits.max_body_bytes = 2;
    }
    if (variant == 7)
    {
        limits.max_header_bytes = 256;
    }
    const bool failure = variant == 1 || variant == 2 || variant == 3 || variant == 5 || variant == 7 || variant == 8;
    bool failed = false;
    try
    {
        auto replies = co_await pace::http2::async_exchange(std::move(stream), "localhost", std::move(batch), limits);
        require(
            replies.size() == 1 && replies[0].status == 200 && replies[0].body == "ok",
            "independent server response"
        );
    }
    catch (const std::exception&)
    {
        if (!failure)
        {
            throw;
        }
        failed = true;
    }
    require(failed == failure, "expected HTTP2 failure");
    done.arrive();
}

void interop_client()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(server(listener, done));
    io.spawn(raw_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "raw client incomplete");
}

void interop_server()
{
    for (unsigned variant = 0; variant < 9; ++variant)
    {
        CAPTURE(variant);
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        io.spawn(raw_server(listener, done, variant));
        io.spawn(simple_client(io, listener.local_endpoint(), done, variant));
        io.run();
        require(done.count == 2, "raw server incomplete");
    }
}

void validation()
{
    for (unsigned variant = 0; variant < 12; ++variant)
    {
        CAPTURE(variant);
        std::vector<pace::http::request> batch(1);
        batch[0].method = "GET";
        batch[0].target = "/";
        if (variant == 0)
        {
            batch[0].headers.push_back({"content-type", "x\r\ny"});
        }
        if (variant == 1)
        {
            batch[0].headers.push_back({"connection", "close"});
        }
        if (variant == 2)
        {
            batch[0].trailers.push_back({"content-length", "1"});
        }
        if (variant == 3)
        {
            batch.clear();
        }
        if (variant == 6)
        {
            batch[0].target = "*";
        }
        if (variant >= 8)
        {
            // RFC 9113 section 8.2.1 covers both initial and trailing fields.
            static constexpr std::array values{" padded", "padded\t", "\tpadded", "padded "};
            auto& fields = variant < 10 ? batch[0].headers : batch[0].trailers;
            fields.push_back({"X-Value", values[variant - 8]});
        }
        pace::http2::limits limits;
        if (variant == 7)
        {
            limits.max_concurrent_handlers = 0;
        }
        if (variant == 4 || variant == 5)
        {
            batch[0].headers.push_back({"x-header", "one"});
            batch[0].trailers.push_back({"x-trailer", "two"});
            if (variant == 4)
            {
                limits.max_header_fields = 6;
            }
            // Fields include the RFC's 32-byte overhead: 264 + 44 trailer bytes.
            if (variant == 5)
            {
                limits.max_header_bytes = 280;
            }
        }
        bool rejected = false;
        // These failures happen before I/O. Run each case from a plain loop;
        // MSVC's optimized coroutine loop lowering otherwise hits C1001 here.
        try
        {
            (void)pace::run(
                [&](pace::io_context& io)
                { return pace::http2::async_exchange(pace::tcp::stream(io), "localhost", std::move(batch), limits); }
            );
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "invalid HTTP2 request reached transport");
    }
}

pace::task<void> unaffected_task(pace::io_context& io, bool& completed)
{
    co_await io.yield();
    require(!io.stopped(), "closed listener stopped unrelated work");
    completed = true;
    io.stop();
}

pace::task<void> stalled_server(pace::tcp::listener& listener)
{
    auto stream = co_await listener.accept();
    (void)co_await read_exact(stream, 24);
    co_await listener.context().sleep_for(5ms);
    listener.context().stop();
}

pace::task<void> cancelled_client(pace::io_context& io, pace::tcp::endpoint endpoint, bool& cancelled)
{
    pace::tcp::stream stream(io);
    co_await stream.connect(endpoint);
    std::vector<pace::http::request> batch(1);
    batch[0].method = "GET";
    batch[0].target = "/";
    try
    {
        (void)co_await pace::http2::async_exchange(std::move(stream), "localhost", std::move(batch));
    }
    catch (const std::system_error& e)
    {
        cancelled = e.code() == std::errc::operation_canceled;
    }
    require(cancelled, "HTTP2 exchange cancellation");
}

pace::task<void> close_listener(pace::tcp::listener& listener, bool& resumed)
{
    auto& io = listener.context();
    co_await io.yield();
    listener.close();
    co_await io.yield();
    require(!io.stopped(), "closing HTTP2 listener stopped unrelated work");
    resumed = true;
    io.stop();
}

void exchange_cancellation()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    bool cancelled = false;
    io.spawn(stalled_server(listener));
    io.spawn(cancelled_client(io, listener.local_endpoint(), cancelled));
    io.run();
    require(cancelled, "cancellation incomplete");
}

void listener_cancellation()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    bool resumed = false;
    io.spawn(pace::http2::serve(listener, echo));
    io.spawn(close_listener(listener, resumed));
    io.run();
    require(resumed, "listener cancellation stopped unrelated task");
}

void closed_listener()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    bool completed = false;
    listener.close();
    io.spawn(pace::http2::serve(listener, echo));
    io.spawn(unaffected_task(io, completed));
    io.run();
    require(completed, "already-closed listener stopped unrelated task");
}

// Handler completion order is independent from stream and batch order. A
// small handler cap must also bound active work while the driver keeps reading.
struct concurrent_handlers
{
    pace::io_context& io;
    unsigned active = 0, peak = 0;
    pace::native_socket_type server_fd = pace::invalid_socket, client_fd = pace::invalid_socket;
    std::vector<unsigned> completed;
    bool parallel, second_completed = false;

    explicit concurrent_handlers(pace::io_context& context, unsigned cap = 2)
        : io(context)
        , parallel(cap > 1)
    {
    }

    pace::task<pace::http::response> operator()(pace::http::request request)
    {
        const auto id = static_cast<unsigned>(std::stoul(request.target.substr(1)));
        require(request.body == std::string(64 * 1024, 'q'), "duplex concurrent request body");
        peak = std::max(peak, ++active);
        // Establish causal order instead of assuming the second request body
        // arrives within 80ms on a slow/contended runner with tiny TCP buffers.
        if (id == 0 && parallel)
        {
            while (!second_completed)
            {
                co_await io.sleep_for(1ms);
            }
        }
        else
        {
            co_await io.sleep_for(2ms);
        }
        if (id == 1)
        {
            second_completed = true;
        }
        --active;
        completed.push_back(id);
        if (id == 4)
        {
            throw std::runtime_error("isolated concurrent handler");
        }
        co_return pace::http::response{.body = std::string(150 * 1024, static_cast<char>('a' + id))};
    }
};

std::vector<pace::http::request> concurrent_requests()
{
    std::vector<pace::http::request> result(6);
    for (unsigned i = 0; i < result.size(); ++i)
    {
        result[i].method = "GET";
        result[i].target = "/" + std::to_string(i);
        result[i].body.assign(64 * 1024, 'q');
    }
    return result;
}

void concurrent_results(const std::vector<pace::http::response>& result)
{
    require(result.size() == 6, "concurrent result count");
    for (unsigned i = 0; i < result.size(); ++i)
    {
        if (i == 4)
        {
            require(result[i].status == 500, "concurrent exception isolation");
        }
        else
        {
            require(
                result[i].body == std::string(150 * 1024, static_cast<char>('a' + i)),
                "concurrent result order/body"
            );
        }
    }
}

template <class Stream>
pace::task<void> concurrent_server(Stream stream, concurrent_handlers& handler, unsigned cap, completion& done)
{
    pace::http2::limits limits;
    limits.max_concurrent_handlers = cap;
    co_await pace::http2::serve_connection(std::move(stream), std::ref(handler), {.bounds = limits});
    done.arrive();
}

pace::task<void> concurrent_tcp_server(
    pace::tcp::listener& listener,
    concurrent_handlers& handler,
    unsigned cap,
    completion& done
)
{
    auto stream = co_await listener.accept();
    stream.set_no_delay();
    const int small = 4096;
    require(
        ::setsockopt(
            stream.native_handle(),
            SOL_SOCKET,
            SO_SNDBUF,
            reinterpret_cast<const char*>(&small),
            sizeof(small)
        ) == 0,
        "small TCP send buffer"
    );
    co_await concurrent_server(std::move(stream), handler, cap, done);
}

pace::task<void> concurrent_tcp_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream stream(io);
    stream.set_no_delay();
    const int small = 4096;
    require(
        ::setsockopt(
            stream.native_handle(),
            SOL_SOCKET,
            SO_SNDBUF,
            reinterpret_cast<const char*>(&small),
            sizeof(small)
        ) == 0,
        "small TCP client send buffer"
    );
    co_await stream.connect(endpoint);
    concurrent_results(co_await pace::http2::async_exchange(std::move(stream), "localhost", concurrent_requests()));
    done.arrive();
}

void concurrency()
{
    for (unsigned cap : {1u, 2u})
    {
        CAPTURE(cap);
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        concurrent_handlers handler{io, cap};
        io.spawn(concurrent_tcp_server(listener, handler, cap, done));
        io.spawn(concurrent_tcp_client(io, listener.local_endpoint(), done));
        io.run();
        require(done.count == 2 && handler.active == 0 && handler.peak == cap, "HTTP2 handler concurrency bound");
        require(handler.completed.front() == (cap == 1 ? 0u : 1u), "slow handler blocked another stream");
    }
}

struct delayed_handler
{
    pace::io_context& io;
    bool started = false, finished = false, cancelled = false;

    pace::task<pace::http::response> operator()(pace::http::request)
    {
        if (!started)
        {
            started = true;
            try
            {
                co_await io.sleep_for(200ms);
                finished = true;
            }
            catch (const std::system_error& error)
            {
                cancelled = error.code() == std::errc::operation_canceled;
                throw;
            }
        }
        co_return pace::http::response{.body = "ok"};
    }
};

pace::task<void> delayed_server(pace::tcp::listener& listener, delayed_handler& handler, bool& ended)
{
    try
    {
        co_await pace::http2::serve_connection(co_await listener.accept(), std::ref(handler));
    }
    catch (const std::system_error&)
    {
    }
    require(handler.finished != handler.cancelled, "HTTP2 connection returned before joining its handler");
    ended = true;
}

pace::task<void> delayed_peer(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    delayed_handler& handler,
    bool& ended,
    unsigned mode
)
{
    pace::tcp::stream stream(io);
    co_await stream.connect(endpoint);
    const std::string headers = std::string("\x82\x86\x84\x01\x09", 5) + "localhost";
    co_await stream.write_all(
        pace::as_bytes(std::string("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") + frame(4, 0, 0) + frame(1, 5, 1, headers))
    );
    while (!handler.started)
    {
        co_await io.yield();
    }
    if (mode == 2)
    {
        io.stop();
        co_return;
    }
    if (mode == 0 || mode == 3)
    {
        // This request arrives after the first handler suspended; processing
        // only requests from the original read would deadlock this exchange.
        if (mode == 3)
        {
            co_await stream.write_all(pace::as_bytes(frame(3, 0, 1, std::string("\0\0\0\x08", 4))));
        }
        co_await stream.write_all(pace::as_bytes(frame(1, 5, 3, headers)));
        bool fast_done = false;
        while (!fast_done)
        {
            const auto head = co_await read_exact(stream, 9);
            const auto size = (static_cast<unsigned char>(head[0]) << 16) | (static_cast<unsigned char>(head[1]) << 8)
                              | static_cast<unsigned char>(head[2]);
            (void)co_await read_exact(stream, size);
            if (head[3] == 4 && head[4] == 0)
            {
                co_await stream.write_all(pace::as_bytes(frame(4, 1, 0)));
            }
            fast_done = head[8] == 3 && (head[3] == 0 || head[3] == 1) && (head[4] & 1);
        }
        require(!handler.finished, "HTTP2 driver stopped reading during a handler");
    }
    stream.close();
    // Wait for the actual boundary, not a guessed 250 ms wall-clock window:
    // a 200 ms handler plus bounded TCP drain can legitimately take longer.
    co_await pace::with_deadline(
        pace::deadline::after(2s),
        [&]() -> pace::task<void>
        {
            while (!ended)
            {
                co_await io.sleep_for(1ms);
            }
        }
    );
    require(handler.finished != handler.cancelled, "HTTP2 handler was not joined");
    io.stop();
}

void delayed_streams()
{
    for (unsigned mode : {0u, 1u, 2u, 3u})
    {
        CAPTURE(mode);
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        delayed_handler handler{io};
        bool ended = false;
        io.spawn(delayed_server(listener, handler, ended));
        io.spawn(delayed_peer(io, listener.local_endpoint(), handler, ended, mode));
        io.run();
        require(
            ended && (mode == 2 ? handler.cancelled && !handler.finished : (handler.finished != handler.cancelled)),
            "delayed stream incomplete"
        );
    }
}

struct eof_case
{
    pace::io_context& io;
    completion done{io};
    unsigned variant, calls = 0;
    bool error = false, cancelled = false;

    pace::task<pace::http::response> handle(pace::http::request)
    {
        ++calls;
        try
        {
            co_await io.sleep_for(variant == 3 ? 1s : 20ms);
        }
        catch (const std::system_error& e)
        {
            cancelled = e.code() == std::errc::operation_canceled;
            throw;
        }
        co_return pace::http::response{.body = variant == 1 ? std::string(100000, 'x') : "half closed"};
    }
};

pace::task<void> eof_server(pace::tcp::listener& listener, eof_case& test)
{
    try
    {
        co_await pace::http2::serve_connection(
            co_await listener.accept(),
            [&](pace::http::request request) { return test.handle(std::move(request)); }
        );
    }
    catch (const std::exception&)
    {
        test.error = true;
    }
    test.done.arrive();
}

pace::task<void> eof_peer(pace::tcp::endpoint endpoint, eof_case& test)
{
    pace::tcp::stream stream(test.io);
    co_await stream.connect(endpoint);
    const std::string headers = std::string("\x82\x86\x84\x01\x09", 5) + "localhost";
    co_await stream.write_all(
        pace::as_bytes(
            std::string("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n") + frame(4, 0, 0)
            + frame(1, test.variant == 2 ? 4 : 5, 1, headers)
        )
    );
#ifdef _WIN32
    require(::shutdown(stream.native_handle(), SD_SEND) == 0, "HTTP2 peer write shutdown");
#else
    require(::shutdown(stream.native_handle(), SHUT_WR) == 0, "HTTP2 peer write shutdown");
#endif
    if (test.variant == 3)
    {
        while (!test.calls)
        {
            co_await test.io.yield();
        }
        // Let the connection enter its handler-completion wait after EOF.
        co_await test.io.sleep_for(5ms);
        test.io.stop();
        test.done.arrive();
        co_return;
    }
    std::string wire;
    std::array<char, 16384> buffer{};
    while (const auto count = co_await stream.read_some(pace::as_writable_bytes(buffer)))
    {
        wire.append(buffer.data(), count);
    }
    std::size_t cursor = 0;
    std::string body;
    bool ended = false;
    while (cursor + 9 <= wire.size())
    {
        const auto size = (static_cast<unsigned char>(wire[cursor]) << 16)
                          | (static_cast<unsigned char>(wire[cursor + 1]) << 8)
                          | static_cast<unsigned char>(wire[cursor + 2]);
        require(static_cast<std::size_t>(size) <= wire.size() - cursor - 9, "HTTP2 EOF output partial frame");
        if (wire[cursor + 3] == 0)
        {
            body.append(wire, cursor + 9, size);
            ended = wire[cursor + 4] & 1;
        }
        cursor += size + 9;
    }
    if (test.variant == 0)
    {
        require(body == "half closed" && ended, "complete request lost after TCP half close");
    }
    else if (test.variant == 1)
    {
        require(body.size() < 100000 && !ended, "EOF response exceeded unavailable flow credit");
    }
    else
    {
        require(test.calls == 0 && body.empty(), "truncated EOF request reached handler");
    }
    test.done.arrive();
}

void half_close()
{
    for (unsigned variant : {0u, 1u, 2u, 3u})
    {
        CAPTURE(variant);
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        eof_case test{io, {io}, variant};
        auto deadline = io.call_after(2s, [&] { io.stop(); });
        io.spawn(eof_server(listener, test));
        io.spawn(eof_peer(listener.local_endpoint(), test));
        io.run();
        require(test.done.count == 2, "HTTP2 EOF stalled on handler/flow control");
        require(test.error == (variant != 0), "HTTP2 EOF error classification");
        if (variant == 3)
        {
            require(test.cancelled, "EOF waiter prevented active handler cancellation");
        }
    }
}
#ifdef PACE_HAS_TLS
pace::task<void> secure_server(pace::tcp::listener& listener, const pace::tls::config& config, completion& done)
{
    auto tcp = co_await listener.accept();
    auto handle = checked_echo(tcp.native_handle());
    pace::tls::stream stream(std::move(tcp), config);
    co_await stream.handshake();
    co_await pace::http2::serve_connection(std::move(stream), handle);
    done.arrive();
}

pace::task<void> secure_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    const pace::tls::config& config,
    completion& done
)
{
    pace::tls::stream stream(io, config);
    co_await stream.connect(endpoint, "localhost");
    check_responses(co_await pace::http2::async_exchange(std::move(stream), "localhost", requests()));
    done.arrive();
}

pace::task<void> concurrent_tls_server(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    concurrent_handlers& handler,
    completion& done,
    bool small_receive
)
{
    auto tcp = co_await listener.accept();
    handler.server_fd = tcp.native_handle();
    tcp.set_no_delay();
    const int small = 4096;
    require(
        ::setsockopt(tcp.native_handle(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&small), sizeof(small))
            == 0,
        "small TLS send buffer"
    );
    if (small_receive)
    {
        require(
            ::setsockopt(
                tcp.native_handle(),
                SOL_SOCKET,
                SO_RCVBUF,
                reinterpret_cast<const char*>(&small),
                sizeof(small)
            ) == 0,
            "small TLS receive buffer"
        );
    }
    pace::tls::stream stream(std::move(tcp), config);
    co_await stream.handshake();
    co_await concurrent_server(std::move(stream), handler, 2, done);
}

pace::task<void> concurrent_tls_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    const pace::tls::config& config,
    completion& done,
    bool small_receive,
    concurrent_handlers& handler
)
{
    pace::tcp::stream tcp(io);
    tcp.set_no_delay();
    const int small = 4096;
    require(
        ::setsockopt(tcp.native_handle(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&small), sizeof(small))
            == 0,
        "small TLS client send buffer"
    );
    if (small_receive)
    {
        require(
            ::setsockopt(
                tcp.native_handle(),
                SOL_SOCKET,
                SO_RCVBUF,
                reinterpret_cast<const char*>(&small),
                sizeof(small)
            ) == 0,
            "small TLS client receive buffer"
        );
    }
    co_await tcp.connect(endpoint);
    handler.client_fd = tcp.native_handle();
    pace::tls::stream stream(std::move(tcp), config, pace::tls::role::client);
    co_await stream.handshake("localhost");
    concurrent_results(co_await pace::http2::async_exchange(std::move(stream), "localhost", concurrent_requests()));
    done.arrive();
}

pace::task<void> tls_driver_server(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    completion& done,
    pace::channel<std::size_t>& staged,
    bool withhold_close
)
{
    auto tcp = co_await listener.accept();
    pace::tls::stream stream(std::move(tcp), config);
    co_await stream.handshake();
    // Hold reads until the sender fills the socket and stages a TLS record.
    const auto expected = co_await staged.receive();
    require(expected.has_value(), "TLS driver payload size");
    std::array<char, 16384> buffer{};
    std::size_t received = 0;
    while (received < *expected)
    {
        const auto count = co_await stream.read_some(pace::as_writable_bytes(buffer));
        require(count != 0, "TLS driver truncated retry");
        require(
            std::all_of(buffer.begin(), buffer.begin() + count, [](char c) { return c == 'x'; }),
            "TLS retry corrupted data"
        );
        received += count;
    }
    require(received == *expected, "TLS driver received extra bytes");
    co_await stream.write_all(pace::as_bytes("ok"));
    if (withhold_close)
    {
        require(
            co_await stream.read_some(pace::as_writable_bytes(buffer)) == 0,
            "TLS driver shutdown omitted close_notify"
        );
        co_await listener.context().sleep_for(20ms);
        stream.close();
    }
    else
    {
        co_await stream.close_gracefully(2s);
    }
    done.arrive();
}

pace::task<void> tls_driver_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    const pace::tls::config& config,
    completion& done,
    pace::channel<std::size_t>& staged,
    bool withhold_close
)
{
    pace::tcp::stream tcp(io);
    tcp.set_no_delay();
    const int small = 4096;
    require(
        ::setsockopt(tcp.native_handle(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&small), sizeof(small))
            == 0,
        "TLS driver small send buffer"
    );
    co_await tcp.connect(endpoint);
    pace::tls::stream stream(std::move(tcp), config, pace::tls::role::client);
    co_await stream.handshake("localhost");
    {
        auto relay = pace::relay_access::endpoint(stream);
        std::array<std::byte, 1> input{};
        bool guarded = false;
        try
        {
            (void)co_await stream.read_some(input);
        }
        catch (const std::logic_error&)
        {
            guarded = true;
        }
        require(guarded, "TLS relay did not reserve the stream");
        const std::string payload(1024 * 1024, 'x');
        std::size_t offered = 0;
        bool draining = false, finished = false;
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        // Loopback can absorb several writes before its negotiated window fills.
                        for (unsigned i = 0; i < 64 && !draining; ++i)
                        {
                            offered += payload.size();
                            co_await relay.write_all(pace::as_bytes(payload));
                        }
                        finished = true;
                    }
                );
                std::size_t previous;
                do
                {
                    previous = offered;
                    co_await io.sleep_for(2ms);
                } while (!finished && (!offered || previous != offered));
                require(!finished, "TLS write did not block under backpressure");
                draining = true;
                require(staged.try_send(offered) == pace::send_status::sent, "release TLS peer to read");
                require(pace::as_string_view(co_await pace::read_exact(relay, 2)) == "ok", "TLS backpressure response");
                co_await group.join();
            }
        );
    }
    require(stream.is_open(), "TLS driver closed a successfully drained transport");
    // The regular backpressure case verifies clean TLS shutdown, not a 100 ms
    // scheduler budget. The separate withheld-close case tests the 5 ms bound.
    co_await stream.close_gracefully(withhold_close ? 5ms : 2s);
    require(!stream.is_open(), "TLS driver graceful close deadline did not close transport");
    done.arrive();
}

pace::task<void> tls_abort_server(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    pace::channel<bool>& closed,
    completion& done
)
{
    auto tcp = co_await listener.accept();
    pace::tls::stream stream(std::move(tcp), config);
    co_await stream.handshake();
    // A client's handshake can finish before the server consumes its Finished
    // message. Confirm server completion before the client deliberately aborts.
    co_await stream.write_all(pace::as_bytes("ready"));
    require((co_await closed.receive()).value_or(false), "TLS abort client close barrier");
    std::array<char, 16384> input{};
    bool truncated = false;
    try
    {
        while (co_await stream.read_some(pace::as_writable_bytes(input)))
        {
        }
    }
    catch (const std::system_error& error)
    {
        truncated = error.code() == std::errc::protocol_error;
    }
    require(truncated, "exceptional TLS driver exit sent a clean close after dropping ciphertext");
    done.arrive();
}

pace::task<void> tls_abort_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    const pace::tls::config& config,
    pace::channel<bool>& closed,
    completion& done
)
{
    pace::tcp::stream tcp(io);
    tcp.set_no_delay();
    const int small = 4096;
    require(
        ::setsockopt(tcp.native_handle(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&small), sizeof(small))
            == 0,
        "TLS abort small send buffer"
    );
    co_await tcp.connect(endpoint);
    pace::tls::stream stream(std::move(tcp), config, pace::tls::role::client);
    co_await stream.handshake("localhost");
    std::array<char, 5> ready{};
    std::size_t received = 0;
    while (received < ready.size())
    {
        const auto count = co_await stream.read_some(pace::as_writable_bytes(std::span<char>(ready).subspan(received)));
        require(count != 0, "TLS abort peer closed before handshake barrier");
        received += count;
    }
    require(std::string_view(ready.data(), ready.size()) == "ready", "TLS abort handshake barrier");

    const std::string data(1024 * 1024, 'x');
    pace::channel<bool> writing(io, 1);
    bool cancelled = false, finished = false;
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    require(writing.try_send(true) == pace::send_status::sent, "signal TLS writer start");
                    try
                    {
                        // Socket buffer sizes do not bound the amount TCP can queue. Keep writing until the
                        // transport suspends, with a limit so a fixture that never backpressures fails promptly.
                        for (int attempt = 0; attempt < 64; ++attempt)
                        {
                            co_await stream.write_all(pace::as_bytes(data));
                        }
                    }
                    catch (const std::system_error& error)
                    {
                        if (error.code() != std::errc::operation_canceled)
                        {
                            throw;
                        }
                        cancelled = true;
                    }
                    finished = true;
                }
            );
            // The writer runs until the socket backpressures it. The peer reads only after close.
            require((co_await writing.receive()).value_or(false), "TLS abort writer start barrier");
            CHECK_MESSAGE(!finished, "TLS writer did not encounter backpressure");
            stream.close();
            require(closed.try_send(true) == pace::send_status::sent, "release TLS peer to observe truncation");
            co_await group.join();
        }
    );
    require(cancelled, "closing TLS did not cancel the pending write");
    require(!stream.is_open(), "TLS stream remained open after close");
    done.arrive();
}

struct tls_configs
{
    pace::tls::config server_config, client_config;

    explicit tls_configs(const std::filesystem::path& certs)
    {
        pace::tls::use_certificate_chain(
            server_config,
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        pace::tls::load_verify_file(client_config, (certs / "ca.pem").string());
        server_config.alpn = {"h2"};
        client_config.alpn = {"h2"};
    }
};

void secure_roundtrip(const tls_configs& configs)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(secure_server(listener, configs.server_config, done));
    io.spawn(secure_client(io, listener.local_endpoint(), configs.client_config, done));
    io.run();
    require(done.count == 2, "secure roundtrip incomplete");
}

void secure_concurrency(const tls_configs& configs)
{
    const auto& server_config = configs.server_config;
    const auto& client_config = configs.client_config;
    // Every case backpressures TLS writes with a 4 KiB send buffer.
    using profile = pace::resource_profile;
    for (const auto& [small_receive, selected] : std::array{
             std::pair{false, profile::throughput},
             std::pair{true, profile::throughput},
             std::pair{false, profile::low_memory},
         })
    {
        CAPTURE(small_receive);
        CAPTURE(pace::to_string(selected));
        pace::io_context concurrent_io({}, selected);
        pace::tcp::listener concurrent_listener(concurrent_io, {"127.0.0.1", 0});
        completion concurrent_done{concurrent_io};
        concurrent_handlers handler{concurrent_io};
        concurrent_io.spawn(
            concurrent_tls_server(concurrent_listener, server_config, handler, concurrent_done, small_receive)
        );
        concurrent_io.spawn(concurrent_tls_client(
            concurrent_io,
            concurrent_listener.local_endpoint(),
            client_config,
            concurrent_done,
            small_receive,
            handler
        ));
        std::array<pace::io_context::timer_handle, 3> diagnostic_timers;
#if defined(__FreeBSD__)
        if (const auto* trace = std::getenv("PACE_HTTP2_TRACE"); trace && *trace)
        {
            std::size_t timer = 0;
            for (const auto elapsed : {2s, 8s, 20s})
            {
                diagnostic_timers[timer++] = concurrent_io.call_after(
                    elapsed,
                    [&, elapsed]
                    {
                        std::cerr << "HTTP2 diagnostic: stage_seconds=" << elapsed.count()
                                  << " small_receive=" << small_receive << " active=" << handler.active
                                  << " peak=" << handler.peak << " handlers_completed=" << handler.completed.size()
                                  << " peers_completed=" << concurrent_done.count << '\n';
                        pace_test_http2_snapshot("server", handler.server_fd);
                        pace_test_http2_snapshot("client", handler.client_fd);
                    }
                );
            }
        }
#endif
        concurrent_io.run();
        for (auto& timer : diagnostic_timers)
        {
            timer.cancel();
        }
        require(
            concurrent_done.count == 2 && handler.active == 0 && handler.peak <= 2,
            "TLS HTTP2 duplex/backpressure"
        );
        // Tiny TCP receive windows can delay the second complete request until
        // after the first handler finishes; use normal windows to test overlap.
        if (!small_receive)
        {
            require(handler.peak == 2 && handler.completed.front() == 1, "TLS HTTP2 concurrent handlers");
        }
    }
}

void tls_driver_backpressure(const tls_configs& configs)
{
    const auto& server_config = configs.server_config;
    const auto& client_config = configs.client_config;
    for (const bool withhold_close : {false, true})
    {
        CAPTURE(withhold_close);
        pace::io_context driver_io;
        pace::tcp::listener driver_listener(driver_io, {"127.0.0.1", 0});
        // Set the receive window before the handshake so the accepted socket inherits it.
        const int receive_buffer = 64 * 1024;
        require(
            ::setsockopt(
                driver_listener.native_handle(),
                SOL_SOCKET,
                SO_RCVBUF,
                reinterpret_cast<const char*>(&receive_buffer),
                sizeof(receive_buffer)
            ) == 0,
            "TLS driver receive buffer smaller than the test payload"
        );
        completion driver_done{driver_io};
        pace::channel<std::size_t> staged(driver_io, 1);
        auto deadline = driver_io.call_after(5s, [&] { driver_io.stop(); });
        driver_io.spawn(tls_driver_server(driver_listener, server_config, driver_done, staged, withhold_close));
        driver_io.spawn(tls_driver_client(
            driver_io,
            driver_listener.local_endpoint(),
            client_config,
            driver_done,
            staged,
            withhold_close
        ));
        driver_io.run();
        require(driver_done.count == 2, "TLS protocol driver backpressure test incomplete");
    }
}

void tls_driver_abandonment(const tls_configs& configs)
{
    const auto& server_config = configs.server_config;
    const auto& client_config = configs.client_config;
    pace::io_context abort_io;
    pace::tcp::listener abort_listener(abort_io, {"127.0.0.1", 0});
    // Set the receive buffer before TCP negotiates its receive window.
    const int small = 4096;
    require(
        ::setsockopt(
            abort_listener.native_handle(),
            SOL_SOCKET,
            SO_RCVBUF,
            reinterpret_cast<const char*>(&small),
            sizeof(small)
        ) == 0,
        "TLS abort small receive buffer"
    );
    completion abort_done{abort_io};
    pace::channel<bool> closed(abort_io, 1);
    abort_io.spawn(tls_abort_server(abort_listener, server_config, closed, abort_done));
    abort_io.spawn(tls_abort_client(abort_io, abort_listener.local_endpoint(), client_config, closed, abort_done));
    abort_io.run();
    require(abort_done.count == 2, "TLS protocol driver abandonment test incomplete");
}

std::filesystem::path certificates()
{
    return pace::test::certificates();
}
#endif
} // namespace

TEST_CASE("multiplexed async route parameters survive suspension and request ownership changes")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            namespace h = pace::http;
            h::request copied;
            h::request moved;
            {
                pace::cancellation_source parent;
                h::router routes;
                routes.get(
                    "/lookup/:key",
                    [&](const h::request& req) -> pace::task<h::response>
                    {
                        co_await io.yield();
                        copied = req;
                        co_return h::text(std::string(req.path_param("key")));
                    }
                );
                routes.get(
                    "/save/{other}",
                    [&](h::request req) -> pace::task<h::response>
                    {
                        co_await io.yield();
                        moved = std::move(req);
                        co_return h::text(std::string(moved.path_param("other")));
                    }
                );
                auto owner = std::make_shared<h::http_dispatch>(io, h::make_handler(std::move(routes)), parent.token());
                const h::close_http_dispatch close{*owner};
                std::int64_t id = 1;
                for (const auto* target : {"/lookup/a", "/save/b"})
                {
                    h::request req;
                    req.method = "GET";
                    req.target = target;
                    owner->start(id, std::move(req), {}, 0, true);
                    id += 2;
                    co_await owner->wait_completion();
                    require(owner->completed.size() == 1, "missing completion");
                    const std::string_view path = target;
                    require(
                        owner->completed.front().response.body == path.substr(path.rfind('/') + 1),
                        "wrong asynchronous capture"
                    );
                    owner->completed.clear();
                }
            }
            require(copied.path_param("key") == "a" && moved.path_param("other") == "b", "expired parameter binding");
        }
    );
}

TEST_CASE("multiplexed dispatch retains stream credit and reply ownership across synchronous errors")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            namespace h = pace::http;
            pace::cancellation_source parent;
            h::router routes;
            routes.post(
                "/reject",
                [](h::request&& message) -> h::response
                {
                    const auto moved = std::move(message);
                    throw std::runtime_error(moved.target);
                }
            );
            auto content = std::make_shared<const std::string>(4096, 'a');
            routes.get(
                "/asset",
                [content] { return h::response{.headers = {{"etag", "v1"}}, .shared_body = content}; }
            );
            auto owner = std::make_shared<h::http_dispatch>(io, h::make_handler(std::move(routes)), parent.token());
            const h::close_http_dispatch close{*owner};
            unsigned failures = 0;
            owner->on_error = [&](const h::handler_failure& failed) -> std::optional<h::response>
            {
                ++failures;
                return h::response{.status = 503, .body = std::string(failed.target)};
            };
            h::detail::handler_base::route_key key;
            h::detail::handler_base::route_hint hint{.exact = &key};
            unsigned offered = 0;
            const auto decline = [&](const h::response&, std::size_t)
            {
                ++offered;
                return false;
            };
            owner->start(1, {.method = "GET", .target = "/asset"}, {}, 0, true, decline, nullptr, &hint);
            owner->start(
                3,
                {.method = "POST", .target = "/reject", .body = "body"},
                {},
                4,
                true,
                decline,
                nullptr,
                &hint
            );
            owner->start(5, {.method = "GET", .target = "/missing"}, {}, 0, true, decline, nullptr, &hint);
            require(failures == 1 && offered == 1 && owner->completed.size() == 3, "completion order");
            const auto& asset = owner->completed.front().response;
            require(asset.shared_body == content && asset.header("etag") == "v1", "declined reply lost ownership");
            const auto& failed = owner->completed.at(1);
            require(failed.id == 3 && failed.buffered_body == 4, "failed stream identity or credit");
            require(failed.response.status == 503 && failed.response.body == "/reject", "error replacement");
            require(owner->completed.back().response.status == 404, "immediate router result");
            co_return;
        }
    );
}

TEST_CASE("multiplexed dispatch avoids child state for synchronous replies and keeps cancellation boundaries")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            namespace h = pace::http;
            pace::cancellation_source parent;
            h::router routes;
            unsigned calls = 0;
            routes.get(
                "/sync",
                [&](h::request incoming)
                {
                    ++calls;
                    return h::text(std::move(incoming.body));
                }
            );
            routes.get("/fail", []() -> h::response { throw std::runtime_error("application failed"); });
            routes.get(
                "/slow",
                [&](const h::request& request) -> pace::task<h::response>
                {
                    co_await io.yield();
                    co_return h::text(request.target);
                }
            );
            routes.get(
                "/cancel",
                [&]
                {
                    parent.request_cancellation();
                    return h::text("discard");
                }
            );
            auto owner = std::make_shared<h::http_dispatch>(io, h::make_handler(std::move(routes)), parent.token());
            const h::close_http_dispatch close{*owner};
            bool inline_reply = false;
            const auto consume = [&](const h::response& reply, std::size_t credit)
            {
                require(!inline_reply && reply.body == "first" && credit == 5, "out-of-order inline reply");
                inline_reply = true;
                return true;
            };
            owner->start(1, {.method = "GET", .target = "/sync", .body = "first"}, {}, 5, true, consume);
            require(inline_reply && owner->completed.capacity() == 0, "synchronous reply used the completion queue");
            owner->start(1, {.method = "GET", .target = "/sync", .body = "body"}, {}, 4, true);
            owner->start(3, {.method = "GET", .target = "/fail"}, {}, 0, true, consume);
            require(owner->active == 0 && owner->children.empty(), "synchronous request allocated a child");
            require(owner->completed.size() == 2, "synchronous responses deferred");
            const auto& first = owner->completed.front();
            require(first.id == 1 && first.buffered_body == 4 && first.response.body == "body", "lost body or credit");
            require(owner->completed.back().response.status == 500, "exception lost its HTTP error response");
            owner->completed.clear();
            owner->start(5, {.method = "GET", .target = "/slow"}, {}, 0, true);
            require(owner->active == 1 && owner->completed.empty(), "asynchronous handler lost its child");
            co_await owner->wait_completion();
            require(owner->completed.at(0).response.body == "/slow", "async request lifetime");
            owner->completed.clear();
            int reported = 0;
            owner->on_error = [&](const h::handler_failure&) -> std::optional<h::response>
            {
                ++reported;
                return {};
            };
            owner->start(7, {.method = "GET", .target = "/cancel"}, {}, 0, true);
            owner->start(9, {.method = "GET", .target = "/sync"}, {}, 0, true);
            require(owner->completed.at(0).cancelled && owner->completed.at(1).cancelled, "missed cancellation");
            require(calls == 2 && !owner->active, "ran a cancelled handler");
            CHECK(reported == 0);
        }
    );
}

TEST_CASE("multiplexed dispatch keeps live callbacks pinned across publication and request moves")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            namespace h = pace::http;
            h::router live({.dynamic = true});
            std::optional<h::request> saved;
            pace::cancellation_source parent;
            auto owner = std::make_shared<h::http_dispatch>(io, h::make_handler(live), parent.token());
            const h::close_http_dispatch close{*owner};
            const auto select = [&](std::string target)
            {
                h::request req{.method = "GET", .target = std::move(target)};
                require(!owner->select(req, 0, 4096) && req.route_snapshot, "missing live selection");
                return req;
            };
            auto state = std::make_shared<unsigned>(41);
            const std::weak_ptr<unsigned> previous(state);
            live.get(
                "/item",
                [&, keep = std::move(state)](h::request req)
                {
                    saved = std::move(req);
                    h::router fresh;
                    fresh.get("/item", [](const h::request&) { return h::text("third"); });
                    live.publish(std::move(fresh));
                    // Refresh the worker while the first callback is still using the old table.
                    (void)select("/item");
                    require(!previous.expired() && *keep == 41, "released the callback while it was running");
                    return h::text("first");
                }
            );
            auto first = select("/item?first");
            h::router next;
            next.get("/item", [](const h::request&) { return h::text("second"); });
            live.publish(std::move(next));
            auto second = select("/item?second");
            h::detail::handler_base::route_key key;
            h::detail::handler_base::route_hint hint{.exact = &key};
            std::string order;
            const auto submit = [&](std::int64_t id, h::request req)
            {
                owner->start(
                    id,
                    std::move(req),
                    {},
                    0,
                    true,
                    [&](const h::response& reply, std::size_t)
                    {
                        order += reply.body;
                        return true;
                    },
                    nullptr,
                    &hint
                );
            };
            submit(1, std::move(first));
            require(saved && saved->target == "/item?first" && !saved->route_snapshot, "saved a live pin");
            require(previous.expired(), "retained a retired callback");
            submit(3, std::move(second));
            submit(5, select("/item"));
            require(order == "firstsecondthird" && !hint.direct && owner->children.empty(), "wrong live callback");

            live.get(
                "/fail",
                [](h::request req) -> h::response
                {
                    req.target.clear();
                    throw std::runtime_error("handler failure");
                }
            );
            owner->on_error = [](const h::handler_failure& error) -> std::optional<h::response>
            { return h::text(std::string(error.target), 503); };
            submit(7, select("/fail?q"));
            require(
                order == "firstsecondthird/fail?q" && owner->completed.empty(),
                "lost the original target of a throwing callback"
            );

            live.get(
                "/async",
                [&](const h::request& req) -> pace::task<h::response>
                {
                    co_await io.yield();
                    require(!req.route_snapshot, "application received a live pin");
                    co_return h::text(req.target);
                }
            );
            submit(9, select("/async"));
            live.publish(h::router{});
            (void)select("/absent");
            co_await owner->wait_completion();
            require(owner->completed.front().response.body == "/async" && !owner->active, "lost asynchronous pin");
        }
    );
}

TEST_CASE("HTTP/2 batch exchange and single GET round trip")
{
    using profile = pace::resource_profile;
    for (auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        CAPTURE(pace::to_string(selected));
        roundtrip(selected);
    }
}

TEST_CASE("HTTP/2 keeps request and response trailers separate in an out-of-order batch")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            namespace h = pace::http;
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::async_event get_finished(io);
            h::router routes;
            routes.head(
                "/item",
                [&]() -> pace::task<h::response>
                {
                    co_await get_finished.wait();
                    co_return h::response{.body = "data", .trailers = {{"x-end", "suppressed"}}};
                }
            );
            routes.get(
                "/item",
                [&](h::request request, h::body_reader& reader, h::body_writer& writer) -> pace::task<void>
                {
                    require((co_await reader.read()).empty(), "unexpected GET body");
                    require(!request.headers.contains("x-end"), "request trailer became a header");
                    h::header_map trailers{{"x-end", "reply-" + std::string(reader.trailers().get("x-end"))}};
                    h::response hint{.status = 103, .headers = {{"link", "</asset>; rel=preload"}}};
                    co_await writer.inform(std::move(hint));
                    co_await writer.start({}, 4);
                    co_await writer.write("data");
                    co_await writer.finish(std::move(trailers));
                    get_finished.set();
                }
            );
            routes.post(
                "/item",
                [](const h::request& request)
                {
                    require(request.trailers.get("x-private") == "input", "missing request trailer");
                    h::response reply;
                    if (!request.body.empty())
                    {
                        reply.trailers.push_back({"X-Out", "reply"});
                    }
                    return reply;
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), routes); }
                    );
                    std::vector<h::request> batch{
                        {.method = "HEAD", .target = "/item"},
                        {.method = "GET", .target = "/item", .trailers = {{"x-end", "request"}}},
                        {.method = "POST", .target = "/item", .body = "data", .trailers = {{"x-private", "input"}}},
                        {.method = "POST", .target = "/item", .trailers = {{"x-private", "input"}}}
                    };
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto replies =
                        co_await pace::http2::async_exchange(std::move(peer), "localhost", std::move(batch));
                    require(replies.size() == 4, "incomplete batch");
                    const auto& head = replies[0];
                    require(head.status == 200 && head.header("content-length") == "4", "HEAD metadata");
                    require(head.body.empty() && head.trailers.empty(), "HEAD sent a body or trailers");
                    const auto& get = replies[1];
                    require(get.status == 200 && get.body == "data", "GET response out of order");
                    require(!get.headers.contains("link") && !get.headers.contains("x-end"), "final GET headers");
                    require(get.trailers.size() == 1 && get.trailers.get("x-end") == "reply-request", "GET trailer");
                    const auto& sent = replies[2];
                    require(
                        sent.status == 200 && sent.body.empty() && sent.trailers.size() == 1
                            && sent.trailers.get("x-out") == "reply",
                        "retired request fields in response trailers"
                    );
                    require(replies[3].status == 200 && replies[3].trailers.empty(), "request trailer echoed");
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 server answers a byte-fragmented independent raw client")
{
    interop_client();
}

TEST_CASE("HTTP/2 client handles independent raw server responses and failures")
{
    interop_server();
}

TEST_CASE("HTTP/2 rejects invalid requests and limits before any I/O")
{
    validation();
}

TEST_CASE("HTTP/2 exchange is cancelled when the io_context stops")
{
    exchange_cancellation();
}

TEST_CASE("closing an HTTP/2 listener leaves unrelated work running")
{
    listener_cancellation();
}

TEST_CASE("serving an already-closed HTTP/2 listener leaves unrelated work running")
{
    closed_listener();
}

TEST_CASE("HTTP/2 bounds handler concurrency over TCP with small send buffers")
{
    concurrency();
}

TEST_CASE("HTTP/2 keeps reading during delayed handlers and joins them on reset and cancellation")
{
    delayed_streams();
}

TEST_CASE("HTTP/2 handles TCP half close with complete, oversized and truncated requests")
{
    half_close();
}

#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/2 batch exchange over TLS")
{
    secure_roundtrip(tls_configs(certificates()));
}

TEST_CASE("HTTP/2 TLS wakes small writes on consecutive turns around a suspended bulk reply")
{
    auto configs = tls_configs(certificates());
    SUBCASE("ordinary records")
    {
    }
    SUBCASE("small negotiated records")
    {
        configs.client_config.record_size_limit = 1024;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::http::router routes;
            routes.get("/", [](const pace::http::request&) { return pace::http::text("ok"); });
            routes.get("/bulk", [](const pace::http::request&) { return pace::http::text(std::string(70000, 'x')); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream peer(co_await listener.accept(), configs.server_config);
                            co_await peer.handshake();
                            co_await pace::http2::serve_connection(std::move(peer), routes);
                        }
                    );
                    pace::tls::stream peer(io, configs.client_config);
                    co_await peer.connect(listener.local_endpoint(), "localhost");
                    pace::http2::connection connection(std::move(peer), "localhost");
                    for (unsigned round = 0; round < 9; ++round)
                    {
                        const bool bulk = round == 4;
                        pace::http::request request{.method = "GET", .target = bulk ? "/bulk" : "/"};
                        const auto reply = co_await connection.request(std::move(request));
                        require(
                            reply.status == 200 && reply.body == (bulk ? std::string(70000, 'x') : "ok"),
                            "HTTP/2 TLS write lost across pump turns"
                        );
                    }
                    co_await connection.close_gracefully();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 TLS preserves gathered bodies across partial batches and flow-control waits")
{
    auto configs = tls_configs(certificates());
    SUBCASE("small negotiated records keep plaintext across suspensions")
    {
        configs.client_config.record_size_limit = 1024;
    }
    SUBCASE("full records seal borrowed DATA before the producer reuses its buffer")
    {
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::http::router respond;
            respond.post(
                "/",
                [](pace::http::request incoming) { return pace::http::response{.body = std::move(incoming.body)}; }
            );
            respond.get(
                "/stream",
                [](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    std::string chunk(131073, 'a');
                    co_await writer.start({}, 2 * chunk.size());
                    co_await writer.write(chunk);
                    std::ranges::fill(chunk, 'b');
                    co_await writer.write(chunk);
                    std::ranges::fill(chunk, 'x');
                    co_await writer.finish();
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream peer(co_await listener.accept(), configs.server_config);
                            co_await peer.handshake();
                            co_await pace::http2::serve_connection(std::move(peer), respond);
                        }
                    );
                    pace::tls::stream peer(io, configs.client_config);
                    co_await peer.connect(listener.local_endpoint(), "localhost");
                    std::vector<pace::http::request> batch;
                    std::vector<std::string> expected;
                    for (unsigned i = 0; i < 4; ++i)
                    {
                        batch.push_back({.method = "GET", .target = "/stream"});
                        expected.push_back(std::string(131073, 'a') + std::string(131073, 'b'));
                    }
                    for (unsigned i = 0; i < 80; ++i)
                    {
                        // Many short bodies fill the segment array. A split body also spans TLS batches.
                        expected.emplace_back(i == 79 ? 70 * 1024 : 64 + i, static_cast<char>(i));
                        batch.push_back({.method = "POST", .target = "/", .body = expected.back()});
                    }
                    auto replies = co_await pace::http2::async_exchange(std::move(peer), "localhost", std::move(batch));
                    REQUIRE(replies.size() == expected.size());
                    for (std::size_t i = 0; i < replies.size(); ++i)
                    {
                        CHECK(replies[i].body == expected[i]);
                    }
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 over TLS bounds concurrent duplex handlers under backpressure")
{
    secure_concurrency(tls_configs(certificates()));
}

TEST_CASE("TLS relay writes under backpressure and the stream honors the close deadline")
{
    tls_driver_backpressure(tls_configs(certificates()));
}

TEST_CASE("closing TLS cancels a pending write and the peer observes truncation")
{
    tls_driver_abandonment(tls_configs(certificates()));
}
#endif

TEST_CASE("HTTP/2 streaming writer wakes when TCP EOF leaves it without response credit")
{
    bool interrupted = false;
    pace::run(
        [&]() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router router;
            router.get(
                "/",
                [&](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({});
                    try
                    {
                        co_await writer.write("blocked");
                    }
                    catch (const std::system_error& error)
                    {
                        interrupted = error.code() == std::errc::operation_canceled;
                        throw;
                    }
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(2s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), router); }
                    );
                    auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                    const std::string headers = std::string("\x82\x86\x84\x01\x09", 5) + "localhost";
                    const auto wire = std::string("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n")
                                      + frame(4, 0, 0, std::string("\0\x04\0\0\0\0", 6)) + frame(1, 5, 1, headers);
                    co_await socket.write_all(pace::as_bytes(wire));
                    co_await socket.shutdown_write();
                    std::array<std::byte, 256> buffer{};
                    std::string reply;
                    while (const auto count = co_await socket.read_some(buffer))
                    {
                        reply.append(pace::as_string_view(std::span(buffer).first(count)));
                    }
                    require(
                        reply.find(frame(3, 0, 1, std::string("\0\0\0\x02", 4))) != reply.npos,
                        "response without credit was not reset"
                    );
                }
            );
        }
    );
    CHECK(interrupted);
}

#ifdef PACE_HAS_HTTP_CLIENT
TEST_CASE("HTTP/2 GOAWAY refuses only higher streams and retires the pooled connection")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto& io = pace::this_context();
            const auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
            pace::http::client pool(io, {.version = pace::http::protocol::http2});
            pace::channel<bool> first_pending(io, 1);
            pace::channel<bool> release(io, 1);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto peer = co_await listener.accept();
                            (void)co_await read_exact(peer, 24);
                            unsigned requests = 0;
                            while (requests < 2)
                            {
                                const auto head = co_await read_exact(peer, 9);
                                const auto size = (static_cast<unsigned char>(head[0]) << 16)
                                                  | (static_cast<unsigned char>(head[1]) << 8)
                                                  | static_cast<unsigned char>(head[2]);
                                (void)co_await read_exact(peer, size);
                                if (head[3] == 1)
                                {
                                    if (++requests == 1)
                                    {
                                        (void)first_pending.try_send(true);
                                    }
                                }
                            }
                            std::string goaway(8, '\0');
                            goaway[3] = 1;
                            co_await peer.write_all(pace::as_bytes(frame(4, 0, 0) + frame(7, 0, 0, goaway)));
                            auto fresh = co_await listener.accept();
                            auto answer = group.spawn(pace::http2::serve_connection(std::move(fresh), echo));
                            (void)co_await release.receive();
                            const auto response = frame(1, 4, 1, std::string("\x88", 1)) + frame(0, 1, 1, "accepted");
                            co_await peer.write_all(pace::as_bytes(response));
                            co_await std::move(answer);
                        }
                    );
                    auto first = group.spawn([&] { return pool.get(url); });
                    (void)co_await first_pending.receive();
                    bool refused = false;
                    try
                    {
                        (void)co_await pool.get(url);
                    }
                    catch (const pace::http::protocol_error&)
                    {
                        refused = true;
                    }
                    require(refused, "GOAWAY did not refuse the higher stream");
                    const auto fresh = co_await pool.get(url);
                    require(fresh.body == "ok", "GOAWAY session admitted new work");
                    (void)release.try_send(true);
                    const auto accepted = co_await std::move(first);
                    require(accepted.body == "accepted", "GOAWAY killed an accepted request");
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("HTTP/2 connection multiplexes streaming uploads and buffered requests")
{
    using namespace std::chrono_literals;
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get("/", [] { return pace::http::text("independent"); });
            routes.post(
                "/duplex",
                [](pace::http::request,
                   pace::http::body_reader& reader,
                   pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({});
                    co_await writer.write("ready");
                    for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
                    {
                        co_await writer.write(chunk);
                    }
                    require(reader.trailers().get("x-check") == "end", "incoming request trailers");
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto serving = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), routes); }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    pace::channel<bool> permit_upload(pace::this_context(), 1);
                    pace::http::request request;
                    request.method = "POST";
                    request.target = "/duplex";
                    request.trailers.push_back({"x-check", "end"});
                    std::string received;
                    bool uploaded = false;
                    pace::http::request_stream body;
                    body.upload = [&]() -> pace::task<std::string>
                    {
                        if (std::exchange(uploaded, true))
                        {
                            co_return std::string{};
                        }
                        (void)co_await permit_upload.receive();
                        co_return std::string(200000, 'd');
                    };
                    body.receive = [&](const pace::http::response& head,
                                       pace::http::body_reader& reader) -> pace::task<void>
                    {
                        require(head.version == "HTTP/2" && head.status == 200, "streaming response head");
                        auto first = co_await reader.read();
                        require(first == "ready", "response arrived before the request body");
                        (void)permit_upload.try_send(true);
                        for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
                        {
                            received += chunk;
                        }
                    };
                    auto streaming = group.spawn(connection.request(std::move(request), std::move(body)));
                    auto independent = pace::http::detail::get_request();
                    independent.target = "/";
                    const auto reply = co_await connection.request(std::move(independent));
                    require(reply.body == "independent", "independent request on the same connection");
                    const auto streamed = co_await std::move(streaming);
                    require(streamed.body.empty() && received == std::string(200000, 'd'), "streamed response body");
                    co_await connection.close_gracefully();
                    co_await std::move(serving);
                    require(!connection.is_open(), "session reported open after GOAWAY");
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 sends GOAWAY on configured SETTINGS and PING limits")
{
    using namespace std::chrono_literals;
    for (bool timeout : {false, true})
    {
        CAPTURE(timeout);
        pace::run(
            [timeout]() -> pace::task<void>
            {
                auto listener = pace::tcp::listen({"127.0.0.1", 0});
                pace::http2::limits bounds;
                bounds.settings_ack_timeout = 50ms;
                bounds.max_pings_per_window = 1;
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto server = group.spawn(
                            [&]() -> pace::task<void>
                            {
                                try
                                {
                                    co_await pace::http2::serve_connection(
                                        co_await listener.accept(),
                                        echo,
                                        {.bounds = bounds}
                                    );
                                }
                                catch (const pace::http::protocol_error&)
                                {
                                    co_return;
                                }
                                FAIL("HTTP/2 limit did not fail the connection");
                            }
                        );
                        auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                        std::string bytes = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
                        bytes += frame(4, 0, 0);
                        if (!timeout)
                        {
                            const auto ping = frame(6, 0, 0, "12345678");
                            bytes += frame(4, 1, 0) + ping + ping;
                        }
                        co_await peer.write_all(pace::as_bytes(bytes));
                        for (;;)
                        {
                            const auto head = co_await read_exact(peer, 9);
                            const auto size = (static_cast<unsigned char>(head[0]) << 16)
                                              | (static_cast<unsigned char>(head[1]) << 8)
                                              | static_cast<unsigned char>(head[2]);
                            const auto body = co_await read_exact(peer, size);
                            if (head[3] == 7)
                            {
                                require(
                                    body.size() >= 8 && body.substr(4, 3) == std::string(3, '\0'),
                                    "GOAWAY payload"
                                );
                                require(body[7] == (timeout ? 4 : 11), "GOAWAY error code");
                                break;
                            }
                        }
                        co_await peer.close_gracefully();
                        co_await std::move(server);
                    }
                );
            }
        );
    }
}

TEST_CASE("a peer reset after HTTP/2 GOAWAY preserves the completed one-shot response")
{
    using namespace std::chrono_literals;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            completion done{io};
            const auto url = "http://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(raw_server(listener, done, 9));
                    const auto response = co_await pace::http2::async_get(url);
                    require(
                        response.status == 200 && response.body == "ok",
                        "one-shot response survives peer teardown"
                    );
                    co_await std::move(server);
                }
            );
        }
    );
}

namespace
{
struct received_frame
{
    unsigned type, flags, id;
    std::string payload;
};

template <class Stream>
pace::task<received_frame> next_frame(Stream& stream)
{
    const auto head = co_await read_exact(stream, 9);
    unsigned size = 0;
    unsigned id = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        if (i < 3)
        {
            size = (size << 8U) | static_cast<unsigned char>(head[i]);
        }
        id = (id << 8U) | static_cast<unsigned char>(head[i + 5]);
    }
    auto payload = co_await read_exact(stream, size);
    co_return received_frame{
        static_cast<unsigned char>(head[3]),
        static_cast<unsigned char>(head[4]),
        id,
        std::move(payload)
    };
}

std::string literal(std::string_view name, std::string_view value, char representation = 0)
{
    std::string bytes{representation, static_cast<char>(name.size())};
    bytes.append(name).push_back(static_cast<char>(value.size()));
    bytes.append(value);
    return bytes;
}

const std::string basic_request = std::string("\x82\x86\x84\x01\x09", 5) + "localhost";
constexpr std::string_view preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

pace::task<void> read_reset(pace::tcp::stream& peer, unsigned id, char code = 1)
{
    for (;;)
    {
        const auto reply = co_await next_frame(peer);
        require(reply.type != 7, "stream failure ended the connection");
        if (reply.type == 3)
        {
            require(reply.id == id && reply.payload == std::string({0, 0, 0, code}), "unexpected stream reset");
            co_return;
        }
    }
}

template <class Stream>
pace::task<void> expect_body(Stream& peer, unsigned id, std::string_view expected)
{
    std::string body;
    bool complete = false;
    while (!complete)
    {
        const auto reply = co_await next_frame(peer);
        require(reply.type != 7 && (reply.type != 3 || reply.id != id), "independent stream failed");
        if (reply.id == id && (reply.type == 0 || reply.type == 1))
        {
            if (reply.type == 0)
            {
                body += reply.payload;
            }
            complete = (reply.flags & 1U) != 0;
        }
    }
    require(body == expected, "independent response body");
}
} // namespace

namespace
{
// The warm-up inserts :authority at dynamic index 62. Each later GET
// borrows that entry and supplies its own literal :path without indexing.
std::string indexed_get(unsigned id, std::string_view path, bool secure = false)
{
    std::string fields("\x82\x86\x04", 3);
    if (secure)
    {
        fields[1] = static_cast<char>(0x87); // Indexed :scheme = https.
    }
    // A pair is large enough for the batched path even with short route names.
    constexpr std::string_view query = "?q=0123456789012345678901234567890123456789";
    fields.push_back(static_cast<char>(path.size() + query.size()));
    fields.append(path).append(query).push_back('\xbe');
    return frame(1, 5, id, fields);
}

// A suspended handler can finish after its later siblings.
template <class Stream>
pace::task<std::array<std::string, 3>> three_replies(Stream& peer, unsigned id)
{
    std::array<std::string, 3> bodies;
    std::array<bool, 3> ended{};
    for (unsigned finished = 0; finished != 3;)
    {
        const auto reply = co_await next_frame(peer);
        const auto slot = (reply.id - id) / 2;
        require(
            (reply.type == 0 || reply.type == 1) && (reply.id & 1U) && slot < 3 && !ended[slot],
            "unexpected stream"
        );
        if (reply.type == 0)
        {
            bodies[slot] += reply.payload;
        }
        if (reply.flags & 1U)
        {
            ended[slot] = true;
            ++finished;
        }
    }
    co_return bodies;
}

template <class Client>
void with_short_requests(pace::http::router routes, Client client, pace::http2::limits bounds = {})
{
    routes.get("/", [] { return pace::http::text("ok"); });
    pace::run(
        [&]() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                routes,
                                {.bounds = bounds}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto first = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0)
                                       + frame(1, 5, 1, "\x82\x86\x84\x41\x09localhost");
                    co_await peer.write_all(pace::as_bytes(first));
                    co_await expect_body(peer, 1, "ok");
                    co_await client(peer);
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}
} // namespace

TEST_CASE("HTTP/2 a lone short request waits for credit and keeps its saved fields")
{
    pace::http::router routes;
    std::vector<pace::http::request> saved;
    routes.get(
        "/one",
        [&](const pace::http::request& req)
        {
            saved.push_back(req);
            return pace::http::text("ok");
        }
    );
    with_short_requests(
        std::move(routes),
        [](pace::tcp::stream& peer) -> pace::task<void>
        {
            co_await peer.write_all(pace::as_bytes(indexed_get(3, "/one")));
            co_await expect_body(peer, 3, "ok");
            co_await peer.write_all(pace::as_bytes(frame(4, 0, 0, std::string("\0\4\0\0\0\0", 6))));
            const auto ack = co_await next_frame(peer);
            require(ack.type == 4 && ack.flags == 1, "missing SETTINGS acknowledgement");
            for (unsigned id : {5U, 7U})
            {
                auto request = indexed_get(id, "/one");
                request[request.size() - 2] = id == 5 ? 'a' : 'b';
                co_await peer.write_all(pace::as_bytes(request));
                const auto head = co_await next_frame(peer);
                require(head.type == 1 && head.id == id && head.flags == 4, "one short head");
                co_await peer.write_all(pace::as_bytes(frame(8, 0, id, std::string("\0\0\0\x02", 4))));
                const auto body = co_await next_frame(peer);
                require(
                    body.type == 0 && body.id == id && body.flags == 1 && body.payload == "ok",
                    "one credited body"
                );
            }
        },
        {.max_concurrent_streams = 1}
    );
    REQUIRE(saved.size() == 3);
    CHECK(saved[1].query().ends_with('a'));
    CHECK(saved[2].query().ends_with('b'));
    CHECK(saved[1].connection == saved.front().connection);
    CHECK(saved[2].header("host") == "localhost");
}

TEST_CASE("HTTP/2 short requests honor a trailing reset and charge each accepted stream once")
{
    pace::http::router routes;
    std::string calls;
    routes.get(
        "/:id",
        [&](const pace::http::request& req)
        {
            calls += req.path_param("id");
            return pace::http::text(std::string(req.path()));
        }
    );
    with_short_requests(
        std::move(routes),
        [&](pace::tcp::stream& peer) -> pace::task<void>
        {
            const auto mixed = indexed_get(3, "/a") + indexed_get(5, "/b") + indexed_get(7, "/c")
                               + frame(3, 0, 5, std::string("\0\0\0\x08", 4)) + frame(6, 0, 0, "abcdefgh");
            co_await peer.write_all(pace::as_bytes(mixed));
            const auto ack = co_await next_frame(peer);
            require(ack.type == 6 && ack.flags == 1 && ack.payload == "abcdefgh", "missing PING acknowledgement");
            co_await expect_body(peer, 3, "/a");
            co_await expect_body(peer, 7, "/c");

            const auto pair = indexed_get(9, "/d") + indexed_get(11, "/e");
            co_await peer.write_all(pace::as_bytes(pair));
            co_await expect_body(peer, 9, "/d");
            co_await expect_body(peer, 11, "/e");
            co_await peer.write_all(pace::as_bytes(indexed_get(13, "/f")));
            co_await read_reset(peer, 13, 7);
            const auto end = co_await next_frame(peer);
            require(end.type == 7 && end.payload == std::string("\0\0\0\x0b\0\0\0\0", 8), "wrong GOAWAY after quota");
            require(calls == "acde", "reset or refused stream reached the application");
        },
        {.max_requests_per_connection = 6}
    );
}

TEST_CASE("HTTP/2 short requests survive a larger reply, suspension and an exception between siblings")
{
    pace::http::router routes;
    std::string calls;
    const auto buffered = [&](const pace::http::request& req)
    {
        calls += req.path();
        if (req.path() == "/fail")
        {
            throw std::runtime_error("handler failure");
        }
        return pace::http::text(req.path() == "/wide" ? std::string(65, 'x') : std::string(req.path()));
    };
    routes.get("/a", buffered).get("/b", buffered).get("/wide", buffered).get("/fail", buffered);
    routes.get(
        "/wait",
        [&](const pace::http::request& req) -> pace::task<pace::http::response>
        {
            calls += req.path();
            co_await pace::io_context::current()->yield();
            co_return pace::http::text(std::string(req.path()));
        }
    );
    with_short_requests(
        std::move(routes),
        [&](pace::tcp::stream& peer) -> pace::task<void>
        {
            unsigned id = 3;
            for (const std::string_view path : {"/wide", "/wait", "/fail"})
            {
                calls.clear();
                const auto batch = indexed_get(id, "/a") + indexed_get(id + 2, path) + indexed_get(id + 4, "/b");
                co_await peer.write_all(pace::as_bytes(batch));
                const auto bodies = co_await three_replies(peer, id);
                const auto expected = path == "/wide"   ? std::string(65, 'x')
                                      : path == "/wait" ? "/wait"
                                                        : "Internal Server Error\n";
                require(bodies[0] == "/a" && bodies[1] == expected && bodies[2] == "/b", "lost or misplaced reply");
                require(calls == "/a" + std::string(path) + "/b", "handler repeated or reordered");
                id += 6;
            }
            const auto pair = indexed_get(id, "/a") + indexed_get(id + 2, "/b");
            co_await peer.write_all(pace::as_bytes(pair));
            co_await expect_body(peer, id, "/a");
            co_await expect_body(peer, id + 2, "/b");
        }
    );
}

TEST_CASE("HTTP/2 exact short requests keep saved connections and independent fields through promotion")
{
    using pace::http::request;
    std::vector<request> kept;
    pace::http::router routes;
    routes.get(
        "/keep",
        [&](const request& incoming)
        {
            kept.push_back(incoming);
            return pace::http::text(incoming.target.ends_with('h') ? std::string(65, 'x') : "ok");
        }
    );
    routes.get(
        "/own",
        [&](request incoming)
        {
            kept.push_back(std::move(incoming));
            return pace::http::text("in");
        }
    );
    with_short_requests(
        std::move(routes),
        [&](pace::tcp::stream& peer) -> pace::task<void>
        {
            for (unsigned offset = 0; offset < 24; offset += 3)
            {
                const auto start = 3 + 2 * offset;
                std::string batch;
                for (unsigned index = offset; index < offset + 3; ++index)
                {
                    auto bytes = indexed_get(3 + 2 * index, index == 10 ? "/own" : "/keep");
                    // Vary the query and alternate between inline and overflow headers.
                    bytes[bytes.size() - 2] = static_cast<char>('a' + index);
                    if (index < 12 ? index % 2 != 0 : index % 3 == 1)
                    {
                        // The last batches overwrite the same slot with a different header.
                        ++bytes[2];
                        bytes.push_back(
                            static_cast<char>(index % 2 ? 0x90 : 0x91)
                        ); // Accept-Encoding or Accept-Language.
                    }
                    batch += bytes;
                }
                co_await peer.write_all(pace::as_bytes(batch));
                const auto bodies = co_await three_replies(peer, start);
                const auto middle = offset == 6 ? std::string(65, 'x') : offset == 9 ? "in" : "ok";
                require(bodies[0] == "ok" && bodies[1] == middle && bodies[2] == "ok", "lost sibling or stale route");
            }
        }
    );
    REQUIRE(kept.size() == 24);
    for (std::size_t i = 0; i < kept.size(); ++i)
    {
        const auto& req = kept[i];
        REQUIRE(req.connection);
        CHECK(req.connection == kept.front().connection);
        CHECK(req.method == "GET");
        CHECK(req.version == "HTTP/2");
        CHECK(req.path() == (i == 10 ? "/own" : "/keep"));
        CHECK(req.query().ends_with(static_cast<char>('a' + i)));
        CHECK(req.headers.get("host") == "localhost");
        const bool extra = i < 12 ? i % 2 != 0 : i % 3 == 1;
        CHECK(req.headers.size() == (extra ? 2 : 1));
        CHECK(req.headers.contains("accept-encoding") == (extra && i % 2 != 0));
        CHECK(req.headers.contains("accept-language") == (extra && i % 2 == 0));
    }
}

TEST_CASE("HTTP/2 short batches shed oversized field storage without losing saved values")
{
    const std::string agent(1200, 'x');
    std::vector<pace::http::request> saved;
    pace::http::router routes;
    routes.get(
        "/mix",
        [&](const pace::http::request& req)
        {
            saved.push_back(req);
            auto reply = pace::http::text("ok");
            if (req.target.ends_with('e'))
            {
                reply.body.reserve(2048);
            }
            return reply;
        }
    );
    with_short_requests(
        std::move(routes),
        [&](pace::tcp::stream& peer) -> pace::task<void>
        {
            // Insert User-Agent at index 62, shifting :authority to 63.
            auto insert = indexed_get(3, "/mix").substr(9);
            insert.append("\x7a\x7f\xb1\x08", 4).append(agent);
            co_await peer.write_all(pace::as_bytes(frame(1, 5, 3, insert)));
            co_await expect_body(peer, 3, "ok");
            for (unsigned offset = 0; offset < 12; offset += 3)
            {
                std::string batch;
                for (unsigned i = offset; i < offset + 3; ++i)
                {
                    const auto id = 5 + 2 * i;
                    auto block = indexed_get(id, "/mix").substr(9);
                    block[block.size() - 2] = static_cast<char>('a' + i);
                    block.back() = '\xbf';
                    block.push_back(i % 2 ? '\x90' : '\xbe');
                    batch += frame(1, 5, id, block);
                }
                co_await peer.write_all(pace::as_bytes(batch));
                for (const auto& body : co_await three_replies(peer, 5 + 2 * offset))
                {
                    require(body == "ok", "lost a short reply");
                }
            }
        }
    );
    REQUIRE(saved.size() == 13);
    CHECK(saved.front().header("user-agent") == agent);
    for (std::size_t i = 0; i < 12; ++i)
    {
        const auto& req = saved[i + 1];
        REQUIRE(req.connection);
        CHECK(req.connection == saved.front().connection);
        CHECK(req.query().ends_with(static_cast<char>('a' + i)));
        CHECK(req.headers.size() == 2);
        CHECK(req.header("host") == "localhost");
        CHECK(req.header("user-agent") == (i % 2 ? "" : agent));
        CHECK(req.header("accept-encoding") == (i % 2 ? "gzip, deflate" : ""));
    }
}

TEST_CASE("HTTP/2 short requests pin the selected dynamic routes before the first handler publishes")
{
    pace::http::router live({.dynamic = true});
    live.get("/value", [] { return pace::http::text("old"); });
    live.get(
        "/wait",
        []() -> pace::task<pace::http::response>
        {
            co_await pace::io_context::current()->yield();
            co_return pace::http::text("waiting");
        }
    );
    live.get(
        "/publish",
        [&]
        {
            pace::http::router next;
            next.get("/value", [] { return pace::http::text("new"); });
            live.publish(std::move(next));
            return pace::http::text("done");
        }
    );
    with_short_requests(
        live,
        [](pace::tcp::stream& peer) -> pace::task<void>
        {
            const auto batch = indexed_get(3, "/publish") + indexed_get(5, "/wait") + indexed_get(7, "/value");
            co_await peer.write_all(pace::as_bytes(batch));
            const auto bodies = co_await three_replies(peer, 3);
            require(
                bodies[0] == "done" && bodies[1] == "waiting" && bodies[2] == "old",
                "pending requests lost their route snapshot"
            );
            const auto pair = indexed_get(9, "/value") + indexed_get(11, "/value");
            co_await peer.write_all(pace::as_bytes(pair));
            co_await expect_body(peer, 9, "new");
            co_await expect_body(peer, 11, "new");
        }
    );
}

TEST_CASE("HTTP/2 keeps saved requests and outgoing trailers intact across blocked shared replies")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<pace::http::request> saved;
            const auto handler = [&](pace::http::request&& request)
            {
                auto reply = pace::http::response{};
                reply.shared_body = std::make_shared<const std::string>(request.headers.get("x-value"));
                if (request.trailers.empty())
                {
                    reply.trailers.push_back({"x-end", std::string(request.headers.get("x-value"))});
                }
                if (saved.size() < 2)
                {
                    saved.push_back(request);
                }
                else
                {
                    saved.push_back(std::move(request));
                }
                return reply;
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler)
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto setup =
                        std::string(preface) + frame(4, 0, 0, std::string({0, 4, 0, 0, 0, 0})) + frame(4, 1, 0);
                    co_await peer.write_all(pace::as_bytes(setup));
                    // Admit each sibling after its predecessor is waiting for DATA credit.
                    for (unsigned id : {1U, 3U, 5U})
                    {
                        const char value = static_cast<char>('a' + id / 2);
                        auto block = std::string("\x82\x86", 2) + literal(":path", "/" + std::string(64, value))
                                     + literal(":authority", "localhost") + literal("x-value", std::string(64, value));
                        if (id == 3)
                        {
                            // A never-indexed field cannot enter the worker's spare array.
                            block += literal("x-private", "transient", 0x10);
                            auto input = frame(1, 4, id, block) + frame(1, 5, id, literal("x-in", "received"));
                            co_await peer.write_all(pace::as_bytes(input));
                        }
                        else
                        {
                            co_await peer.write_all(pace::as_bytes(frame(1, 5, id, block)));
                        }
                        for (;;)
                        {
                            const auto reply = co_await next_frame(peer);
                            require(reply.type != 7 && reply.type != 3 && reply.type != 0, "unexpected response");
                            if (reply.type == 1)
                            {
                                require(reply.id == id && !(reply.flags & 1U), "missing pending reply");
                                break;
                            }
                        }
                    }
                    for (unsigned id : {5U, 3U, 1U})
                    {
                        co_await peer.write_all(pace::as_bytes(frame(8, 0, id, std::string({0, 0, 0, 64}))));
                        const auto data = co_await next_frame(peer);
                        require(data.type == 0 && data.id == id && ((data.flags & 1U) != 0) == (id == 3), "wrong DATA");
                        CHECK(data.payload == std::string(64, static_cast<char>('a' + id / 2)));
                        if (id == 3)
                        {
                            continue;
                        }
                        const auto trailers = co_await next_frame(peer);
                        require(trailers.type == 1 && trailers.id == id && (trailers.flags & 1U), "missing trailers");
                    }
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
            REQUIRE(saved.size() == 3);
            for (std::size_t i = 0; i < saved.size(); ++i)
            {
                const auto value = std::string(64, static_cast<char>('a' + i));
                CHECK(saved[i].target == "/" + value);
                CHECK(saved[i].headers.get("x-value") == value);
                CHECK(saved[i].headers.get("x-private") == (i == 1 ? "transient" : ""));
                CHECK(saved[i].trailers.get("x-in") == (i == 1 ? "received" : ""));
            }
        }
    );
}

TEST_CASE("HTTP/2 replay owns validated fields and preserves pseudo-header and Host semantics")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<pace::http::request> requests;
            const auto handler = [&](pace::http::request&& request)
            {
                // Leave the first two maps with the session for reuse. The
                // later requests take their storage with them.
                if (requests.size() < 2)
                {
                    requests.push_back(request);
                }
                else
                {
                    requests.push_back(std::move(request));
                }
                return pace::http::text("ok");
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler)
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto setup = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0);
                    co_await peer.write_all(pace::as_bytes(setup));
                    // An authority before the method, two Accept values and an indexed https scheme on cleartext.
                    const auto rich = std::string("\x01\x09", 2) + "localhost"
                                      + std::string("\x84\x87\x82\x0f\x04\x03", 6) + "one"
                                      + std::string("\x0f\x04\x03", 3) + "two";
                    // A regular Host can supply the authority. No synthetic Host should be added.
                    const auto host = std::string("\x86\x83\x84\x0f\x17\x07", 6) + "example";
                    // A smaller field list reuses storage after the two inline
                    // requests. An empty Accept precedes a regular Host.
                    const auto late = std::string("\x86\x83\x84\x0f\x04\x00\x0f\x17\x07", 9) + "another";
                    // A never-indexed authority forces full decoding. Check both a
                    // single inline Host and a larger list retaining field order.
                    const auto owned = std::string("\x86\x11\x07", 3) + "private" + std::string("\x84\x82", 2);
                    const auto extra =
                        owned + std::string("\x0f\x04\x03", 3) + "one" + std::string("\x0f\x04\x03", 3) + "two";
                    // Repeat a read-only field section, then switch to a single
                    // cookie and a fully decoded section with a sensitive crumb.
                    const auto single = basic_request + std::string("\x0f\x11\x03", 3) + "a=1";
                    const auto pair =
                        single + std::string("\x0f\x04\x03", 3) + "one" + std::string("\x0f\x11\x03", 3) + "b=2";
                    const auto sensitive = pair + std::string("\x1f\x11\x03", 3) + "c=3";
                    const std::array<std::string_view, 12> blocks{
                        rich,
                        rich,
                        host,
                        host,
                        late,
                        basic_request,
                        owned,
                        extra,
                        pair,
                        pair,
                        single,
                        sensitive
                    };
                    unsigned id = 1;
                    for (const auto block : blocks)
                    {
                        co_await peer.write_all(pace::as_bytes(frame(1, 5, id, block)));
                        co_await expect_body(peer, id, "ok");
                        id += 2;
                    }
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
            REQUIRE(requests.size() == 12);
            for (std::size_t i = 0; i < 2; ++i)
            {
                const auto& request = requests[i];
                CHECK(request.method == "GET");
                CHECK(request.target == "/");
                REQUIRE(request.connection);
                CHECK(request.connection->authority_default_port == 443);
                REQUIRE(request.headers.size() == 3);
                CHECK(request.headers[0].name == "host");
                CHECK(request.headers[0].value == "localhost");
                CHECK(request.headers[1].name == "accept");
                CHECK(request.headers[1].value == "one");
                CHECK(request.headers[2].name == "accept");
                CHECK(request.headers[2].value == "two");
                const auto& next = requests[i + 2];
                CHECK(next.method == "POST");
                REQUIRE(next.headers.size() == 1);
                CHECK(next.headers.front().name == "host");
                CHECK(next.headers.front().value == "example");
            }
            REQUIRE(requests[4].headers.size() == 2);
            CHECK(requests[4].headers[0].name == "accept");
            CHECK(requests[4].headers[0].value.empty());
            CHECK(requests[4].headers[1].name == "host");
            CHECK(requests[4].headers[1].value == "another");
            REQUIRE(requests[5].headers.size() == 1);
            CHECK(requests[5].headers.front().value == "localhost");
            for (const auto i : {6U, 7U})
            {
                CHECK(requests[i].method == "GET");
                CHECK(requests[i].target == "/");
                REQUIRE(requests[i].headers.size() == (i == 6 ? 1 : 3));
                CHECK(requests[i].headers[0].name == "host");
                CHECK(requests[i].headers[0].value == "private");
                CHECK(requests[i].headers[0].never_index);
            }
            CHECK(requests[7].headers[1].value == "one");
            CHECK(requests[7].headers[2].value == "two");
            for (const auto i : {8U, 9U, 11U})
            {
                REQUIRE(requests[i].headers.size() == 3);
                const auto& cookie = requests[i].headers[1];
                CHECK(cookie.name == "cookie");
                CHECK(cookie.value == (i == 11 ? "a=1; b=2; c=3" : "a=1; b=2"));
                CHECK(cookie.never_index == (i == 11));
                CHECK(requests[i].headers[2].value == "one");
            }
            REQUIRE(requests[10].headers.size() == 2);
            CHECK(requests[10].headers[1].value == "a=1");
        }
    );
}

TEST_CASE("HTTP/2 rejects body, aggregate receive and trailer limits on individual streams")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            unsigned calls = 0;
            const auto handler = [&](pace::http::request request)
            {
                ++calls;
                if (!request.trailers.empty())
                {
                    require(
                        request.trailers.size() == 2 && request.trailers.get("x-b") == std::string(55, 'b'),
                        "incomplete trailers"
                    );
                    return pace::http::text(std::string(request.trailers.get("x-a")));
                }
                return pace::http::text(request.body.empty() ? "ok" : request.body);
            };
            pace::http2::limits bounds;
            bounds.max_body_bytes = 8;
            bounds.max_buffered_body_bytes = 10;
            bounds.max_trailer_fields = 2;
            bounds.max_trailer_bytes = 128;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler),
                                {.bounds = bounds}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    // An incomplete body holds eight bytes. Stream 3 has room in its own limit
                    // but cannot reserve aggregate capacity until stream 1 is released.
                    const auto post = std::string("\x83", 1) + basic_request.substr(1);
                    auto bytes = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0) + frame(1, 4, 1, post)
                                 + frame(0, 0, 1, "holdhold") + frame(1, 4, 3, post) + frame(0, 1, 3, "abc");
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await read_reset(peer, 3, 7);

                    bytes = frame(3, 0, 1, std::string("\0\0\0\x08", 4)) + frame(1, 4, 5, post)
                            + frame(0, 1, 5, "12345678");
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await expect_body(peer, 5, "12345678");

                    bytes = frame(1, 4, 7, post) + frame(0, 1, 7, "123456789") + frame(1, 5, 9, basic_request);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await read_reset(peer, 7);
                    co_await expect_body(peer, 9, "ok");

                    bytes = frame(1, 4, 11, post) + frame(0, 0, 11, "trailer")
                            + frame(1, 5, 11, literal("host", "forbidden.example"));
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await read_reset(peer, 11);
                    co_await peer.write_all(pace::as_bytes(frame(1, 5, 13, basic_request)));
                    co_await expect_body(peer, 13, "ok");
                    // Two fields, exactly 128 bytes including the two HPACK charges.
                    const auto first = literal("x-a", "one");
                    const auto last = literal("x-b", std::string(55, 'b'));
                    bytes = frame(1, 4, 15, post) + frame(1, 1, 15, first) + frame(9, 4, 15, last);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await expect_body(peer, 15, "one");
                    bytes = frame(1, 4, 17, post) + frame(1, 1, 17, first)
                            + frame(9, 4, 17, literal("x-b", std::string(56, 'b')));
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await read_reset(peer, 17);
                    // Three fields fit the byte budget but exceed the field count.
                    bytes = frame(1, 4, 19, post)
                            + frame(1, 5, 19, literal("x", "a") + literal("y", "b") + literal("z", "c"));
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await read_reset(peer, 19);
                    co_await peer.write_all(pace::as_bytes(frame(1, 5, 21, basic_request)));
                    co_await expect_body(peer, 21, "ok");
                    require(calls == 5, "invalid requests reached the handler");
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

namespace
{
constexpr std::size_t mib = 1024 * 1024;

pace::task<void> send_full_buffered_body(pace::tcp::stream& peer, unsigned id)
{
    constexpr std::size_t frame_size = 16 * 1024;
    const std::string chunk(frame_size, 'x');
    std::string bytes = frame(1, 4, id, "\x88");
    for (std::size_t sent = 0; sent < mib; sent += frame_size)
    {
        bytes += frame(0, 0, id, chunk);
    }
    co_await peer.write_all(pace::as_bytes(bytes));
}

pace::task<void> buffered_download_peer(pace::tcp::stream peer)
{
    (void)co_await read_exact(peer, preface.size());
    const auto setup = frame(4, 0, 0) + frame(4, 1, 0);
    co_await peer.write_all(pace::as_bytes(setup));
    unsigned last_request = 0;
    while (last_request < 19)
    {
        const auto incoming = co_await next_frame(peer);
        if (incoming.type == 1)
        {
            last_request = incoming.id;
        }
    }
    // Fill the initial connection window, then use the returned credit to send
    // the remaining bodies while every response still awaits END_STREAM.
    for (unsigned id = 1; id <= 15; id += 2)
    {
        co_await send_full_buffered_body(peer, id);
    }
    for (;;)
    {
        const auto incoming = co_await next_frame(peer);
        if (incoming.type == 8 && incoming.id == 0)
        {
            break;
        }
    }
    for (unsigned id = 17; id <= last_request; id += 2)
    {
        co_await send_full_buffered_body(peer, id);
    }
    std::string ends;
    for (unsigned id = 1; id <= last_request; id += 2)
    {
        ends += frame(0, 1, id);
    }
    co_await peer.write_all(pace::as_bytes(ends));
    while ((co_await next_frame(peer)).type != 7)
    {
    }
    co_await peer.close_gracefully();
}
} // namespace

TEST_CASE("HTTP/2 completes ten concurrent full-size buffered downloads on one connection")
{
    bool batch = false;
    SUBCASE("connection")
    {
    }
    SUBCASE("batch")
    {
        batch = true;
    }
    pace::run(
        [batch]() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void> { co_await buffered_download_peer(co_await listener.accept()); }
                    );
                    auto transport = co_await pace::tcp::connect(listener.local_endpoint());
                    const std::string expected(mib, 'x');
                    const pace::http::request request{.method = "GET", .target = "/"};
                    if (batch)
                    {
                        std::vector<pace::http::request> requests(10, request);
                        const auto responses = co_await pace::http2::async_exchange(
                            std::move(transport),
                            "localhost",
                            std::move(requests)
                        );
                        require(responses.size() == 10, "buffered batch did not finish");
                        for (const auto& reply : responses)
                        {
                            require(reply.status == 200 && reply.body == expected, "incomplete batch response");
                        }
                    }
                    else
                    {
                        pace::http2::connection connection(std::move(transport), "localhost");
                        std::vector<pace::join_handle<pace::http::response>> calls;
                        for (unsigned i = 0; i < 10; ++i)
                        {
                            calls.push_back(group.spawn(connection.request(request)));
                        }
                        for (auto& call : calls)
                        {
                            const auto reply = co_await std::move(call);
                            require(reply.status == 200 && reply.body == expected, "incomplete concurrent response");
                        }
                        co_await connection.close_gracefully();
                    }
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 opens a full batch of buffered requests before receiving responses")
{
    pace::run(
        []() -> pace::task<void>
        {
            constexpr std::size_t stream_count = 100;
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto& io = pace::this_context();
            std::size_t received = 0;
            const auto handler = [&](pace::http::request) -> pace::task<pace::http::response>
            {
                ++received;
                while (received < stream_count)
                {
                    co_await io.sleep_for(1ms);
                }
                co_return pace::http::response{.body = "ok"};
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), handler); }
                    );
                    auto transport = co_await pace::tcp::connect(listener.local_endpoint());
                    std::vector<pace::http::request> requests(stream_count, {.method = "GET", .target = "/"});
                    const auto responses =
                        co_await pace::http2::async_exchange(std::move(transport), "localhost", std::move(requests));
                    require(responses.size() == stream_count, "buffered batch did not finish");
                    for (const auto& reply : responses)
                    {
                        require(reply.status == 200 && reply.body == "ok", "incomplete batch response");
                    }
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 publishes a 204 before reading the rest of a duplex upload")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::string read;
            pace::http::router routes;
            routes.post(
                "/",
                [&](pace::http::request,
                    pace::http::body_reader& reader,
                    pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({.status = 204});
                    for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
                    {
                        read += chunk;
                    }
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), routes); }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto post = std::string("\x83", 1) + basic_request.substr(1);
                    const auto bytes = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0) + frame(1, 4, 1, post);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await expect_body(peer, 1, {});
                    co_await peer.write_all(pace::as_bytes(frame(0, 1, 1, "upload after head")));
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                    require(read == "upload after head", "bodyless reply closed the handler's input reader");
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 cleartext bulk output still services new requests and resets before exhausting credit")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::channel<bool> cancelled(io, 1);
            bool first = true;
            pace::http::router router;
            router.get(
                "/",
                [&](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    const bool bulk = std::exchange(first, false);
                    co_await writer.start({});
                    if (!bulk)
                    {
                        co_await writer.write("ok");
                        co_return;
                    }
                    const std::string chunk(65500, 'a');
                    try
                    {
                        for (;;)
                        {
                            co_await writer.write(chunk);
                        }
                    }
                    catch (const std::system_error& error)
                    {
                        (void)cancelled.try_send(error.code() == std::errc::operation_canceled);
                        throw;
                    }
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), router); }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    peer.set_no_delay();
                    // Give stream 1 enough credit to keep producing batches without a WINDOW_UPDATE.
                    const std::string credit{1, 0, 0, 0};
                    const auto setup = std::string(preface) + frame(4, 0, 0, std::string({0, 4}) + credit)
                                       + frame(4, 1, 0) + frame(8, 0, 0, credit) + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(setup));
                    std::size_t bytes = 0;
                    while (bytes < 131072)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 3 && reply.type != 7, "bulk stream failed");
                        if (reply.type == 0)
                        {
                            bytes += reply.payload.size();
                        }
                    }
                    co_await peer.write_all(pace::as_bytes(frame(1, 5, 3, basic_request)));
                    std::string body;
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 3 && reply.type != 7, "sibling stream failed");
                        if (reply.id == 1 && reply.type == 0)
                        {
                            bytes += reply.payload.size();
                            require(bytes < 16 * mib, "bulk response starved new request");
                        }
                        if (reply.id == 3 && reply.type == 0)
                        {
                            body += reply.payload;
                            if (reply.flags & 1U)
                            {
                                break;
                            }
                        }
                    }
                    require(body == "ok", "sibling response");
                    const auto reset = frame(3, 0, 1, std::string({0, 0, 0, 8})) + frame(1, 5, 5, basic_request);
                    co_await peer.write_all(pace::as_bytes(reset));
                    co_await expect_body(peer, 5, "ok");
                    require((co_await cancelled.receive()).value(), "bulk writer was not cancelled");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 cleartext streaming releases borrowed writes on reset and preserves later DATA and trailers")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            bool cancelled = false;
            unsigned started = 0;
            std::size_t hint = 0;
            pace::http::router router;
            router.get(
                "/",
                [&](pace::http::request,
                    pace::http::body_reader& reader,
                    pace::http::body_writer& writer) -> pace::task<void>
                {
                    hint = pace::http::stream_exchange::preferred_response_input(reader);
                    const auto first = ++started == 1;
                    std::string source(65537, first ? 'a' : 'b');
                    co_await writer.start({});
                    try
                    {
                        co_await writer.write(source);
                    }
                    catch (const std::system_error& error)
                    {
                        cancelled = first && error.code() == std::errc::operation_canceled;
                        throw;
                    }
                    source.assign(source.size(), 'x');
                    pace::http::header_map trailers{{"x-end", "yes"}};
                    co_await writer.finish(std::move(trailers));
                }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), router); }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto setup = std::string(preface) + frame(4, 0, 0, std::string({0, 4, 0, 0, 0, 4}))
                                       + frame(4, 1, 0) + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(setup));
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 3 && reply.type != 7, "first stream failed");
                        if (reply.type == 0)
                        {
                            require(reply.id == 1 && reply.payload == "aaaa", "stream window");
                            break;
                        }
                    }
                    const std::string credit{0, 1, 0, 0};
                    const auto next = frame(3, 0, 1, std::string({0, 0, 0, 8})) + frame(8, 0, 0, credit)
                                      + frame(1, 5, 3, basic_request) + frame(8, 0, 3, credit);
                    co_await peer.write_all(pace::as_bytes(next));
                    std::string body;
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 3 && reply.type != 7 && reply.id != 1, "reset affected another stream");
                        if (reply.type == 0)
                        {
                            require(reply.payload.size() <= 16384, "peer frame limit");
                            body += reply.payload;
                        }
                        if (reply.id == 3 && (reply.flags & 1U))
                        {
                            require(reply.type == 1 && !reply.payload.empty(), "trailing HEADERS");
                            break;
                        }
                    }
                    require(cancelled && body == std::string(65537, 'b'), "borrow lifetime");
                    require(hint > 16384 && hint <= 65536, "bounded HTTP/2 origin read hint");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 ends owned and borrowed responses on the last credited DATA")
{
    for (const bool borrowed : {false, true})
    {
        CAPTURE(borrowed);
        pace::run(
            [borrowed]() -> pace::task<void>
            {
                auto listener = pace::tcp::listen({"127.0.0.1", 0});
                pace::http::router router;
                router.get(
                    "/",
                    [borrowed](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer)
                        -> pace::task<void>
                    {
                        using pace::http::stream_exchange;
                        co_await writer.start({}, 1024);
                        std::string partial(512, 'a');
                        if (borrowed)
                        {
                            require(!stream_exchange::finish_borrowed_response(writer, partial), "short tail accepted");
                            co_await writer.write(std::string(256, 'b'));
                            std::string tail(768, 'c');
                            auto writing = stream_exchange::finish_borrowed_response(writer, tail);
                            require(writing.has_value(), "last write cannot finish");
                            co_await std::move(*writing);
                            tail.assign(768, 'x');
                            co_return;
                        }
                        require(!stream_exchange::finish_small_response(writer, partial), "partial body accepted");
                        std::string body(1024, 'b');
                        require(stream_exchange::finish_small_response(writer, body), "complete body rejected");
                        body.assign(1024, 'x');
                        require(!stream_exchange::finish_small_response(writer, body), "second completion accepted");
                        co_return;
                    }
                );
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            { co_await pace::http2::serve_connection(co_await listener.accept(), router); }
                        );
                        auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                        const auto setup = std::string(preface) + frame(4, 0, 0, std::string({0, 4, 0, 0, 1, 0}))
                                           + frame(4, 1, 0) + frame(1, 5, 1, basic_request);
                        co_await peer.write_all(pace::as_bytes(setup));
                        std::size_t received = 0;
                        for (;;)
                        {
                            const auto reply = co_await next_frame(peer);
                            require(reply.type != 3 && reply.type != 7, "small response reset");
                            if (reply.type != 0)
                            {
                                continue;
                            }
                            const auto count = !received || (borrowed && received == 256) ? 256U : 1024U - received;
                            require(
                                reply.payload == std::string(count, borrowed && received ? 'c' : 'b'),
                                "incorrect DATA fragment"
                            );
                            received += count;
                            require(((reply.flags & 1U) != 0) == (received == 1024), "incorrect END_STREAM");
                            if (received == 1024)
                            {
                                break;
                            }
                            const char units = borrowed ? (received == 256 ? '\x01' : '\x02') : '\x03';
                            const auto credit = frame(8, 0, 1, std::string({0, 0, units, 0}));
                            co_await peer.write_all(pace::as_bytes(credit));
                        }
                        group.cancel();
                    }
                );
            }
        );
    }
}

TEST_CASE("HTTP/2 sends ready small replies without waiting for a parked sibling")
{
    for (const bool limited : {false, true})
    {
        CAPTURE(limited);
        pace::run(
            [limited]() -> pace::task<void>
            {
                auto listener = pace::tcp::listen({"127.0.0.1", 0});
                auto& io = listener.context();
                pace::async_event first(io);
                pace::async_event second(io);
                pace::async_event parked(io);
                pace::async_event cancelled(io);
                unsigned started = 0;
                pace::http::router router;
                router.get(
                    "/",
                    [&](pace::http::request,
                        pace::http::body_reader&,
                        pace::http::body_writer& writer) -> pace::task<void>
                    {
                        const auto index = ++started;
                        if (index == 1)
                        {
                            co_await first.wait();
                        }
                        else if (index == 2)
                        {
                            co_await second.wait();
                        }
                        else if (index == 3)
                        {
                            first.set();
                            try
                            {
                                co_await parked.wait();
                            }
                            catch (const std::system_error& error)
                            {
                                require(error.code() == std::errc::operation_canceled, "unexpected cancellation");
                                cancelled.set();
                                throw;
                            }
                        }
                        std::string body(1024, static_cast<char>('a' + index - 1));
                        co_await writer.start({}, body.size());
                        require(pace::http::stream_exchange::finish_small_response(writer, body), "small response");
                        body.assign(1024, 'x');
                        if (index == 1)
                        {
                            // The second completion is runnable behind the HTTP/2 pump.
                            second.set();
                        }
                    }
                );
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(5s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            { co_await pace::http2::serve_connection(co_await listener.accept(), router); }
                        );
                        auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                        const auto setting = limited ? std::string({0, 4, 0, 0, 1, 0}) : std::string{};
                        const auto setup = std::string(preface) + frame(4, 0, 0, setting) + frame(4, 1, 0)
                                           + frame(1, 5, 1, basic_request) + frame(1, 5, 3, basic_request)
                                           + frame(1, 5, 5, basic_request);
                        co_await peer.write_all(pace::as_bytes(setup));
                        unsigned seen = 0;
                        while (seen != 3)
                        {
                            const auto reply = co_await next_frame(peer);
                            require(reply.type != 3 && reply.type != 7, "small reply failed");
                            if (reply.type != 0)
                            {
                                continue;
                            }
                            require(reply.id == 1 || reply.id == 3, "unexpected stream");
                            const auto bit = reply.id == 1 ? 1U : 2U;
                            require(!(seen & bit), "duplicate small reply");
                            seen |= bit;
                            require(reply.payload == std::string(limited ? 256 : 1024, bit == 1 ? 'a' : 'b'), "DATA");
                            require(((reply.flags & 1U) != 0) == !limited, "premature or missing END_STREAM");
                        }
                        const std::string cancel{0, 0, 0, 8};
                        co_await peer.write_all(pace::as_bytes(frame(3, 0, 5, cancel)));
                        co_await cancelled.wait();
                        if (limited)
                        {
                            // Retire one stalled reply and give only its sibling the remaining credit.
                            const auto resume = frame(3, 0, 1, cancel) + frame(8, 0, 3, std::string({0, 0, 3, 0}));
                            co_await peer.write_all(pace::as_bytes(resume));
                            co_await expect_body(peer, 3, std::string(768, 'b'));
                        }
                        group.cancel();
                    }
                );
            }
        );
    }
}

TEST_CASE("HTTP/2 streaming finishes with empty uploads or trailers at zero send credit")
{
    for (const bool upload : {false, true})
    {
        CAPTURE(upload);
        pace::run(
            [upload]() -> pace::task<void>
            {
                auto listener = pace::tcp::listen({"127.0.0.1", 0});
                pace::channel<bool> send_upload(pace::this_context(), 1);
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto server = group.spawn(
                            [&]() -> pace::task<void>
                            {
                                auto peer = co_await listener.accept();
                                (void)co_await read_exact(peer, preface.size());
                                const auto setting = std::string({0, 4, 0, 0, 0, upload ? '\x04' : '\0'});
                                const auto setup = frame(4, 0, 0, setting) + frame(4, 1, 0);
                                co_await peer.write_all(pace::as_bytes(setup));
                                std::string body;
                                for (;;)
                                {
                                    const auto incoming = co_await next_frame(peer);
                                    if (incoming.id != 1)
                                    {
                                        continue;
                                    }
                                    if (incoming.type == 0)
                                    {
                                        body += incoming.payload;
                                    }
                                    if (incoming.type == 1 && (incoming.flags & 1U) == 0)
                                    {
                                        (void)send_upload.try_send(true);
                                    }
                                    if ((incoming.flags & 1U) != 0)
                                    {
                                        if (upload)
                                        {
                                            require(
                                                incoming.type == 1 && !incoming.payload.empty(),
                                                "trailers did not end the upload"
                                            );
                                        }
                                        break;
                                    }
                                }
                                require(body == (upload ? "data" : ""), "unexpected streaming upload");
                                co_await peer.write_all(pace::as_bytes(frame(1, 5, 1, std::string("\x88", 1))));
                                co_await peer.close_gracefully();
                            }
                        );
                        pace::http2::connection connection(
                            co_await pace::tcp::connect(listener.local_endpoint()),
                            "localhost"
                        );
                        auto request = pace::http::request{.method = "GET", .target = "/"};
                        request.method = "POST";
                        if (upload)
                        {
                            request.trailers.push_back({"x-end", "yes"});
                        }
                        bool sent = false;
                        pace::http::request_stream body;
                        body.upload = [&]() -> pace::task<std::string>
                        {
                            if (std::exchange(sent, true))
                            {
                                co_return std::string{};
                            }
                            (void)co_await send_upload.receive();
                            co_return upload ? std::string("data") : std::string{};
                        };
                        body.receive = [](const pace::http::response&, pace::http::body_reader&) -> pace::task<void>
                        { co_return; };
                        const auto response = co_await connection.request(std::move(request), std::move(body));
                        require(response.status == 200, "zero-credit stream did not finish");
                        co_await std::move(server);
                    }
                );
            }
        );
    }
}

TEST_CASE("HTTP/2 returns streaming credit when the reader consumes data")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::channel<bool> read(pace::this_context(), 1);
            pace::http::router routes;
            routes.post(
                "/",
                [&](pace::http::request,
                    pace::http::body_reader& reader,
                    pace::http::body_writer& writer) -> pace::task<void>
                {
                    (void)co_await read.receive();
                    std::size_t bytes = 0;
                    while (bytes < 32768)
                    {
                        const auto chunk = co_await reader.read();
                        require(!chunk.empty(), "stream ended early");
                        bytes += chunk.size();
                    }
                    require((co_await reader.read()).empty(), "unexpected additional input");
                    co_await writer.start({.status = 204});
                }
            );
            pace::http2::limits bounds;
            bounds.initial_stream_receive_window = 40000;
            bounds.connection_receive_window = 65536;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                routes,
                                {.bounds = bounds}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto post = std::string("\x83", 1) + basic_request.substr(1);
                    const auto data = frame(0, 0, 1, std::string(16384, 'd'));
                    auto bytes = std::string(preface) + frame(4, 0, 0);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    const auto settings = co_await next_frame(peer);
                    require(
                        settings.type == 4
                            && settings.payload.find(std::string("\0\x04\0\0\x9c\x40", 6)) != std::string::npos,
                        "configured initial stream window was not advertised"
                    );
                    for (;;)
                    {
                        const auto update = co_await next_frame(peer);
                        if (update.type == 8)
                        {
                            require(
                                update.id == 0 && update.payload == std::string("\0\0\0\x01", 4),
                                "configured connection window was not advertised"
                            );
                            break;
                        }
                    }
                    bytes = frame(4, 1, 0) + frame(1, 4, 1, post) + data + data + frame(6, 0, 0, "12345678");
                    co_await peer.write_all(pace::as_bytes(bytes));
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 8, "streaming DATA returned credit before consumption");
                        if (reply.type == 6)
                        {
                            break;
                        }
                    }
                    (void)read.try_send(true);
                    bool connection_credit = false;
                    bool stream_credit = false;
                    while (!connection_credit || !stream_credit)
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 8)
                        {
                            connection_credit |= reply.id == 0;
                            stream_credit |= reply.id == 1;
                        }
                    }
                    co_await peer.write_all(pace::as_bytes(frame(0, 1, 1)));
                    co_await expect_body(peer, 1, {});
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 counts peer-induced and received resets in the same budget")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http2::limits bounds;
            bounds.max_resets_per_window = 1;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            try
                            {
                                co_await pace::http2::serve_connection(
                                    co_await listener.accept(),
                                    echo,
                                    {.bounds = bounds}
                                );
                            }
                            catch (const pace::http::protocol_error&)
                            {
                                co_return;
                            }
                            throw std::runtime_error("reset limit did not fail the server session");
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    auto bytes = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0) + frame(1, 4, 1, basic_request)
                                 + frame(3, 0, 1, std::string("\0\0\0\x08", 4))
                                 + frame(1, 5, 3, basic_request + literal("content-length", "1"));
                    co_await peer.write_all(pace::as_bytes(bytes));
                    while (true)
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 7)
                        {
                            require(reply.payload.size() >= 8 && reply.payload[7] == 11, "reset-budget error code");
                            break;
                        }
                    }
                    co_await peer.close_gracefully();
                }
            );
        }
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/2 keeps gathered TLS data separate across backpressured connections on one worker")
{
    auto configs = tls_configs(certificates());
    bool split = false;
    SUBCASE("ordinary gathered records on both connections")
    {
    }
    SUBCASE("low-memory framing reuse while a peer retains views across smaller records")
    {
        split = true;
    }
    const auto run_lanes = [split](auto entry)
    {
        const auto profile = split ? pace::resource_profile::low_memory : pace::default_resource_profile();
        pace::io_context io(pace::io_backend::automatic, profile);
        io.spawn(entry(io));
        io.run();
    };
    run_lanes(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            // Mix inline fragments with full DATA frames and shared owners
            // larger than the retention budget. Each stream has a unique byte.
            auto body = [](char lane, char part)
            {
                static constexpr std::array<std::size_t, 8> sizes{1537, 1430, 6170, 8021, 32800, 1819, 31211, 70399};
                const auto index = static_cast<std::size_t>(part - 'A');
                return std::string(sizes[index % sizes.size()], static_cast<char>(lane + index));
            };
            auto serve = [&](pace::tcp::stream socket) -> pace::task<void>
            {
                if (!split)
                {
                    const int small = 4096;
                    require(
                        ::setsockopt(
                            socket.native_handle(),
                            SOL_SOCKET,
                            SO_SNDBUF,
                            reinterpret_cast<const char*>(&small),
                            sizeof(small)
                        ) == 0,
                        "small TLS server send buffer"
                    );
                }
                pace::tls::stream stream(std::move(socket), configs.server_config);
                co_await stream.handshake();
                co_await pace::http2::serve_connection(
                    std::move(stream),
                    [&](const pace::http::request& request)
                    {
                        if (request.target == "/aI")
                        {
                            throw std::runtime_error("isolated handler failure");
                        }
                        auto data = body(request.target.at(1), request.target.at(2));
                        return pace::http::response{
                            .shared_body = std::make_shared<const std::string>(std::move(data))
                        };
                    }
                );
            };
            auto client = [&](char lane) -> pace::task<void>
            {
                auto config = configs.client_config;
                if (split && lane == 'a')
                {
                    // This lane can suspend mid-batch while the other
                    // connection collects and seals a fresh wide batch.
                    config.record_size_limit = 1024;
                }
                pace::tls::stream stream(io, std::move(config));
                co_await stream.connect(listener.local_endpoint(), "localhost");
                constexpr std::size_t count = 24;
                std::vector<pace::http::request> requests(count);
                for (std::size_t i = 0; i < count; ++i)
                {
                    requests[i].method = "GET";
                    requests[i].target = std::string{'/', lane, static_cast<char>('A' + i)};
                }
                auto replies =
                    co_await pace::http2::async_exchange(std::move(stream), "localhost", std::move(requests));
                require(replies.size() == count, "TLS reply count");
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (lane == 'a' && i == 8)
                    {
                        require(replies[i].status == 500, "TLS failure escaped its stream");
                        continue;
                    }
                    require(
                        replies[i].status == 200 && replies[i].body == body(lane, static_cast<char>('A' + i)),
                        "crossed TLS body or corrupted frame tail"
                    );
                }
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(15s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto first = group.spawn(client('A'));
                    auto second = group.spawn(client('a'));
                    auto a = group.spawn(serve(co_await listener.accept()));
                    auto b = group.spawn(serve(co_await listener.accept()));
                    co_await std::move(first);
                    co_await std::move(second);
                    co_await std::move(a);
                    co_await std::move(b);
                }
            );
            io.stop();
        }
    );
}

TEST_CASE("HTTP/2 reads the next ready TLS record before dispatching short requests")
{
    // Each TLS write is delivered in one read. The following record is
    // queued without waiting for a socket or relying on TCP segmentation.
    struct record_pipe
    {
        pace::io_context& io;
        pace::channel<std::string>& input;
        pace::channel<std::string>& output;

        pace::io_context& context() const noexcept
        {
            return io;
        }

        void close() noexcept
        {
            input.close();
            output.close();
        }

        pace::task<void> shutdown_write()
        {
            output.close();
            co_return;
        }

        pace::task<void> write_all(std::span<const std::byte> bytes)
        {
            require(
                output.try_send(std::string(pace::as_string_view(bytes))) == pace::send_status::sent,
                "TLS pipe full"
            );
            co_return;
        }

        pace::task<std::size_t> read_some(std::span<std::byte> bytes)
        {
            const auto chunk = co_await input.receive();
            if (!chunk)
            {
                co_return 0;
            }
            require(chunk->size() <= bytes.size(), "TLS pipe read too small");
            std::ranges::copy(pace::as_bytes(*chunk), bytes.begin());
            co_return chunk->size();
        }
    };

    auto configs = tls_configs(certificates());
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::channel<std::string> incoming(io, 16);
            pace::channel<std::string> outgoing(io, 16);
            bool reset_called = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream peer(record_pipe{io, incoming, outgoing}, configs.server_config);
                            co_await peer.handshake();
                            co_await pace::http2::serve_connection(
                                std::move(peer),
                                [&](const pace::http::request& request)
                                {
                                    reset_called |= request.path() == "/b";
                                    return pace::http::text(std::string(request.path()));
                                }
                            );
                        }
                    );
                    pace::tls::stream client(
                        record_pipe{io, outgoing, incoming},
                        configs.client_config,
                        pace::tls::role::client
                    );
                    co_await client.handshake("localhost");
                    const auto warm = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0)
                                      + frame(1, 5, 1, "\x82\x87\x84\x41\x09localhost");
                    co_await client.write_all(pace::as_bytes(warm));
                    co_await expect_body(client, 1, "/");

                    const auto batch = indexed_get(3, "/a", true) + indexed_get(5, "/b", true);
                    const auto control =
                        frame(3, 0, 5, std::string(4, '\0')) + frame(4, 0, 0, std::string("\0\4\0\0\0\0", 6));
                    co_await client.write_all(pace::as_bytes(batch));
                    co_await client.write_all(pace::as_bytes(control));
                    const auto ack = co_await next_frame(client);
                    require(ack.type == 4 && ack.flags == 1, "next TLS record skipped");
                    const auto head = co_await next_frame(client);
                    require(head.type == 1 && head.id == 3 && !reset_called, "reset stream reached a handler");
                    // The peer lowered the initial window to zero. Even a ready
                    // response cannot supply DATA before the next WINDOW_UPDATE.
                    const auto ping = frame(6, 0, 0, "abcdefgh");
                    co_await client.write_all(pace::as_bytes(ping));
                    const auto pong = co_await next_frame(client);
                    require(pong.type == 6 && pong.flags == 1 && pong.payload == "abcdefgh", "DATA ignored SETTINGS");
                    const auto resume = frame(8, 0, 3, std::string("\0\0\0\2", 4));
                    co_await client.write_all(pace::as_bytes(resume));
                    co_await expect_body(client, 3, "/a");
                    co_await client.shutdown_write();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 TLS preserves cancellation after repeated handler and input wakes")
{
    const auto configs = tls_configs(certificates());
    bool timeout = false;
    bool shutdown = false;
    bool queued = false;
    bool passive = false;
    SUBCASE("cancel an idle TLS pump")
    {
    }
    SUBCASE("time out a low-memory TLS pump")
    {
        timeout = true;
    }
    SUBCASE("stop the owning context")
    {
        shutdown = true;
    }
    SUBCASE("shutdown wins over a passively expired token on a parked receive")
    {
        shutdown = true;
        passive = true;
    }
    SUBCASE("cancel after a drain notification has queued the pump")
    {
        queued = true;
    }
    SUBCASE("time out after a drain notification has queued the pump")
    {
        queued = true;
        timeout = true;
    }
    const auto profile = timeout ? pace::resource_profile::low_memory : pace::default_resource_profile();
    pace::io_context io(pace::io_backend::automatic, profile);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    pace::tls::stream client(io, configs.client_config);
    pace::http::drain_signal drain;
    pace::cancellation_source stop;
    std::error_code failure;
    bool finished = false;
    bool expired = false;
    auto serve = [&]() -> pace::task<void>
    {
        pace::tls::stream peer(co_await listener.accept(), configs.server_config);
        co_await peer.handshake();
        if (passive)
        {
            stop = pace::cancellation_source(pace::deadline::after(500ms));
        }
        auto work = pace::http2::serve_gateway_http2(
            std::move(peer),
            [&](pace::http::request request) -> pace::task<pace::http::response>
            {
                co_await io.yield();
                co_return pace::http::text(std::string(request.path()));
            },
            {},
            {},
            &drain
        );
        try
        {
            co_await pace::task_access::bind(std::move(work), stop.token());
        }
        catch (const std::system_error& error)
        {
            failure = error.code();
        }
        io.stop();
    };
    auto send = [&]() -> pace::task<void>
    {
        co_await client.connect(listener.local_endpoint(), "localhost");
        const auto warm =
            std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0) + frame(1, 5, 1, "\x82\x87\x84\x41\x09localhost");
        co_await client.write_all(pace::as_bytes(warm));
        co_await expect_body(client, 1, "/");
        for (unsigned first : {3U, 9U, 15U})
        {
            // Several handlers can finish before the pump runs again.
            const auto batch = indexed_get(first, "/a", true) + indexed_get(first + 2, "/b", true)
                               + indexed_get(first + 4, "/c", true);
            co_await client.write_all(pace::as_bytes(batch));
            const auto bodies = co_await three_replies(client, first);
            require(bodies == std::array<std::string, 3>{"/a", "/b", "/c"}, "lost TLS wake");
        }
        // Leave the peer open while the pump parks on its next receive.
        co_await io.sleep_for(5ms);
        if (passive)
        {
            // A deadline without request_timeout does not wake the waiter.
            const auto until = stop.token().expires().time();
            co_await io.sleep_for(until - pace::deadline::clock::now() + 1ms);
            require(stop.token().error() == std::errc::timed_out, "expected an expired token");
        }
        if (queued)
        {
            // The drain wake is synchronous. Cancel before the pump can run.
            drain.request();
        }
        finished = true;
        if (shutdown)
        {
            io.stop();
        }
        else
        {
            require(timeout ? stop.request_timeout() : stop.request_cancellation(), "unexpected cancellation");
        }
    };
    auto timer = io.call_after(
        5s,
        [&]
        {
            expired = true;
            io.stop();
        }
    );
    io.spawn(serve());
    io.spawn(send());
    io.run();
    require(finished && !expired, "TLS pump stalled");
    require(failure == (timeout ? std::errc::timed_out : std::errc::operation_canceled), "TLS pump reason");
}

TEST_CASE("HTTP/2 cancels a queued TLS response before writing its batch")
{
    auto configs = tls_configs(certificates());
    bool parked = false;
    bool batched = false;
    unsigned dispatched = 0;
    SUBCASE("asynchronous handler")
    {
    }
    SUBCASE("small synchronous response after the writer has parked")
    {
        parked = true;
    }
    SUBCASE("short responses sharing one TLS batch")
    {
        batched = true;
        parked = true;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            pace::cancellation_source stop;
            auto cancel = [&]() -> pace::task<void>
            {
                stop.request_cancellation();
                co_return;
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<bool>
                        {
                            pace::tls::stream peer(co_await listener.accept(), configs.server_config);
                            co_await peer.handshake();
                            pace::http::handler handler = [&](pace::http::request) -> pace::task<pace::http::response>
                            {
                                io.spawn(cancel());
                                co_return pace::http::response{.body = "cancelled response"};
                            };
                            if (parked)
                            {
                                handler = [&](const pace::http::request& request)
                                {
                                    if (request.path() == "/" && request.headers.get("x-cancel").empty())
                                    {
                                        return pace::http::text("warm");
                                    }
                                    // The pump queues this reply synchronously. Posts
                                    // run before it resumes from the shared yield.
                                    if (++dispatched == 1)
                                    {
                                        io.post([stop] { stop.request_cancellation(); });
                                    }
                                    return pace::http::text("cancelled response");
                                };
                            }
                            auto work = pace::http2::serve_connection(std::move(peer), std::move(handler));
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
                    pace::tls::stream client(io, configs.client_config);
                    co_await client.connect(listener.local_endpoint(), "localhost");
                    const auto setup = std::string(preface) + frame(4, 0, 0);
                    co_await client.write_all(pace::as_bytes(setup));
                    require((co_await next_frame(client)).type == 4, "expected server SETTINGS");
                    auto request = basic_request;
                    request[1] = static_cast<char>(0x87); // Indexed :scheme = https.
                    if (batched)
                    {
                        request[3] = '\x41'; // Index :authority for the following GETs.
                    }
                    const auto input = frame(4, 1, 0) + frame(1, 5, 1, request);
                    co_await client.write_all(pace::as_bytes(input));
                    if (parked)
                    {
                        co_await expect_body(client, 1, "warm");
                        const auto second = batched ? indexed_get(3, "/a", true) + indexed_get(5, "/b", true)
                                                    : frame(1, 5, 3, request + literal("x-cancel", "yes"));
                        co_await client.write_all(pace::as_bytes(second));
                    }
                    require(co_await std::move(server), "expected server cancellation");
                    std::string wire;
                    std::array<char, 512> bytes{};
                    try
                    {
                        while (const auto n = co_await client.read_some(pace::as_writable_bytes(bytes)))
                        {
                            wire.append(bytes.data(), n);
                        }
                    }
                    catch (const std::system_error&)
                    {
                        // The cancelled server can tear down TLS without close_notify.
                    }
                    if (batched)
                    {
                        require(dispatched == 2, "cancellation did not cover both queued replies");
                    }
                    require(wire.find("cancelled response") == wire.npos, "cancelled DATA reached the peer");
                }
            );
        }
    );
}
#endif

TEST_CASE("HTTP/2 GOAWAY prevents unsent streams from opening and close cancels accepted work")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto& io = pace::this_context();
            pace::channel<bool> first_sent(io, 1), send_goaway(io, 1);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto peer = co_await listener.accept();
                            (void)co_await read_exact(peer, preface.size());
                            const auto setup = frame(4, 0, 0, std::string("\0\x03\0\0\0\x01", 6)) + frame(4, 1, 0);
                            co_await peer.write_all(pace::as_bytes(setup));
                            // The client may send HEADERS before receiving our SETTINGS.
                            // Wait for its ACK before queuing a second request behind the limit.
                            bool opened = false;
                            bool acknowledged = false;
                            while (!opened || !acknowledged)
                            {
                                const auto incoming = co_await next_frame(peer);
                                if (incoming.type == 1)
                                {
                                    require(incoming.id == 1, "wrong first request");
                                    opened = true;
                                }
                                if (incoming.type == 4 && (incoming.flags & 1U))
                                {
                                    acknowledged = true;
                                }
                            }
                            (void)first_sent.try_send(true);
                            (void)co_await send_goaway.receive();
                            const auto goaway = frame(7, 0, 0, std::string("\x7f\xff\xff\xff\0\0\0\0", 8));
                            co_await peer.write_all(pace::as_bytes(goaway));
                            std::array<std::byte, 4096> bytes{};
                            while (co_await peer.read_some(bytes))
                            {
                                // The accepted stream is kept open until the client closes.
                            }
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    const auto cancelled = [&]() -> pace::task<bool>
                    {
                        try
                        {
                            (void)co_await connection.request(pace::http::request{.method = "GET", .target = "/"});
                        }
                        catch (const pace::http::protocol_error&)
                        {
                            co_return true;
                        }
                        catch (const std::system_error& error)
                        {
                            co_return error.code() == std::errc::operation_canceled;
                        }
                        co_return false;
                    };
                    auto first = group.spawn(cancelled());
                    (void)co_await first_sent.receive();
                    auto second = group.spawn(cancelled());
                    // Give the second call a turn to enqueue behind the acknowledged limit.
                    co_await io.yield();
                    (void)send_goaway.try_send(true);
                    require(co_await std::move(second), "unopened request survived GOAWAY");
                    require(!connection.is_open(), "GOAWAY did not retire the connection");
                    connection.close();
                    require(co_await std::move(first), "close after GOAWAY did not cancel the accepted stream");
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 keeps repeated fields ordered across short and long field sections")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handler = [](const pace::http::request& request)
            {
                require(request.header("host") == "localhost", "missing request authority");
                std::string joined;
                for (const auto value : request.headers.get_all("x-entry"))
                {
                    joined.append(value).push_back('\n');
                }
                return pace::http::text(std::move(joined));
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler)
                            );
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    constexpr std::array counts{0, 1, 3, 5, 10, 18, 4, 0, 1};
                    for (const int count : counts)
                    {
                        auto request = pace::http::request{.method = "GET", .target = "/list"};
                        std::string expected;
                        for (int i = 0; i < count; ++i)
                        {
                            const auto entry = "variable-length-field-" + std::to_string(i);
                            request.headers.push_back({"x-entry", entry});
                            expected.append(entry).push_back('\n');
                        }
                        const auto response = co_await connection.request(std::move(request));
                        require(
                            response.status == 200 && response.body == expected,
                            "field order or count changed between streams"
                        );
                    }
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 combines Cookie fields and preserves never-indexed fields on both hops")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handler = [](pace::http::request request)
            {
                require(request.header("cookie") == "a=1; b=2", "cookie crumbs were not combined");
                const auto* field = request.headers.find("x-private");
                require(field != request.headers.end() && field->never_index, "request lost never-indexed flag");
                auto response = pace::http::text("ok");
                response.headers.push_back(*field);
                return response;
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler)
                            );
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    auto request = pace::http::request{.method = "GET", .target = "/"};
                    request.headers = {{"cookie", "a=1"}, {"x-private", "secret", true}, {"cookie", "b=2"}};
                    const auto response = co_await connection.request(std::move(request));
                    const auto* forwarded = response.headers.find("x-private");
                    require(
                        response.status == 200 && forwarded != response.headers.end() && forwarded->never_index
                            && forwarded->value == "secret",
                        "response lost never-indexed flag"
                    );
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 refills alternating field sections without leaking fields across streams")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            std::vector<pace::http::request> saved;
            const auto handler = [&](const pace::http::request& incoming)
            {
                saved.push_back(incoming);
                return pace::http::text("ok");
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler)
                            );
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    for (int i = 0; i < 12; ++i)
                    {
                        pace::http::request next{.method = "GET", .target = "/v/" + std::to_string(i)};
                        if (i % 3 != 0)
                        {
                            next.headers.push_back({"x-tag", std::string(40 + i, 'v')});
                        }
                        if (i % 3 == 2)
                        {
                            next.headers.push_back({"x-note", "extra"});
                        }
                        const auto reply = co_await connection.request(std::move(next));
                        require(reply.status == 200, "alternating header request failed");
                    }
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
            REQUIRE(saved.size() == 12);
            for (std::size_t i = 0; i < saved.size(); ++i)
            {
                const auto& incoming = saved[i];
                CHECK(incoming.target == "/v/" + std::to_string(i));
                CHECK(incoming.header("host") == "localhost");
                CHECK(incoming.headers.contains("x-note") == (i % 3 == 2));
                CHECK(incoming.headers.contains("x-tag") == (i % 3 != 0));
                if (i % 3 != 0)
                {
                    CHECK(incoming.header("x-tag") == std::string(40 + i, 'v'));
                }
            }
        }
    );
}

TEST_CASE("HTTP/2 streams event bodies larger than the buffered-body limit")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get(
                "/events",
                [](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({.content_type = "text/event-stream"});
                    for (unsigned i = 0; i < 32; ++i)
                    {
                        co_await writer.write("data: event\n\n");
                    }
                }
            );
            const pace::http2::limits bounds{.max_body_bytes = 64};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                routes,
                                {.bounds = bounds}
                            );
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost",
                        bounds
                    );
                    std::string events;
                    pace::http::request_stream response;
                    response.receive = [&](const pace::http::response& head,
                                           pace::http::body_reader& reader) -> pace::task<void>
                    {
                        require(head.content_type == "text/event-stream", "event response content type");
                        for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
                        {
                            events += chunk;
                        }
                    };
                    auto request = pace::http::request{.method = "GET", .target = "/events"};
                    const auto reply = co_await connection.request(std::move(request), std::move(response));
                    require(
                        reply.status == 200 && events.size() == 32 * 13 && events.ends_with("data: event\n\n"),
                        "event stream exceeded the buffered-body limit"
                    );
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 graceful close drains a streaming response that ends with DATA")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto peer = co_await listener.accept();
                            (void)co_await read_exact(peer, preface.size());
                            co_await peer.write_all(pace::as_bytes(frame(4, 0, 0) + frame(4, 1, 0)));
                            for (;;)
                            {
                                const auto incoming = co_await next_frame(peer);
                                if (incoming.id == 1 && (incoming.flags & 1) != 0)
                                {
                                    break;
                                }
                            }
                            const auto reply = frame(1, 4, 1, std::string("\x88", 1)) + frame(0, 1, 1, "last chunk");
                            co_await peer.write_all(pace::as_bytes(reply));
                            while ((co_await next_frame(peer)).type != 7)
                            {
                            }
                            co_await peer.close_gracefully();
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    std::string body;
                    pace::http::request_stream stream;
                    stream.receive = [&](const pace::http::response&,
                                         pace::http::body_reader& reader) -> pace::task<void>
                    {
                        for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
                        {
                            body += chunk;
                        }
                    };
                    auto request = pace::http::request{.method = "GET", .target = "/"};
                    const auto reply = co_await connection.request(std::move(request), std::move(stream));
                    require(reply.status == 200 && body == "last chunk", "lost the final DATA");
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/2 server finishes after a TLS peer resets TCP following graceful GOAWAY")
{
    pace::run(
        []() -> pace::task<void>
        {
            const auto certs = pace::test::certificates();
            pace::tls::config server_config, trust;
            pace::tls::use_certificate_chain(
                server_config,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            server_config.alpn = {"h2"};
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            trust.alpn = {"h2"};
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream secure(co_await listener.accept(), server_config);
                            co_await secure.handshake();
                            co_await pace::http2::serve_connection(std::move(secure), echo);
                        }
                    );
                    auto tcp = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto handle = tcp.native_handle();
                    pace::tls::stream secure(std::move(tcp), trust, pace::tls::role::client);
                    co_await secure.handshake("localhost");
                    const auto request =
                        std::string(preface) + frame(4, 0, 0)
                        + frame(1, 5, 1, std::string("\x82\x87\x84", 3) + literal(":authority", "localhost"));
                    co_await secure.write_all(pace::as_bytes(request));
                    std::string body;
                    for (;;)
                    {
                        const auto incoming = co_await next_frame(secure);
                        if (incoming.type == 4 && incoming.flags == 0)
                        {
                            co_await secure.write_all(pace::as_bytes(frame(4, 1, 0)));
                        }
                        if (incoming.type == 0 && incoming.id == 1)
                        {
                            body += incoming.payload;
                            if ((incoming.flags & 1) != 0)
                            {
                                break;
                            }
                        }
                    }
                    require(body == "ok", "response before GOAWAY");
                    co_await secure.write_all(pace::as_bytes(frame(7, 0, 0, std::string(8, '\0'))));
                    std::array<std::byte, 64> bytes{};
                    // The close alert confirms the server processed GOAWAY before we reset TCP.
                    require(co_await secure.read_some(bytes) == 0, "server did not send close_notify after GOAWAY");
                    reset_on_close(handle);
                    secure.close();
                    co_await std::move(server);
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP1) && defined(PACE_HAS_TLS)
TEST_CASE("HTTPS HTTP/2 upgrades honor a raised buffered body limit")
{
    bool pooled = false;
    SUBCASE("one-shot")
    {
    }
#ifdef PACE_HAS_HTTP_CLIENT
    SUBCASE("pool")
    {
        pooled = true;
    }
#endif
    pace::run(
        [pooled]() -> pace::task<void>
        {
            const tls_configs tls(pace::test::certificates());
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
            const std::string expected(10 * mib, 'x');
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::tls::stream peer(co_await listener.accept(), tls.server_config);
                            co_await peer.handshake();
                            require(peer.selected_protocol() == "h2", "HTTPS fetch did not negotiate HTTP/2");
                            const auto handler = [&](pace::http::request) { return pace::http::text(expected); };
                            const pace::http2::limits bounds{.max_body_bytes = 32 * mib};
                            co_await pace::http2::serve_connection(
                                std::move(peer),
                                pace::http::make_handler(handler),
                                {.bounds = bounds}
                            );
                        }
                    );
                    if (pooled)
                    {
#ifdef PACE_HAS_HTTP_CLIENT
                        const auto make_client = []
                        {
                            pace::http::pool_options options;
                            options.tls.emplace();
                            pace::tls::load_verify_file(*options.tls, (pace::test::certificates() / "ca.pem").string());
                            options.h2.max_body_bytes = 32 * mib;
                            return pace::http::client(pace::this_context(), std::move(options));
                        };
                        auto client = make_client();
                        const auto reply = co_await client.get(url);
                        require(reply.status == 200 && reply.body == expected, "incomplete pooled HTTPS body");
#endif
                    }
                    else
                    {
                        const pace::http1::limits bounds{.max_body_bytes = 32 * mib};
                        const auto reply =
                            co_await pace::http1::async_get(pace::this_context(), tls.client_config, url, bounds);
                        require(reply.status == 200 && reply.body == expected, "incomplete one-shot HTTPS body");
                    }
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("one-shot HTTPS HTTP/2 upgrade carries over trailer limits and close options")
{
    for (auto mode : {0, 1, 2})
    {
        CAPTURE(mode);
        pace::run(
            [mode]() -> pace::task<void>
            {
                const auto certs = pace::test::certificates();
                pace::tls::config tls, trust;
                pace::tls::use_certificate_chain(
                    tls,
                    (certs / "localhost.pem").string(),
                    (certs / "localhost-key.pem").string()
                );
                tls.alpn = {"h2"};
                pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
                auto listener = pace::tcp::listen({"127.0.0.1", 0});
                const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
                pace::channel<bool> finished(pace::this_context(), 1);
                std::chrono::steady_clock::time_point goaway_received;
                co_await pace::with_task_group(
                    {.deadline = pace::deadline::after(3s)},
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto server = group.spawn(
                            [&]() -> pace::task<void>
                            {
                                auto tcp = co_await listener.accept();
                                tcp.set_no_delay();
                                pace::tls::stream peer(std::move(tcp), tls);
                                co_await peer.handshake();
                                (void)co_await read_exact(peer, preface.size());
                                const auto client_settings = co_await next_frame(peer);
                                require(client_settings.type == 4 && client_settings.flags == 0, "client SETTINGS");
                                const auto settings = frame(4, 0, 0) + frame(4, 1, 0);
                                co_await peer.write_all(pace::as_bytes(settings));
                                bool settings_acked = false;
                                bool request_received = false;
                                while (!settings_acked || !request_received)
                                {
                                    const auto incoming = co_await next_frame(peer);
                                    settings_acked |= incoming.type == 4 && incoming.flags == 1;
                                    request_received |= incoming.type == 1 && incoming.id == 1;
                                }
                                const auto reply =
                                    frame(1, 4, 1, std::string("\x88", 1)) + frame(1, 5, 1, literal("x-end", "yes"));
                                co_await peer.write_all(pace::as_bytes(reply));
                                if (mode != 0)
                                {
                                    while ((co_await next_frame(peer)).type != 7)
                                    {
                                    }
                                    // GOAWAY marks the end of HTTP/2 I/O. Keep the TLS peer open without replying
                                    // to close_notify until the client has returned.
                                    goaway_received = std::chrono::steady_clock::now();
                                    std::array<std::byte, 1> input{};
                                    require(
                                        co_await peer.read_some(input) == 0,
                                        "upgraded client omitted close_notify"
                                    );
                                }
                                (void)co_await finished.receive();
                            }
                        );
                        pace::http1::limits bounds;
                        if (mode == 0)
                        {
                            bounds.max_trailer_fields = 0;
                        }
                        const pace::http1::client_options options{
                            .close_policy = mode == 2 ? pace::http1::client_close_policy::graceful
                                                      : pace::http1::client_close_policy::no_wait,
                            .close_linger = 300ms
                        };
                        bool rejected = false;
                        try
                        {
                            const auto response =
                                co_await pace::http1::async_get(pace::this_context(), trust, url, bounds, options);
                            require(response.trailers.get("x-end") == "yes", "missing upgrade trailer");
                        }
                        catch (const pace::http::protocol_error&)
                        {
                            rejected = true;
                        }
                        const auto client_finished = std::chrono::steady_clock::now();
                        (void)finished.try_send(true);
                        co_await std::move(server);
                        require(rejected == (mode == 0), "upgrade lost caller trailer limit");
                        if (mode == 2)
                        {
                            require(client_finished >= goaway_received + 270ms, "upgrade lost graceful close timeout");
                        }
                        else if (mode == 1)
                        {
                            require(client_finished < goaway_received + 100ms, "no-wait upgrade waited for peer close");
                        }
                    }
                );
            }
        );
    }
}
#endif

TEST_CASE("HTTP/2 keeps the active stream and idle priority count within the advertised limit")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const pace::http2::limits bounds{.max_concurrent_streams = 2};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            try
                            {
                                co_await pace::http2::serve_connection(
                                    co_await listener.accept(),
                                    echo,
                                    {.bounds = bounds}
                                );
                            }
                            catch (const pace::http::protocol_error&)
                            {
                                // The wire response below is what the peer observes.
                            }
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto setup = std::string(preface) + frame(4, 0, 0, std::string("\0\x09\0\0\0\x01", 6));
                    co_await peer.write_all(pace::as_bytes(setup));
                    const auto settings = co_await next_frame(peer);
                    require(settings.type == 4, "no initial settings");
                    const auto priority = [](char id) { return frame(16, 0, 0, std::string({0, 0, 0, id}) + "u=3"); };
                    auto bytes = frame(4, 1, 0) + priority(5) + priority(7) + frame(1, 4, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await read_reset(peer, 1, 7);
                    bytes = frame(1, 4, 5, basic_request) + priority(9);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    while (true)
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 7)
                        {
                            require(reply.payload.size() >= 8 && reply.payload[7] == 1, "priority GOAWAY code");
                            break;
                        }
                    }
                    co_await peer.close_gracefully();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 a parked h2c reader delivers a completed response across reset and GOAWAY")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::channel<bool> first(listener.context(), 1);
            pace::channel<bool> second(listener.context(), 1);
            unsigned started = 0;
            const auto handler = [&](const pace::http::request&) -> pace::task<pace::http::response>
            {
                auto& release = ++started == 1 ? first : second;
                (void)co_await release.receive();
                co_return pace::http::text("ready");
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler),
                                {.bounds = {.max_requests_per_connection = 2}}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    // The third request exceeds the quota and triggers GOAWAY.
                    const auto requests = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0)
                                          + frame(1, 5, 1, basic_request) + frame(1, 5, 3, basic_request)
                                          + frame(1, 5, 5, basic_request);
                    co_await peer.write_all(pace::as_bytes(requests));
                    auto control = co_await next_frame(peer);
                    while (control.type != 7)
                    {
                        control = co_await next_frame(peer);
                    }
                    // A PING round trip ensures the server has consumed RST_STREAM
                    // and is waiting for input when the surviving handler finishes.
                    const auto reset = frame(3, 0, 1, std::string("\0\0\0\x08", 4)) + frame(6, 0, 0, "abcdefgh");
                    co_await peer.write_all(pace::as_bytes(reset));
                    do
                    {
                        control = co_await next_frame(peer);
                    } while (control.type != 6);
                    require(control.flags == 1 && control.payload == "abcdefgh", "missing PING acknowledgement");
                    require(started == 2, "both handlers must have run");
                    first.close();
                    second.close();
                    std::string body;
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 0 || reply.type == 1)
                        {
                            require(reply.id == 3, "reset stream received a response");
                            if (reply.type == 0)
                            {
                                body += reply.payload;
                            }
                            if (reply.flags & 1U)
                            {
                                break;
                            }
                        }
                    }
                    require(body == "ready", "reader missed the handler wakeup");
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 drains accepted requests and refuses a burst beyond its quota")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const pace::http2::limits bounds{.max_requests_per_connection = 2};
            unsigned calls = 0;
            const auto handler = [&](pace::http::request request)
            {
                ++calls;
                return pace::http::text(request.trailers.get("x-end") == "yes" ? "trailer" : "ok");
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::http::make_handler(handler),
                                {.bounds = bounds}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto bytes = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0)
                                       + frame(1, 4, 1, basic_request) + frame(1, 5, 3, basic_request)
                                       + frame(1, 5, 5, basic_request + literal("x-end", "yes", '\x40'))
                                       + frame(1, 5, 7, basic_request) + frame(1, 5, 1, "\xbe");
                    co_await peer.write_all(pace::as_bytes(bytes));
                    std::array<std::string, 2> bodies;
                    std::array<bool, 2> ended{}, refused{};
                    bool final_goaway = false;
                    while (!final_goaway || !ended[0] || !ended[1] || !refused[0] || !refused[1])
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 7)
                        {
                            require(
                                reply.payload.size() >= 8 && reply.payload.substr(4, 4) == std::string(4, '\0'),
                                "request quota sent a connection error"
                            );
                            const bool final = reply.payload.compare(0, 4, "\0\0\0\x03", 4) == 0;
                            require(
                                final || reply.payload.compare(0, 4, "\x7f\xff\xff\xff", 4) == 0,
                                "quota GOAWAY used an incorrect last stream ID"
                            );
                            final_goaway |= final;
                        }
                        else if (reply.type == 3)
                        {
                            require(
                                (reply.id == 5 || reply.id == 7) && reply.payload == std::string("\0\0\0\x07", 4),
                                "request quota reset the wrong stream or used the wrong code"
                            );
                            refused[(reply.id - 5) / 2] = true;
                        }
                        else if (reply.type == 0 || reply.type == 1)
                        {
                            require(reply.id == 1 || reply.id == 3, "refused request got a response");
                            const auto index = (reply.id - 1) / 2;
                            if (reply.type == 0)
                            {
                                bodies[index] += reply.payload;
                            }
                            ended[index] = (reply.flags & 1U) != 0;
                        }
                    }
                    require(
                        bodies[0] == "trailer" && bodies[1] == "ok" && calls == 2,
                        "accepted requests did not finish or refused requests reached the handler"
                    );
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 bounds continued requests after the connection request quota")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const pace::http2::limits bounds{.max_requests_per_connection = 1, .max_resets_per_window = 2};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            try
                            {
                                co_await pace::http2::serve_connection(
                                    co_await listener.accept(),
                                    echo,
                                    {.bounds = bounds}
                                );
                            }
                            catch (const pace::http::protocol_error&)
                            {
                                co_return;
                            }
                            throw std::runtime_error("request quota did not close the connection");
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto setup = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0)
                                       + frame(1, 4, 1, basic_request) + frame(1, 5, 3, basic_request);
                    co_await peer.write_all(pace::as_bytes(setup));
                    bool refused = false, goaway = false;
                    while (!refused || !goaway)
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 3)
                        {
                            require(
                                reply.id == 3 && reply.payload == std::string("\0\0\0\x07", 4),
                                "first quota refusal"
                            );
                            refused = true;
                        }
                        else if (reply.type == 7)
                        {
                            require(
                                reply.payload.size() >= 8 && reply.payload.substr(4, 4) == std::string(4, '\0'),
                                "first quota GOAWAY"
                            );
                            goaway = true;
                        }
                    }
                    co_await peer.write_all(pace::as_bytes(frame(1, 5, 5, basic_request)));
                    co_await read_reset(peer, 5, 7);
                    co_await peer.write_all(pace::as_bytes(frame(1, 5, 7, basic_request)));
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        if (reply.type == 7 && reply.payload.size() >= 8 && reply.payload[7] == 11)
                        {
                            break;
                        }
                    }
                    co_await peer.close_gracefully();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 rejects TE in a response and continues to serve other streams")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto peer = co_await listener.accept();
                            (void)co_await read_exact(peer, preface.size());
                            const auto setup = frame(4, 0, 0) + frame(4, 1, 0);
                            co_await peer.write_all(pace::as_bytes(setup));
                            for (const unsigned id : {1U, 3U})
                            {
                                for (;;)
                                {
                                    const auto incoming = co_await next_frame(peer);
                                    if (incoming.type == 1)
                                    {
                                        require(incoming.id == id, "unexpected request");
                                        break;
                                    }
                                }
                                auto fields = std::string("\x88", 1);
                                if (id == 1)
                                {
                                    fields += literal("te", "trailers");
                                }
                                co_await peer.write_all(pace::as_bytes(frame(1, 5, id, fields)));
                                if (id == 1)
                                {
                                    co_await read_reset(peer, id);
                                }
                            }
                            co_await peer.close_gracefully();
                        }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    const pace::http::request request{.method = "GET", .target = "/"};
                    bool rejected = false;
                    try
                    {
                        (void)co_await connection.request(request);
                    }
                    catch (const pace::http::protocol_error&)
                    {
                        rejected = true;
                    }
                    require(rejected, "response with TE was accepted");
                    const auto response = co_await connection.request(request);
                    require(response.status == 200, "invalid response closed other streams");
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 CONNECT requires a destination port and signals tunnel transport failure with CONNECT_ERROR")
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            http::router routes;
            routes.get("/", [] { return http::response{.body = "ok"}; });
            channel<bool> reset_seen(io, 1);
            routes.add(
                "CONNECT",
                "/",
                [&](http::request req, http::body_reader&, http::body_writer& writer) -> task<void>
                {
                    auto tunnel = co_await writer.accept_tunnel();
                    std::array<std::byte, 1> byte{};
                    if (req.target == "peer.example:80")
                    {
                        try
                        {
                            (void)co_await tunnel.read_some(byte);
                        }
                        catch (const std::system_error& error)
                        {
                            (void)reset_seen.try_send(error.code() == std::errc::connection_reset);
                        }
                        co_return;
                    }
                    (void)co_await tunnel.read_some(byte);
                    throw std::system_error(std::make_error_code(std::errc::broken_pipe));
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(listener, routes));
                    auto peer = co_await tcp::connect(listener.local_endpoint());
                    const auto connect = literal(":method", "CONNECT");
                    const auto setup = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0);
                    co_await write(peer, setup + frame(1, 4, 1, connect + literal(":authority", "host.example")));
                    co_await read_reset(peer, 1);
                    co_await write(peer, frame(1, 4, 3, literal(":authority", "host.example:80") + connect));
                    while ((co_await next_frame(peer)).id != 3)
                    {
                    }
                    co_await write(peer, frame(0, 0, 3, "x"));
                    co_await read_reset(peer, 3, '\x0a');
                    co_await write(peer, frame(1, 4, 5, connect + literal(":authority", "peer.example:80")));
                    while ((co_await next_frame(peer)).id != 5)
                    {
                    }
                    co_await write(peer, frame(3, 0, 5, std::string(4, '\0')));
                    require(
                        (co_await reset_seen.receive()).value_or(false),
                        "server tunnel read reported cancellation"
                    );
                    co_await write(peer, frame(1, 5, 7, basic_request));
                    co_await expect_body(peer, 7, "ok");
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 resets a malformed request capsule with PROTOCOL_ERROR")
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            http::router routes;
            routes.add(
                "CONNECT",
                "/",
                [](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
                {
                    auto tunnel = co_await writer.accept_datagrams();
                    (void)co_await tunnel.receive();
                }
            );
            co_await with_task_group(
                {.deadline = deadline::after(3s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http2::serve(listener, routes); });
                    auto peer = co_await tcp::connect(listener.local_endpoint());
                    const auto connect = literal(":method", "CONNECT") + literal(":scheme", "http")
                                         + literal(":path", "/") + literal(":authority", "host.example")
                                         + literal(":protocol", "connect-udp");
                    const auto setup = std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0);
                    co_await write(peer, setup + frame(1, 4, 1, connect));
                    while ((co_await next_frame(peer)).id != 1)
                    {
                    }
                    co_await write(peer, frame(0, 1, 1, std::string("\0\x02x", 3)));
                    co_await read_reset(peer, 1);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 client tunnel reads and writes report a peer reset")
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            channel<bool> tunnel_opened(io, 1);
            const auto serve = [&]() -> task<void>
            {
                auto socket = co_await listener.accept();
                (void)co_await pace::read_exact(socket, preface.size());
                co_await write(socket, frame(4, 0, 0) + frame(4, 1, 0));
                while ((co_await next_frame(socket)).type != 1)
                {
                }
                co_await write(socket, frame(1, 4, 1, "\x88"));
                (void)co_await tunnel_opened.receive();
                co_await write(socket, frame(3, 0, 1, std::string({0, 0, 0, '\x08'})));
                while ((co_await next_frame(socket)).type != 7)
                {
                }
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(serve());
                    http2::connection client(co_await tcp::connect(listener.local_endpoint()), "host.example:80");
                    auto tunnel = co_await client.open_tunnel({.method = "CONNECT", .target = {}, .body = {}});
                    (void)tunnel_opened.try_send(true);
                    std::array<std::byte, 1> byte{};
                    bool reset = false;
                    try
                    {
                        (void)co_await tunnel.read_some(byte);
                    }
                    catch (const std::system_error& error)
                    {
                        reset = error.code() == std::errc::connection_reset;
                    }
                    require(reset, "client tunnel read reported cancellation");
                    reset = false;
                    try
                    {
                        co_await tunnel.write_all(byte);
                    }
                    catch (const std::system_error& error)
                    {
                        reset = error.code() == std::errc::connection_reset;
                    }
                    require(reset, "client tunnel write reported cancellation");
                    co_await client.close_gracefully();
                }
            );
        }
    );
}

TEST_CASE("established HTTP/2 tunnels can exceed the streamed body limit in both directions")
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            const auto data = payload();
            http::router routes;
            routes.add(
                "CONNECT",
                "/",
                [&](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
                {
                    auto tunnel = co_await writer.accept_tunnel();
                    const auto received = co_await pace::read_exact(tunnel, data.size());
                    require(pace::as_string_view(received) == data, "large tunnel upload");
                    co_await write(tunnel, received);
                    co_await tunnel.shutdown_write();
                }
            );
            const http2::limits bounds{.max_streamed_body_bytes = 8};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(listener, routes, {.bounds = bounds}));
                    http2::connection client(
                        co_await tcp::connect(listener.local_endpoint()),
                        "host.example:80",
                        bounds
                    );
                    auto tunnel = co_await client.open_tunnel({.method = "CONNECT", .target = {}, .body = {}});
                    co_await write(tunnel, data);
                    co_await tunnel.shutdown_write();
                    require(
                        pace::as_string_view(co_await pace::read_exact(tunnel, data.size())) == data,
                        "large tunnel download"
                    );
                    co_await client.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 CONNECT reports the authority form and refuses an owned tunnel")
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            http::router routes;
            routes.add(
                "CONNECT",
                "/",
                [&](http::request req, http::body_reader&, http::body_writer& writer) -> task<void>
                {
                    require(
                        req.form == http::target_form::authority && req.target == "host.example:80"
                            && req.target_scheme.empty() && req.target_authority.empty(),
                        "HTTP/2 CONNECT target form"
                    );
                    bool refused = false;
                    try
                    {
                        (void)co_await writer.accept_tunnel({}, http::tunnel_ownership::owned);
                    }
                    catch (const std::logic_error&)
                    {
                        refused = true;
                    }
                    require(refused, "HTTP/2 handed a stream to an owned tunnel");
                    auto tunnel = co_await writer.accept_tunnel({}, http::tunnel_ownership::borrowed);
                    const auto bytes = co_await pace::read_exact(tunnel, 4);
                    co_await write(tunnel, bytes);
                    co_await tunnel.shutdown_write();
                }
            );
            routes.get(
                "/",
                [](http::request req) { return http::text(req.form == http::target_form::origin ? "origin" : "?"); }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http2::serve(listener, routes));
                    http2::connection client(co_await tcp::connect(listener.local_endpoint()), "host.example:80");
                    require(
                        (co_await client.request({.method = "GET", .target = "/", .body = {}})).body == "origin",
                        "HTTP/2 origin form"
                    );
                    auto tunnel = co_await client.open_tunnel({.method = "CONNECT", .target = {}, .body = {}});
                    co_await write(tunnel, "ping");
                    co_await tunnel.shutdown_write();
                    require(
                        pace::as_string_view(co_await pace::read_exact(tunnel, 4)) == "ping",
                        "borrowed HTTP/2 tunnel"
                    );
                    co_await client.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 resets unlink queued streams and preserve request completion order")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::channel<bool> started(listener.context(), 1);
            pace::channel<bool> release(listener.context(), 1);
            pace::http::router routes;
            routes.get(
                "/",
                [&](pace::http::request) -> pace::task<pace::http::response>
                {
                    (void)started.try_send(true);
                    (void)co_await release.receive();
                    co_return pace::http::text("ok");
                }
            );
            routes.post(
                "/",
                [](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
                { co_await writer.start({.status = 204}); }
            );
            routes.get("/one", [](const pace::http::request& req) { return pace::http::text("A" + req.target); });
            routes.get("/two", [](const pace::http::request& req) { return pace::http::text("B" + req.target); });
            routes.post("/two", [](const pace::http::request&) { return pace::http::text("post"); });
            pace::http2::limits bounds;
            bounds.max_concurrent_streams = 6;
            bounds.max_concurrent_handlers = 1;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                routes,
                                {.bounds = bounds}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto first =
                        std::string(preface) + frame(4, 0, 0) + frame(4, 1, 0) + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(first));
                    (void)co_await started.receive();
                    // Stream 1 holds the only handler slot. 3 is a streaming
                    // upload, while 5 waits for END_STREAM before dispatch.
                    const auto post = std::string("\x83", 1) + basic_request.substr(1);
                    const auto cancel = std::string("\0\0\0\x08", 4);
                    // The same HPACK index (62) names different paths on
                    // streams 7 and 15 before either gets to run.
                    const auto get = std::string("\x82\x86", 2) + literal(":authority", "localhost");
                    const auto indexed = get + '\xbe';
                    const auto one = get + literal(":path", "/one?a", 0x40);
                    const auto two = get + literal(":path", "/two?b", 0x40);
                    const auto bytes = frame(1, 4, 3, post) + frame(1, 4, 5, one) + frame(1, 5, 7, indexed)
                                       + frame(1, 5, 9, basic_request) + frame(1, 5, 11, basic_request)
                                       + frame(3, 0, 3, std::string(4, '\0')) + frame(3, 0, 9, cancel)
                                       + frame(3, 0, 11, cancel) + frame(0, 1, 5) + frame(1, 5, 13, two)
                                       + frame(1, 5, 15, indexed) + frame(1, 5, 17, "\x83" + indexed.substr(1))
                                       + frame(6, 0, 0, "abcdefgh");
                    co_await peer.write_all(pace::as_bytes(bytes));
                    // Wait until all three freed slots have been reused, even
                    // the one reset with NO_ERROR before its handler started.
                    auto reply = co_await next_frame(peer);
                    while (reply.type != 6)
                    {
                        require(reply.id == 0 && reply.type != 7, "queued request refused or dispatched early");
                        reply = co_await next_frame(peer);
                    }
                    require(reply.flags == 1 && reply.payload == "abcdefgh", "missing PING acknowledgement");
                    release.close();
                    co_await expect_body(peer, 1, "ok");
                    co_await expect_body(peer, 7, "A/one?a");
                    co_await expect_body(peer, 5, "A/one?a");
                    co_await expect_body(peer, 13, "B/two?b");
                    co_await expect_body(peer, 15, "B/two?b");
                    co_await expect_body(peer, 17, "post");
                    co_await peer.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 request reset frees a buffered handler slot")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            pace::channel<bool> started(io, 1);
            bool cancelled = false;
            auto handler = [&](pace::http::request request) -> pace::task<pace::http::response>
            {
                if (request.target == "/cancel")
                {
                    (void)started.try_send(true);
                    try
                    {
                        co_await io.sleep_for(20s);
                    }
                    catch (const std::system_error& error)
                    {
                        cancelled = error.code() == std::errc::operation_canceled;
                        throw;
                    }
                }
                co_return pace::http::text("next");
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(4s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    pace::http2::limits bounds;
                    bounds.max_concurrent_handlers = 1;
                    (void)group.spawn(pace::http2::serve(listener, handler, {.bounds = bounds}));
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    pace::cancellation_source stop;
                    auto abandoned = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::http::request request{.method = "GET", .target = "/cancel"};
                            auto pending = client.request(std::move(request));
                            try
                            {
                                (void)co_await pace::task_access::bind(std::move(pending), stop.token());
                            }
                            catch (const std::system_error& error)
                            {
                                require(error.code() == std::errc::operation_canceled, "unexpected request failure");
                            }
                        }
                    );
                    (void)co_await started.receive();
                    stop.request_cancellation();
                    co_await std::move(abandoned);
                    pace::http::request request{.method = "GET", .target = "/"};
                    const auto reply = co_await client.request(std::move(request));
                    CHECK(reply.body == "next");
                    CHECK(cancelled);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 servers close idle connections and reset requests that do not arrive in time")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::make_handler([] { return pace::http::text("ok"); });
            bool idle_returned = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                handle,
                                {.idle_timeout = 100ms, .request_timeout = std::nullopt}
                            );
                            idle_returned = true;
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                handle,
                                {.idle_timeout = std::nullopt, .request_timeout = 100ms}
                            );
                        }
                    );
                    {
                        pace::http2::connection client(
                            co_await pace::tcp::connect(listener.local_endpoint()),
                            "localhost"
                        );
                        const auto first =
                            co_await client.request({.method = "GET", .target = "/", .version = {}, .body = {}});
                        require(first.body == "ok", "HTTP/2 request before the idle timeout");
                        for (unsigned i = 0; !idle_returned && i < 300; ++i)
                        {
                            co_await io.sleep_for(10ms);
                        }
                        require(idle_returned, "an idle HTTP/2 connection outlived idle_timeout");
                        client.close();
                    }
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    pace::channel<bool> never(io, 1);
                    bool reset = false;
                    try
                    {
                        (void)co_await client.request(
                            {.method = "POST", .target = "/", .version = {}, .body = {}},
                            {.upload = [&]() -> pace::task<std::string>
                             {
                                 (void)co_await never.receive();
                                 co_return std::string{};
                             },
                             .receive = [](const pace::http::response&, pace::http::body_reader&) -> pace::task<void>
                             { co_return; },
                             .content_length = {}}
                        );
                    }
                    catch (const pace::http::protocol_error&)
                    {
                        reset = true;
                    }
                    never.close();
                    require(reset, "an incomplete HTTP/2 request outlived request_timeout");
                    client.close();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 starts an upload deadline while an earlier response is waiting for credit")
{
    pace::run(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::make_handler([] { return pace::http::text("ok"); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                handle,
                                {.idle_timeout = 5s, .request_timeout = 100ms, .send_timeout = std::nullopt}
                            );
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    // A complete GET holds the connection busy without a request deadline.
                    const auto first = std::string(preface) + frame(4, 0, 0, std::string("\0\x04\0\0\0\0", 6))
                                       + frame(4, 1, 0) + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(first));
                    for (;;)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 3 && reply.type != 7, "complete request failed");
                        if (reply.type == 1 && reply.id == 1)
                        {
                            break;
                        }
                    }
                    const auto started = std::chrono::steady_clock::now();
                    co_await peer.write_all(pace::as_bytes(frame(1, 4, 3, basic_request)));
                    co_await read_reset(peer, 3, 8);
                    require(std::chrono::steady_clock::now() - started >= 100ms, "request reset before its deadline");
                    co_await peer.write_all(pace::as_bytes(frame(8, 0, 1, std::string("\0\0\0\x02", 4))));
                    co_await expect_body(peer, 1, "ok");
                    peer.close();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 buffered exchanges restart the connection idle interval")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                [] { return pace::http::text("ok"); },
                                {.idle_timeout = 250ms}
                            );
                        }
                    );
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    for (int i = 0; i < 8; ++i)
                    {
                        auto reply = co_await client.request({.method = "GET", .target = "/"});
                        REQUIRE(reply.body == "ok");
                        co_await io.sleep_for(50ms);
                    }
                    client.close();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 repeated response heads follow the handler's media type, length and status")
{
    bool shared = false;
    SUBCASE("owned bodies")
    {
    }
    SUBCASE("shared bodies")
    {
        shared = true;
    }
    pace::run(
        [shared](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto handler = [shared](const pace::http::request& request)
            {
                if (request.target == "/empty")
                {
                    return pace::http::response{.status = 204};
                }
                pace::http::response result{.content_type = std::string(request.header("accept"))};
                if (shared)
                {
                    result.shared_body = std::make_shared<const std::string>(request.target);
                }
                else
                {
                    result.body = request.target;
                }
                return result;
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), handler); }
                    );
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    for (const auto& [path, type] : std::vector<std::pair<std::string, std::string>>{
                             {"/a", "text/plain"},
                             {"/a", "text/plain"},
                             {"/a", "text/plain"},
                             {"/a", "text/html"},
                             {"/longer", "text/html"},
                             // Change the decimal width without changing other managed fields.
                             {"/" + std::string(8, 'a'), "text/html"},
                             {"/" + std::string(9, 'b'), "text/html"},
                             {"/" + std::string(98, 'c'), "text/html"},
                             {"/" + std::string(99, 'd'), "text/html"},
                             {"/" + std::string(9, 'e'), "text/html"},
                             {"/b", "text/html"},
                             // Interleave colliding lengths and change metadata on reuse.
                             {"/0123456789abcdef0123456789abcdef", "text/plain"},
                             {"/" + std::string(63, 'c'), "text/html"},
                             {"/b", "text/plain"},
                             {"/" + std::string(63, 'd'), "text/plain"},
                             {"/0123456789abcdef0123456789abcdef", "text/html"},
                             {"/a", "text/html"},
                             {"/longer", ""},
                             {"/empty", "text/html"},
                             {"/a", "text/plain"}
                         })
                    {
                        pace::http::request request{.method = "GET", .target = path, .headers = {{"accept", type}}};
                        const auto response = co_await client.request(std::move(request));
                        CHECK(response.header("date").size() == 29);
                        if (path == "/empty")
                        {
                            CHECK(response.status == 204);
                            CHECK(response.body.empty());
                            CHECK(response.content_type.empty());
                        }
                        else
                        {
                            CHECK(response.status == 200);
                            CHECK(response.body == path);
                            CHECK(response.content_type == type);
                            CHECK(response.header("content-length") == std::to_string(path.size()));
                            CHECK(std::ranges::distance(response.headers.get_all("content-length")) == 1);
                        }
                    }
                    client.close();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 rechecks the field budget when a buffered response length grows wider")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            bool rejected = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto handler = [](const pace::http::request& req)
                            {
                                return pace::http::response{
                                    .body = std::string(req.target == "/a" ? 9 : 10, 'x'),
                                    .content_type = "text/" + std::string(53, 'a')
                                };
                            };
                            // Status 42 + length 47 + Date 65 + type 102 fit exactly for a one-digit length.
                            pace::http2::server_options options;
                            options.bounds.max_header_bytes = 256;
                            try
                            {
                                co_await pace::http2::serve_connection(co_await listener.accept(), handler, options);
                            }
                            catch (const std::invalid_argument&)
                            {
                                rejected = true;
                            }
                        }
                    );
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    const auto first = co_await client.request({.method = "GET", .target = "/a"});
                    REQUIRE(first.status == 200);
                    CHECK(first.header("content-length") == "9");
                    // The peer can reset TCP or disconnect before the client shuts down its send side.
                    bool closed = false;
                    try
                    {
                        const auto response = co_await client.request({.method = "GET", .target = "/b"});
                        CHECK(response.status != 200);
                    }
                    catch (const pace::http::protocol_error&)
                    {
                        closed = true;
                    }
                    catch (const std::system_error& error)
                    {
#ifdef _WIN32
                        closed = error.code() == std::error_code(WSAECONNRESET, std::system_category());
#else
                        closed =
                            error.code() == std::errc::connection_reset || error.code() == std::errc::not_connected;
#endif
                        if (!closed)
                        {
                            throw;
                        }
                    }
                    client.close();
                    co_await std::move(server);
                    CHECK(rejected);
                    CHECK(closed);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 shared file metadata respects each connection's HPACK state and field limits")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto handler = [](const pace::http::request& request)
            {
                pace::http::response reply{.content_type = "text/plain"};
                const bool second = request.target.starts_with("/b");
                reply.shared_body = std::make_shared<const std::string>(second ? "bb" : "aa");
                reply.headers.push_back(
                    {second ? "eTaG" : "ETag", second ? "\"b\"" : "\"a\"", request.target.ends_with("private")}
                );
                reply.headers.push_back(
                    {"Vary", request.target == "/b-alt" ? "Accept-Encoding, Origin" : "Accept-Encoding"}
                );
                reply.headers.push_back({"Cache-Control", "max-age=90"});
                reply.headers.push_back({"Accept-Ranges", "bytes"});
                // The count and validators do not reveal a Date or Content-Type override.
                if (request.target == "/typed")
                {
                    reply.headers.push_back({"Content-Type", "application/json"});
                }
                else
                {
                    reply.headers.push_back(
                        {request.target == "/dated" ? "Date" : "Last-Modified", "Sun, 06 Nov 1994 08:49:37 GMT"}
                    );
                }
                return reply;
            };
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto serve = [&]() -> pace::task<void>
                    { co_await pace::http2::serve_connection(co_await listener.accept(), handler); };
                    auto first = group.spawn(serve);
                    pace::http2::connection a(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    auto check = [](pace::http2::connection& client, std::string path) -> pace::task<void>
                    {
                        const auto response = co_await client.request({.method = "GET", .target = path});
                        REQUIRE(response.status == 200);
                        CHECK(response.body == (path.starts_with("/b") ? "bb" : "aa"));
                        CHECK(response.header("etag") == (path.starts_with("/b") ? "\"b\"" : "\"a\""));
                        CHECK(
                            response.header("vary")
                            == (path == "/b-alt" ? "Accept-Encoding, Origin" : "Accept-Encoding")
                        );
                        CHECK(response.header("content-length") == "2");
                        CHECK_FALSE(response.header("date").empty());
                        CHECK(response.headers.contains("last-modified") == (path != "/dated" && path != "/typed"));
                        CHECK(response.content_type == (path == "/typed" ? "application/json" : "text/plain"));
                        if (path == "/dated")
                        {
                            CHECK(response.header("date") == "Sun, 06 Nov 1994 08:49:37 GMT");
                        }
                        const auto* tag = response.headers.find("etag");
                        REQUIRE(tag != response.headers.end());
                        CHECK(tag->never_index == (path.ends_with("private")));
                    };
                    for (int i = 0; i < 3; ++i)
                    {
                        co_await check(a, "/a");
                    }
                    auto second = group.spawn(serve);
                    pace::http2::connection b(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    co_await check(b, "/a");
                    co_await check(b, "/b");
                    // The same length and ETag do not imply identical Vary or indexing policy.
                    co_await check(b, "/b-alt");
                    co_await check(b, "/b-private");
                    co_await check(b, "/b");
                    co_await check(a, "/b");
                    co_await check(a, "/a");
                    co_await check(a, "/private");
                    co_await check(b, "/a");
                    co_await check(b, "/dated");
                    co_await check(b, "/a");
                    co_await check(b, "/typed");
                    co_await check(b, "/a");
                    co_await check(a, "/a");

                    bool rejected = false;
                    auto strict = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            pace::http2::server_options options;
                            options.bounds.max_header_fields = 6;
                            try
                            {
                                co_await pace::http2::serve_connection(co_await listener.accept(), handler, options);
                            }
                            catch (const std::invalid_argument&)
                            {
                                rejected = true;
                            }
                        }
                    );
                    pace::http2::connection c(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    // The peer can reset TCP or disconnect before the client shuts down its send side.
                    bool closed = false;
                    try
                    {
                        const auto response = co_await c.request({.method = "GET", .target = "/a"});
                        CHECK(response.status != 200);
                    }
                    catch (const pace::http::protocol_error&)
                    {
                        closed = true;
                    }
                    catch (const std::system_error& error)
                    {
#ifdef _WIN32
                        closed = error.code() == std::error_code(WSAECONNRESET, std::system_category());
#else
                        closed =
                            error.code() == std::errc::connection_reset || error.code() == std::errc::not_connected;
#endif
                        if (!closed)
                        {
                            throw;
                        }
                    }
                    c.close();
                    co_await std::move(strict);
                    CHECK(rejected);
                    CHECK(closed);
                    co_await check(b, "/a");
                    a.close();
                    b.close();
                    co_await std::move(first);
                    co_await std::move(second);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 repeated custom response fields preserve order, sensitivity and overrides")
{
    bool shared = false;
    SUBCASE("owned bodies")
    {
    }
    SUBCASE("shared bodies with file metadata")
    {
        shared = true;
    }
    pace::run(
        [shared](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto handler = [shared](const pace::http::request& req)
            {
                auto reply = pace::http::text("ok");
                if (shared)
                {
                    reply.shared_body = std::make_shared<const std::string>(std::exchange(reply.body, {}));
                    reply.headers.append("etag", req.target == "/reverse" ? "\"b\"" : "\"a\"");
                    reply.headers.append("cache-control", "public");
                    reply.headers.append("accept-ranges", "bytes");
                    reply.headers.append("vary", "Accept-Encoding");
                }
                const bool reversed = req.target == "/reverse";
                if (req.target != "/plain")
                {
                    reply.headers.push_back({"X-Test", reversed ? "b" : "a", req.target == "/private"});
                    reply.headers.append("x-test", reversed ? "a" : "b");
                }
                if (req.target == "/explicit")
                {
                    reply.headers.append("Content-Type", "application/example");
                    reply.headers.append("Date", "Mon, 10 Jan 2000 00:00:00 GMT");
                }
                if (req.target == "/date" || req.target == "/changed")
                {
                    reply.headers.append(
                        "Date",
                        req.target == "/date" ? "Mon, 10 Jan 2000 00:00:00 GMT" : "Tue, 11 Jan 2000 00:00:00 GMT"
                    );
                    if (req.target == "/changed")
                    {
                        reply.headers.append("date", "Wed, 12 Jan 2000 00:00:00 GMT");
                    }
                }
                if (req.target == "/sensitive")
                {
                    reply.headers.append("Set-Cookie", "session=1");
                }
                return reply;
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), handler); }
                    );
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    for (const std::string_view path :
                         {"/a",
                          "/a",
                          "/a",
                          "/private",
                          "/a",
                          "/reverse",
                          "/reverse",
                          "/explicit",
                          "/date",
                          "/date",
                          "/date",
                          "/changed",
                          "/date",
                          "/sensitive",
                          "/reverse",
                          "/plain",
                          "/a"})
                    {
                        auto reply = co_await client.request({.method = "GET", .target = std::string(path)});
                        REQUIRE(reply.status == 200);
                        CHECK(reply.body == "ok");
                        if (shared)
                        {
                            CHECK(reply.header("etag") == (path == "/reverse" ? "\"b\"" : "\"a\""));
                            CHECK(reply.header("vary") == "Accept-Encoding");
                        }
                        std::string values;
                        for (const auto& value : reply.headers.get_all("x-test"))
                        {
                            values += value;
                        }
                        CHECK(values == (path == "/plain" ? "" : path == "/reverse" ? "ba" : "ab"));
                        if (path != "/plain")
                        {
                            const auto* field = reply.headers.find("X-Test");
                            REQUIRE(field != reply.headers.end());
                            CHECK(field->never_index == (path == "/private"));
                        }
                        if (path == "/explicit")
                        {
                            CHECK(reply.content_type == "application/example");
                            CHECK(reply.header("Date") == "Mon, 10 Jan 2000 00:00:00 GMT");
                        }
                        else
                        {
                            CHECK(reply.content_type != "application/example");
                        }
                        if (path == "/date" || path == "/changed")
                        {
                            CHECK(
                                reply.header("date")
                                == (path == "/date" ? "Mon, 10 Jan 2000 00:00:00 GMT" : "Tue, 11 Jan 2000 00:00:00 GMT")
                            );
                        }
                        CHECK(reply.headers.contains("set-cookie") == (path == "/sensitive"));
                    }
                    client.close();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 starts a buffered task factory with a live request and contains factory exceptions")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            const auto delayed = [&](const pace::http::request& request) -> pace::task<pace::http::response>
            {
                co_await io.yield();
                co_return pace::http::text(request.target);
            };
            const auto factory = [&](const pace::http::request& request)
            {
                if (request.target == "/throw")
                {
                    throw std::runtime_error("handler factory failed");
                }
                return delayed(request);
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), factory); }
                    );
                    std::vector<pace::http::request> requests{
                        {.method = "GET", .target = "/first"},
                        {.method = "GET", .target = "/throw"},
                        {.method = "GET", .target = "/last"}
                    };
                    auto replies = co_await pace::http2::async_exchange(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost",
                        std::move(requests)
                    );
                    REQUIRE(replies.size() == 3);
                    CHECK(replies[0].body == "/first");
                    CHECK(replies[1].status == 500);
                    CHECK(replies[2].body == "/last");
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 send timeout resets a stream whose peer opens no flow-control window")
{
    pace::run(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::make_handler([] { return pace::http::text("held"); });
            bool returned = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                handle,
                                {.idle_timeout = 100ms, .request_timeout = 100ms, .send_timeout = 200ms}
                            );
                            returned = true;
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    // SETTINGS_INITIAL_WINDOW_SIZE = 0, one complete GET, and then nothing: the response body can
                    // never be sent, and neither the idle nor the request timeout applies to the stream.
                    const auto bytes = std::string(preface) + frame(4, 0, 0, std::string("\0\x04\0\0\0\0", 6))
                                       + frame(4, 1, 0) + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    const auto started = std::chrono::steady_clock::now();
                    bool head = false;
                    bool reset = false;
                    bool goaway = false;
                    while (!goaway)
                    {
                        const auto reply = co_await next_frame(peer);
                        require(reply.type != 0, "DATA was sent without a flow-control window");
                        head = head || (reply.type == 1 && reply.id == 1);
                        if (reply.type == 3)
                        {
                            require(reply.id == 1 && reply.payload == std::string({0, 0, 0, 8}), "not CANCEL");
                            require(std::chrono::steady_clock::now() - started >= 200ms, "reset before the timeout");
                            reset = true;
                        }
                        // With its only stream reset the connection is idle, and idle_timeout ends it.
                        goaway = reply.type == 7;
                    }
                    require(head, "the response head was not sent");
                    require(reset, "a stream without flow-control credit outlived send_timeout");
                    co_await std::move(server);
                    require(returned, "the stalled connection was not closed");
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 send timeout closes a connection whose peer stops reading the transport")
{
    pace::run(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::make_handler(
                [] { return pace::http::response{.body = std::string(std::size_t{64} * 1024 * 1024, 'x')}; }
            );
            std::errc result{};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            try
                            {
                                co_await pace::http2::serve_connection(
                                    co_await listener.accept(),
                                    handle,
                                    {.idle_timeout = std::nullopt, .send_timeout = 200ms}
                                );
                            }
                            catch (const std::system_error& error)
                            {
                                result = static_cast<std::errc>(error.code().value());
                            }
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    // Every window is open, but the peer never reads the socket.
                    const auto bytes = std::string(preface) + frame(4, 0, 0, std::string("\0\x04\x7f\xff\xff\xff", 6))
                                       + frame(4, 1, 0) + frame(8, 0, 0, std::string("\x7f\xff\0\0", 4))
                                       + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    co_await std::move(server);
                    require(result == std::errc::timed_out, "a peer that reads nothing outlived send_timeout");
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 responses carry one Content-Type and a Date")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto handler = [](const pace::http::request& request)
            {
                if (request.target == "/override")
                {
                    return pace::http::response{.body = "{}", .headers = {{"Content-Type", "application/json"}}};
                }
                if (request.target == "/dated")
                {
                    return pace::http::response{
                        .body = "{}",
                        .headers =
                            {{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"date", "Mon, 07 Nov 1994 08:49:37 GMT"}}
                    };
                }
                return pace::http::response{.body = "{}"};
            };
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), handler); }
                    );
                    pace::http2::connection client(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
                    // The second and third use the head cached for the connection.
                    for (int i = 0; i < 3; ++i)
                    {
                        const auto plain = co_await client.request({.method = "GET", .target = "/"});
                        const auto date = plain.header("date");
                        CHECK(plain.status == 200);
                        CHECK(plain.content_type == "text/plain; charset=utf-8");
                        CHECK(date.size() == 29);
                        CHECK(date.ends_with(" GMT"));
                    }
                    const auto typed = co_await client.request({.method = "GET", .target = "/override"});
                    CHECK(typed.status == 200);
                    CHECK(typed.content_type == "application/json");
                    CHECK(typed.header("date").size() == 29);
                    const auto dated = co_await client.request({.method = "GET", .target = "/dated"});
                    CHECK(dated.header("date") == "Sun, 06 Nov 1994 08:49:37 GMT");
                    CHECK(std::ranges::count_if(dated.headers, [](const auto& f) { return f.name == "date"; }) == 1);
                    client.close();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 send timeout leaves streams that share a slowly opened connection window alone")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::make_handler(
                [] { return pace::http::response{.body = std::string(std::size_t{128} * 1024, 'x')}; }
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(20s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            try
                            {
                                co_await pace::http2::serve_connection(
                                    co_await listener.accept(),
                                    handle,
                                    {.idle_timeout = std::nullopt, .send_timeout = 200ms}
                                );
                            }
                            catch (const std::exception&) // NOLINT(bugprone-empty-catch): the peer just leaves
                            {
                            }
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    // Twenty streams with wide-open stream windows behind the default 65535-byte connection window,
                    // which the peer reopens one frame at a time: every stream gets a turn far less often than the
                    // send timeout, but the connection never stops moving.
                    constexpr unsigned streams = 20;
                    auto bytes = std::string(preface) + frame(4, 0, 0, std::string("\0\x04\x7f\xff\xff\xff", 6))
                                 + frame(4, 1, 0);
                    for (unsigned index = 0; index < streams; ++index)
                    {
                        bytes += frame(1, 5, 1 + 2 * index, basic_request);
                    }
                    co_await peer.write_all(pace::as_bytes(bytes));
                    std::size_t granted = 65535;
                    std::size_t received = 0;
                    for (unsigned round = 0; round < 50; ++round)
                    {
                        while (received < granted)
                        {
                            const auto reply = co_await next_frame(peer);
                            require(reply.type != 3, "a stream waiting for the shared connection window was reset");
                            require(reply.type != 7, "a connection that keeps moving was closed");
                            if (reply.type == 0)
                            {
                                received += reply.payload.size();
                            }
                        }
                        co_await io.sleep_for(40ms);
                        co_await peer.write_all(pace::as_bytes(frame(8, 0, 0, std::string("\0\0\x40\0", 4))));
                        granted += 16384;
                    }
                    peer.close();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 send timeout ends a connection whose peer never reopens the connection window")
{
    pace::run(
        [](pace::io_context&) -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            const auto handle = pace::http::make_handler(
                [] { return pace::http::response{.body = std::string(std::size_t{1024} * 1024, 'x')}; }
            );
            bool returned = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                handle,
                                {.idle_timeout = std::nullopt, .send_timeout = 200ms}
                            );
                            returned = true;
                        }
                    );
                    auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                    const auto bytes = std::string(preface) + frame(4, 0, 0, std::string("\0\x04\x7f\xff\xff\xff", 6))
                                       + frame(4, 1, 0) + frame(1, 5, 1, basic_request);
                    co_await peer.write_all(pace::as_bytes(bytes));
                    const auto started = std::chrono::steady_clock::now();
                    std::size_t received = 0;
                    bool reset = false;
                    bool goaway = false;
                    while (!reset || !goaway)
                    {
                        const auto reply = co_await next_frame(peer);
                        received += reply.type == 0 ? reply.payload.size() : 0;
                        if (reply.type == 3)
                        {
                            require(reply.id == 1 && reply.payload == std::string({0, 0, 0, 8}), "not CANCEL");
                            reset = true;
                        }
                        goaway = goaway || reply.type == 7;
                    }
                    require(received == 65535, "DATA beyond the connection window");
                    require(std::chrono::steady_clock::now() - started >= 200ms, "ended before the timeout");
                    co_await std::move(server);
                    require(returned, "the connection without window was not closed");
                }
            );
        }
    );
}

TEST_CASE("HTTP/2 reports handler failures on one stream without disturbing its siblings")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::test::handler_failures probe;
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await pace::http2::serve_connection(
                                co_await listener.accept(),
                                pace::test::handler_failures::routes(io),
                                {.on_error = std::ref(probe)}
                            );
                        }
                    );
                    auto replies = co_await pace::http2::async_exchange(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost",
                        pace::test::handler_failures::batch()
                    );
                    probe.check(replies);
                    co_await std::move(server);
                }
            );
        }
    );
}
