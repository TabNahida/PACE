// HTTP/3 handoff to an application protocol (serve_until_handoff, the borrowing overloads, QUIC DATAGRAMs at the
// switch), the way an "authenticate over HTTP/3, then switch" protocol such as Hysteria 2 uses it.
#include <pace/http/router.hpp>
#include <pace/http3/protocol.hpp>
#include <pace/quic/custom_policies.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/runtime/this_context.hpp>
#include "http3/frame.hpp"
#include "http3/qpack.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using pace::test::require;

struct fixture
{
    pace::io_context io;
    pace::tls::config server, client;
    std::unique_ptr<pace::quic::listener> listener;

    fixture()
    {
        const auto certs = pace::test::certificates();
        server.identity = pace::crypto::credentials::from_pem_files(
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        client.trust = pace::crypto::trust_store(pace::crypto::trust_roots::none)
                           .with_roots_from_pem_file((certs / "ca.pem").string());
        server.alpn = {"h3"};
        client.alpn = {"h3"};
        listener = std::make_unique<pace::quic::listener>(io, pace::udp::endpoint{"127.0.0.1", 0}, server);
    }
};

// A Hysteria-like server handler: POST /auth with the right password switches with status 233, everything else is
// answered like an ordinary web site ("masquerade"), 2xx responses included.
pace::task<pace::http::response> masquerade(pace::http::request request)
{
    if (request.target == "/auth" && request.method == "POST")
    {
        if (request.body == "secret")
        {
            co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
        }
        co_return pace::http::response{.status = 404, .body = "not found"};
    }
    if (request.target == "/marked-404")
    {
        // Marked, but not 2xx: an ordinary response.
        co_return pace::http::response{.status = 404, .body = "marked", .handoff = true};
    }
    co_return pace::http::response{.status = 200, .body = "masquerade " + request.target};
}

pace::http::request request(std::string method, std::string target, std::string body = {})
{
    pace::http::request result;
    result.method = std::move(method);
    result.target = std::move(target);
    result.body = std::move(body);
    return result;
}

// The application stream after the switch: a varint frame type 0x401 and a payload, answered with "ok".
constexpr std::string_view application_prefix("\x44\x01hi", 4);

pace::task<void> answer_application_stream(pace::quic::connection_base& transport)
{
    auto s = co_await transport.accept_stream();
    while (s.is_unidirectional())
    {
        s = co_await transport.accept_stream();
    }
    std::array<std::byte, 4> raw{};
    co_await pace::read_exact(s, raw);
    require(std::ranges::equal(raw, pace::as_bytes(application_prefix)), "application stream prefix");
    co_await s.write_all(pace::as_bytes("ok"));
    s.finish_write();
    // Closing would discard what has not left yet: serve until the client closes the connection.
    auto closed = co_await pace::as_result(transport.accept_stream());
    require(!closed, "the client closes the connection");
}

pace::task<void> open_application_stream(pace::quic::connection_base& transport)
{
    auto s = co_await transport.open_stream();
    co_await s.write_all(pace::as_bytes(application_prefix));
    s.finish_write();
    std::array<std::byte, 2> raw{};
    co_await pace::read_exact(s, raw);
    require(std::ranges::equal(raw, pace::as_bytes("ok")), "application stream answer");
    transport.close();
}

std::string text(const std::vector<std::byte>& bytes)
{
    return std::string(pace::as_string_view(bytes));
}

// GET https://localhost/ as a raw HEADERS frame: static :method GET, :scheme https, :path /, a literal :authority.
std::string raw_get()
{
    std::string get{'\x01', '\x10', '\x00', '\x00', '\xd1', '\xd7', '\xc1', '\x50', '\x09'};
    get += "localhost";
    return get;
}

// Opens a request stream that carries raw_get(), without HTTP/3's control streams: the server answers requests
// before the client's SETTINGS.
pace::task<pace::quic::stream> send_raw_get(pace::quic::connection_base& connection)
{
    auto stream = co_await connection.open_stream();
    const auto get = raw_get();
    co_await stream.write_all(pace::as_bytes(get));
    stream.finish_write();
    co_return stream;
}

// Reads `stream` to its end.
pace::task<std::string> read_to_end(pace::quic::stream& stream)
{
    std::string data;
    std::array<std::byte, 4096> buffer{};
    for (;;)
    {
        const auto size = co_await stream.read_some(buffer);
        if (size == 0)
        {
            co_return data;
        }
        data.append(pace::as_string_view(std::span<const std::byte>(buffer).first(size)));
    }
}

pace::task<void> nap(std::chrono::milliseconds duration)
{
    co_await pace::this_context().sleep_for(duration);
}

using handoff_result = std::pair<pace::http::response, std::optional<pace::http3::handed_off_connection>>;

// exchange_for_handoff of POST /auth with the right password, on a borrowed or an owned connection.
pace::task<handoff_result> authenticate(pace::quic::connection& connection)
{
    std::string authority = "localhost";
    auto auth = request("POST", "/auth", "secret");
    co_return co_await pace::http3::exchange_for_handoff(connection, std::move(authority), std::move(auth));
}

pace::task<handoff_result> authenticate_owned(pace::quic::connection connection)
{
    std::string authority = "localhost";
    auto auth = request("POST", "/auth", "secret");
    co_return co_await pace::http3::exchange_for_handoff(std::move(connection), std::move(authority), std::move(auth));
}

// serve_until_handoff (or serve_for_handoff) of an owned connection with `handle`.
pace::task<std::optional<pace::http3::handed_off_connection>> serve_switch(
    pace::quic::connection connection,
    pace::http::handler handle,
    bool until = true
)
{
    if (until)
    {
        co_return co_await pace::http3::serve_until_handoff(std::move(connection), std::move(handle));
    }
    co_return co_await pace::http3::serve_for_handoff(std::move(connection), std::move(handle));
}
} // namespace

