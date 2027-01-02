#include <pace/http/router.hpp>
#include <pace/http3/protocol.hpp>
#include <pace/http_client/client.hpp>
#include <pace/quic/qlog.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/sync.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/websocket/http3.hpp>
#include "http3/frame.hpp"
#include "http3/native.hpp"
#include "http3/qpack.hpp"
#include "quic/driver.hpp"
#include "support/handler_errors.hpp"
#include "support/pace_test.hpp"
#ifdef PACE_HAS_WEBSOCKET
#include "support/websocket_push.hpp"
#endif

#include <algorithm>
#include <array>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace
{
#ifdef PACE_HAS_WEBSOCKET
// The payload of a WebSocket message as text, whether it arrived as text or binary.
std::string ws_text(const pace::websocket::message& value)
{
    if (const auto* text = std::get_if<std::string>(&value.payload))
    {
        return *text;
    }
    return std::string(pace::as_string_view(std::get<std::vector<std::byte>>(value.payload)));
}
#endif

using namespace std::chrono_literals;

using pace::test::require;

struct fixture
{
    pace::io_context io;
    pace::tls::config server, client;
    std::unique_ptr<pace::quic::listener> listener;

    fixture(const std::filesystem::path& certs, std::string protocol = "h3", const char* address = "127.0.0.1")
    {
        server.identity = pace::crypto::credentials::from_pem_files(
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
        server.alpn = {protocol};
        client.alpn = {protocol};
        listener = std::make_unique<pace::quic::listener>(io, pace::udp::endpoint{address, 0}, server);
    }
};

std::string payload()
{
    std::string value(256 * 1024 + 7, '\0');
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        value[i] = static_cast<char>(i % 251);
    }
    return value;
}

pace::task<pace::http::response> echo(pace::http::request request)
{
    require(request.version == "HTTP/3", "request version");
    require(request.header("host") == "localhost", "authority mapped to host");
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
        result.content_type.clear();
    }
    else if (request.target == "/large")
    {
        require(request.body == payload(), "large request flow control");
        require(request.trailers.size() == 1 && request.trailers[0].value == "request", "request trailers");
        result.body = std::move(request.body);
        result.trailers.push_back({"x-trailer", "response"});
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

std::vector<pace::http::request> one_request()
{
    std::vector<pace::http::request> batch(1);
    batch[0].method = "GET";
    batch[0].target = "/";
    return batch;
}

pace::task<void> batch_client(fixture& test, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    auto extension = co_await connection.open_stream(pace::quic::stream_type::unidirectional);
    co_await extension.write_all(pace::as_bytes("!")); // RFC 9114 reserved stream type 0x21
    auto replies = co_await pace::http3::async_exchange(std::move(connection), "localhost", requests());
    require(replies.size() == 5, "batch result count");
    for (const auto& reply : replies)
    {
        require(reply.version == "HTTP/3", "response version");
    }
    require(replies[0].body == payload(), "large response flow control");
    require(replies[0].trailers.size() == 1 && replies[0].trailers[0].value == "response", "response trailers");
    require(
        replies[1].status == 200 && replies[1].body.empty() && replies[1].header("content-length") == "13",
        "HEAD response"
    );
    require(replies[1].content_type.empty(), "HEAD without Content-Type");
    require(replies[2].status == 205 && replies[2].body.empty(), "205 body suppression");
    require(replies[3].status == 500, "handler failure isolation");
    require(replies[4].body == "ok", "batch input ordering");
    require(replies[4].content_type == "text/plain; charset=utf-8", "GET content type");
    auto next = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
    const auto one = co_await pace::http3::async_get(std::move(next), "localhost");
    require(one.status == 200 && one.body == "ok" && one.version == "HTTP/3", "HTTP3 single GET");
    complete = true;
    test.io.stop();
}

void roundtrip(const std::filesystem::path& certs, const char* address = "127.0.0.1")
{
    fixture test(certs, "h3", address);
    bool complete = false;
    test.io.spawn(pace::http3::serve(*test.listener, echo));
    test.io.spawn(batch_client(test, complete));
    test.io.run();
    require(complete, "roundtrip incomplete");
}

pace::task<void> stream_credit_client(fixture& test, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    std::vector<pace::http::request> batch(130);
    for (auto& request : batch)
    {
        request.method = "GET";
        request.target = "/";
    }
    pace::http3::limits limits;
    limits.max_concurrent_streams = batch.size();
    const auto replies =
        co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(batch), limits);
    require(replies.size() == 130, "stream credit response count");
    for (const auto& reply : replies)
    {
        require(reply.status == 200 && reply.body == "ok", "stream credit response");
    }
    complete = true;
    test.io.stop();
}

void stream_credit(const std::filesystem::path& certs)
{
    fixture test(certs);
    bool complete = false;
    pace::http3::limits limits;
    limits.max_concurrent_streams = 130;
    test.io.spawn(pace::http3::serve(*test.listener, echo, {.bounds = limits}));
    test.io.spawn(stream_credit_client(test, complete));
    test.io.run();
    require(complete, "stream credit incomplete");
}

// Independent RFC 9114 frames and RFC 9204 static-table QPACK. These peers do
// not use nghttp3; this prevents a paired implementation bug passing roundtrip.
std::string bytes(std::initializer_list<unsigned> values)
{
    std::string result;
    for (const auto value : values)
    {
        result.push_back(static_cast<char>(value));
    }
    return result;
}

pace::task<std::vector<pace::quic::stream>> raw_controls(
    pace::quic::connection& connection,
    std::string_view settings = {}
)
{
    std::vector<pace::quic::stream> streams;
    for (const auto type : {0u, 2u, 3u})
    {
        streams.push_back(co_await connection.open_stream(pace::quic::stream_type::unidirectional));
        auto wire = bytes({type});
        if (type == 0)
        {
            pace::http3::wire::append_frame(wire, 4, settings);
        }
        co_await streams.back().write_all(pace::as_bytes(wire));
    }
    co_return streams;
}

pace::task<std::string> read_all(pace::quic::stream& stream)
{
    std::string result;
    std::array<char, 4096> buffer{};
    while (const auto size = co_await stream.read_some(pace::as_writable_bytes(buffer)))
    {
        result.append(buffer.data(), size);
    }
    co_return result;
}

pace::task<void> raw_server(fixture& test, std::string fields = bytes({0xd9}))
{
    auto connection = co_await test.listener->accept();
    auto controls = co_await raw_controls(connection);
    std::vector<pace::quic::stream> peer_controls;
    for (;;)
    {
        auto stream = co_await connection.accept_stream();
        if (stream.is_unidirectional())
        {
            peer_controls.push_back(std::move(stream));
            continue;
        }
        const auto request = co_await read_all(stream);
        require(!request.empty() && request[0] == 1, "client emitted HEADERS frame");
        // Static QPACK prefix, caller-provided fields, then one DATA frame.
        auto response = bytes({1, static_cast<unsigned>(fields.size() + 2), 0, 0}) + fields + bytes({0, 4}) + "wire";
        co_await stream.write_all(pace::as_bytes(response));
        stream.finish_write();
        // Keep the connection and critical streams alive until the client closes.
        try
        {
            for (;;)
            {
                co_await pace::quic::detail::driver::wait_events(connection);
            }
        }
        catch (const std::system_error&)
        {
            co_return;
        }
    }
}

pace::task<void> raw_server_client(fixture& test, bool malformed, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    bool rejected = false;
    try
    {
        auto replies = co_await pace::http3::async_exchange(std::move(connection), "localhost", one_request());
        require(
            !malformed && replies.size() == 1 && replies[0].status == 200 && replies[0].body == "wire",
            "independent server response"
        );
    }
    catch (const pace::http::protocol_error&)
    {
        rejected = true;
    }
    require(rejected == malformed, "unexpected HTTP/3 response acceptance");
    complete = true;
    test.io.stop();
}

pace::task<void> bounded_client(fixture& test, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    pace::http3::limits limits;
    limits.max_body_bytes = 3;
    bool rejected = false;
    try
    {
        (void)co_await pace::http3::async_exchange(std::move(connection), "localhost", one_request(), limits);
    }
    catch (const pace::http::protocol_error& error)
    {
        rejected = error.code() == std::errc::message_size;
    }
    require(rejected, "incoming response body limit");
    complete = true;
    test.io.stop();
}

std::uint64_t varint(const std::string& data, std::size_t& cursor)
{
    require(cursor < data.size(), "truncated frame varint");
    const auto first = static_cast<unsigned char>(data[cursor++]);
    const auto length = 1u << (first >> 6);
    std::uint64_t value = first & 63;
    for (unsigned i = 1; i < length; ++i)
    {
        require(cursor < data.size(), "truncated frame varint");
        value = (value << 8) | static_cast<unsigned char>(data[cursor++]);
    }
    return value;
}

pace::task<void> raw_client(fixture& test, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    auto controls = co_await raw_controls(connection);
    auto stream = co_await connection.open_stream();
    // GET https://localhost/ using static indexed GET/https/path and a
    // literal :authority value with static name reference.
    auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9});
    request += "localhost";
    co_await stream.write_all(pace::as_bytes(request));
    stream.finish_write();
    const auto response = co_await read_all(stream);
    std::size_t cursor = 0;
    bool headers = false;
    std::string body;
    while (cursor < response.size())
    {
        const auto type = varint(response, cursor), length = varint(response, cursor);
        require(length <= response.size() - cursor, "truncated HTTP3 frame");
        if (type == 1)
        {
            headers = true;
        }
        if (type == 0)
        {
            body.append(response, cursor, static_cast<std::size_t>(length));
        }
        cursor += static_cast<std::size_t>(length);
    }
    require(headers && body == "ok", "independent client response");
    connection.close();
    complete = true;
    test.io.stop();
}

void interop_server(const std::filesystem::path& certs)
{
    const auto ok = bytes({0xd9}); // :status=200
    for (const auto& fields : {
             ok,
             bytes({0xd9, 0x54, 1, '5'}), // DATA shorter than content-length
             bytes({0xd9, 0xd9}),         // duplicate :status
             bytes({0x5f, 9, 0, 0xd9}),   // empty :status followed by a valid one
             bytes({0xd1, 0xd9}),         // request pseudo-field in a response
             bytes({0xdd, 0xd9}),         // status following a regular field
         })
    {
        const bool malformed = fields != ok;
        CAPTURE(fields);
        fixture test(certs);
        bool complete = false;
        test.io.spawn(raw_server(test, fields));
        test.io.spawn(raw_server_client(test, malformed, complete));
        test.io.run();
        require(complete, "independent server incomplete");
    }
}

void interop_client(const std::filesystem::path& certs)
{
    fixture test(certs);
    bool complete = false;
    test.io.spawn(pace::http3::serve(*test.listener, echo));
    test.io.spawn(raw_client(test, complete));
    test.io.run();
    require(complete, "independent client incomplete");
}

struct concurrent_handlers
{
    pace::io_context& io;
    unsigned active = 0, peak = 0;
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

pace::task<void> concurrent_client(fixture& test, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    std::vector<pace::http::request> requests(6);
    for (unsigned i = 0; i < requests.size(); ++i)
    {
        requests[i].method = "GET";
        requests[i].target = "/" + std::to_string(i);
    }
    const auto replies = co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(requests));
    require(replies.size() == 6, "concurrent response count");
    for (unsigned i = 0; i < replies.size(); ++i)
    {
        if (i == 4)
        {
            require(replies[i].status == 500, "concurrent exception isolation");
        }
        else
        {
            require(
                replies[i].body == std::string(150 * 1024, static_cast<char>('a' + i)),
                "concurrent response order/body"
            );
        }
    }
    complete = true;
    test.io.stop();
}

void concurrency(const std::filesystem::path& certs)
{
    for (unsigned cap : {1u, 2u})
    {
        CAPTURE(cap);
        fixture test(certs);
        concurrent_handlers handler{test.io, cap};
        bool complete = false;
        pace::http3::limits limits;
        limits.max_concurrent_handlers = cap;
        test.io.spawn(pace::http3::serve(*test.listener, std::ref(handler), {.bounds = limits}));
        test.io.spawn(concurrent_client(test, complete));
        test.io.run();
        require(complete && handler.active == 0 && handler.peak == cap, "HTTP3 handler concurrency bound");
        require(handler.completed.front() == (cap == 1 ? 0u : 1u), "slow HTTP3 handler blocked another stream");
    }
}

// One-shot, context-affine test signal. The otherwise idle UDP socket gives
// the waiter normal reactor cancellation on stop(), without polling or a
// coroutine handle that could outlive its frame. No datagrams are sent.
struct test_signal
{
    pace::udp::socket socket;
    bool ready = false;

    explicit test_signal(pace::io_context& io)
        : socket(io, pace::udp::endpoint{"127.0.0.1", 0})
    {
    }

    void set()
    {
        ready = true;
        socket.close();
    }

    pace::task<void> wait()
    {
        if (ready)
        {
            co_return;
        }
        try
        {
            co_await socket.context().wait_readable(socket.native_handle());
        }
        catch (const std::system_error& error)
        {
            if (ready && error.code() == std::errc::operation_canceled)
            {
                co_return;
            }
            throw;
        }
        throw std::runtime_error("unexpected HTTP3 test signal readability");
    }
};

struct delayed_handler
{
    test_signal entered, release, completed;
    bool started = false, finished = false, cancelled = false;

    explicit delayed_handler(pace::io_context& io)
        : entered(io)
        , release(io)
        , completed(io)
    {
    }

