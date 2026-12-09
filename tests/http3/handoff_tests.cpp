// HTTP/3 handoff to an application protocol (serve_until_handoff, the borrowing overloads, QUIC DATAGRAMs at the
// switch), the way an "authenticate over HTTP/3, then switch" protocol such as Hysteria 2 uses it.
#include <pace/http/router.hpp>
#include <pace/http3/protocol.hpp>
#include <pace/quic/custom_policies.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/this_context.hpp>
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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
    try
    {
        (void)co_await transport.accept_stream();
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the client closed the connection
    {
    }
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
        auto handed = co_await pace::http3::serve_until_handoff(std::move(connection), masquerade);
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
            test.io.spawn(serve_one(co_await test.listener->accept()));
        }
    };
    // A browser: several requests on one connection, a failed authentication and a marked 404 among them.
    auto browser = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        co_await c.connect(test.listener->local_endpoint(), "localhost");
        std::vector<pace::http::request> batch;
        batch.push_back(request("GET", "/"));
        batch.push_back(request("POST", "/auth", "wrong"));
        batch.push_back(request("GET", "/marked-404"));
        batch.push_back(request("GET", "/index.html"));
        auto replies = co_await pace::http3::async_exchange(std::move(c), "localhost", std::move(batch));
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
        co_await c.connect(test.listener->local_endpoint(), "localhost");
        auto [response, handed] = co_await pace::http3::exchange_for_handoff(
            std::move(c),
            "localhost",
            request("POST", "/auth", "secret")
        );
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
            try
            {
                co_await pace::this_context().sleep_for(30s);
            }
            catch (const std::system_error& error)
            {
                slow_cancelled = error.code() == std::errc::operation_canceled;
                throw;
            }
            co_return pace::http::response{.status = 200, .body = "late"};
        }
        // The switch waits until the slow request runs.
        (void)co_await slow_started.receive();
        co_return pace::http::response{.status = 233, .content_type = {}, .handoff = true};
    };
    auto server = [&]() -> pace::task<void>
    {
        auto handed = co_await pace::http3::serve_until_handoff(co_await test.listener->accept(), handler);
        require(handed.has_value(), "switched with a request in progress");
        co_await answer_application_stream(handed->transport());
        server_done = true;
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::quic::connection c(test.io, test.client);
        co_await c.connect(test.listener->local_endpoint(), "localhost");
        // GET https://localhost/ as a raw HEADERS frame on stream 0: static :method GET, :scheme https, :path /,
        // and a literal :authority.
        auto slow = co_await c.open_stream();
        std::string get{'\x01', '\x10', '\x00', '\x00', '\xd1', '\xd7', '\xc1', '\x50', '\x09'};
        get += "localhost";
        co_await slow.write_all(pace::as_bytes(get));
        slow.finish_write();
        auto [response, handed] =
            co_await pace::http3::exchange_for_handoff(c, "localhost", request("POST", "/auth", "secret"));
        require(response.status == 233 && handed.has_value(), "client switch");
        std::array<std::byte, 64> buffer{};
        bool reset = false;
        try
        {
            while (co_await slow.read_some(buffer) != 0)
            {
            }
        }
        catch (const std::system_error&)
        {
            reset = true;
        }
        require(reset && slow.peer_reset() == 0x10c, "request in progress reset with H3_REQUEST_CANCELLED");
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
            auto handed = until ? co_await pace::http3::serve_until_handoff(std::move(connection), masquerade)
                                : co_await pace::http3::serve_for_handoff(std::move(connection), masquerade);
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
            co_await c.connect(test.listener->local_endpoint(), "localhost");
            auto [response, handed] = co_await pace::http3::exchange_for_handoff(
                std::move(c),
                "localhost",
                request("POST", "/auth", "secret")
            );
            require(response.status == 233 && handed.has_value(), "client switch");
            auto& transport = handed->transport();
            // Sent together with the acknowledgement the server waits for before it returns the connection.
            for (const auto* payload : {"udp 1", "udp 2", "udp 3"})
            {
                transport.send_datagram(pace::as_bytes(std::string_view(payload)));
            }
            require(text(co_await transport.receive_datagram()) == "from server", "server datagram after the switch");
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
        try
        {
            for (;;)
            {
                const auto received = co_await port.receive_from(buffer);
                client_connection.inject(std::span(buffer).first(received.size), received.sender);
            }
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the socket closed at the end of the test
        {
        }
        pump_done = true;
        finish();
    };
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        auto handed = co_await pace::http3::serve_until_handoff(connection, masquerade);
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
        co_await client_connection.connect(test.listener->local_endpoint(), "localhost");
        auto [response, handed] = co_await pace::http3::exchange_for_handoff(
            client_connection,
            "localhost",
            request("POST", "/auth", "secret")
        );
        require(response.status == 233 && handed.has_value(), "client switch");
        require(
            &handed->transport() == &static_cast<pace::quic::connection_base&>(client_connection),
            "client borrows"
        );
        require(client_connection.congestion().congestion_window() > 0, "client congestion controller");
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

TEST_CASE("serve_connection serves a borrowed typed QUIC connection")
{
    fixture test;
    bool served = false, fetched = false;
    auto server = [&]() -> pace::task<void>
    {
        auto connection = co_await test.listener->accept();
        co_await pace::http3::serve_connection(connection, masquerade);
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
        co_await c.connect(test.listener->local_endpoint(), "localhost");
        auto reply = co_await pace::http3::async_get(std::move(c), "localhost", "/page");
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
        try
        {
            (void)co_await pace::http3::serve_until_handoff(first, masquerade, {.webtransport = true});
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        // Without a switch the call ends with the connection: nullopt.
        ended = !(co_await pace::http3::serve_until_handoff(std::move(first), masquerade)).has_value();
        auto second = co_await test.listener->accept();
        try
        {
            (void)co_await pace::with_deadline(
                pace::deadline::after(50ms),
                pace::http3::serve_until_handoff(std::move(second), masquerade)
            );
        }
        catch (const std::system_error& error)
        {
            timed_out = error.code() == std::errc::timed_out;
        }
        finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        {
            pace::quic::connection c(test.io, test.client);
            co_await c.connect(test.listener->local_endpoint(), "localhost");
            auto reply = co_await pace::http3::async_get(std::move(c), "localhost", "/");
            require(reply.status == 200, "ordinary request");
        }
        pace::quic::connection idle(test.io, test.client);
        co_await idle.connect(test.listener->local_endpoint(), "localhost");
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