TEST_CASE("serve_until_handoff answers ordinary requests and hands the connection off on a marked 2xx response")
{
    fixture test;
    std::size_t served = 0, handed_off = 0;
    bool browsed = false, authenticated = false;
    auto finish = [&]
    {
        if (served == 2 && browsed && authenticated)
        {
            test.io.stop();
        }
    };
    auto serve_one = [&](pace::quic::connection connection) -> pace::task<void>
    {
        auto handed = co_await serve_switch(std::move(connection), masquerade);
        if (handed)
        {
            ++handed_off;
            co_await answer_application_stream(handed->transport());
        }
        ++served;
        finish();
    };
    auto server = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 2; ++i)
        {
            auto connection = co_await test.listener->accept();
            test.io.spawn(serve_one(std::move(connection)));
        }
    };
    // A browser: several requests on one connection, a failed authentication and a marked 404 among them.
    auto browser = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        const auto target = test.listener->local_endpoint();
        co_await c.connect(target, "localhost");
        std::vector<pace::http::request> batch;
        batch.push_back(request("GET", "/"));
        batch.push_back(request("POST", "/auth", "wrong"));
        batch.push_back(request("GET", "/marked-404"));
        batch.push_back(request("GET", "/index.html"));
        std::string authority = "localhost";
        auto replies = co_await pace::http3::async_exchange(std::move(c), std::move(authority), std::move(batch));
        require(replies.size() == 4, "all requests answered");
        require(replies[0].status == 200 && replies[0].body == "masquerade /", "ordinary 2xx");
        require(replies[1].status == 404 && replies[1].body == "not found", "failed authentication");
        require(replies[2].status == 404 && replies[2].body == "marked", "marked non-2xx is ordinary");
        require(replies[3].status == 200 && replies[3].body == "masquerade /index.html", "later request");
        browsed = true;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        const auto target = test.listener->local_endpoint();
        co_await c.connect(target, "localhost");
        auto [response, handed] = co_await authenticate_owned(std::move(c));
        require(response.status == 233 && handed.has_value(), "authenticated switch");
        co_await open_application_stream(handed->transport());
        authenticated = true;
        finish();
    };
    test.io.spawn(server());
    test.io.spawn(browser());
    test.io.spawn(client());
    test.io.run();
    CHECK(browsed);
    CHECK(authenticated);
    CHECK(served == 2);
    CHECK(handed_off == 1);
}