    pace::task<pace::http::response> operator()(pace::http::request)
    {
        if (!started)
        {
            started = true;
            entered.set();
            try
            {
                co_await release.wait();
                finished = true;
                completed.set();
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

pace::task<void> delayed_server(
    fixture& test,
    delayed_handler& handler,
    test_signal& ended,
    bool& critical_closed,
    unsigned mode
)
{
    try
    {
        co_await pace::http3::serve_connection(co_await test.listener->accept(), std::ref(handler));
    }
    catch (const pace::http3::wire::connection_error& error)
    {
        if (mode != 1 || error.code != pace::http3::wire::closed_critical_stream)
        {
            throw;
        }
        critical_closed = true;
    }
    catch (const std::system_error& error)
    {
        if (mode == 1 || error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
    ended.set();
}

pace::task<void> delayed_peer(
    fixture& test,
    delayed_handler& handler,
    test_signal& ended,
    bool& critical_closed,
    unsigned mode
)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    auto controls = co_await raw_controls(connection);
    const auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
    auto slow = co_await connection.open_stream();
    co_await slow.write_all(pace::as_bytes(request));
    slow.finish_write();
    co_await handler.entered.wait();
    if (mode == 2)
    {
        test.io.stop();
        co_return;
    }
    if (mode == 0)
    {
        auto fast = co_await connection.open_stream();
        co_await fast.write_all(pace::as_bytes(request));
        fast.finish_write();
        require(
            !(co_await read_all(fast)).empty() && !handler.finished,
            "HTTP3 driver stopped reading during a handler"
        );
        test.listener->close();
    }
    else
    {
        // RFC 9114 section 6.2.1: closing a control stream is a connection
        // error. Keep the QUIC engine alive so its FIN is retransmittable;
        // connection.close() only promises a best-effort CONNECTION_CLOSE.
        controls.front().finish_write();
    }
    co_await ended.wait();
    require(!handler.finished && handler.cancelled, "HTTP3 connection must join its cancelled handler");
    require(critical_closed == (mode == 1), "HTTP3 critical-stream closure was not observed");
    handler.release.set();
    co_await test.io.yield();
    require(!handler.finished, "HTTP3 cancelled handler resumed after connection teardown");
    connection.close();
    test.io.stop();
}

void delayed_streams(const std::filesystem::path& certs)
{
    for (unsigned mode : {0u, 1u, 2u})
    {
        CAPTURE(mode);
        fixture test(certs);
        delayed_handler handler{test.io};
        test_signal ended{test.io};
        bool critical_closed = false;
        test.io.spawn(delayed_server(test, handler, ended, critical_closed, mode));
        test.io.spawn(delayed_peer(test, handler, ended, critical_closed, mode));
        test.io.run();
        require(ended.ready && handler.cancelled && !handler.finished, "delayed HTTP3 stream incomplete");
    }
}

#if defined(_MSC_VER) && !defined(__clang__)
// The MSVC x64 optimizer stops with C1001 on this coroutine.
#pragma optimize("", off)
#endif
pace::task<void> validation(fixture& test, bool& complete)
{
    for (unsigned variant = 0; variant < 7; ++variant)
    {
        auto batch = one_request();
        pace::http3::limits limits;
        switch (variant)
        {
            case 0:
                batch[0].headers.push_back({"connection", "close"});
                break;
            case 1:
                batch[0].target = "/bad\r\n";
                break;
            case 2:
                batch[0].method = "CONNECT";
                break;
            case 3:
                batch[0].trailers.push_back({"content-length", "1"});
                break;
            case 4:
                limits.max_header_bytes = 1;
                break;
            case 5:
                limits.max_concurrent_streams = 0;
                break;
            case 6:
                limits.max_concurrent_handlers = 0;
                break;
        }
        bool rejected = false;
        try
        {
            (void)co_await pace::http3::async_exchange(
                pace::quic::connection(test.io, test.client),
                "localhost",
                std::move(batch),
                limits
            );
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "invalid HTTP3 request reached transport");
    }
    complete = true;
    test.io.stop();
}
#if defined(_MSC_VER) && !defined(__clang__)
#pragma optimize("", on)
#endif

pace::task<void> silent_server(fixture& test, bool stop)
{
    auto connection = co_await test.listener->accept();
    if (stop)
    {
        co_await test.io.sleep_for(10ms);
        test.io.stop();
    }
    else
    {
        try
        {
            for (;;)
            {
                co_await pace::quic::detail::driver::wait_events(connection);
            }
        }
        catch (const std::system_error&)
        {
        }
    }
}

pace::task<void> rejection_client(fixture& test, bool cancellation, bool& complete)
{
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    bool rejected = false;
    try
    {
        (void)co_await pace::http3::async_exchange(std::move(connection), "localhost", one_request());
    }
    catch (const std::invalid_argument&)
    {
        rejected = !cancellation;
    }
    catch (const std::system_error& error)
    {
        rejected = cancellation && error.code() == std::errc::operation_canceled;
    }
    require(rejected, "HTTP3 ALPN/cancellation rejection");
    complete = true;
    test.io.stop();
}

pace::task<void> rejected_peer_then_valid(fixture& test, const std::filesystem::path& certs, bool& complete)
{
    pace::tls::config wrong_protocol;
    wrong_protocol.trust =
        pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    wrong_protocol.alpn = {"wrong"};
    bool rejected = false;
    try
    {
        pace::quic::connection bad(test.io, wrong_protocol, {.handshake_timeout = 100ms});
        co_await bad.connect(test.listener->local_endpoint(), "localhost");
    }
    catch (const std::system_error&)
    {
        rejected = true;
    }
    require(rejected, "wrong-ALPN handshake unexpectedly succeeded");
    pace::quic::connection connection(test.io, test.client);
    co_await connection.connect(test.listener->local_endpoint(), "localhost");
    const auto replies = co_await pace::http3::async_exchange(std::move(connection), "localhost", one_request());
    require(replies.size() == 1 && replies[0].body == "ok", "failed handshake stopped listener");
    complete = true;
    test.io.stop();
}

void request_validation(const std::filesystem::path& certs)
{
    fixture test(certs);
    bool complete = false;
    test.io.spawn(validation(test, complete));
    test.io.run();
    require(complete, "validation incomplete");
}

void incoming_limit(const std::filesystem::path& certs)
{
    fixture test(certs);
    bool complete = false;
    test.io.spawn(raw_server(test));
    test.io.spawn(bounded_client(test, complete));
    test.io.run();
    require(complete, "incoming limit check incomplete");
}

void handshake_isolation(const std::filesystem::path& certs)
{
    fixture test(certs);
    bool complete = false;
    test.io.spawn(pace::http3::serve(*test.listener, echo));
    test.io.spawn(rejected_peer_then_valid(test, certs, complete));
    test.io.run();
    require(complete, "failed handshake isolation incomplete");
}

pace::task<void> serve_until_deadline(fixture& test, std::error_code& result)
{
    try
    {
        co_await pace::with_deadline(pace::deadline::after(50ms), pace::http3::serve(*test.listener, echo));
    }
    catch (const std::system_error& error)
    {
        result = error.code();
    }
    test.io.stop();
}

void serve_deadline(const std::filesystem::path& certs)
{
    fixture test(certs);
    std::error_code result;
    test.io.spawn(serve_until_deadline(test, result));
    test.io.run();
    CHECK(result == std::errc::timed_out);
}

void rejection(const std::filesystem::path& certs)
{
    for (bool cancellation : {false, true})
    {
        CAPTURE(cancellation);
        fixture test(certs, cancellation ? "h3" : "other");
        bool complete = false;
        test.io.spawn(silent_server(test, cancellation));
        test.io.spawn(rejection_client(test, cancellation, complete));
        test.io.run();
        require(complete, "rejection incomplete");
    }
}

std::filesystem::path certificates()
{
    return pace::test::certificates();
}
} // namespace

TEST_CASE("one HTTP/3 request can hand the same connection to an application stream")
{
    for (const auto status : {200U, 403U, 425U})
    {
        CAPTURE(status);
        fixture test(certificates());
        bool client_done = false, server_done = false;
        test_signal reply_acked{test.io};
        auto finish = [&]
        {
            if (client_done && server_done)
            {
                test.io.stop();
            }
        };
        auto server = [&]() -> pace::task<void>
        {
            auto transport = co_await test.listener->accept();
            auto handoff = co_await pace::http3::serve_for_handoff(
                std::move(transport),
                [status](pace::http::request r) -> pace::task<pace::http::response>
                {
                    require(r.target == "/open" && r.body == "hello", "handoff request");
                    require(status != 425, "unsafe early request reached handler");
                    co_return pace::http::response{.status = status, .body = "decision"};
                }
            );
            require(handoff.has_value() == (status == 200), "server handoff decision");
            if (handoff)
            {
                auto s = co_await handoff->transport().accept_stream();
                while (s.is_unidirectional())
                {
                    s = co_await handoff->transport().accept_stream();
                }
                std::array<std::byte, 4> raw{};
                co_await pace::read_exact(s, raw);
                require(
                    std::ranges::equal(raw, pace::as_bytes(std::string_view("\x44\x01hi", 4))),
                    "raw stream prefix and payload"
                );
                co_await s.write_all(pace::as_bytes("ok"));
                s.finish_write();
                co_await s.drain();
                reply_acked.set();
            }
            server_done = true;
            finish();
        };
        auto client = [&]() -> pace::task<void>
        {
            pace::quic::connection c(test.io, test.client);
            co_await c.connect(test.listener->local_endpoint(), "localhost");
            pace::http::request request{.method = "POST", .target = "/open", .body = "hello"};
            if (status == 425)
            {
                request.headers.push_back({"Early-Data", "1"});
            }
            auto [response, handoff] =
                co_await pace::http3::exchange_for_handoff(std::move(c), "localhost", std::move(request));
            require(response.status == status && handoff.has_value() == (status == 200), "client handoff decision");
            if (handoff)
            {
                auto s = co_await handoff->transport().open_stream();
                require(s.id() == 4, "first stream after HTTP request");
                co_await s.write_all(pace::as_bytes(std::string_view("\x44\x01hi", 4)));
                s.finish_write();
                std::array<std::byte, 2> raw{};
                co_await pace::read_exact(s, raw);
                require(std::ranges::equal(raw, pace::as_bytes("ok")), "raw stream response");
                co_await reply_acked.wait();
            }
            client_done = true;
            finish();
        };
        test.io.spawn(server());
        test.io.spawn(client());
        test.io.run();
        CHECK(client_done);
        CHECK(server_done);
    }
}

TEST_CASE("HTTP/3 batch exchange and single GET over IPv4")
{
    roundtrip(certificates());
}

TEST_CASE("HTTP/3 batch exchange and single GET over IPv6")
{
    roundtrip(certificates(), "::1");
}

TEST_CASE("HTTP/3 starts buffered handlers in the dispatch turn and yields between bounded batches")
{
    struct observed_handler final : pace::http::detail::handler_base
    {
        pace::io_context& io;
        mutable unsigned heads{}, started{}, completed_posts{};
        mutable bool after_first_head{};

        explicit observed_handler(pace::io_context& context)
            : io(context)
        {
        }

        const pace::http::detail::streaming_function* stream_for(const pace::http::request&) const override
        {
            if (++heads == 1)
            {
                io.post([this] { after_first_head = true; });
            }
            return nullptr;
        }

        pace::task<pace::http::response> call(pace::http::request&, bool) const override
        {
            // HEADERS and FIN arrive together. The first handler can start before the reactor
            // processes the post from selecting its route. A limit of one still bounds each batch.
            if (!started)
            {
                CHECK_FALSE(after_first_head);
            }
            CHECK(started == completed_posts);
            ++started;
            io.post([this] { ++completed_posts; });
            co_return pace::http::text("ok");
        }
    };

    fixture test(certificates());
    bool complete = false;
    const auto observer = std::make_shared<observed_handler>(test.io);
    const auto handler = pace::http::detail::handler_access::make(observer);
    pace::http3::limits bounds;
    bounds.max_concurrent_handlers = 1;
    bounds.max_concurrent_streams = 130;
    test.io.spawn(pace::http3::serve(*test.listener, handler, {.bounds = bounds}));
    test.io.spawn(stream_credit_client(test, complete));
    test.io.run();
    CHECK(complete);
    CHECK(observer->heads == 130);
    CHECK(observer->started == 130);
    CHECK(observer->completed_posts == observer->started);
}

TEST_CASE("HTTP/3 stream credit admits 130 concurrent requests")
{
    stream_credit(certificates());
}

TEST_CASE("HTTP/3 reuses request slots across empty bodies and independent trailer sections")
{
    fixture test(certificates());
    const auto handler = [](pace::http::request request) -> pace::task<pace::http::response>
    {
        pace::http::response result;
        result.body = std::move(request.body);
        if (request.trailers.size() == 1)
        {
            result.trailers.push_back({"X-Reply", request.trailers[0].value});
        }
        co_return result;
    };
    bool complete = false;
    pace::http3::limits limits;
    limits.max_concurrent_streams = 130;
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection connection(test.io, test.client);
        co_await connection.connect(test.listener->local_endpoint(), "localhost");
        std::vector<pace::http::request> batch(limits.max_concurrent_streams);
        for (std::size_t i = 0; i < batch.size(); ++i)
        {
            auto& request = batch[i];
            request.method = "POST";
            request.target = "/";
            if (i % 2)
            {
                request.body = std::to_string(i);
            }
            if (i % 4 < 2)
            {
                request.trailers.push_back({"X-Request", std::to_string(i)});
            }
        }
        const auto replies =
            co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(batch), limits);
        require(replies.size() == limits.max_concurrent_streams, "trailer batch count");
        for (std::size_t i = 0; i < replies.size(); ++i)
        {
            const auto& response = replies[i];
            require(response.status == 200, "trailer response failed");
            require(response.body == (i % 2 ? std::to_string(i) : std::string{}), "body changed");
            if (i % 4 < 2)
            {
                require(
                    response.trailers.size() == 1 && response.trailers[0].name == "x-reply"
                        && response.trailers[0].value == std::to_string(i),
                    "incorrect response trailer"
                );
            }
            else
            {
                require(response.trailers.empty(), "trailer survived stream retirement");
            }
        }
        complete = true;
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, handler, {.bounds = limits}));
    test.io.spawn(client());
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 client accepts a raw server and rejects malformed lengths and response pseudo-fields")
{
    interop_server(certificates());
}

TEST_CASE("HTTP/3 server answers an independent raw client")
{
    interop_client(certificates());
}

TEST_CASE("HTTP/3 rejects invalid requests and limits before reaching the transport")
{
    request_validation(certificates());
}

TEST_CASE("HTTP/3 enforces the incoming response body limit")
{
    incoming_limit(certificates());
}

TEST_CASE("a failed HTTP/3 handshake does not stop the listener")
{
    handshake_isolation(certificates());
}

TEST_CASE("HTTP/3 rejects a non-h3 ALPN and unwinds on cancellation")
{
    rejection(certificates());
}

TEST_CASE("HTTP/3 serve ends with timed_out when its own deadline expires")
{
    serve_deadline(certificates());
}

TEST_CASE("HTTP/3 bounds handler concurrency without blocking other streams")
{
    concurrency(certificates());
}

TEST_CASE("HTTP/3 connection teardown cancels and joins a delayed handler")
{
    delayed_streams(certificates());
}

#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>
#include <pace/tls/handshake.hpp>
#include <pace/tls/ticket.hpp>

#include <fstream>

TEST_CASE("HTTP/3 over 0-RTT answers unsafe methods with 425 and marks safe early requests")
{
    using namespace std::chrono_literals;
    auto load = [](const char* name)
    {
        std::ifstream input(certificates() / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    pace::tls::config sc, cc;
    const auto key = load("localhost-key.pem");
    sc.identity = std::make_shared<pace::crypto::credentials>(
        pace::crypto::certificates_from_pem(load("localhost.pem")),
        pace::as_bytes(key)
    );
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(load("ca.pem")).front());
    cc.trust = trust;
    sc.alpn = cc.alpn = {"h3"};
    sc.tickets = std::make_shared<pace::tls::ticket_keys>();
    sc.max_early_data = cc.max_early_data = 4096;
    std::shared_ptr<const pace::tls::session_ticket> ticket;
    cc.on_ticket = [&](auto next) { ticket = std::move(next); };
    pace::io_context io;
    auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, sc);
    std::vector<std::pair<std::string, bool>> handled;
    auto handler = [&](pace::http::request request) -> pace::task<pace::http::response>
    {
        handled.emplace_back(request.method, request.early_data);
        co_return pace::http::response{.body = "ok"};
    };
    // Static QPACK references: :method (GET 0xd1, POST 0xd4), :scheme https, :path /, then :authority.
    auto request = [](std::uint8_t method)
    {
        auto bytes = std::string({1, 16, 0, 0, static_cast<char>(method), char(0xd7), char(0xc1), 0x50, 9});
        return bytes + "localhost";
    };
    std::vector<std::string> bodies;
    auto server = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 3; ++i)
        {
            io.spawn(pace::http3::serve_connection(co_await listener.accept(), std::ref(handler)));
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        for (std::uint8_t method : {0xd1, 0xd4, 0xd1})
        {
            cc.resume = ticket;
            const bool offered_early = static_cast<bool>(cc.resume);
            pace::quic::connection conn(io, cc);
            auto stream =
                co_await conn.connect_early(listener.local_endpoint(), "localhost", pace::as_bytes(request(method)));
            stream.finish_write();
            auto controls = co_await raw_controls(conn);
            const auto response = co_await read_all(stream);
            std::size_t cursor = 0;
            std::string body;
            while (cursor < response.size())
            {
                const auto type = varint(response, cursor), length = varint(response, cursor);
                if (type == 0)
                {
                    body.append(response, cursor, static_cast<std::size_t>(length));
                }
                cursor += static_cast<std::size_t>(length);
            }
            require(conn.early_data_accepted() == offered_early, "HTTP/3 0-RTT state");
            const auto deadline = std::chrono::steady_clock::now() + 1s;
            while (!ticket && std::chrono::steady_clock::now() < deadline)
            {
                co_await io.sleep_for(1ms);
            }
            require(ticket != nullptr, "HTTP/3 TLS ticket did not arrive");
            bodies.push_back(body);
            conn.close();
        }
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    CHECK(bodies == std::vector<std::string>{"ok", "Too Early\n", "ok"});
    // The 1-RTT GET and the early GET reach the handler; the early POST does not.
    CHECK(handled == std::vector<std::pair<std::string, bool>>{{"GET", false}, {"GET", true}});
}
#endif

#ifdef PACE_HAS_TLS
TEST_CASE("HTTP/3 URL clients and servers take a native TLS configuration")
{
    using namespace std::chrono_literals;
    auto load = [](const char* name)
    {
        std::ifstream input(certificates() / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    pace::tls::config sc, cc;
    const auto key = load("localhost-key.pem");
    sc.identity = std::make_shared<pace::crypto::credentials>(
        pace::crypto::certificates_from_pem(load("localhost.pem")),
        pace::as_bytes(key)
    );
    sc.alpn = {"h3"};
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(load("ca.pem")).front());
    cc.trust = trust; // ALPN is supplied by the HTTP/3 client.
    std::vector<std::string> lines;
    cc.key_log = [&](std::string_view line) { lines.emplace_back(line); };
    pace::io_context io;
    auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, sc);
    std::string body;
    io.spawn(
        pace::http3::serve(
            listener,
            [](pace::http::request request) -> pace::task<pace::http::response>
            { co_return pace::http::response{.body = "native " + request.target}; }
        )
    );
    // A named lambda: the coroutine refers to its captures for as long as it runs.
    auto client = [&]() -> pace::task<void>
    {
        const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/path";
        body = (co_await pace::http3::async_get(io, cc, url)).body;
#ifdef PACE_HAS_DNS
        const auto hostname_url = "https://localhost:" + std::to_string(listener.local_endpoint().port) + "/hostname";
        require(
            (co_await pace::http3::async_get(io, cc, hostname_url)).body == "native /hostname",
            "hostname QUIC connection"
        );
#endif
        listener.close();
        io.stop();
    };
    io.spawn(client());
    io.run();
    CHECK(body == "native /path");
    CHECK_FALSE(lines.empty()); // The caller's configuration, not a default one, made the connection.
}
#endif

TEST_CASE("HTTP/3 requests work over a mutually authenticated QUIC connection")
{
    fixture test(pace::test::certificates());
    const auto certs = pace::test::certificates();
    test.client.identity = pace::crypto::credentials::from_pem_files(
        (certs / "client-ed25519.pem").string(),
        (certs / "client-ed25519-key.pem").string()
    );
    test.server.client_auth = pace::tls::client_authentication::require;
    test.server.trust = pace::crypto::trust_store(pace::crypto::trust_roots::none)
                            .with_roots_from_pem_file((certs / "client-ca.pem").string());
    auto listener = pace::quic::listen(test.io, {"127.0.0.1", 0}, test.server);
    auto serve = [&]() -> pace::task<void>
    {
        auto peer = co_await listener.accept();
        CHECK(peer.peer_certificates() == test.client.identity->chain());
        co_await pace::http3::serve_connection(
            std::move(peer),
            pace::http::make_handler([] { return pace::http::text("verified"); })
        );
    };
    auto fetch = [&]() -> pace::task<void>
    {
        const auto url = "https://127.0.0.1:" + std::to_string(listener.local_endpoint().port) + "/";
        const auto reply = co_await pace::http3::async_get(test.io, test.client, url);
        CHECK(reply.body == "verified");
        test.io.stop();
    };
    test.io.spawn(serve());
    test.io.spawn(fetch());
    test.io.run();
}

TEST_CASE("a one-shot HTTP/3 GET sends its close before its pace::run entry returns")
{
    // The client's context stops as soon as its entry returns. A CONNECTION_CLOSE that is only queued then never
    // leaves, and the server would wait for the QUIC idle timeout (30 seconds).
    fixture test(certificates());
    const auto endpoint = test.listener->local_endpoint();
    auto served = std::chrono::steady_clock::time_point::max();
    auto serve = [&]() -> pace::task<void>
    {
        try
        {
            co_await pace::with_deadline(
                pace::deadline::after(5s),
                pace::http3::serve_connection(
                    co_await test.listener->accept(),
                    pace::http::make_handler([] { return pace::http::text("ok"); })
                )
            );
            served = std::chrono::steady_clock::now();
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): `served` stays unset and the check fails
        {
        }
        test.io.stop();
    };
    test.io.spawn(serve());
    std::thread server([&] { test.io.run(); });
    pace::http::response reply;
    try
    {
        reply = pace::run(
            [&]() -> pace::task<pace::http::response>
            {
                auto connection = co_await pace::quic::connect(test.client, endpoint, "localhost");
                co_return co_await pace::http3::async_get(std::move(connection), "localhost", "/");
            }
        );
    }
    catch (...)
    {
        test.io.stop();
        server.join();
        throw;
    }
    const auto returned = std::chrono::steady_clock::now();
    server.join();
    CHECK(reply.body == "ok");
    REQUIRE(served != std::chrono::steady_clock::time_point::max());
    CHECK(served - returned < 1s);
}

#ifdef PACE_HAS_HTTP_CLIENT
TEST_CASE("HTTP/3 GOAWAY refuses only higher streams and retires the pooled connection")
{
    fixture test(pace::test::certificates());
    bool complete = false;
    auto exercise = [&]() -> pace::task<void>
    {
        const auto url = "https://127.0.0.1:" + std::to_string(test.listener->local_endpoint().port) + "/";
        pace::http::client pool(test.io, {.version = pace::http::protocol::http3, .http3_tls = test.client});
        pace::channel<bool> first_pending(test.io, 1), release(test.io, 1);
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(3s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        auto peer = co_await test.listener->accept();
                        auto controls = co_await raw_controls(peer);
                        std::vector<pace::quic::stream> peer_controls, requests;
                        while (requests.size() != 2)
                        {
                            auto stream = co_await peer.accept_stream();
                            if (stream.is_unidirectional())
                            {
                                peer_controls.push_back(std::move(stream));
                            }
                            else
                            {
                                require(!(co_await read_all(stream)).empty(), "request missing on GOAWAY peer");
                                requests.push_back(std::move(stream));
                                (void)first_pending.try_send(true);
                            }
                        }
                        require(requests[0].id() == 0 && requests[1].id() == 4, "unexpected client stream IDs");
                        co_await controls.front().write_all(pace::as_bytes(bytes({7, 1, 4})));
                        auto fresh = co_await test.listener->accept();
                        auto answer = group.spawn(
                            pace::http3::serve_connection(
                                std::move(fresh),
                                pace::http::make_handler([] { return pace::http::text("fresh"); })
                            )
                        );
                        (void)co_await release.receive();
                        auto response = bytes({1, 3, 0, 0, 0xd9, 0, 8}) + "accepted";
                        co_await requests.front().write_all(pace::as_bytes(response));
                        requests.front().finish_write();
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
                catch (const pace::http::request_refused&)
                {
                    refused = true;
                }
                require(refused, "GOAWAY did not refuse the higher stream");
                const auto fresh = co_await pool.get(url);
                require(fresh.body == "fresh", "GOAWAY session admitted new work");
                (void)release.try_send(true);
                const auto accepted = co_await std::move(first);
                require(accepted.body == "accepted", "GOAWAY killed an accepted request");
                group.cancel();
            }
        );
        complete = true;
        test.io.stop();
    };
    test.io.spawn(exercise());
    test.io.run();
    require(complete, "HTTP/3 GOAWAY test incomplete");
}
#endif

TEST_CASE("HTTP/3 response starts before upload completes on a shared connection")
{
    fixture test(certificates());
    pace::channel<bool> got_head(test.io, 1);
    const auto message = payload();
    pace::http::router routes;
    routes.post(
        "/duplex",
        [&](pace::http::request, pace::http::body_reader& input, pace::http::body_writer& output) -> pace::task<void>
        {
            pace::http::response head;
            co_await output.start(std::move(head));
            co_await output.write("start");
            std::size_t received = 0;
            for (auto chunk = co_await input.read(); !chunk.empty(); chunk = co_await input.read())
            {
                require(message.substr(received, chunk.size()) == chunk, "streamed upload bytes");
                received += chunk.size();
            }
            require(received == message.size(), "streamed upload truncated");
            pace::http::header_map trailers{{"x-received", "yes"}};
            co_await output.finish(std::move(trailers));
        }
    );
    routes.get("/", [] { return pace::http::text("other"); });
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::limits bounds;
        bounds.max_body_bytes = 128;
        pace::http3::connection client(std::move(transport), "localhost", bounds);
        const auto run = [&]() -> pace::task<pace::http::response>
        {
            pace::http::request_stream streaming;
            streaming.content_length = message.size();
            std::size_t sent = 0;
            streaming.upload = [&]() -> pace::task<std::string>
            {
                if (!sent)
                {
                    (void)co_await got_head.receive();
                }
                auto chunk = message.substr(sent, 4096);
                sent += chunk.size();
                co_return chunk;
            };
            streaming.receive = [&](const pace::http::response& head,
                                    pace::http::body_reader& input) -> pace::task<void>
            {
                require(head.status == 200, "streamed response head");
                require((co_await input.read()) == "start", "did not get DATA while waiting to upload");
                (void)got_head.try_send(true);
            };
            pace::http::request post{.method = "POST", .target = "/duplex"};
            co_return co_await client.request(std::move(post), std::move(streaming));
        };
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(8s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto streamed = group.spawn(run());
                auto request = one_request().front();
                const auto other = co_await client.request(std::move(request));
                require(other.body == "other", "stream delayed a concurrent request");
                const auto result = co_await std::move(streamed);
                require(result.trailers.size() == 1 && result.trailers[0].value == "yes", "missing streamed trailer");
            }
        );
        co_await client.close_gracefully();
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
}

TEST_CASE("HTTP/3 shared replies preserve the current media type while reusing file metadata")
{
    fixture test(certificates());
    const auto data = std::make_shared<const std::string>(4096, 's');
    pace::http::router routes;
    routes.get(
        "/file",
        [&](const pace::http::request& req)
        {
            pace::http::response reply;
            reply.shared_body = data;
            reply.headers = {{"ETag", "\"version\""}, {"Vary", "Accept-Encoding"}};
            reply.content_type = "application/octet-stream";
            if (req.header("accept") == "text/css")
            {
                reply.content_type = "text/css";
            }
            else if (req.header("accept") == "image/svg+xml")
            {
                reply.headers.push_back({"Content-Type", "image/svg+xml"});
            }
            return reply;
        }
    );
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        for (const auto* type : {
                 "application/octet-stream",
                 "application/octet-stream",
                 "text/css",
                 "text/css",
                 "image/svg+xml",
                 "application/octet-stream",
             })
        {
            pace::http::request request{.method = "GET", .target = "/file"};
            request.headers.append("accept", type);
            const auto reply = co_await client.request(std::move(request));
            require(reply.status == 200 && reply.content_type == type, "stale shared response media type");
            require(reply.body == *data && reply.header("content-length") == "4096", "shared response content");
            require(reply.header("etag") == "\"version\"" && reply.header("date").size() == 29, "shared metadata");
        }
        co_await client.close_gracefully();
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
}

TEST_CASE("HTTP/3 keeps immutable response storage until all DATA has been supplied")
{
    fixture test(certificates());
    const std::string payload(128 * 1024 + 27, 'h');
    pace::http::router routes;
    routes.get("/", [&] { return pace::http::response{.shared_body = std::make_shared<const std::string>(payload)}; });
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        pace::http::request head{.method = "HEAD", .target = "/"};
        const auto metadata = co_await client.request(std::move(head));
        require(metadata.body.empty() && metadata.representation_length == payload.size(), "HTTP/3 HEAD length");
        pace::http::request get{.method = "GET", .target = "/"};
        const auto reply = co_await client.request(std::move(get));
        require(reply.status == 200 && reply.body == payload && !reply.shared_body, "lost shared content");
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
}