TEST_CASE("serve_until_handoff cancels the requests still in progress at the switch")
{
    fixture test;
    pace::channel<bool> slow_started(test.io, 1);
    bool slow_cancelled = false, server_done = false, client_done = false;
    auto finish = [&]
    {
        if (server_done && client_done)
        {
            test.io.stop();
        }
    };
    auto handler = [&](pace::http::request r) -> pace::task<pace::http::response>
    {
        if (r.target == "/")
        {
            (void)slow_started.try_send(true);
            auto slept = co_await pace::as_result(nap(30s));
            slow_cancelled = !slept && slept.error() == std::errc::operation_canceled;
            if (!slept)
            {
                throw std::system_error(slept.error());
            }
            co_return pace::http::response{.status = 200, .body = "late"};
        }
        // The switch waits until the slow request runs.
        (void)co_await slow_started.receive();
        co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
    };
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto handed = co_await serve_switch(std::move(connection), handler);
        require(handed.has_value(), "switched with a request in progress");
        co_await answer_application_stream(handed->transport());
        server_done = true;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        const auto target = test.listener->local_endpoint();
        co_await c.connect(target, "localhost");
        auto slow = co_await send_raw_get(c);
        auto [response, handed] = co_await authenticate(c);
        require(response.status == 233 && handed.has_value(), "client switch");
        auto read = co_await pace::as_result(read_to_end(slow));
        require(!read && slow.peer_reset() == 0x10c, "request in progress reset with H3_REQUEST_CANCELLED");
        co_await open_application_stream(handed->transport());
        client_done = true;
        finish();
    };
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(server_done);
    CHECK(client_done);
    CHECK(slow_cancelled);
}

TEST_CASE("serve_until_handoff delivers a response completed in the same batch as the marked one")
{
    fixture test;
    pace::channel<bool> started(test.io, 2), ordinary_go(test.io, 1), switch_go(test.io, 1);
    bool server_done = false, client_done = false;
    auto finish = [&]
    {
        if (server_done && client_done)
        {
            test.io.stop();
        }
    };
    auto handler = [&](pace::http::request r) -> pace::task<pace::http::response>
    {
        (void)started.try_send(true);
        if (r.target == "/")
        {
            (void)co_await ordinary_go.receive();
            co_return pace::http::response{.status = 200, .body = "ordinary"};
        }
        (void)co_await switch_go.receive();
        co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
    };
    // Both handlers finish in one turn, the marked one first, before the server reads their results.
    auto trigger = [&]() -> pace::task<void>
    {
        (void)co_await started.receive();
        (void)co_await started.receive();
        (void)switch_go.try_send(true);
        (void)ordinary_go.try_send(true);
    };
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto handed = co_await serve_switch(std::move(connection), handler);
        require(handed.has_value(), "switch");
        co_await answer_application_stream(handed->transport());
        server_done = true;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        const auto target = test.listener->local_endpoint();
        co_await c.connect(target, "localhost");
        auto ordinary = co_await send_raw_get(c);
        auto [response, handed] = co_await authenticate(c);
        require(response.status == 233 && handed.has_value(), "client switch");
        auto read = co_await pace::as_result(read_to_end(ordinary));
        require(read && read.value().find("ordinary") != std::string::npos, "response of the same batch delivered");
        co_await open_application_stream(handed->transport());
        client_done = true;
        finish();
    };
    test.io.spawn(trigger());
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(server_done);
    CHECK(client_done);
}

TEST_CASE("a peer that resets a response still delivered at the switch does not fail the handoff")
{
    fixture test;
    pace::channel<bool> large_sent(test.io, 1);
    bool server_done = false, client_done = false;
    auto finish = [&]
    {
        if (server_done && client_done)
        {
            test.io.stop();
        }
    };
    auto handler = [&](pace::http::request r) -> pace::task<pace::http::response>
    {
        if (r.target == "/")
        {
            (void)large_sent.try_send(true);
            // Far more than the stream's flow-control window: still being delivered at the switch.
            co_return pace::http::response{.status = 200, .body = std::string(std::size_t{8} << 20, 'x')};
        }
        (void)co_await large_sent.receive();
        co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
    };
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto handed = co_await serve_switch(std::move(connection), handler);
        require(handed.has_value(), "switch after the peer reset the other response");
        co_await answer_application_stream(handed->transport());
        server_done = true;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        const auto target = test.listener->local_endpoint();
        co_await c.connect(target, "localhost");
        auto large = co_await send_raw_get(c);
        auto [response, handed] = co_await authenticate(c);
        require(response.status == 233 && handed.has_value(), "client switch");
        // RESET_STREAM and STOP_SENDING for the response the server is still sending.
        large.close();
        co_await open_application_stream(handed->transport());
        client_done = true;
        finish();
    };
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(server_done);
    CHECK(client_done);
}

TEST_CASE("a switching response that the peer stops before acknowledging it hands nothing off")
{
    for (const bool until : {false, true})
    {
        CAPTURE(until);
        fixture test;
        bool server_done = false, client_done = false;
        auto finish = [&]
        {
            if (server_done && client_done)
            {
                test.io.stop();
            }
        };
        auto handler = [](pace::http::request) -> pace::task<pace::http::response>
        {
            // Larger than the stream's flow-control window, so it waits for the client.
            co_return pace::http::response{
                .status = 200,
                .body = std::string(std::size_t{8} << 20, 'x'),
                .handoff = true
            };
        };
        auto server = [&]() -> pace::task<void>
        {
            auto connection = co_await test.listener->accept();
            auto handed = co_await serve_switch(std::move(connection), handler, until);
            require(!handed.has_value(), "no switch for a stopped response");
            server_done = true;
            finish();
        };
        auto client = [&]() -> pace::task<void>
        {
            pace::quic::connection c(test.io, test.client);
            const auto target = test.listener->local_endpoint();
            co_await c.connect(target, "localhost");
            auto stream = co_await send_raw_get(c);
            std::array<std::byte, 1024> buffer{};
            (void)co_await stream.read_some(buffer);
            // RESET_STREAM and STOP_SENDING before the response is complete.
            stream.close();
            // The server closes the connection; its HTTP/3 streams arrive first, and stay open (released, they would
            // be stopped).
            std::vector<pace::quic::stream> critical;
            for (;;)
            {
                auto opened = co_await pace::as_result(c.accept_stream());
                if (!opened)
                {
                    break;
                }
                require(opened.value().is_unidirectional(), "only HTTP/3's own streams");
                critical.push_back(std::move(opened).value());
            }
            client_done = true;
            finish();
        };
        test.io.spawn(server());
        test.io.spawn(client());
        test.io.run();
        CHECK(server_done);
        CHECK(client_done);
    }
}

TEST_CASE("QUIC DATAGRAMs sent right after an HTTP/3 switch reach the handed-off connection")
{
    for (const bool until : {false, true})
    {
        CAPTURE(until);
        fixture test;
        bool server_done = false, client_done = false;
        pace::channel<bool> client_received(test.io, 1);
        auto finish = [&]
        {
            if (server_done && client_done)
            {
                test.io.stop();
            }
        };
        auto server = [&]() -> pace::task<void>
        {
            auto connection = co_await test.listener->accept();
            auto handed = co_await serve_switch(std::move(connection), masquerade, until);
            require(handed.has_value(), "server switch");
            auto& transport = handed->transport();
            // The server's first datagram leaves at once, while the client may still finish its exchange.
            transport.send_datagram(pace::as_bytes("from server"));
            for (const auto* expected : {"udp 1", "udp 2", "udp 3"})
            {
                const auto payload = co_await transport.receive_datagram();
                require(text(payload) == expected, "client datagram after the switch");
            }
            // Closing discards output that has not left yet: keep the connection until the client has its datagram.
            (void)co_await client_received.receive();
            server_done = true;
            finish();
        };
        auto client = [&]() -> pace::task<void>
        {
            pace::quic::connection c(test.io, test.client);
            const auto target = test.listener->local_endpoint();
            co_await c.connect(target, "localhost");
            auto [response, handed] = co_await authenticate_owned(std::move(c));
            require(response.status == 233 && handed.has_value(), "client switch");
            auto& transport = handed->transport();
            // Sent together with the acknowledgement the server waits for before it returns the connection.
            for (const auto* payload : {"udp 1", "udp 2", "udp 3"})
            {
                transport.send_datagram(pace::as_bytes(std::string_view(payload)));
            }
            const auto received = co_await transport.receive_datagram();
            require(text(received) == "from server", "server datagram after the switch");
            (void)client_received.try_send(true);
            client_done = true;
            finish();
        };
        test.io.spawn(server());
        test.io.spawn(client());
        test.io.run();
        CHECK(server_done);
        CHECK(client_done);
    }
}