TEST_CASE("HTTP/3 releases a copied response before its FIN is acknowledged during drain")
{
    std::weak_ptr<const std::string> body;
    std::optional<bool> released;
    fixture test(certificates());
    pace::http::router routes;
    routes.get(
        "/",
        [&]
        {
            // QUIC copies this small body. Only the HTTP layer could still be holding it.
            auto data = std::make_shared<const std::string>("copied");
            body = data;
            return pace::http::response{.shared_body = std::move(data)};
        }
    );
    auto exercise = [&]() -> pace::task<void>
    {
        pace::quic::transport_options options;
        options.qlog.emplace(
            [&](std::string_view) -> pace::quic::trace::qlog::writer
            {
                return [&](std::string_view record)
                {
                    // The client cannot have acknowledged its first receipt of the response FIN yet.
                    if (!released.has_value() && record.find("quic:packet_received") != std::string_view::npos
                        && record.find("\"stream_id\":0,") != std::string_view::npos
                        && record.find("\"fin\":true") != std::string_view::npos)
                    {
                        released = body.expired();
                    }
                };
            }
        );
        auto transport =
            co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost", options);
        const auto replies = co_await pace::http3::async_exchange(std::move(transport), "localhost", one_request());
        require(replies.size() == 1 && replies[0].body == "copied", "drain interrupted the response");
        test.io.stop();
    };
    pace::http3::limits bounds;
    bounds.max_requests_per_connection = 1;
    test.io.spawn(pace::http3::serve(*test.listener, routes, {.bounds = bounds}));
    test.io.spawn(exercise());
    test.io.run();
    REQUIRE(released.has_value());
    CHECK(released.value_or(false));
}

TEST_CASE("HTTP/3 preserves concurrent large responses while a paused reader waits for a small sibling")
{
    fixture test(certificates());
    constexpr std::size_t streams = 8;
    const auto content = [](std::size_t id)
    {
        std::string data(512 * 1024, '\0');
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            data[i] = static_cast<char>((i + (i >> 8) + 17 * (i >> 16) + 31 * id) & 255);
        }
        return data;
    };
    std::deque<pace::async_event> gates;
    for (std::size_t i = 0; i < streams; ++i)
    {
        gates.emplace_back(test.io);
    }
    std::size_t arrived = 0, completed = 0;
    const auto handle = [&](const pace::http::request& request) -> pace::task<pace::http::response>
    {
        if (request.target == "/small")
        {
            co_return pace::http::response{.body = "sibling"};
        }
        const auto id = std::stoul(request.target.substr(1));
        // Release the large responses together, independently of packet timing.
        if (++arrived < streams)
        {
            co_await gates.at(id).wait();
        }
        else
        {
            for (auto& gate : gates)
            {
                gate.set();
            }
        }
        if (id % 2 == 0)
        {
            co_return pace::http::response{.shared_body = std::make_shared<const std::string>(content(id))};
        }
        co_return pace::http::response{.body = content(id)};
    };
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        pace::async_event paused(test.io), resume(test.io);
        const auto read_first = [&]() -> pace::task<void>
        {
            const auto expected = content(0);
            std::size_t received = 0;
            pace::http::request_stream stream;
            stream.receive = [&](const pace::http::response& head, pace::http::body_reader& reader) -> pace::task<void>
            {
                require(head.status == 200, "paused response status");
                for (auto part = co_await reader.read(); !part.empty(); part = co_await reader.read())
                {
                    require(std::string_view(expected).substr(received, part.size()) == part, "paused response bytes");
                    if (!received)
                    {
                        paused.set();
                        co_await resume.wait();
                    }
                    received += part.size();
                }
            };
            (void)co_await client.request({.method = "GET", .target = "/0"}, std::move(stream));
            require(received == expected.size(), "paused response truncated");
            ++completed;
        };
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(15s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(read_first());
                for (std::size_t id = 1; id < streams; ++id)
                {
                    (void)group.spawn(
                        [&, id]() -> pace::task<void>
                        {
                            const auto reply =
                                co_await client.request({.method = "GET", .target = "/" + std::to_string(id)});
                            require(reply.status == 200 && reply.body == content(id), "concurrent response bytes");
                            ++completed;
                        }
                    );
                }
                co_await paused.wait();
                const auto small = co_await client.request({.method = "GET", .target = "/small"});
                require(small.status == 200 && small.body == "sibling", "small response while reader paused");
                resume.set();
            }
        );
        co_await client.close_gracefully();
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, handle));
    test.io.spawn(exercise());
    test.io.run();
    CHECK(completed == streams);
}

TEST_CASE("HTTP/3 batched exact routes retain fresh queries and recheck methods, captures and misses")
{
    fixture test(certificates());
    pace::http::router routes;
    routes.get(
        "/read",
        [](const pace::http::request& req) { return pace::http::text("read:" + std::string(req.query())); }
    );
    routes.post("/read", [](const pace::http::request& req) { return pace::http::text("write:" + req.body); });
    routes.get(
        "/read/:id",
        [](const pace::http::request& req) { return pace::http::text("item:" + std::string(req.path_param("id"))); }
    );
    bool complete = false;
    auto exercise = [&]() -> pace::task<void>
    {
        auto connection = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        std::vector<pace::http::request> batch;
        for (std::size_t i = 0; i < 6; ++i)
        {
            batch.push_back({.method = "GET", .target = "/read?first"});
            batch.push_back({.method = "GET", .target = "/read?" + std::to_string(i)});
            batch.push_back({.method = "POST", .target = "/read", .body = "body"});
            batch.push_back({.method = "GET", .target = "/read/" + std::to_string(i)});
            batch.push_back({.method = "GET", .target = "/missing"});
        }
        const auto replies = co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(batch));
        REQUIRE(replies.size() == 30);
        for (std::size_t i = 0; i < 6; ++i)
        {
            CHECK(replies[i * 5].body == "read:first");
            CHECK(replies[i * 5 + 1].body == "read:" + std::to_string(i));
            CHECK(replies[i * 5 + 2].body == "write:body");
            CHECK(replies[i * 5 + 3].body == "item:" + std::to_string(i));
            CHECK(replies[i * 5 + 4].status == 404);
        }
        complete = true;
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
    REQUIRE(complete);
}

TEST_CASE("HTTP/3 routes requests by authority and returns 421 for a different SNI")
{
    fixture test(certificates());
    pace::http::router routes, local, other;
    local.get("/", [] { return pace::http::text("local"); });
    other.get("/", [] { return pace::http::text("other"); });
    routes.host("localhost", std::move(local));
    routes.host("other.example", std::move(other));
    auto exercise = [&]() -> pace::task<void>
    {
        for (const auto& authority : {"localhost", "other.example"})
        {
            auto transport =
                co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
            const auto reply = co_await pace::http3::async_get(std::move(transport), authority);
            require(reply.status == (std::string_view(authority) == "localhost" ? 200 : 421), "virtual host status");
        }
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
}

TEST_CASE("HTTP/3 extended CONNECT carries a byte stream and closes its write side")
{
    fixture test(certificates());
    pace::http::router routes;
    routes.add(
        "CONNECT",
        "/tunnel",
        [](pace::http::request req, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            require(req.connect_protocol == "example", "missing extended CONNECT protocol");
            require(req.form == pace::http::target_form::origin, "extended CONNECT has an origin-form path");
            bool refused = false;
            try
            {
                (void)co_await writer.accept_tunnel(pace::http::response{}, pace::http::tunnel_ownership::owned);
            }
            catch (const std::logic_error&)
            {
                refused = true;
            }
            require(refused, "HTTP/3 handed a stream to an owned tunnel");
            auto tunnel = co_await writer.accept_tunnel(pace::http::response{});
            std::array<std::byte, 32> input;
            while (const auto count = co_await tunnel.read_some(input))
            {
                co_await tunnel.write_all(std::span(input).first(count));
            }
            co_await tunnel.shutdown_write();
        }
    );
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        pace::http::request_stream declined;
        declined.receive = [](const pace::http::response& head, pace::http::body_reader&) -> pace::task<void>
        {
            require(head.status == 501, "unsupported extended CONNECT status");
            co_return;
        };
        pace::http::request unknown{.method = "CONNECT", .target = "/unsupported"};
        unknown.connect_protocol = "unknown";
        (void)co_await client.request(std::move(unknown), std::move(declined));
        pace::http::request req{.method = "CONNECT", .target = "/tunnel"};
        req.connect_protocol = "example";
        auto tunnel = co_await client.open_tunnel(std::move(req));
        co_await tunnel.write_all(pace::as_bytes("hello"));
        co_await tunnel.shutdown_write();
        std::array<std::byte, 32> input;
        std::string answer;
        while (const auto count = co_await tunnel.read_some(input))
        {
            answer += pace::as_string_view(std::span(input).first(count));
        }
        require(answer == "hello", "CONNECT byte stream mismatched");
        co_await client.close_gracefully();
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
}

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("HTTP/3 WebSocket negotiates a subprotocol and exchanges a message")
{
    fixture test(certificates());
    pace::http::router routes;
    routes.add(
        "CONNECT",
        "/ws",
        pace::websocket::accept_handler(
            [](pace::websocket::tunneled_stream& stream) -> pace::task<void>
            {
                co_await pace::test::push_while_reading(stream);
                const auto incoming = co_await stream.receive();
                require(incoming && ws_text(*incoming) == "hello", "WebSocket request");
                co_await stream.send_text(ws_text(*incoming));
                (void)co_await stream.receive();
            },
            {"echo"}
        )
    );
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        const std::vector<std::string> protocols{"unused", "echo"};
        co_await pace::websocket::connect(
            client,
            "/ws",
            [](pace::websocket::tunneled_stream& stream) -> pace::task<void>
            {
                require(stream.selected_protocol() == "echo", "WebSocket subprotocol");
                co_await pace::test::acknowledge_push(stream);
                co_await stream.send_text("hello");
                const auto reply = co_await stream.receive();
                require(reply && ws_text(*reply) == "hello", "WebSocket reply");
                co_await stream.send_close();
                (void)co_await stream.receive();
            },
            protocols
        );
        co_await client.close_gracefully();
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(exercise());
    test.io.run();
}
#endif

TEST_CASE("HTTP/3 aggregate body rejection leaves the connection usable")
{
    fixture test(certificates());
    pace::http3::limits bounds;
    bounds.max_body_bytes = 1024;
    bounds.max_buffered_body_bytes = 64;
    const auto echo =
        pace::http::make_handler([](pace::http::request request) { return pace::http::text(std::move(request.body)); });
    auto exercise = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        pace::http::request large{.method = "POST", .target = "/", .body = std::string(128, 'x')};
        bool reset = false;
        try
        {
            (void)co_await client.request(std::move(large));
        }
        catch (const pace::http::protocol_error&)
        {
            reset = true;
        }
        require(reset, "aggregate limit admitted an oversized request");
        pace::http::request small{.method = "POST", .target = "/", .body = "within budget"};
        const auto answer = co_await client.request(std::move(small));
        require(answer.body == "within budget", "stream reset poisoned another request");
        co_await client.close_gracefully();
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, echo, {.bounds = bounds}));
    test.io.spawn(exercise());
    test.io.run();
}

TEST_CASE("HTTP/3 reset budget limits malformed requests on a single connection")
{
    fixture test(certificates());
    test_signal finished{test.io};
    pace::http3::limits limits;
    limits.max_resets_per_window = 1;
    auto serve = [&]() -> pace::task<void>
    {
        const auto handler = pace::http::make_handler([] { return pace::http::text("unexpected handler"); });
        try
        {
            co_await pace::http3::serve_connection(co_await test.listener->accept(), handler, {.bounds = limits});
        }
        catch (const pace::http3::wire::connection_error& error)
        {
            require(error.code == pace::http3::wire::excessive_load, "wrong reset budget error");
            finished.set();
        }
    };
    auto exercise = [&]() -> pace::task<void>
    {
        auto client = co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(client);
        // Two :method fields in the same QPACK field section.
        const auto request = bytes({1, 17, 0, 0, 0xd1, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        auto first = co_await client.open_stream();
        auto second = co_await client.open_stream();
        co_await first.write_all(pace::as_bytes(request));
        first.finish_write();
        co_await second.write_all(pace::as_bytes(request));
        second.finish_write();
        co_await finished.wait();
        test.io.stop();
    };
    test.io.spawn(serve());
    test.io.spawn(exercise());
    test.io.run();
    require(finished.ready, "server did not enforce reset budget");
}

TEST_CASE("HTTP/3 graceful drain delivers a FIN after the last DATA was acknowledged")
{
    fixture test(certificates());
    pace::channel<bool> finish(test.io, 1);
    pace::http::router routes;
    routes.get(
        "/",
        [&](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            co_await writer.start(pace::http::response{}, 4);
            co_await writer.write("tail");
            (void)co_await finish.receive();
        }
    );
    pace::http3::limits bounds;
    bounds.max_requests_per_connection = 1;
    bool complete = false;
    auto exchange = [&]() -> pace::task<void>
    {
        auto connection = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(connection);
        auto stream = co_await connection.open_stream();
        auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        co_await stream.write_all(pace::as_bytes(request));
        stream.finish_write();
        std::array<char, 256> buffer{};
        std::string response;
        while (!response.ends_with("tail"))
        {
            const auto size = co_await stream.read_some(pace::as_writable_bytes(buffer));
            require(size != 0, "FIN arrived before response body");
            response.append(buffer.data(), size);
        }
        // Let the transport ACK the DATA while the handler is still suspended.
        co_await test.io.sleep_for(100ms);
        (void)finish.try_send(true);
        require((co_await stream.read_some(pace::as_writable_bytes(buffer))) == 0, "response did not end with FIN");
        complete = true;
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes, {.bounds = bounds}));
    test.io.spawn(exchange());
    test.io.run();
    REQUIRE(complete);
}

TEST_CASE("HTTP/3 batch waits for a flow-controlled upload after an early response")
{
    fixture test(certificates());
    const std::string upload(800 * 1024, 'a');
    bool received = false;
    pace::channel<bool> finished(test.io, 1);
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto controls = co_await raw_controls(connection);
        std::vector<pace::quic::stream> peer_controls;
        for (;;)
        {
            auto stream = co_await connection.accept_stream();
            if (stream.is_unidirectional())
            {
                peer_controls.push_back(std::move(stream));
                continue;
            }
            auto response = bytes({1, 3, 0, 0, 0xd9, 0, 2}) + "ok";
            co_await stream.write_all(pace::as_bytes(response));
            stream.finish_write();
            co_await test.io.sleep_for(100ms);
            auto request = co_await read_all(stream);
            received = std::count(request.begin(), request.end(), 'a') >= static_cast<std::ptrdiff_t>(upload.size());
            (void)co_await finished.receive();
            break;
        }
    };
    auto exchange = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(5s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto peer = group.spawn(server());
                auto connection =
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
                auto batch = one_request();
                batch[0].method = "POST";
                batch[0].body = upload;
                auto replies =
                    co_await pace::http3::async_exchange(std::move(connection), "localhost", std::move(batch));
                require(replies.front().body == "ok", "early response not delivered");
                (void)finished.try_send(true);
                co_await std::move(peer);
            }
        );
        test.io.stop();
    };
    test.io.spawn(exchange());
    test.io.run();
    CHECK(received);
}