namespace
{
// A client whose packets travel through an application-owned UDP socket.
struct injected_policies : pace::quic::default_policies
{
    using packet_io = pace::quic::io::injected;
};

pace::task<handoff_result> authenticate_injected(pace::quic::basic_connection<injected_policies>& connection)
{
    std::string authority = "localhost";
    auto auth = request("POST", "/auth", "secret");
    co_return co_await pace::http3::exchange_for_handoff(connection, std::move(authority), std::move(auth));
}

pace::task<std::optional<pace::http3::handed_off_connection>> serve_borrowed(pace::quic::connection& connection)
{
    pace::http::handler handle = masquerade;
    co_return co_await pace::http3::serve_until_handoff(connection, std::move(handle));
}
} // namespace

TEST_CASE("HTTP/3 handoff calls borrow a typed QUIC connection: inject() during the exchange, congestion() after")
{
    fixture test;
    pace::udp::socket port(test.io, pace::udp::endpoint{"127.0.0.1", 0});
    pace::quic::basic_connection<injected_policies> client_connection(
        test.io,
        test.client,
        pace::quic::io::injected::share(port)
    );
    bool server_done = false, client_done = false, pump_done = false;
    auto finish = [&]
    {
        if (server_done && client_done)
        {
            // Ends the pump, which stops the test.
            port.close();
        }
        if (pump_done)
        {
            test.io.stop();
        }
    };
    // Every datagram the application's socket receives is fed to the connection, also while the HTTP/3 calls own
    // the exchange.
    auto pump = [&]() -> pace::task<void>
    {
        std::vector<std::byte> buffer(65536);
        for (;;)
        {
            auto received = co_await port.receive_from(pace::as_result, buffer);
            if (!received)
            {
                break; // The socket closed at the end of the test.
            }
            client_connection.inject(std::span(buffer).first(received.value().size), received.value().sender);
        }
        pump_done = true;
        finish();
    };
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto handed = co_await serve_borrowed(connection);
        require(handed.has_value(), "server switch");
        require(&handed->transport() == &static_cast<pace::quic::connection_base&>(connection), "server borrows");
        // The controller is reachable after the exchange, for example to select one from the negotiated bandwidth.
        require(connection.congestion().congestion_window() > 0, "server congestion controller");
        co_await answer_application_stream(connection);
        server_done = true;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        const auto target = test.listener->local_endpoint();
        co_await client_connection.connect(target, "localhost");
        auto [response, handed] = co_await authenticate_injected(client_connection);
        require(response.status == 233 && handed.has_value(), "client switch");
        require(
            &handed->transport() == &static_cast<pace::quic::connection_base&>(client_connection),
            "client borrows"
        );
        require(client_connection.congestion().congestion_window() > 0, "client congestion controller");
        // The HTTP/3 streams stay open without the handed_off_connection: the borrowed connection stays usable.
        handed.reset();
        co_await nap(50ms);
        co_await open_application_stream(client_connection);
        client_done = true;
        finish();
    };
    test.io.spawn(pump());
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(pump_done);
    CHECK(server_done);
    CHECK(client_done);
}

namespace
{
pace::task<void> serve_borrowed_connection(pace::quic::connection& connection)
{
    pace::http::handler handle = masquerade;
    co_await pace::http3::serve_connection(connection, std::move(handle));
}

pace::task<pace::http::response> get(pace::quic::connection connection, std::string target)
{
    std::string authority = "localhost";
    co_return co_await pace::http3::async_get(std::move(connection), std::move(authority), std::move(target));
}
} // namespace

TEST_CASE("serve_connection serves a borrowed typed QUIC connection")
{
    fixture test;
    bool served = false, fetched = false;
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        co_await serve_borrowed_connection(connection);
        require(!connection.is_open(), "the peer ended the borrowed connection");
        served = true;
        if (fetched)
        {
            test.io.stop();
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        const auto target = test.listener->local_endpoint();
        co_await c.connect(target, "localhost");
        std::string page = "/page";
        auto reply = co_await get(std::move(c), std::move(page));
        require(reply.status == 200 && reply.body == "masquerade /page", "borrowed serve_connection");
        fetched = true;
        if (served)
        {
            test.io.stop();
        }
    };
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(served);
    CHECK(fetched);
}

namespace
{
pace::task<bool> rejects_webtransport(pace::quic::connection& connection)
{
    pace::http3::server_options options;
    options.webtransport = true;
    pace::http::handler handle = masquerade;
    try
    {
        (void)co_await pace::http3::serve_until_handoff(connection, std::move(handle), options);
    }
    catch (const std::invalid_argument&)
    {
        co_return true;
    }
    co_return false;
}

pace::task<std::error_code> serve_with_deadline(pace::quic::connection connection)
{
    const auto deadline = pace::deadline::after(50ms);
    auto served =
        co_await pace::as_result(pace::with_deadline(deadline, serve_switch(std::move(connection), masquerade)));
    co_return served ? std::error_code{} : served.error();
}
} // namespace

TEST_CASE("serve_until_handoff rejects WebTransport and ends with the connection or its deadline")
{
    fixture test;
    bool rejected = false, ended = false, timed_out = false;
    std::size_t done = 0;
    auto finish = [&]
    {
        if (++done == 2)
        {
            test.io.stop();
        }
    };
    auto server = [&]() -> pace::task<void>
    {
        auto first = co_await test.listener->accept();
        rejected = co_await rejects_webtransport(first);
        // Without a switch the call ends with the connection: nullopt.
        auto rest = co_await serve_switch(std::move(first), masquerade);
        ended = !rest.has_value();
        auto second = co_await test.listener->accept();
        const auto error = co_await serve_with_deadline(std::move(second));
        timed_out = error == std::errc::timed_out;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        const auto target = test.listener->local_endpoint();
        {
            pace::quic::connection c(test.io, test.client);
            co_await c.connect(target, "localhost");
            std::string root = "/";
            auto reply = co_await get(std::move(c), std::move(root));
            require(reply.status == 200, "ordinary request");
        }
        pace::quic::connection idle(test.io, test.client);
        co_await idle.connect(target, "localhost");
        co_await test.io.sleep_for(500ms);
        idle.close();
        finish();
    };
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
    CHECK(rejected);
    CHECK(ended);
    CHECK(timed_out);
}

namespace
{
// GET https://localhost`path` as a raw HEADERS frame.
std::string raw_get(std::string_view path)
{
    const pace::http::header_map fields{
        {":method", "GET"},
        {":scheme", "https"},
        {":authority", "localhost"},
        {":path", std::string(path)},
    };
    pace::http3::qpack encoder(0);
    std::string instructions;
    std::string frame;
    pace::http3::wire::append_frame(frame, 1, encoder.encode(0, fields, instructions, 1024));
    return frame;
}

// /marked switches; /slow switches after 200 ms; anything else is an ordinary 200.
pace::task<pace::http::response> limit_handler(pace::http::request request)
{
    if (request.target == "/slow")
    {
        co_await nap(200ms);
    }
    const bool marked = request.target == "/marked" || request.target == "/slow";
    co_return pace::http::response{.status = 200, .handoff = marked};
}

// Appends what arrives on `stream` to `received` until the stream ends or fails.
pace::task<void> collect(pace::quic::stream& stream, std::string& received)
{
    std::array<std::byte, 256> buffer{};
    for (;;)
    {
        auto read = co_await pace::as_result(stream.read_some(buffer));
        if (!read || read.value() == 0)
        {
            co_return;
        }
        received += pace::as_string_view(std::span(buffer).first(read.value()));
    }
}
} // namespace