TEST_CASE("HTTP/3 accepts peer critical streams behind a full request queue")
{
    using namespace pace;
    fixture test(certificates());
    auto run = [&]() -> task<void>
    {
        auto connection = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto peer = co_await test.listener->accept();
        std::string request;
        const auto fields = bytes({0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        http3::wire::append_frame(request, 1, fields);

        // Queue one complete request and enough incomplete HEADERS to fill transport admission.
        std::vector<quic::stream> requests;
        for (std::size_t i = 0; i < 46; ++i)
        {
            auto stream = co_await connection.open_stream();
            const std::string_view input = i == 0 ? std::string_view(request) : std::string_view(request).substr(0, 1);
            co_await stream.write_all(as_bytes(input));
            if (i == 0)
            {
                stream.finish_write();
            }
            co_await stream.drain();
            requests.push_back(std::move(stream));
        }
        auto controls = co_await raw_controls(connection);
        for (auto& stream : controls)
        {
            co_await stream.drain();
        }
        const auto handler = http::make_handler([] { return http::response{.body = "ok"}; });
        co_await with_task_group(
            {.deadline = deadline::after(5s)},
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(http3::serve_connection(std::move(peer), handler));
                const auto response = co_await read_all(requests.front());
                CHECK(response.ends_with("ok"));
                const auto refused = co_await as_result(read_all(requests.back()));
                CHECK_FALSE(refused);
                CHECK(quic::detail::driver::peer_reset(requests.back()) == http3::wire::request_rejected);
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
}

TEST_CASE("HTTP/3 exposes peer refusal as a replayable request error")
{
    fixture test(certificates());
    bool refused = false;
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto controls = co_await raw_controls(connection);
        std::vector<pace::quic::stream> peer_controls;
        for (;;)
        {
            auto stream = co_await connection.accept_stream();
            if (stream.is_unidirectional())
            {
                peer_controls.push_back(std::move(stream));
                continue;
            }
            stream.reset(pace::http3::wire::request_rejected);
            pace::channel<bool> keep_open(test.io, 1);
            (void)co_await keep_open.receive();
            break;
        }
    };
    auto exchange = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(5s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(server());
                auto transport =
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
                try
                {
                    (void)co_await pace::http3::async_get(std::move(transport), "localhost");
                }
                catch (const pace::http::request_refused&)
                {
                    refused = true;
                }
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(exchange());
    test.io.run();
    CHECK(refused);
}

TEST_CASE("HTTP/3 preserves an early 413 after the peer stops the upload")
{
    fixture test(certificates());
    pace::channel<bool> waiting(test.io, 1), response_head(test.io, 1);
    bool stopped = false, cancelled = false, received = false;
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto controls = co_await raw_controls(connection);
        std::vector<pace::quic::stream> peer_controls;
        for (;;)
        {
            auto stream = co_await connection.accept_stream();
            if (stream.is_unidirectional())
            {
                peer_controls.push_back(std::move(stream));
                continue;
            }
            (void)co_await waiting.receive();
            stopped = pace::quic::detail::driver::stop_read(stream, pace::http3::wire::no_error);
            // QPACK literal :status=413 and a short response body.
            auto response = bytes({1, 8, 0, 0, 0x5f, 9, 3, '4', '1', '3', 0, 4}) + "stop";
            co_await test.io.sleep_for(30ms);
            co_await stream.write_all(pace::as_bytes(response));
            stream.finish_write();
            if (!stopped)
            {
                (void)co_await read_all(stream);
            }
            pace::channel<bool> keep_open(test.io, 1);
            (void)co_await keep_open.receive();
            break;
        }
    };
    auto exchange = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(5s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(server());
                auto transport =
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
                pace::http3::connection client(std::move(transport), "localhost");
                pace::http::request_stream body;
                body.upload = [&]() -> pace::task<std::string>
                {
                    (void)waiting.try_send(true);
                    try
                    {
                        (void)co_await response_head.receive();
                    }
                    catch (const std::system_error& error)
                    {
                        cancelled = error.code() == std::errc::operation_canceled;
                        throw;
                    }
                    co_return "";
                };
                body.receive = [&](const pace::http::response& head, pace::http::body_reader& input) -> pace::task<void>
                {
                    require(head.status == 413, "early response status");
                    if (!stopped)
                    {
                        (void)response_head.try_send(true);
                    }
                    received = (co_await input.read()) == "stop" && (co_await input.read()).empty();
                };
                pace::http::request request{.method = "POST", .target = "/"};
                const auto reply = co_await client.request(std::move(request), std::move(body));
                require(reply.status == 413, "early response was discarded");
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(exchange());
    test.io.run();
    CHECK(received);
    CHECK(stopped);
    CHECK(cancelled == stopped);
}

TEST_CASE("HTTP/3 returns the single request slot while retiring completed streams")
{
    fixture test(certificates());
    pace::http3::limits bounds;
    bounds.max_concurrent_streams = 1;
    bounds.max_concurrent_handlers = 1;
    constexpr unsigned requests = 32;
    unsigned replies = 0;
    auto exchange = [&]() -> pace::task<void>
    {
        auto connection = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(connection);
        const auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        for (unsigned i = 0; i < requests; ++i)
        {
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(pace::as_bytes(request));
            stream.finish_write();
            // Open the next stream as soon as the response arrives, without
            // waiting for the peer to retire this stream's acknowledged data.
            const auto response = co_await read_all(stream);
            require(response.ends_with("ok"), "lost HTTP/3 request slot");
            ++replies;
        }
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, echo, {.bounds = bounds}));
    test.io.spawn(exchange());
    test.io.run();
    CHECK(replies == requests);
}

TEST_CASE("HTTP/3 retires acknowledged batches while a slow response and a reset leave gaps")
{
    fixture test(certificates());
    const auto large = std::make_shared<const std::string>(payload());
    auto handler = [&](const pace::http::request& request)
    {
        return request.target == "/slow" ? pace::http::response{.shared_body = large}
                                         : pace::http::response{.body = "ok"};
    };
    bool complete = false;
    auto exchange = [&]() -> pace::task<void>
    {
        using namespace pace::http3::wire;
        auto connection = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(connection);
        auto slow = co_await connection.open_stream();
        std::string held;
        append_frame(held, 1, bytes({0, 0, 0xd1, 0xd7, 0x51, 5}) + "/slow" + bytes({0x50, 9}) + "localhost");
        co_await slow.write_all(pace::as_bytes(held));
        slow.finish_write();
        // Keep the first response beyond its stream window while siblings
        // retire and QUIC must grant additional stream credit.
        const auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        for (unsigned round = 0; round < 12; ++round)
        {
            std::vector<pace::quic::stream> group;
            for (unsigned index = 0; index < 12; ++index)
            {
                auto stream = co_await connection.open_stream();
                co_await stream.write_all(pace::as_bytes(request));
                stream.finish_write();
                if (index == round)
                {
                    stream.reset(request_cancelled);
                }
                else
                {
                    group.push_back(std::move(stream));
                }
            }
            for (auto& stream : group)
            {
                const auto reply = co_await read_all(stream);
                require(reply.ends_with("ok"), "retired the wrong HTTP/3 response");
            }
        }
        const auto reply = co_await read_all(slow);
        std::string_view rest(reply);
        std::string received;
        while (!rest.empty())
        {
            frame_header frame{};
            require(read_frame_header(rest, frame) && frame.length <= rest.size(), "incomplete HTTP/3 response");
            if (frame.type == 0)
            {
                received.append(rest.substr(0, frame.length));
            }
            rest.remove_prefix(frame.length);
        }
        require(received == *large, "lost a blocked HTTP/3 response");
        complete = true;
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, handler));
    test.io.spawn(exchange());
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 request reset frees a buffered handler slot")
{
    fixture test(certificates());
    pace::channel<bool> started(test.io, 1);
    bool cancelled = false, completed = false;
    auto handler = [&](pace::http::request request) -> pace::task<pace::http::response>
    {
        if (request.target == "/cancel")
        {
            (void)started.try_send(true);
            try
            {
                co_await test.io.sleep_for(20s);
            }
            catch (const std::system_error& error)
            {
                cancelled = error.code() == std::errc::operation_canceled;
                throw;
            }
        }
        co_return pace::http::text("next");
    };
    auto exchange = [&]() -> pace::task<void>
    {
        auto transport = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection client(std::move(transport), "localhost");
        pace::cancellation_source stop;
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(4s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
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
                pace::http::request request{.method = "GET", .target = "/"};
                const auto reply = co_await client.request(std::move(request));
                completed = reply.body == "next";
            }
        );
        test.io.stop();
    };
    pace::http3::limits bounds;
    bounds.max_concurrent_handlers = 1;
    test.io.spawn(pace::http3::serve(*test.listener, handler, {.bounds = bounds}));
    test.io.spawn(exchange());
    test.io.run();
    CHECK(cancelled);
    CHECK(completed);
}

namespace
{
using pace::http3::wire::append_frame;
using pace::http3::wire::body_chunk;
using pace::http3::wire::connection_error;
using pace::http3::wire::engine;
using pace::http3::wire::stream_id;
using pace::http3::wire::write_varint;

struct wire_events
{
    std::string large = std::string(128 * 1024, 'a');
    std::string_view small = "ok";
    std::vector<std::pair<stream_id, std::uint64_t>> resets;

    void on_headers(stream_id, pace::http::header_map&&, bool)
    {
    }

    std::size_t on_data(stream_id, std::string_view data)
    {
        return data.size();
    }

    void on_end_stream(stream_id)
    {
    }

    void on_output_consumed(stream_id, std::size_t)
    {
    }

    void on_reset(stream_id id, std::uint64_t code)
    {
        resets.emplace_back(id, code);
    }

    void on_goaway(stream_id)
    {
    }

    void on_credit(stream_id, std::size_t)
    {
    }

    body_chunk provide(stream_id id)
    {
        return {id == 4 ? std::string_view(large) : small, nullptr, true};
    }
};

using wire_engine = engine<wire_events>;

std::uint64_t frame_error_for(wire_engine& conn, stream_id id, std::string_view input)
{
    try
    {
        (void)conn.read(id, input, false);
        return pace::http3::wire::no_error;
    }
    catch (const connection_error& error)
    {
        return error.code;
    }
}

std::string request_head()
{
    return bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
}

pace::task<std::uint64_t> read_server_goaway(pace::quic::connection& client, std::vector<pace::quic::stream>& retained)
{
    using namespace pace::http3::wire;
    // Keep both QPACK streams alive if they arrive before the control stream.
    do
    {
        retained.emplace_back(co_await client.accept_stream());
    } while (retained.back().id() != 3);
    std::array<char, 128> buffer{};
    std::string input;
    for (;;)
    {
        auto n = co_await retained.back().read_some(pace::as_writable_bytes(buffer));
        require(n && input.size() < 4096, "missing GOAWAY on the HTTP/3 control stream");
        input.append(buffer.data(), n);
        std::string_view rest(input);
        std::uint64_t id = 0;
        require(read_varint(rest, id) && id == 0, "expected control stream");
        frame_header frame{};
        bool settings = false;
        while (read_frame_header(rest, frame) && frame.length <= rest.size())
        {
            auto value = rest.substr(0, frame.length);
            rest.remove_prefix(frame.length);
            if (frame.type == 7)
            {
                require(settings && read_varint(value, id) && value.empty(), "invalid GOAWAY after SETTINGS");
                co_return id;
            }
            settings = settings || frame.type == 4;
        }
    }
}

void priority_update(std::string& output, std::uint64_t id, std::string_view value)
{
    std::string payload;
    write_varint(payload, id);
    payload.append(value);
    append_frame(output, 0xf0700, payload);
}
} // namespace

TEST_CASE("HTTP/3 DATAGRAM requires both SETTINGS and rejects a value greater than one")
{
    using namespace pace::http3::wire;
    wire_events calls;
    for (const bool local : {false, true})
    {
        for (const bool peer : {false, true})
        {
            wire_engine conn(true, {}, calls, local);
            conn.bind({3, 7, 11});
            CHECK_FALSE(conn.datagrams());
            (void)conn.read(2, bytes({0, 4, 2, 0x33, static_cast<std::uint8_t>(peer)}), false);
            CHECK(conn.datagrams() == (local && peer));
        }
    }
    wire_engine conn(true, {}, calls);
    conn.bind({3, 7, 11});
    CHECK(frame_error_for(conn, 2, bytes({0, 4, 2, 0x33, 2})) == settings_error);
}

TEST_CASE("HTTP/3 rejected datagram CONNECT carries an ordinary response body")
{
    using namespace pace;
    fixture test(certificates());
    bool complete = false;
    const auto settings = bytes({8, 1});
    auto peer = [&]() -> task<void>
    {
        auto connection = co_await test.listener->accept();
        auto controls = co_await raw_controls(connection, settings);
        std::vector<quic::stream> incoming_controls;
        auto stream = co_await connection.accept_stream();
        while (stream.is_unidirectional())
        {
            incoming_controls.push_back(std::move(stream));
            stream = co_await connection.accept_stream();
        }
        std::string response;
        append_frame(response, 1, bytes({0, 0, 0x27, 0}) + ":status" + bytes({3}) + "407");
        append_frame(response, 0, "proxy credentials required");
        co_await stream.write_all(as_bytes(response));
        stream.finish_write();
        while (!quic::detail::driver::peer_reset(stream))
        {
            co_await quic::detail::driver::wait_events(stream);
        }
        require(
            quic::detail::driver::peer_reset(stream) == http3::wire::request_cancelled,
            "the rejection body was parsed as a capsule"
        );
        complete = true;
        test.io.stop();
    };
    auto run = [&]() -> task<void>
    {
        auto transport = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        http3::connection client(std::move(transport), "localhost");
        try
        {
            (void)co_await client.open_datagrams(
                {.method = "CONNECT", .target = "/", .version = {}, .body = {}, .connect_protocol = "connect-udp"}
            );
            throw test::failure("HTTP/3 accepted a rejected tunnel");
        }
        catch (const std::system_error& error)
        {
            require(
                error.code() == std::errc::permission_denied
                    && std::string_view(error.what()).find("407") != std::string_view::npos,
                error.what()
            );
        }
        // Keep the client transport alive while the peer checks the stream error code.
        co_await test.io.sleep_for(10s);
    };
    test.io.spawn(with_deadline(deadline::after(3s), peer()));
    test.io.spawn(run());
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 GOAWAY closes two datagram tunnels without charging the peer reset budget")
{
    using namespace pace;
    fixture test(certificates());
    const auto settings = bytes({8, 1});
    bool complete = false;
    auto peer = [&]() -> task<void>
    {
        auto connection = co_await test.listener->accept();
        auto controls = co_await raw_controls(connection, settings);
        std::vector<quic::stream> retained;
        for (;;)
        {
            auto stream = co_await connection.accept_stream();
            if (stream.is_unidirectional())
            {
                retained.push_back(std::move(stream));
                continue;
            }
            auto response = bytes({1, 3, 0, 0, 0xd9});
            if (stream.id() == 8)
            {
                co_await controls.front().write_all(as_bytes(bytes({7, 1, 12})));
                append_frame(response, 0, "completed during drain");
                co_await stream.write_all(as_bytes(response));
                stream.finish_write();
                co_await test.io.sleep_for(10s);
                co_return;
            }
            co_await stream.write_all(as_bytes(response));
            retained.push_back(std::move(stream));
        }
    };
    auto run = [&]() -> task<void>
    {
        auto transport = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        http3::connection client(std::move(transport), "localhost", {.max_resets_per_window = 1});
        http::request
            connect{.method = "CONNECT", .target = "/", .version = {}, .body = {}, .connect_protocol = "connect-udp"};
        auto first = co_await client.open_datagrams(connect);
        auto second = co_await client.open_datagrams(std::move(connect));
        const auto response = co_await client.request({.method = "GET", .target = "/", .version = {}, .body = {}});
        require(response.body == "completed during drain", "GOAWAY broke an unrelated request");
        for (auto* tunnel : {&first, &second})
        {
            try
            {
                require(!(co_await tunnel->receive()), "peer sent an unexpected datagram");
            }
            catch (const http::protocol_error& error)
            {
                require(
                    std::string_view(error.what()).starts_with("HTTP/3 request stream rejected or malformed"),
                    error.what()
                );
            }
        }
        complete = true;
        test.io.stop();
    };
    test.io.spawn(peer());
    test.io.spawn(with_deadline(deadline::after(3s), run()));
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 resets a malformed request capsule with H3_MESSAGE_ERROR")
{
    using namespace pace;
    fixture test(certificates());
    const auto routes = http::make_handler(
        [](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            auto tunnel = co_await writer.accept_datagrams();
            (void)co_await tunnel.receive();
        }
    );
    std::optional<std::uint64_t> reset;
    auto run = [&]() -> task<void>
    {
        auto connection = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(connection);
        auto stream = co_await connection.open_stream();
        const auto fields = bytes({0, 0, 0xcf, 0xd7, 0xc1, 0x50, 9}) + "localhost" + bytes({0x27, 2}) + ":protocol"
                            + bytes({11}) + "connect-udp";
        std::string request;
        append_frame(request, 1, fields);
        co_await stream.write_all(as_bytes(request));
        std::array<std::byte, 32> response{};
        require(co_await stream.read_some(response) != 0, "the datagram tunnel was not established");
        std::string broken_capsule;
        append_frame(broken_capsule, 0, bytes({0, 2, 'x'}));
        co_await stream.write_all(as_bytes(broken_capsule));
        stream.finish_write();
        while (!(reset = quic::detail::driver::peer_reset(stream)))
        {
            co_await quic::detail::driver::wait_events(stream);
        }
        test.io.stop();
    };
    test.io.spawn(http3::serve(*test.listener, routes));
    test.io.spawn(with_deadline(deadline::after(3s), run()));
    test.io.run();
    CHECK(reset == http3::wire::message_error);
}

TEST_CASE("HTTP/3 rejects a datagram associated with a byte-only extended CONNECT")
{
    using namespace pace;
    fixture test(certificates());
    http::router router;
    router.add(
        "CONNECT",
        "/",
        [](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            auto stream = co_await writer.accept_tunnel(http::response{.body = {}, .content_type = {}});
            std::array<std::byte, 1> data{};
            (void)co_await stream.read_some(data);
        }
    );
    std::optional<std::uint64_t> reset;
    const auto settings = bytes({0x33, 1});
    auto run = [&]() -> task<void>
    {
        auto connection = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(connection, settings);
        auto stream = co_await connection.open_stream();
        auto fields = bytes({0, 0, 0xcf, 0xd7, 0xc1, 0x50, 9}) + "localhost" + bytes({0x27, 2}) + ":protocol"
                      + bytes({9}) + "websocket";
        std::string request;
        append_frame(request, 1, fields);
        co_await stream.write_all(as_bytes(request));
        std::array<std::byte, 32> response{};
        require(co_await stream.read_some(response) != 0, "the byte tunnel was not established");
        connection.send_datagram(as_bytes(bytes({0, 0})));
        while (!(reset = quic::detail::driver::peer_reset(stream)))
        {
            co_await quic::detail::driver::wait_events(stream);
        }
        test.io.stop();
    };
    test.io.spawn(http3::serve(*test.listener, router));
    test.io.spawn(with_deadline(deadline::after(3s), run()));
    test.io.run();
    CHECK(reset == http3::wire::datagram_error);
}

TEST_CASE("HTTP/3 ignores delayed priorities for retired requests and validates future IDs")
{
    using namespace pace::http3::wire;
    wire_events calls;
    wire_engine conn(true, {}, calls);
    conn.bind({3, 7, 11});
    conn.peer_bidi_limit(100);
    const auto request = request_head();
    for (stream_id id = 0; id < 200; id += 4)
    {
        conn.open_request(id);
        (void)conn.read(id, request, true);
        conn.close(id, no_error);
    }
    auto control = bytes({0, 4, 0});
    for (std::uint64_t id = 0; id < 200; id += 4)
    {
        priority_update(control, id, "u=2");
    }
    CHECK(frame_error_for(conn, 2, control) == no_error);
    control.clear();
    priority_update(control, 400, "u=0");
    CHECK(frame_error_for(conn, 2, control) == id_error);
}

TEST_CASE("HTTP/3 gives a low urgency response a turn during high urgency output")
{
    using namespace pace::http3::wire;
    wire_events calls;
    wire_engine conn(true, {}, calls);
    conn.bind({3, 7, 11});
    conn.peer_bidi_limit(64);
    auto control = bytes({0, 4, 0});
    priority_update(control, 0, "u=7");
    priority_update(control, 4, "u=0");
    (void)conn.read(2, control, false);
    for (const auto id : {0, 4})
    {
        conn.open_request(id);
        (void)conn.read(id, request_head(), true);
        conn.submit(id, {{":status", "200"}}, true);
    }
    std::size_t high_bytes = 0;
    bool served = false;
    for (unsigned i = 0; i < 20; ++i)
    {
        const auto output = conn.write();
        REQUIRE(output.id >= 0);
        if (output.id == 0)
        {
            served = true;
            break;
        }
        std::size_t written = 0;
        for (const auto chunk : output.chunks)
        {
            written += chunk.size();
        }
        if (output.id == 4)
        {
            high_bytes += written;
        }
        conn.advance(output.id, written);
    }
    CHECK(served);
    CHECK(high_bytes >= 64 * 1024);
    CHECK(high_bytes < 96 * 1024);
}

TEST_CASE("HTTP/3 rejects HEADERS in an established CONNECT tunnel")
{
    using namespace pace::http3::wire;
    wire_events calls;
    wire_engine conn(true, {}, calls);
    conn.bind({3, 7, 11});
    conn.peer_bidi_limit(64);
    const auto request = bytes({1, 14, 0, 0, 0xcf, 0x50, 9}) + "localhost";
    REQUIRE(frame_error_for(conn, 0, request) == no_error);
    conn.establish_tunnel(0);
    conn.submit(0, {{":status", "200"}}, true);
    CHECK(frame_error_for(conn, 0, bytes({0, 2, 'o', 'k'})) == no_error);
    CHECK(frame_error_for(conn, 0, bytes({1, 2, 0, 0})) == frame_unexpected);
}

TEST_CASE("HTTP/3 push identifier errors agree across engines")
{
    using namespace pace::http3::wire;
    wire_events calls;
    wire_engine server(true, {}, calls);
    server.bind({3, 7, 11});
    CHECK(frame_error_for(server, 2, bytes({0, 4, 0, 0xd, 1, 1, 0xd, 1})) == no_error);
    CHECK(frame_error_for(server, 2, bytes({0})) == id_error);
    wire_engine client(false, {}, calls);
    client.bind({2, 6, 10});
    CHECK(frame_error_for(client, 3, bytes({1})) == id_error);
    wire_engine cancelled(true, {}, calls);
    cancelled.bind({3, 7, 11});
    CHECK(frame_error_for(cancelled, 2, bytes({0, 4, 0, 3, 1, 0})) == id_error);
    wire_engine trailing(true, {}, calls);
    trailing.bind({3, 7, 11});
    CHECK(frame_error_for(trailing, 2, bytes({0, 4, 0, 0xd, 2, 0, 0})) == frame_error);
    wire_engine settings(true, {}, calls);
    settings.bind({3, 7, 11});
    CHECK(frame_error_for(settings, 2, bytes({0, 4, 4, 0x21, 0, 0x21, 1})) == settings_error);
}

#ifdef PACE_HAS_WEBSOCKET
TEST_CASE("HTTP/3 server WebSocket abort sends H3_REQUEST_CANCELLED")
{
    fixture test(certificates());
    pace::http::router routes;
    routes.add(
        "CONNECT",
        "/",
        pace::websocket::accept_handler(
            [](pace::websocket::tunneled_stream& stream) -> pace::task<void>
            {
                (void)co_await stream.receive();
                stream.close();
            }
        )
    );
    std::optional<std::uint64_t> reset;
    auto run = [&]() -> pace::task<void>
    {
        auto conn = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(conn);
        auto stream = co_await conn.open_stream();
        // Extended CONNECT and a masked, empty WebSocket text message.
        auto field_section = bytes({0, 0, 0xcf, 0xd7, 0xc1, 0x50, 9}) + "localhost" + bytes({0x27, 2}) + ":protocol"
                             + bytes({9}) + "websocket" + bytes({0x27, 14}) + "sec-websocket-version" + bytes({2})
                             + "13";
        std::string frames;
        append_frame(frames, 1, field_section);
        append_frame(frames, 0, bytes({0x81, 0x80, 0, 0, 0, 0}));
        co_await stream.write_all(pace::as_bytes(frames));
        while (!(reset = pace::quic::detail::driver::peer_reset(stream)))
        {
            co_await pace::quic::detail::driver::wait_events(stream);
        }
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(run());
    test.io.run();
    CHECK(reset == pace::http3::wire::request_cancelled);
}
#endif

TEST_CASE("HTTP/3 stops decoding a field section at the configured decoded limit")
{
    using namespace pace::http3::wire;
    wire_events calls;
    pace::http3::limits bounds;
    bounds.max_header_bytes = 4096;
    wire_engine conn(true, bounds, calls);
    conn.bind({3, 7, 11});
    conn.peer_bidi_limit(64);
    const auto request = request_head();
    auto section = request.substr(2) + bytes({0x21, 'x', 0x7f, 0x89, 0x26});
    section.append(5000, 'a');
    // A malformed representation after the oversized field must never be decoded.
    section += bytes({0xff});
    std::string frame;
    append_frame(frame, 1, section);
    CHECK(frame_error_for(conn, 0, frame) == no_error);
    REQUIRE(calls.resets.size() == 1);
    CHECK(calls.resets.front().second == excessive_load);
    conn.close(0, excessive_load);
    CHECK(frame_error_for(conn, 4, request) == no_error);
}

TEST_CASE("HTTP/3 client cancels the upload of a stream refused by GOAWAY")
{
    fixture test(certificates());
    pace::channel<bool> reset_seen(test.io, 1), upload(test.io, 1);
    std::optional<std::uint64_t> reset;
    bool refused = false;
    auto server = [&]() -> pace::task<void>
    {
        auto conn = co_await test.listener->accept();
        auto controls = co_await raw_controls(conn);
        std::vector<pace::quic::stream> peer_controls;
        for (;;)
        {
            auto stream = co_await conn.accept_stream();
            if (stream.is_unidirectional())
            {
                peer_controls.push_back(std::move(stream));
                continue;
            }
            co_await controls.front().write_all(pace::as_bytes(bytes({7, 1, 0})));
            while (!(reset = pace::quic::detail::driver::peer_reset(stream)))
            {
                co_await pace::quic::detail::driver::wait_events(stream);
            }
            (void)reset_seen.try_send(true);
            (void)co_await upload.receive();
            break;
        }
    };
    auto run = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(5s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(server());
                auto transport =
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
                pace::http3::connection client(std::move(transport), "localhost");
                pace::http::request_stream body;
                body.upload = [&]() -> pace::task<std::string>
                {
                    (void)co_await upload.receive();
                    co_return "";
                };
                body.receive = [](const pace::http::response&, pace::http::body_reader&) -> pace::task<void>
                { co_return; };
                try
                {
                    pace::http::request request{.method = "POST", .target = "/"};
                    (void)co_await client.request(std::move(request), std::move(body));
                }
                catch (const pace::http::request_refused&)
                {
                    refused = true;
                }
                (void)co_await reset_seen.receive();
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
    CHECK(refused);
    CHECK(reset == pace::http3::wire::request_cancelled);
}

#ifdef PACE_HAS_HTTP_CLIENT
TEST_CASE("HTTP/3 pooled client retries an explicitly refused buffered request")
{
    fixture test(certificates());
    auto server = [&]() -> pace::task<void>
    {
        auto conn = co_await test.listener->accept();
        auto controls = co_await raw_controls(conn);
        std::vector<pace::quic::stream> peer_controls;
        for (;;)
        {
            auto stream = co_await conn.accept_stream();
            if (stream.is_unidirectional())
            {
                peer_controls.push_back(std::move(stream));
                continue;
            }
            stream.reset(pace::http3::wire::request_rejected);
            break;
        }
        auto next = co_await test.listener->accept();
        co_await pace::http3::serve_connection(
            std::move(next),
            pace::http::make_handler([](const pace::http::request& request) { return pace::http::text(request.body); })
        );
    };
    auto run = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(6s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(server());
                pace::http::client client(test.io, {.version = pace::http::protocol::http3, .http3_tls = test.client});
                // Keep the retry test independent of the optional DNS module.
                const auto url = "https://127.0.0.1:" + std::to_string(test.listener->local_endpoint().port) + "/";
                const auto response = co_await client.post(url, "replayed", "text/plain");
                CHECK(response.body == "replayed");
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
}
#endif

TEST_CASE("HTTP/3 rejects outgoing trailers on a successful CONNECT")
{
    fixture test(certificates());
    pace::http::router routes;
    routes.add(
        "CONNECT",
        "/",
        [](pace::http::request req, pace::http::body_reader&, pace::http::body_writer& output) -> pace::task<void>
        {
            require(
                req.form == pace::http::target_form::authority && req.target == "localhost:443",
                "HTTP/3 CONNECT target form"
            );
            co_await output.start(pace::http::response{});
            pace::http::header_map trailers{{"x-unexpected", "yes"}};
            co_await output.finish(std::move(trailers));
        }
    );
    auto run = [&]() -> pace::task<void>
    {
        auto conn = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(conn);
        auto stream = co_await conn.open_stream();
        auto section = bytes({0, 0, 0xcf, 0x50, 13}) + "localhost:443";
        std::string request;
        append_frame(request, 1, section);
        co_await stream.write_all(pace::as_bytes(request));
        std::optional<std::uint64_t> reset;
        while (!(reset = pace::quic::detail::driver::peer_reset(stream)))
        {
            co_await pace::quic::detail::driver::wait_events(stream);
        }
        CHECK(reset == pace::http3::wire::frame_unexpected);
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, routes));
    test.io.spawn(run());
    test.io.run();
}

TEST_CASE("HTTP/3 keeps the encoder static when its dynamic table is disabled")
{
    using namespace pace::http3::wire;
    wire_events calls;
    wire_engine conn(true, {.max_dynamic_table_bytes = 0}, calls);
    conn.bind({3, 7, 11});
    conn.peer_bidi_limit(64);
    (void)conn.read(2, bytes({0, 4, 5, 1, 0x50, 0, 7, 1}), false);
    std::string encoder;
    const auto drain = [&]
    {
        while (true)
        {
            const auto output = conn.write();
            if (output.id < 0)
            {
                break;
            }
            std::size_t written = 0;
            for (const auto chunk : output.chunks)
            {
                written += chunk.size();
                if (output.id == 7)
                {
                    encoder.append(chunk);
                }
            }
            conn.advance(output.id, written);
            if (output.fin)
            {
                conn.block(output.id, true);
            }
        }
    };
    for (const auto id : {0, 4})
    {
        (void)conn.read(id, request_head(), true);
        conn.submit(id, {{":status", "200"}, {"content-type", "application/x-pace-long-repeated-media-type"}}, false);
        drain();
    }
    CHECK(encoder == bytes({2}));
    CHECK(frame_error_for(conn, 10, bytes({3, 1})) == 0x202);
}

TEST_CASE("HTTP/3 request limit sends GOAWAY, rejects a racing request and retires the connection")
{
    using namespace pace;
    fixture test(certificates());
    channel<bool> entered(test.io, 1), release(test.io, 1);
    int calls = 0;
    const auto handle = http::make_handler(
        [&]() -> task<http::response>
        {
            ++calls;
            (void)entered.try_send(true);
            (void)co_await release.receive();
            co_return http::text("last");
        }
    );
    bool complete = false;
    auto run = [&]() -> task<void>
    {
        co_await with_task_group(
            {.deadline = deadline::after(5s)},
            [&](task_group& group) -> task<void>
            {
                auto client = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
                http3::server_options options;
                options.bounds.max_requests_per_connection = 1;
                auto server = group.spawn(http3::serve_connection(co_await test.listener->accept(), handle, options));
                auto controls = co_await raw_controls(client);
                const auto request = request_head();
                auto first = co_await client.open_stream();
                co_await first.write_all(as_bytes(request));
                first.finish_write();
                (void)co_await entered.receive();
                auto extra = co_await client.open_stream();
                co_await extra.write_all(as_bytes(request));
                extra.finish_write();
                require((co_await read_server_goaway(client, controls)) == extra.id(), "wrong first refused stream");
                require(!(co_await as_result(read_all(extra))), "request beyond the limit received a response");
                require(quic::detail::driver::peer_reset(extra) == http3::wire::request_rejected, "wrong rejection");
                (void)release.try_send(true);
                require((co_await read_all(first)).ends_with("last"), "last admitted response lost");
                co_await std::move(server);
                complete = true;
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
    REQUIRE(complete);
    CHECK(calls == 1);
}

TEST_CASE("HTTP/3 charges a late STOP_SENDING while draining a buffered response")
{
    using namespace pace;
    for (const bool copied : {false, true})
    {
        std::weak_ptr<const std::string> body;
        std::optional<bool> released;
        fixture test(certificates());
        if (copied)
        {
            quic::transport_options local;
            local.qlog.emplace(
                [&](std::string_view) -> quic::trace::qlog::writer
                {
                    return [&](std::string_view record)
                    {
                        // Packet receipt is logged before QUIC processes the STOP or any ACK in this packet.
                        if (!released.has_value() && record.find("quic:packet_received") != std::string_view::npos
                            && record.find(R"("frame_type":"stop_sending")") != std::string_view::npos
                            && record.find(R"("stream_id":0,)") != std::string_view::npos)
                        {
                            released = body.expired();
                        }
                    };
                }
            );
            test.listener =
                std::make_unique<quic::listener>(test.io, udp::endpoint{"127.0.0.1", 0}, test.server, local);
        }
        bool charged = false;
        auto run = [&]() -> task<void>
        {
            auto client = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
            auto server = co_await test.listener->accept();
            auto controls = co_await raw_controls(client);
            auto stream = co_await client.open_stream();
            const auto request = request_head();
            co_await stream.write_all(as_bytes(request));
            stream.finish_write();

            auto handle = http::make_handler(
                [&]
                {
                    http::response reply;
                    if (copied)
                    {
                        // QUIC copies a short body, so its lifetime reflects the HTTP layer alone.
                        reply.shared_body = std::make_shared<const std::string>("copied");
                        body = reply.shared_body;
                    }
                    else
                    {
                        reply.body.assign(std::size_t{32} * 1024, 'x');
                    }
                    // Both peers use this one event loop. The synchronous reply queues FIN before
                    // the server can process the STOP, and the client cannot yet ACK that FIN.
                    stream.stop_sending(http3::wire::request_cancelled);
                    return reply;
                }
            );
            http3::server_options options;
            options.bounds.max_requests_per_connection = 1;
            options.bounds.max_resets_per_window = 0;
            try
            {
                co_await http3::serve_connection(std::move(server), std::move(handle), options);
            }
            catch (const http3::wire::connection_error& error)
            {
                charged = error.code == http3::wire::excessive_load;
            }
            test.io.stop();
        };
        test.io.spawn(with_deadline(deadline::after(5s), run()));
        test.io.run();
        CHECK(charged);
        if (copied)
        {
            CHECK(released == true);
        }
    }
}

TEST_CASE("HTTP/3 idle drain sends GOAWAY even without an in-flight stream")
{
    using namespace pace;
    fixture test(certificates());
    bool complete = false;
    auto run = [&]() -> task<void>
    {
        co_await with_task_group(
            {.deadline = deadline::after(5s)},
            [&](task_group& group) -> task<void>
            {
                auto client = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
                const auto handle = http::make_handler([] { return http::text("unexpected"); });
                auto server = group.spawn(
                    http3::serve_connection(co_await test.listener->accept(), handle, {.idle_timeout = 100ms})
                );
                auto controls = co_await raw_controls(client);
                require((co_await read_server_goaway(client, controls)) == 0, "idle GOAWAY admitted a request");
                co_await std::move(server);
                complete = true;
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
    REQUIRE(complete);
}

TEST_CASE("HTTP/3 servers close idle connections and reset requests that do not arrive in time")
{
    fixture test(certificates());
    const auto handle = pace::http::make_handler([] { return pace::http::text("ok"); });
    bool idle_returned = false;
    bool reset = false;
    auto run = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(10s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto server = group.spawn(
                    [&]() -> pace::task<void>
                    {
                        co_await pace::http3::serve_connection(
                            co_await test.listener->accept(),
                            handle,
                            {.idle_timeout = 100ms, .request_timeout = std::nullopt}
                        );
                        idle_returned = true;
                        co_await pace::http3::serve_connection(
                            co_await test.listener->accept(),
                            handle,
                            {.idle_timeout = std::nullopt, .request_timeout = 100ms}
                        );
                    }
                );
                {
                    pace::http3::connection client(
                        co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost"),
                        "localhost"
                    );
                    const auto first = co_await client.request({.method = "GET", .target = "/"});
                    require(first.body == "ok", "HTTP/3 request before the idle timeout");
                    for (unsigned i = 0; !idle_returned && i < 300; ++i)
                    {
                        co_await test.io.sleep_for(10ms);
                    }
                    require(idle_returned, "an idle HTTP/3 connection outlived idle_timeout");
                    client.close();
                }
                pace::http3::connection client(
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost"),
                    "localhost"
                );
                pace::channel<bool> never(test.io, 1);
                try
                {
                    (void)co_await client.request(
                        {.method = "POST", .target = "/"},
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
                client.close();
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
    require(idle_returned && reset, "HTTP/3 server timeouts");
}

TEST_CASE("HTTP/3 completing one request keeps the timeout armed for a stream still awaiting FIN")
{
    using namespace pace;
    fixture test(certificates());
    bool complete = false;
    auto run = [&]() -> task<void>
    {
        auto client = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(client);
        const auto head = request_head();
        auto first = co_await client.open_stream();
        co_await first.write_all(as_bytes(head));
        co_await first.drain();
        auto slow = co_await client.open_stream();
        co_await slow.write_all(as_bytes(head));
        co_await slow.drain();

        // The peer has both HEADERS. Finish only the stream with the earlier deadline.
        first.finish_write();
        require((co_await read_all(first)).ends_with("ok"), "first response lost");
        require(!quic::detail::driver::peer_reset(slow), "sibling reset before the first response");
        require(!(co_await as_result(read_all(slow))), "unfinished request received a response");
        require(quic::detail::driver::peer_reset(slow) == http3::wire::request_cancelled, "wrong timeout reset");

        auto next = co_await client.open_stream();
        co_await next.write_all(as_bytes(head));
        next.finish_write();
        complete = (co_await read_all(next)).ends_with("ok");
        test.io.stop();
    };
    test.io.spawn(http3::serve(*test.listener, echo, {.idle_timeout = std::nullopt, .request_timeout = 500ms}));
    test.io.spawn(with_deadline(deadline::after(5s), run()));
    test.io.run();
    REQUIRE(complete);
}

TEST_CASE("HTTP/3 handlers own decoded request fields and preserve forwarding metadata")
{
    fixture test(certificates());
    const auto target = "/" + std::string(80, 'a');
    bool complete = false;
    auto handle = [&](pace::http::request request) -> pace::task<pace::http::response>
    {
        co_await test.io.yield();
        CHECK(request.method == "GET");
        CHECK(request.target == target);
        CHECK(request.form == pace::http::target_form::origin);
        REQUIRE(request.connection);
        CHECK(request.connection->authority_default_port == 80);
        REQUIRE(request.headers.size() == 3);
        CHECK(request.headers[0].name == "x-long");
        CHECK(request.headers[0].value == target);
        CHECK(request.headers[1].name == "cookie");
        CHECK(request.headers[1].value == "a=1; b=2");
        CHECK(request.headers[1].never_index);
        CHECK(request.headers[2].name == "host");
        CHECK(request.headers[2].value == "Example.test");
        CHECK(request.headers[2].never_index);
        co_return pace::http::text("owned");
    };
    auto exercise = [&]() -> pace::task<void>
    {
        auto client = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto controls = co_await raw_controls(client);
        auto stream = co_await client.open_stream();
        pace::http3::qpack codec(0);
        const pace::http::header_map fields{
            {":path", target},
            {":method", "GET"},
            {":authority", "Example.test", true},
            {":scheme", "http"},
            {"x-long", target},
            {"host", "example.test"},
            {"cookie", "a=1"},
            {"cookie", "b=2", true}
        };
        std::string instructions, request;
        pace::http3::wire::append_frame(request, 1, codec.encode(stream.id(), fields, instructions, 4096));
        co_await stream.write_all(pace::as_bytes(request));
        stream.finish_write();
        const auto response = co_await read_all(stream);
        CHECK(response.ends_with("owned"));
        complete = true;
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, handle));
    test.io.spawn(exercise());
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 retries a blocked sibling after the peer cancels another stalled response")
{
    fixture test(certificates());
    const auto body = std::make_shared<const std::string>(32 * 1024, 'z');
    const auto handler = pace::http::make_handler([body](const pace::http::request&)
                                                  { return pace::http::response{.shared_body = body}; });
    std::size_t completed = 0;
    auto exercise = [&]() -> pace::task<void>
    {
        pace::quic::transport_options options;
        options.initial_max_stream_data = 2048;
        options.max_stream_data_window = 2048;
        auto connection =
            co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost", options);
        auto controls = co_await raw_controls(connection);
        const auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        const auto begin = [&]() -> pace::task<pace::quic::stream>
        {
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(pace::as_bytes(request));
            stream.finish_write();
            // Both replies are larger than the fixed window. Leave them stalled after HEADERS starts.
            std::array<std::byte, 1> type{};
            require(co_await stream.read_some(type) == 1 && type.front() == std::byte{1}, "missing response HEADERS");
            co_return stream;
        };
        auto cancelled = co_await begin();
        auto paused = co_await begin();
        cancelled.stop_sending(pace::http3::wire::request_cancelled);
        auto fresh = co_await begin();
        for (auto* stream : {&fresh, &paused})
        {
            auto response = bytes({1});
            response += co_await read_all(*stream);
            std::string received;
            std::size_t cursor = 0;
            while (cursor < response.size())
            {
                const auto type = varint(response, cursor);
                const auto length = varint(response, cursor);
                require(length <= response.size() - cursor, "truncated resumed response");
                if (type == 0)
                {
                    received.append(response, cursor, static_cast<std::size_t>(length));
                }
                cursor += static_cast<std::size_t>(length);
            }
            require(received == *body, "blocked response lost or repeated bytes");
            ++completed;
        }
        test.io.stop();
    };
    test.io.spawn(pace::http3::serve(*test.listener, handler));
    test.io.spawn(exercise());
    test.io.run();
    CHECK(completed == 2);
}

TEST_CASE("HTTP/3 serves a fresh request after a full pass of stream-level stalls")
{
    fixture test(pace::test::certificates());
    constexpr std::size_t stalls = 256;
    pace::quic::transport_options local;
    local.initial_max_streams_bidi = stalls + 1;
    test.listener =
        std::make_unique<pace::quic::listener>(test.io, pace::udp::endpoint{"127.0.0.1", 0}, test.server, local);
    std::size_t accepted = 0;
    const auto handle = pace::http::make_handler(
        [&](const pace::http::request&)
        {
            if (++accepted == stalls + 1)
            {
                return pace::http::response{.body = "fresh"};
            }
            // Stall in HEADERS so a periodic DATA fairness turn cannot pick the fresh request.
            return pace::http::response{.headers = {{"x-pad", std::string(4096, 'z')}}};
        }
    );
    bool complete = false;
    auto exercise = [&]() -> pace::task<void>
    {
        pace::quic::transport_options peer;
        peer.initial_max_stream_data = peer.max_stream_data_window = 1200;
        auto connection = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost", peer);
        auto controls = co_await raw_controls(connection);
        const auto request = bytes({1, 16, 0, 0, 0xd1, 0xd7, 0xc1, 0x50, 9}) + "localhost";
        const auto open = [&]() -> pace::task<pace::quic::stream>
        {
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(pace::as_bytes(request));
            stream.finish_write();
            co_return stream;
        };
        // The connection still has ample credit. Only the older streams exhaust their own windows.
        std::vector<pace::quic::stream> paused;
        for (std::size_t i = 0; i < stalls; ++i)
        {
            paused.push_back(co_await open());
            std::array<std::byte, 1> type{};
            require(co_await paused.back().read_some(type) == 1 && type.front() == std::byte{1}, "missing HEADERS");
        }
        auto fresh = co_await open();
        const auto response = co_await read_all(fresh);
        require(response.ends_with("fresh"), "fresh request did not complete");
        // Leave the table above its compact index limit. Retiring stalled
        // entries must not detach siblings as the retry list is compacted.
        paused.front().stop_sending(pace::http3::wire::request_cancelled);
        paused[stalls / 2].stop_sending(pace::http3::wire::request_cancelled);
        for (auto* survivor : {&paused.back(), &paused[1]})
        {
            auto headers = bytes({1});
            headers += co_await read_all(*survivor);
            std::size_t cursor = 0;
            require(varint(headers, cursor) == 1, "missing resumed HEADERS");
            const auto length = varint(headers, cursor);
            require(length == headers.size() - cursor, "truncated or duplicated resumed HEADERS");
        }
        complete = true;
        test.io.stop();
    };
    pace::http3::server_options options;
    options.bounds.max_concurrent_streams = stalls + 1;
    options.send_timeout.reset();
    test.io.spawn(pace::http3::serve(*test.listener, handle, options));
    test.io.spawn(pace::with_deadline(pace::deadline::after(5s), exercise()));
    test.io.run();
    CHECK(accepted == stalls + 1);
    CHECK(complete);
}

TEST_CASE("HTTP/3 send timeout cancels a stalled response while its siblings keep completing")
{
    using namespace pace;
    fixture test(certificates());
    bool first = true;
    const auto handle = http::make_handler(
        [&](const http::request&)
        { return http::response{.body = std::exchange(first, false) ? std::string(8192, 's') : "ok"}; }
    );
    bool complete = false;
    const auto exercise = [&]() -> task<void>
    {
        quic::transport_options peer;
        peer.initial_max_stream_data = peer.max_stream_data_window = 1200;
        auto connection = co_await quic::connect(test.client, test.listener->local_endpoint(), "localhost", peer);
        auto controls = co_await raw_controls(connection);
        const auto request = request_head();
        const auto open = [&]() -> task<quic::stream>
        {
            auto stream = co_await connection.open_stream();
            co_await stream.write_all(as_bytes(request));
            stream.finish_write();
            co_return stream;
        };
        auto slow = co_await open();
        std::array<std::byte, 1> type{};
        require(co_await slow.read_some(type) == 1 && type.front() == std::byte{1}, "missing HEADERS");
        // Leave the first response unread while siblings on the same connection complete.
        do
        {
            auto sibling = co_await open();
            require((co_await read_all(sibling)).ends_with("ok"), "sibling response lost");
        } while (!quic::detail::driver::peer_reset(slow));
        require(quic::detail::driver::peer_reset(slow) == http3::wire::request_cancelled, "wrong timeout reset");
        auto next = co_await open();
        complete = (co_await read_all(next)).ends_with("ok");
        test.io.stop();
    };
    http3::server_options options;
    options.bounds.max_requests_per_connection = 1000000;
    options.send_timeout = 100ms;
    test.io.spawn(http3::serve(*test.listener, handle, options));
    test.io.spawn(with_deadline(deadline::after(5s), exercise()));
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 send timeout resets a request stream whose peer stops reading the response")
{
    fixture test(certificates());
    const auto handle = pace::http::make_handler(
        [](const pace::http::request& request)
        {
            return pace::http::response{
                .body = request.target == "/large" ? std::string(std::size_t{32} * 1024 * 1024, 'x') : "ok"
            };
        }
    );
    bool stalled_failed = false;
    bool served_after = false;
    auto run = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(15s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        co_await pace::http3::serve_connection(
                            co_await test.listener->accept(),
                            handle,
                            {.idle_timeout = std::nullopt, .send_timeout = 300ms}
                        );
                    }
                );
                pace::http3::connection client(
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost"),
                    "localhost"
                );
                try
                {
                    // The response is far larger than the stream's flow-control window, and nothing reads it for
                    // several send timeouts. Reading it afterwards finds the stream reset, not the rest of the body.
                    std::size_t received = 0;
                    (void)co_await client.request(
                        {.method = "GET", .target = "/large"},
                        {.receive = [&](const pace::http::response&,
                                        pace::http::body_reader& reader) -> pace::task<void>
                         {
                             co_await test.io.sleep_for(1500ms);
                             for (auto part = co_await reader.read(); !part.empty(); part = co_await reader.read())
                             {
                                 received += part.size();
                             }
                         }}
                    );
                    stalled_failed = received < std::size_t{32} * 1024 * 1024;
                }
                catch (const std::exception&)
                {
                    stalled_failed = true;
                }
                // Only the stalled stream ended; the connection still serves.
                const auto next = co_await client.request({.method = "GET", .target = "/"});
                served_after = next.body == "ok" && next.header("date").size() == 29;
                client.close();
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
    CHECK(stalled_failed);
    CHECK(served_after);
}

TEST_CASE("HTTP/3 responses carry one Content-Type and a Date")
{
    fixture test(certificates());
    const auto handle = pace::http::make_handler(
        [](const pace::http::request& request)
        {
            if (request.target == "/override")
            {
                return pace::http::response{.body = "{}", .headers = {{"Content-Type", "application/json"}}};
            }
            if (request.target == "/dated")
            {
                return pace::http::response{
                    .body = "{}",
                    .headers = {{"Date", "Sun, 06 Nov 1994 08:49:37 GMT"}, {"date", "Mon, 07 Nov 1994 08:49:37 GMT"}}
                };
            }
            return pace::http::response{.body = "{}"};
        }
    );
    bool complete = false;
    auto run = [&]() -> pace::task<void>
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(10s)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(pace::http3::serve(*test.listener, handle));
                pace::http3::connection client(
                    co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost"),
                    "localhost"
                );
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
                complete = true;
                group.cancel();
            }
        );
        test.io.stop();
    };
    test.io.spawn(run());
    test.io.run();
    CHECK(complete);
}

namespace
{
// A raw server whose first response ends with a RESET_STREAM_AT that keeps every byte written (its Reliable Size is
// the final size) and whose second response ends in order.
pace::task<void> reliable_reset_server(fixture& test)
{
    auto connection = co_await test.listener->accept();
    auto controls = co_await raw_controls(connection);
    std::vector<pace::quic::stream> peer_controls;
    for (int answered = 0; answered < 2;)
    {
        auto stream = co_await connection.accept_stream();
        if (stream.is_unidirectional())
        {
            peer_controls.push_back(std::move(stream));
            continue;
        }
        (void)co_await read_all(stream);
        auto response = bytes({1, 3, 0, 0, 0xd9, 0, 4}); // :status 200, then DATA
        response += "wire";
        co_await stream.write_all(pace::as_bytes(response));
        if (answered++ == 0)
        {
            stream.reset_at(0x10c, response.size()); // H3_REQUEST_CANCELLED
        }
        else
        {
            stream.finish_write();
        }
    }
    auto closed = co_await pace::as_result(connection.accept_stream());
    CHECK_FALSE(closed);
}
} // namespace

TEST_CASE("HTTP/3 reads a reset whose Reliable Size is the whole response as a reset, and the connection goes on")
{
    fixture test(certificates());
    bool complete = false;
    test.io.spawn(reliable_reset_server(test));
    auto client = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection connection(std::move(transport), "localhost");
        pace::http::request get{.method = "GET", .target = "/"};
        auto asking = connection.request(get);
        auto first = co_await pace::as_result(std::move(asking));
        // Not a complete response: the server abandoned it.
        CHECK_FALSE(first);
        auto again = connection.request(get);
        auto second = co_await pace::as_result(std::move(again));
        REQUIRE(second);
        CHECK(second.value().status == 200);
        CHECK(second.value().body == "wire");
        complete = true;
        connection.close();
        test.io.stop();
    };
    test.io.spawn(client());
    test.io.run();
    CHECK(complete);
}

namespace
{
// A raw server that answers a CONNECT with 200 and the DATA frame "wire", then a DATA frame "lost", and resets the
// stream with a RESET_STREAM_AT whose Reliable Size ends after "wire"; it answers the following GET in order.
pace::task<void> partly_reliable_reset_server(fixture& test)
{
    auto connection = co_await test.listener->accept();
    auto controls = co_await raw_controls(connection);
    std::vector<pace::quic::stream> peer_controls, tunnels;
    for (int answered = 0; answered < 2;)
    {
        auto stream = co_await connection.accept_stream();
        if (stream.is_unidirectional())
        {
            peer_controls.push_back(std::move(stream));
            continue;
        }
        if (answered++ == 0)
        {
            // The CONNECT stream stays open: answer without waiting for the end of the request, and keep the handle,
            // whose release with unread input would send STOP_SENDING.
            auto response = bytes({1, 3, 0, 0, 0xd9, 0, 4}); // :status 200, then DATA
            response += "wire";
            const auto reliable = response.size();
            response += bytes({0, 4});
            response += "lost";
            co_await stream.write_all(pace::as_bytes(response));
            stream.reset_at(0x10c, reliable); // H3_REQUEST_CANCELLED
            tunnels.push_back(std::move(stream));
            continue;
        }
        (void)co_await read_all(stream);
        auto response = bytes({1, 3, 0, 0, 0xd9, 0, 4});
        response += "next";
        co_await stream.write_all(pace::as_bytes(response));
        stream.finish_write();
    }
    auto closed = co_await pace::as_result(connection.accept_stream());
    CHECK_FALSE(closed);
}

struct tunnel_end
{
    std::string data;
    bool failed = false;
};

// Reads a tunnel to its end: what arrived, and whether it ended with an error rather than in order.
pace::task<tunnel_end> read_tunnel_end(pace::http::tunnel& tunnel)
{
    tunnel_end end;
    std::array<std::byte, 64> buffer{};
    for (;;)
    {
        auto read = co_await pace::as_result(tunnel.read_some(buffer));
        if (!read || !read.value())
        {
            end.failed = !read;
            co_return end;
        }
        end.data += pace::as_string_view(std::span(buffer).first(read.value()));
    }
}
} // namespace

TEST_CASE("HTTP/3 delivers a tunnel's reliable prefix before a RESET_STREAM_AT and reads the rest as a reset")
{
    fixture test(certificates());
    bool complete = false;
    test.io.spawn(partly_reliable_reset_server(test));
    auto client = [&]() -> pace::task<void>
    {
        auto transport =
            co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
        pace::http3::connection connection(std::move(transport), "localhost");
        pace::http::request connect{.method = "CONNECT", .target = "example.test:443"};
        auto tunnel = co_await connection.open_tunnel(std::move(connect));
        const auto end = co_await read_tunnel_end(tunnel);
        // "wire" lies inside the Reliable Size; "lost" does not, and the stream ends reset, not with a FIN.
        CHECK(end.data == "wire");
        CHECK(end.failed);
        tunnel.close();
        pace::http::request get{.method = "GET", .target = "/"};
        auto asking = connection.request(get);
        auto next = co_await pace::as_result(std::move(asking));
        REQUIRE(next);
        CHECK(next.value().status == 200);
        CHECK(next.value().body == "next");
        complete = true;
        connection.close();
        test.io.stop();
    };
    test.io.spawn(client());
    test.io.run();
    CHECK(complete);
}

TEST_CASE("HTTP/3 reports handler failures on one stream without disturbing its siblings")
{
    fixture test(certificates());
    pace::test::handler_failures probe;
    auto server = [&]() -> pace::task<void>
    {
        co_await pace::http3::serve_connection(
            co_await test.listener->accept(),
            pace::test::handler_failures::routes(test.io),
            {.on_error = std::ref(probe)}
        );
    };
    bool done = false;
    auto client = [&]() -> pace::task<void>
    {
        auto peer = co_await pace::quic::connect(test.client, test.listener->local_endpoint(), "localhost");
        auto replies =
            co_await pace::http3::async_exchange(std::move(peer), "localhost", pace::test::handler_failures::batch());
        probe.check(replies);
        done = true;
        test.io.stop();
    };
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(done);
}