TEST_CASE("serve_until_handoff sends the request limit's GOAWAY only when no permitted request switches")
{
    struct scenario
    {
        std::size_t limit;
        std::vector<std::string> paths;
        bool switches;
    };

    const std::vector<scenario> scenarios{
        // The last permitted request switches: no GOAWAY.
        {1, {"/marked"}, true},
        // An ordinary last request: the connection drains with GOAWAY, as serve_connection's does.
        {1, {"/"}, false},
        // The last permitted request is ordinary, but an earlier one still in progress switches.
        {2, {"/slow", "/"}, true},
    };
    for (const auto& current : scenarios)
    {
        CAPTURE(current.paths.front());
        CAPTURE(current.limit);
        fixture test;
        bool switched = false;
        auto server = [&]() -> pace::task<void>
        {
            auto c = co_await test.listener->accept();
            pace::http3::server_options options;
            options.bounds.max_requests_per_connection = current.limit;
            auto serving = pace::http3::serve_until_handoff(c, limit_handler, options);
            auto handed = co_await std::move(serving);
            switched = handed.has_value();
            co_await nap(1s);
            test.io.stop();
        };
        auto client = [&]() -> pace::task<void>
        {
            pace::quic::connection c(test.io, test.client);
            co_await c.connect(test.listener->local_endpoint(), "localhost");
            // The server's control and QPACK streams open first.
            std::vector<pace::quic::stream> incoming;
            for (int i = 0; i < 3; ++i)
            {
                incoming.push_back(co_await c.accept_stream());
            }
            std::array<std::string, 3> received;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    for (std::size_t i = 0; i < incoming.size(); ++i)
                    {
                        (void)group.spawn(collect(incoming[i], received[i]));
                    }
                    std::vector<pace::quic::stream> requests;
                    for (const auto& path : current.paths)
                    {
                        requests.push_back(co_await c.open_stream());
                        const auto get = raw_get(path);
                        co_await requests.back().write_all(pace::as_bytes(get));
                        requests.back().finish_write();
                    }
                    for (auto& request_stream : requests)
                    {
                        auto reply = co_await read_to_end(request_stream);
                        CHECK_FALSE(reply.empty());
                    }
                    co_await nap(150ms);
                    group.cancel();
                }
            );
            const auto control = std::ranges::find_if(received, [](const auto& b) { return b.starts_with('\0'); });
            REQUIRE(control != received.end());
            // GOAWAY with the first refused stream ID follows SETTINGS.
            std::string goaway{'\x07', '\x01', static_cast<char>(current.limit * 4)};
            CHECK(control->ends_with(goaway) == !current.switches);
            CHECK(switched == current.switches);
            test.io.stop();
        };
        test.io.spawn(server());
        test.io.spawn(client());
        test.io.run();
    }
}

TEST_CASE("serve_until_handoff refuses requests past the limit without charging the reset budget")
{
    fixture test;
    bool switched = false;
    auto server = [&]() -> pace::task<void>
    {
        auto c = co_await test.listener->accept();
        pace::http3::server_options options;
        options.bounds.max_requests_per_connection = 1;
        // Fewer than the refused requests: charging them would close the connection with H3_EXCESSIVE_LOAD.
        options.bounds.max_resets_per_window = 4;
        options.bounds.abuse_window = 10s;
        auto serving = pace::http3::serve_until_handoff(c, limit_handler, options);
        auto handed = co_await std::move(serving);
        switched = handed.has_value();
        co_await nap(1s);
        test.io.stop();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        co_await c.connect(test.listener->local_endpoint(), "localhost");
        std::vector<pace::quic::stream> incoming;
        for (int i = 0; i < 3; ++i)
        {
            incoming.push_back(co_await c.accept_stream());
        }
        std::array<std::string, 3> received;
        std::vector<std::optional<std::uint64_t>> refusals;
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                for (std::size_t i = 0; i < incoming.size(); ++i)
                {
                    (void)group.spawn(collect(incoming[i], received[i]));
                }
                // The last permitted request switches after 200 ms; more requests follow while it runs.
                auto slow = co_await c.open_stream();
                const auto marked = raw_get("/slow");
                co_await slow.write_all(pace::as_bytes(marked));
                slow.finish_write();
                std::vector<pace::quic::stream> extra;
                const auto plain = raw_get("/");
                for (int i = 0; i < 8; ++i)
                {
                    extra.push_back(co_await c.open_stream());
                    co_await extra.back().write_all(pace::as_bytes(plain));
                    extra.back().finish_write();
                }
                for (auto& refused : extra)
                {
                    auto reply = co_await pace::as_result(read_to_end(refused));
                    CHECK_FALSE(reply);
                    refusals.push_back(refused.peer_reset());
                }
                auto reply = co_await read_to_end(slow);
                CHECK_FALSE(reply.empty());
                co_await nap(150ms);
                group.cancel();
            }
        );
        for (const auto& code : refusals)
        {
            CHECK(code == 0x10bU); // H3_REQUEST_REJECTED
        }
        const auto control = std::ranges::find_if(received, [](const auto& b) { return b.starts_with('\0'); });
        REQUIRE(control != received.end());
        CHECK_FALSE(control->ends_with(std::string{'\x07', '\x01', '\x04'}));
        CHECK(switched);
        test.io.stop();
    };
    test.io.spawn(server());
    test.io.spawn(client());
    test.io.run();
}

namespace
{
// Inspect the peer's SETTINGS independently of PACE's HTTP/3 decoder. Keep the other streams open until
// the control stream arrives, since closing either QPACK stream would close the connection.
pace::task<bool> offers_http_datagrams(pace::quic::connection& connection)
{
    std::vector<pace::quic::stream> streams;
    for (;;)
    {
        auto& control = streams.emplace_back(co_await connection.accept_stream());
        if (control.id() != 2 && control.id() != 3)
        {
            continue;
        }
        std::array<std::byte, 256> buffer{};
        std::size_t used = 0;
        for (;;)
        {
            require(used < buffer.size(), "oversized SETTINGS");
            const auto count = co_await control.read_some(std::span(buffer).subspan(used));
            require(count != 0, "incomplete SETTINGS");
            used += count;
            auto bytes = pace::as_string_view(std::span(buffer).first(used));
            std::uint64_t type = 0;
            pace::http3::wire::frame_header frame;
            if (!pace::http3::wire::read_varint(bytes, type) || !pace::http3::wire::read_frame_header(bytes, frame)
                || bytes.size() < frame.length)
            {
                continue;
            }
            require(type == 0 && frame.type == 4, "control stream starts with SETTINGS");
            auto settings = bytes.substr(0, frame.length);
            while (!settings.empty())
            {
                std::uint64_t key = 0, value = 0;
                require(
                    pace::http3::wire::read_varint(settings, key) && pace::http3::wire::read_varint(settings, value),
                    "invalid HTTP/3 setting"
                );
                if (key == 0x33)
                {
                    co_return value == 1;
                }
            }
            co_return false;
        }
    }
}
} // namespace

TEST_CASE("HTTP/3 handoff reserves QUIC DATAGRAMs for the application in both peers' SETTINGS")
{
    for (const std::string_view mode : {"client", "single", "until", "ordinary"})
    {
        CAPTURE(mode);
        fixture test;
        const bool inspect_client = mode == "client";
        const bool ordinary = mode == "ordinary";
        std::optional<bool> offered;
        auto server = [&]() -> pace::task<void>
        {
            auto c = co_await test.listener->accept();
            if (inspect_client)
            {
                offered = co_await offers_http_datagrams(c);
                test.io.stop();
            }
            else if (ordinary)
            {
                (void)co_await pace::as_result(pace::http3::serve_connection(c, masquerade));
            }
            else
            {
                (void)co_await pace::as_result(serve_switch(std::move(c), masquerade, mode == "until"));
            }
        };
        auto client = [&]() -> pace::task<void>
        {
            pace::quic::connection c(test.io, test.client);
            co_await c.connect(test.listener->local_endpoint(), "localhost");
            if (inspect_client)
            {
                (void)co_await pace::as_result(authenticate(c));
            }
            else
            {
                offered = co_await offers_http_datagrams(c);
                test.io.stop();
            }
        };
        test.io.spawn(server());
        test.io.spawn(client());
        test.io.run();
        CHECK(offered == ordinary);
    }
}
