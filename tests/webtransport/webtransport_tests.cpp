#include <pace/http/router.hpp>
#include <pace/http3/protocol.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/webtransport.hpp>
#include "http3/frame.hpp"
#include "http3/native.hpp"
#include "http3/qpack.hpp"
#include "quic/driver.hpp"
#include "support/pace_test.hpp"
#include "webtransport/capsule.hpp"
#include "webtransport/fields.hpp"

#include <array>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using pace::test::require;
namespace wt = pace::webtransport;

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
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
        server.alpn = {"h3"};
        client.alpn = {"h3"};
        listener = std::make_unique<pace::quic::listener>(io, pace::udp::endpoint{"127.0.0.1", 0}, server);
    }

    [[nodiscard]] std::string url(std::string_view path) const
    {
        return "https://127.0.0.1:" + std::to_string(listener->local_endpoint().port) + std::string(path);
    }

    [[nodiscard]] wt::client_options options() const
    {
        wt::client_options result;
        result.tls = &client;
        return result;
    }

    void serve(pace::http::router routes, bool webtransport = true)
    {
        pace::http3::server_options settings;
        settings.webtransport = webtransport;
        io.spawn(pace::http3::serve(*listener, std::move(routes), settings));
    }

    // Runs `body` and stops the context when it ends; a failure propagates from run().
    template <class Body>
    void run(Body body, std::chrono::seconds limit = 10s)
    {
        std::exception_ptr failure;
        auto wrapper = [&]() -> pace::task<void>
        {
            try
            {
                co_await pace::with_deadline(pace::deadline::after(limit), body());
            }
            catch (...)
            {
                failure = std::current_exception();
            }
            io.stop();
        };
        io.spawn(wrapper());
        io.run();
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }
};

std::span<const std::byte> bytes_of(std::string_view text)
{
    return pace::as_bytes(text);
}

pace::task<std::string> read_all(wt::stream& stream)
{
    std::string result;
    std::array<std::byte, 4096> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        result += pace::as_string_view(std::span(buffer).first(count));
    }
    co_return result;
}

// An echo server: bidirectional streams echo, unidirectional ones are answered on a new unidirectional stream,
// datagrams echo, and a datagram "close" closes the session with code 7.
pace::task<void> echo_session(wt::session& session)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    while (auto datagram = co_await session.receive_datagram())
                    {
                        if (pace::as_string_view(*datagram) == "close")
                        {
                            co_await session.close(7, "bye");
                            co_return;
                        }
                        (void)co_await session.send_datagram(*datagram);
                    }
                }
            );
            try
            {
                for (;;)
                {
                    auto incoming = std::make_shared<wt::stream>(co_await session.accept_stream());
                    (void)group.spawn(
                        [&session, incoming]() -> pace::task<void>
                        {
                            const auto text = co_await read_all(*incoming);
                            if (incoming->is_unidirectional())
                            {
                                auto reply = co_await session.open_stream(pace::quic::stream_type::unidirectional);
                                co_await reply.write_all(bytes_of("uni:" + text));
                                reply.finish_write();
                            }
                            else
                            {
                                co_await incoming->write_all(bytes_of(text));
                                incoming->finish_write();
                            }
                        }
                    );
                }
            }
            catch (const std::system_error&)
            {
            }
            group.cancel();
        }
    );
}
} // namespace

TEST_CASE("WebTransport capsules encode, parse and reject malformed values")
{
    namespace wire = wt::wire;
    const auto value = wire::encode_close(0x01020304, "done");
    CHECK(value.substr(0, 4) == std::string("\x01\x02\x03\x04", 4));
    const auto parsed = wire::parse_close(value);
    REQUIRE(parsed);
    CHECK(parsed->code == 0x01020304);
    CHECK(parsed->message == "done");
    CHECK_FALSE(wire::parse_close("abc"));
    CHECK_FALSE(wire::parse_close(std::string(4, '\0') + std::string(1025, 'x')));
    CHECK(wire::parse_close(std::string(4, '\0') + std::string(1024, 'x')));
    CHECK_FALSE(wire::parse_close(std::string(4, '\0') + "\xc3"));
    CHECK_FALSE(wire::parse_close(std::string(4, '\0') + "\xed\xa0\x80")); // a surrogate
    CHECK_FALSE(wire::parse_close(std::string(4, '\0') + "\xc0\xaf"));     // overlong
    // A long message is cut at a character boundary: 1023 ASCII bytes and a two-byte character.
    const auto cut = wire::encode_close(1, std::string(1023, 'a') + "\xc3\xa9");
    CHECK(cut.size() == 4 + 1023);
    CHECK_THROWS_AS(wire::encode_close(1, "\xff"), std::invalid_argument);

    CHECK(wire::parse_limit(wire::max_data, wire::encode_limit(12345)) == 12345U);
    CHECK_FALSE(wire::parse_limit(wire::max_data, ""));
    CHECK_FALSE(wire::parse_limit(wire::max_data, wire::encode_limit(1) + "x"));
    CHECK(wire::parse_limit(wire::max_streams_bidi, wire::encode_limit(std::uint64_t{1} << 60)));
    CHECK_FALSE(wire::parse_limit(wire::max_streams_uni, wire::encode_limit((std::uint64_t{1} << 60) + 1)));
    CHECK(wire::parse_limit(wire::max_data, wire::encode_limit((std::uint64_t{1} << 60) + 1)));

    CHECK(wire::session_capsule(wire::close_session));
    CHECK(wire::session_capsule(wire::drain_session));
    CHECK(wire::session_capsule(wire::max_stream_data));
    CHECK(wire::session_capsule(pace::http::datagram_capsule));
    CHECK_FALSE(wire::session_capsule(0x190b4d3b)); // WT_STREAM of HTTP/2
    CHECK_FALSE(wire::session_capsule(1));

    CHECK(wire::stream_header(true, 4) == std::string("\x40\x41\x04", 3));
    CHECK(wire::stream_header(false, 8) == std::string("\x40\x54\x08", 3));
}

TEST_CASE("WebTransport application error codes map around the reserved HTTP/3 code points")
{
    namespace wire = wt::wire;
    CHECK(wire::to_http3_error(0) == 0x52e4a40fa8db);
    CHECK(wire::to_http3_error(0xffffffff) == 0x52e5ac983162);
    for (const std::uint32_t code : {0U, 1U, 0x1dU, 0x1eU, 0x1fU, 0x3cU, 1000U, 0x7fffffffU, 0xffffffffU})
    {
        const auto mapped = wire::to_http3_error(code);
        CHECK((mapped - 0x21) % 0x1f != 0);
        CHECK(wire::from_http3_error(mapped) == code);
    }
    // Reserved code points and codes outside the range carry no application code.
    std::uint64_t reserved = wire::first_application_error;
    while ((reserved - 0x21) % 0x1f != 0)
    {
        ++reserved;
    }
    CHECK_FALSE(wire::from_http3_error(reserved));
    CHECK_FALSE(wire::from_http3_error(0x100));
    CHECK_FALSE(wire::from_http3_error(wire::last_application_error + 1));
}

TEST_CASE("WebTransport protocol negotiation fields and the same-origin check")
{
    namespace fields = wt::fields;
    const auto list = fields::parse_string_list(R"("moq-00", "chat";q=1 , "a\"b")");
    REQUIRE(list);
    CHECK(*list == std::vector<std::string>{"moq-00", "chat", "a\"b"});
    CHECK_FALSE(fields::parse_string_list("token"));
    CHECK_FALSE(fields::parse_string_list(R"("a", )"));
    CHECK_FALSE(fields::parse_string_list(R"("a" "b")"));
    CHECK_FALSE(fields::parse_string_list(""));
    CHECK(fields::parse_string_item(R"( "chat";v=2)") == std::string("chat"));
    CHECK_FALSE(fields::parse_string_item("chat"));
    CHECK(fields::serialize_list({"a", "b\"c"}) == R"("a", "b\"c")");

    CHECK(fields::same_origin("https://Example.com", "example.com"));
    CHECK(fields::same_origin("https://example.com:443", "example.com"));
    CHECK(fields::same_origin("https://example.com:8443", "example.com:8443"));
    CHECK_FALSE(fields::same_origin("https://example.com:8443", "example.com"));
    CHECK_FALSE(fields::same_origin("http://example.com", "example.com"));
    CHECK_FALSE(fields::same_origin("https://evil.example", "example.com"));
    CHECK_FALSE(fields::same_origin("https://example.com/path", "example.com"));
    CHECK_FALSE(fields::same_origin("null", "example.com"));
}

namespace
{
using pace::http3::wire::stream_id;

struct wt_events
{
    std::vector<std::tuple<stream_id, std::uint64_t, std::string, bool>> streams;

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

    void on_reset(stream_id, std::uint64_t)
    {
    }

    void on_goaway(stream_id)
    {
    }

    void on_credit(stream_id, std::size_t)
    {
    }

    void on_webtransport_stream(stream_id id, std::uint64_t session, std::string_view rest, bool fin)
    {
        streams.emplace_back(id, session, std::string(rest), fin);
    }

    pace::http3::wire::body_chunk provide(stream_id)
    {
        return {{}, nullptr, true};
    }
};

std::string wire_bytes(std::initializer_list<unsigned> values)
{
    std::string result;
    for (const auto value : values)
    {
        result.push_back(static_cast<char>(value));
    }
    return result;
}

std::uint64_t connection_error_for(auto& engine, stream_id id, std::string_view bytes)
{
    try
    {
        (void)engine.read(id, bytes, false);
    }
    catch (const pace::http3::wire::connection_error& error)
    {
        return error.code;
    }
    return 0;
}
} // namespace

TEST_CASE("HTTP/3 engine advertises WebTransport and hands its streams over")
{
    using namespace pace::http3::wire;
    wt_events calls;
    engine<wt_events> server(true, {}, calls);
    server.enable_webtransport();
    server.bind({3, 7, 11});
    // SETTINGS carries both WebTransport code points.
    std::string settings;
    for (auto output = server.write(); output.id >= 0; output = server.write())
    {
        if (output.id == 3)
        {
            settings.append(output.chunks[0]);
        }
        server.advance(output.id, output.chunks[0].size() + output.chunks[1].size());
    }
    CHECK(settings.find(wire_bytes({0xa0, 0xb8, 0x93, 0x3b, 1})) != std::string::npos);
    CHECK(settings.find(wire_bytes({0xac, 0x7c, 0xf0, 0x00, 1})) != std::string::npos);
    CHECK(server.webtransport());

    // A bidirectional stream: signal 0x41 (two bytes), session 0, then data, in two pieces.
    CHECK(server.read(0 + 4, wire_bytes({0x40}), false) == 1);
    CHECK(server.read(4, wire_bytes({0x41, 0x00}) + "hello", true) == 7);
    REQUIRE(calls.streams.size() == 1);
    CHECK(std::get<0>(calls.streams[0]) == 4);
    CHECK(std::get<1>(calls.streams[0]) == 0);
    CHECK(std::get<2>(calls.streams[0]) == "hello");
    CHECK(std::get<3>(calls.streams[0]));
    // A unidirectional stream (client-initiated: ID 2 mod 4) of type 0x54 for session 0.
    (void)server.read(6, wire_bytes({0x40, 0x54, 0x00}) + "x", false);
    REQUIRE(calls.streams.size() == 2);
    CHECK(std::get<0>(calls.streams[1]) == 6);
    CHECK(std::get<2>(calls.streams[1]) == "x");
    // A session ID that is no client-initiated bidirectional stream.
    CHECK(connection_error_for(server, 10, wire_bytes({0x40, 0x54, 0x01})) == id_error);
    CHECK(connection_error_for(server, 8, wire_bytes({0x40, 0x41, 0x02})) == id_error);

    // The signal after a frame on the same stream.
    engine<wt_events> late(true, {}, calls);
    late.enable_webtransport();
    late.bind({3, 7, 11});
    (void)late.read(0, wire_bytes({0x21, 0x00}), false); // a reserved frame type, then the signal
    CHECK(connection_error_for(late, 0, wire_bytes({0x40, 0x41, 0x00})) == frame_unexpected);

    // A client accepts server-initiated bidirectional streams only with the signal.
    engine<wt_events> client(false, {}, calls);
    client.enable_webtransport();
    client.bind({2, 6, 10});
    CHECK_FALSE(client.webtransport()); // no SETTINGS_WT_ENABLED from the server yet
    (void)client.read(3, wire_bytes({0, 4, 5, 0xac, 0x7c, 0xf0, 0x00, 1}), false);
    CHECK(client.webtransport());
    calls.streams.clear();
    (void)client.read(1, wire_bytes({0x40, 0x41, 0x00}), false);
    CHECK(calls.streams.size() == 1);
    CHECK(connection_error_for(client, 5, wire_bytes({0x00, 0x00})) == stream_creation_error);
    engine<wt_events> strict(false, {}, calls);
    strict.enable_webtransport();
    strict.bind({2, 6, 10});
    CHECK(connection_error_for(strict, 3, wire_bytes({0, 4, 5, 0xa0, 0xb8, 0x93, 0x3b, 2})) == settings_error);

    // Without QUIC DATAGRAM frames WebTransport is not offered.
    engine<wt_events> no_datagrams(true, {}, calls, false);
    no_datagrams.enable_webtransport();
    no_datagrams.bind({3, 7, 11});
    CHECK_FALSE(no_datagrams.webtransport());
    std::string plain_settings;
    for (auto output = no_datagrams.write(); output.id >= 0; output = no_datagrams.write())
    {
        plain_settings.append(output.chunks[0]);
        no_datagrams.advance(output.id, output.chunks[0].size() + output.chunks[1].size());
    }
    CHECK(plain_settings.find(wire_bytes({0xa0, 0xb8, 0x93, 0x3b})) == std::string::npos);

    // Without WebTransport a unidirectional stream of type 0x54 is ignored.
    engine<wt_events> plain(true, {}, calls);
    plain.bind({3, 7, 11});
    calls.streams.clear();
    (void)plain.read(2, wire_bytes({0x40, 0x54, 0x00, 'x'}), false);
    CHECK(calls.streams.empty());
}

TEST_CASE("WebTransport streams, datagrams and close over HTTP/3 loopback")
{
    fixture test;
    pace::http::router routes;
    routes.add("CONNECT", "/echo", wt::accept_handler(echo_session, {.protocols = {"echo/1", "echo/2"}}));
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto options = test.options();
            options.protocols = {"echo/2", "echo/1"};
            auto session = co_await wt::connect(test.io, test.url("/echo"), options);
            CHECK(session.protocol() == "echo/1");
            CHECK(session.id() == 0);
            CHECK(session.is_open());
            CHECK(session.max_datagram_size() > 1000);

            // A bidirectional stream echoes, with a payload larger than one QUIC packet.
            const std::string payload(100000, 'p');
            auto bidi = co_await session.open_stream();
            CHECK_FALSE(bidi.is_unidirectional());
            CHECK(bidi.is_local());
            co_await bidi.write_all(bytes_of(payload));
            bidi.finish_write();
            CHECK(co_await read_all(bidi) == payload);

            // A unidirectional stream is answered on a server-opened one.
            auto uni = co_await session.open_stream(pace::quic::stream_type::unidirectional);
            co_await uni.write_all(bytes_of("ping"));
            uni.finish_write();
            auto answer = co_await session.accept_stream();
            CHECK(answer.is_unidirectional());
            CHECK_FALSE(answer.is_local());
            CHECK(co_await read_all(answer) == "uni:ping");

            // Datagrams echo (QUIC DATAGRAM frames on loopback do not get lost).
            for (int i = 0; i < 5; ++i)
            {
                const auto text = "datagram " + std::to_string(i);
                REQUIRE(co_await session.send_datagram(bytes_of(text)));
                const auto echoed = co_await session.receive_datagram();
                REQUIRE(echoed);
                CHECK(pace::as_string_view(*echoed) == text);
            }
            std::vector<std::byte> oversized(session.max_datagram_size() + 1);
            CHECK_THROWS_AS(co_await session.send_datagram(oversized), std::system_error);

            // The server closes the session with a code and a message.
            auto waiting = co_await session.open_stream();
            REQUIRE(co_await session.send_datagram(bytes_of("close")));
            const auto how = co_await session.closed();
            CHECK(how.code == 7);
            CHECK(how.message == "bye");
            CHECK(how.clean);
            CHECK_FALSE(session.is_open());
            std::array<std::byte, 8> buffer{};
            CHECK_THROWS_AS(co_await waiting.read_some(buffer), std::system_error);
            CHECK_THROWS_AS(co_await session.open_stream(), std::system_error);
            CHECK_THROWS_AS(co_await session.accept_stream(), std::system_error);
            CHECK_FALSE(co_await session.receive_datagram());
        }
    );
}

TEST_CASE("WebTransport server streams, stream reset codes and a client close")
{
    fixture test;
    pace::http::router routes;
    bool server_done = false, checked = false;
    routes.add(
        "CONNECT",
        "/push",
        wt::accept_handler(
            [&](wt::session& session) -> pace::task<void>
            {
                // A server-opened bidirectional stream.
                auto pushed = co_await session.open_stream();
                co_await pushed.write_all(bytes_of("from server"));
                pushed.finish_write();
                CHECK(co_await read_all(pushed) == "reply");
                // The client resets its stream with an application code.
                auto incoming = co_await session.accept_stream();
                std::array<std::byte, 16> buffer{};
                CHECK_THROWS_AS(
                    {
                        while (co_await incoming.read_some(buffer))
                        {
                        }
                    },
                    std::system_error
                );
                CHECK(incoming.peer_reset() == 42U);
                checked = true;
                const auto how = co_await session.closed();
                CHECK(how.code == 0x12345678);
                CHECK(how.message == "client done");
                server_done = true;
            }
        )
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto session = co_await wt::connect(test.io, test.url("/push"), test.options());
            CHECK(session.protocol().empty());
            auto pushed = co_await session.accept_stream();
            CHECK_FALSE(pushed.is_local());
            CHECK_FALSE(pushed.is_unidirectional());
            CHECK(co_await read_all(pushed) == "from server");
            co_await pushed.write_all(bytes_of("reply"));
            pushed.finish_write();
            auto doomed = co_await session.open_stream();
            co_await doomed.write_all(bytes_of("partial"));
            doomed.reset(42);
            // Closing resets the session's streams: wait until the server has read them.
            while (!checked)
            {
                co_await test.io.sleep_for(5ms);
            }
            co_await session.close(0x12345678, "client done");
            while (!server_done)
            {
                co_await test.io.sleep_for(5ms);
            }
            const auto how = co_await session.closed();
            CHECK(how.code == 0x12345678);
        }
    );
    CHECK(server_done);
}

TEST_CASE("WebTransport servers enforce Origin, authorization and the session limit")
{
    fixture test;
    pace::http::router routes;
    pace::channel<bool> release(test.io, 4);
    wt::server_options limited;
    limited.max_sessions = 1;
    limited.authorize = [](const pace::http::request& request)
    { return request.header("authorization") != "Bearer wrong"; };
    routes.add(
        "CONNECT",
        "/limited",
        wt::accept_handler(
            [&](wt::session&) -> pace::task<void> { (void)co_await release.receive(); },
            std::move(limited)
        )
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            const auto status_of = [&](wt::client_options options) -> pace::task<std::string>
            {
                try
                {
                    auto session = co_await wt::connect(test.io, test.url("/limited"), std::move(options));
                    co_return "opened";
                }
                catch (const std::system_error& error)
                {
                    const std::string text = error.what();
                    co_return text.substr(0, text.find(':'));
                }
            };
            auto cross = test.options();
            cross.headers.push_back({"Origin", "https://evil.example"});
            CHECK(co_await status_of(cross) == "WebTransport CONNECT returned 403");
            auto wrong = test.options();
            wrong.headers.push_back({"Authorization", "Bearer wrong"});
            CHECK(co_await status_of(wrong) == "WebTransport CONNECT returned 403");

            auto same = test.options();
            same.headers.push_back(
                {"Origin", "https://127.0.0.1:" + std::to_string(test.listener->local_endpoint().port)}
            );
            auto first = co_await wt::connect(test.io, test.url("/limited"), same);
            CHECK(first.is_open());
            CHECK(co_await status_of(test.options()) == "WebTransport CONNECT returned 429");
            (void)release.try_send(true);
            const auto how = co_await first.closed();
            CHECK(how.code == 0);
            CHECK(how.clean);
            // The slot is free again.
            auto second = co_await wt::connect(test.io, test.url("/limited"), test.options());
            CHECK(second.is_open());
            (void)release.try_send(true);
            (void)co_await second.closed();
        }
    );
}

TEST_CASE("WebTransport needs a server that offers it")
{
    fixture test;
    pace::http::router routes;
    routes.add("CONNECT", "/wt", wt::accept_handler([](wt::session&) -> pace::task<void> { co_return; }));
    test.serve(std::move(routes), false);
    test.run(
        [&]() -> pace::task<void>
        {
            CHECK_THROWS_AS(co_await wt::connect(test.io, test.url("/wt"), test.options()), pace::http::protocol_error);
            CHECK_THROWS_AS(
                co_await wt::connect(test.io, "http://127.0.0.1/wt", test.options()),
                std::invalid_argument
            );
        }
    );
}

TEST_CASE("WebTransport rejects a second session on a connection and a malformed close capsule")
{
    fixture test;
    pace::http::router routes;
    std::optional<wt::close_info> seen;
    routes.add(
        "CONNECT",
        "/wt",
        wt::accept_handler(
            [&](wt::session& session) -> pace::task<void>
            {
                try
                {
                    seen = co_await session.closed();
                }
                catch (const std::system_error&)
                {
                    // The reset of the CONNECT stream also cancels the handler.
                    seen = wt::close_info{.code = 0, .message = {}, .clean = false};
                }
            }
        )
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto transport =
                co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
            pace::http3::connection client(std::move(transport), "localhost");
            pace::http::request request{.method = "CONNECT", .target = "/wt", .connect_protocol = "webtransport-h3"};
            auto first = co_await client.open_tunnel(request);
            // Without WebTransport flow control a connection carries one session (draft 17 section 4.1).
            CHECK_THROWS(co_await client.open_tunnel(request));
            // A WT_CLOSE_SESSION whose message exceeds 1024 bytes is malformed: H3_MESSAGE_ERROR.
            std::string capsule;
            pace::http::append_varint(capsule, wt::wire::close_session);
            pace::http::append_varint(capsule, 4 + 1025);
            capsule.append(4, '\0');
            capsule.append(1025, 'x');
            co_await first.write_all(bytes_of(capsule));
            std::array<std::byte, 64> buffer{};
            CHECK_THROWS_AS(
                {
                    while (co_await first.read_some(buffer))
                    {
                    }
                },
                std::exception
            );
            while (!seen)
            {
                co_await test.io.sleep_for(5ms);
            }
            CHECK_FALSE(seen->clean);
            co_await client.close_gracefully();
        }
    );
}

TEST_CASE("WebTransport drain capsules reach the peer and the session stays usable")
{
    fixture test;
    pace::http::router routes;
    bool server_saw_drain = false;
    routes.add(
        "CONNECT",
        "/drain",
        wt::accept_handler(
            [&](wt::session& session) -> pace::task<void>
            {
                co_await session.drain();
                while (!session.draining())
                {
                    co_await session.context().sleep_for(5ms);
                }
                server_saw_drain = true;
                // Still usable after WT_DRAIN_SESSION (draft 17 section 4.7).
                auto stream = co_await session.open_stream(pace::quic::stream_type::unidirectional);
                co_await stream.write_all(bytes_of("still here"));
                stream.finish_write();
                (void)co_await session.closed();
            }
        )
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto session = co_await wt::connect(test.io, test.url("/drain"), test.options());
            while (!session.draining())
            {
                co_await test.io.sleep_for(5ms);
            }
            co_await session.drain();
            auto stream = co_await session.accept_stream();
            CHECK(co_await read_all(stream) == "still here");
            CHECK(server_saw_drain);
            co_await session.close();
        }
    );
}

TEST_CASE("WebTransport sessions keep opening streams after the server starts to drain")
{
    fixture test;
    pace::http::router routes;
    routes.add("CONNECT", "/echo", wt::accept_handler(echo_session));
    pace::http3::server_options settings;
    settings.webtransport = true;
    // The CONNECT is the connection's last request: the server sends GOAWAY right away.
    settings.bounds.max_requests_per_connection = 1;
    test.io.spawn(pace::http3::serve(*test.listener, std::move(routes), settings));
    test.run(
        [&]() -> pace::task<void>
        {
            auto session = co_await wt::connect(test.io, test.url("/echo"), test.options());
            while (!session.draining())
            {
                co_await test.io.sleep_for(5ms);
            }
            for (int round = 0; round < 3; ++round)
            {
                auto stream = co_await session.open_stream();
                co_await stream.write_all(bytes_of("after GOAWAY"));
                stream.finish_write();
                CHECK(co_await read_all(stream) == "after GOAWAY");
            }
            co_await session.close();
        }
    );
}

namespace
{
std::string raw_bytes(std::initializer_list<unsigned> values)
{
    std::string result;
    for (const auto value : values)
    {
        result.push_back(static_cast<char>(value));
    }
    return result;
}

// Opens the control stream, whose SETTINGS enable WebTransport, and the QPACK streams of a raw HTTP/3 endpoint, and
// keeps them in `controls`.
pace::task<void> open_raw_controls(
    pace::quic::connection_base& connection,
    std::vector<pace::quic::stream>& controls,
    bool server
)
{
    for (const auto type : {0U, 2U, 3U})
    {
        controls.push_back(co_await connection.open_stream(pace::quic::stream_type::unidirectional));
        auto wire = raw_bytes({type});
        if (type == 0)
        {
            // ENABLE_CONNECT_PROTOCOL (a server's), H3_DATAGRAM and SETTINGS_WT_ENABLED (draft 17).
            const auto settings = server ? raw_bytes({8, 1, 0x33, 1, 0xa0, 0xb8, 0x93, 0x3b, 1})
                                         : raw_bytes({0x33, 1, 0xa0, 0xb8, 0x93, 0x3b, 1});
            pace::http3::wire::append_frame(wire, 4, settings);
        }
        co_await controls.back().write_all(pace::as_bytes(wire));
    }
}

// The server side of a raw HTTP/3 connection that offers WebTransport, up to the client's first request stream.
pace::task<pace::quic::stream> accept_raw_request(
    pace::quic::connection& connection,
    std::vector<pace::quic::stream>& controls
)
{
    co_await open_raw_controls(connection, controls, true);
    auto stream = co_await connection.accept_stream();
    while (stream.is_unidirectional())
    {
        controls.push_back(std::move(stream));
        stream = co_await connection.accept_stream();
    }
    co_return stream;
}

std::string close_capsule(std::uint32_t code, std::string_view message)
{
    const auto value = wt::wire::encode_close(code, message);
    std::string capsule;
    pace::http::append_varint(capsule, wt::wire::close_session);
    pace::http::append_varint(capsule, value.size());
    capsule += value;
    return capsule;
}

// A raw HTTP/3 server that accepts one WebTransport CONNECT with 200, optionally sends `capsules` on it, and then
// sends STOP_SENDING on the CONNECT stream. It keeps the connection open while the client reacts.
pace::task<void> stop_sending_server(fixture& test, std::string capsules, bool& done)
{
    auto connection = co_await test.listener->accept();
    std::vector<pace::quic::stream> controls;
    auto stream = co_await accept_raw_request(connection, controls);
    std::string response;
    pace::http3::wire::append_frame(response, 1, raw_bytes({0, 0, 0xd9})); // QPACK static ":status: 200"
    if (!capsules.empty())
    {
        pace::http3::wire::append_frame(response, 0, capsules);
    }
    co_await stream.write_all(pace::as_bytes(response));
    co_await test.io.sleep_for(50ms);
    (void)pace::quic::detail::driver::stop_read(stream, wt::wire::to_http3_error(0));
    while (!done)
    {
        co_await test.io.sleep_for(10ms);
    }
}
} // namespace

TEST_CASE("STOP_SENDING on the CONNECT stream ends a WebTransport session")
{
    for (const bool with_close : {false, true})
    {
        fixture test;
        bool done = false;
        const auto capsules = with_close ? close_capsule(5, "stopped") : std::string();
        test.io.spawn(stop_sending_server(test, capsules, done));
        test.run(
            [&]() -> pace::task<void>
            {
                auto transport =
                    co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
                auto session = co_await wt::connect(std::move(transport), "localhost", "/wt");
                // The session may already have ended when the capsule came with the response.
                std::optional<wt::stream> stream;
                if (!with_close)
                {
                    stream.emplace(co_await session.open_stream());
                }
                const auto start = std::chrono::steady_clock::now();
                const auto how = co_await session.closed();
                done = true;
                CHECK_FALSE(session.is_open());
                CHECK(std::chrono::steady_clock::now() - start < 4s);
                if (with_close)
                {
                    // The capsule sent before STOP_SENDING still gives the reason.
                    CHECK(how.code == 5);
                    CHECK(how.message == "stopped");
                }
                else
                {
                    CHECK_FALSE(how.clean);
                }
                if (stream)
                {
                    // The session's streams are reset when it ends.
                    std::array<std::byte, 8> buffer{};
                    CHECK_THROWS_AS(co_await stream->read_some(buffer), std::system_error);
                }
            }
        );
    }
}

TEST_CASE("A WebTransport stream reset during a write still reaches the peer's session")
{
    fixture test;
    pace::http::router routes;
    std::optional<std::uint32_t> code;
    routes.add(
        "CONNECT",
        "/reset",
        wt::accept_handler(
            [&](wt::session& session) -> pace::task<void>
            {
                auto stream = co_await session.accept_stream();
                std::array<std::byte, 4096> buffer{};
                try
                {
                    while (co_await stream.read_some(buffer))
                    {
                    }
                }
                catch (const std::system_error&)
                {
                }
                code = stream.peer_reset();
                (void)co_await session.closed();
            }
        )
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto session = co_await wt::connect(test.io, test.url("/reset"), test.options());
            auto stream = std::make_shared<wt::stream>(co_await session.open_stream());
            // A write larger than the stream's flow-control window is still in progress when the reset comes.
            const std::string large(std::size_t{4} * 1024 * 1024, 'x');
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [stream, &large]() -> pace::task<void>
                        {
                            try
                            {
                                co_await stream->write_all(bytes_of(large));
                            }
                            catch (const std::system_error&)
                            {
                            }
                        }
                    );
                    co_await test.io.yield();
                    stream->reset(9);
                    co_return;
                }
            );
            while (!code)
            {
                co_await test.io.sleep_for(5ms);
            }
            CHECK(code == 9U);
            co_await session.close();
        }
    );
}

namespace
{
// A UDP relay between a QUIC client and the fixture's listener that can drop everything the client sends.
struct lossy_relay
{
    pace::udp::socket front, back;
    pace::udp::endpoint server;
    std::optional<pace::udp::endpoint> client;
    bool drop = false;

    lossy_relay(pace::io_context& io, pace::udp::endpoint target)
        : front(pace::udp::bind(io, {"127.0.0.1", 0}))
        , back(pace::udp::bind(io, {"127.0.0.1", 0}))
        , server(std::move(target))
    {
    }

    pace::task<void> upstream()
    {
        for (;;)
        {
            auto packet = co_await front.receive();
            client = packet.sender;
            if (!drop)
            {
                (void)co_await back.send(packet.data, server);
            }
        }
    }

    pace::task<void> downstream()
    {
        for (;;)
        {
            auto packet = co_await back.receive();
            if (client)
            {
                (void)co_await front.send(packet.data, *client);
            }
        }
    }
};
} // namespace

TEST_CASE("A WebTransport stream reset while its header is lost still reaches the session with its code")
{
    fixture test;
    pace::http::router routes;
    std::optional<std::uint32_t> code;
    std::string received;
    routes.add(
        "CONNECT",
        "/reset",
        wt::accept_handler(
            [&](wt::session& session) -> pace::task<void>
            {
                auto stream = co_await session.accept_stream();
                std::array<std::byte, 64> buffer{};
                try
                {
                    while (const auto count = co_await stream.read_some(buffer))
                    {
                        received += pace::as_string_view(std::span(buffer).first(count));
                    }
                }
                catch (const std::system_error&)
                {
                }
                code = stream.peer_reset();
                (void)co_await session.closed();
            }
        )
    );
    test.serve(std::move(routes));
    lossy_relay relay(test.io, test.listener->local_endpoint());
    test.io.spawn(relay.upstream());
    test.io.spawn(relay.downstream());
    test.run(
        [&]() -> pace::task<void>
        {
            const auto url = "https://127.0.0.1:" + std::to_string(relay.front.local_endpoint().port) + "/reset";
            auto session = co_await wt::connect(test.io, url, test.options());
            // The stream header, the data and the first reset are all lost; the reset keeps the header reliable.
            relay.drop = true;
            auto stream = co_await session.open_stream();
            co_await stream.write_all(bytes_of("lost data"));
            stream.reset(7);
            co_await test.io.sleep_for(100ms);
            relay.drop = false;
            while (!code)
            {
                co_await test.io.sleep_for(5ms);
            }
            CHECK(code == 7U);
            // Only the header was reliable: the data written after it is not delivered.
            CHECK(received.empty());
            co_await session.close();
        }
    );
}

TEST_CASE("A WebTransport stream reset right after its header reads as a reset, not as its end")
{
    fixture test;
    pace::http::router routes;
    std::optional<std::uint32_t> code;
    bool threw = false;
    routes.add(
        "CONNECT",
        "/reset",
        wt::accept_handler(
            [&](wt::session& session) -> pace::task<void>
            {
                auto stream = co_await session.accept_stream();
                std::array<std::byte, 64> buffer{};
                try
                {
                    while (co_await stream.read_some(buffer))
                    {
                    }
                }
                catch (const std::system_error&)
                {
                    threw = true;
                }
                code = stream.peer_reset();
                (void)co_await session.closed();
            }
        )
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto session = co_await wt::connect(test.io, test.url("/reset"), test.options());
            // Nothing follows the header: the reset's final size equals its Reliable Size.
            auto stream = co_await session.open_stream(pace::quic::stream_type::unidirectional);
            stream.reset(11);
            while (!code)
            {
                co_await test.io.sleep_for(5ms);
            }
            CHECK(threw);
            CHECK(code == 11U);
            co_await session.close();
        }
    );
}

TEST_CASE("A WebTransport session whose CONNECT response ends the stream at once is closed")
{
    fixture test;
    pace::http::router routes;
    routes.add(
        "CONNECT",
        "/wt",
        [](pace::http::request, pace::http::body_reader&, pace::http::body_writer& writer) -> pace::task<void>
        {
            // End the CONNECT response in the same turn as its headers, without a close capsule.
            auto t = co_await writer.accept_tunnel(pace::http::response{});
            co_await t.shutdown_write();
            std::array<std::byte, 16> buf{};
            (void)co_await t.read_some(buf);
        }
    );
    test.serve(std::move(routes));
    test.run(
        [&]() -> pace::task<void>
        {
            auto session = co_await wt::connect(test.io, test.url("/wt"), test.options());
            co_await test.io.sleep_for(150ms);
            CHECK_FALSE(session.is_open());
            auto info = co_await session.closed();
            CHECK(info.clean);
        },
        3s
    );
}

namespace
{
// A raw HTTP/3 server that answers one WebTransport CONNECT with 200 and ends the CONNECT stream in the same turn:
// with WT_CLOSE_SESSION (code 5, "bye") and FIN, or with a RESET_STREAM_AT whose Reliable Size covers the response,
// its final size. It keeps the connection open while the client reacts.
pace::task<void> ending_server(fixture& test, bool reset, bool& done)
{
    auto connection = co_await test.listener->accept();
    std::vector<pace::quic::stream> controls;
    auto stream = co_await accept_raw_request(connection, controls);
    std::string response;
    pace::http3::wire::append_frame(response, 1, raw_bytes({0, 0, 0xd9})); // QPACK static ":status: 200"
    if (!reset)
    {
        pace::http3::wire::append_frame(response, 0, close_capsule(5, "bye"));
    }
    co_await stream.write_all(pace::as_bytes(response));
    if (reset)
    {
        stream.reset_at(wt::wire::to_http3_error(0), response.size());
    }
    else
    {
        stream.finish_write();
    }
    while (!done)
    {
        co_await test.io.sleep_for(10ms);
    }
}

// A raw HTTP/3 client's WebTransport CONNECT to /wt, optionally followed by WT_CLOSE_SESSION (code 5, "bye").
std::string raw_connect_request(bool with_close)
{
    const pace::http::header_map fields{
        {":method", "CONNECT"},
        {":scheme", "https"},
        {":authority", "localhost"},
        {":path", "/wt"},
        {":protocol", "webtransport-h3"},
    };
    pace::http3::qpack encoder(0);
    std::string instructions;
    std::string request;
    pace::http3::wire::append_frame(request, 1, encoder.encode(0, fields, instructions, 1024));
    if (with_close)
    {
        pace::http3::wire::append_frame(request, 0, close_capsule(5, "bye"));
    }
    return request;
}

// Reads `stream` until its end or reset; whether it ended in order.
pace::task<bool> drain_raw(pace::quic::stream& stream)
{
    std::array<std::byte, 256> buffer{};
    for (;;)
    {
        auto count = co_await pace::as_result(stream.read_some(buffer));
        if (!count)
        {
            co_return false;
        }
        if (count.value() == 0)
        {
            co_return true;
        }
    }
}
} // namespace

TEST_CASE("A WebTransport client sees a CONNECT stream that ends with the response, with its close reason")
{
    for (const bool reset : {false, true})
    {
        CAPTURE(reset);
        fixture test;
        bool done = false;
        test.io.spawn(ending_server(test, reset, done));
        test.run(
            [&]() -> pace::task<void>
            {
                auto transport =
                    co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
                auto opening = wt::connect(std::move(transport), "localhost", "/wt");
                auto opened = co_await pace::as_result(std::move(opening));
                REQUIRE(opened);
                auto& session = opened.value();
                const auto start = std::chrono::steady_clock::now();
                const auto how = co_await session.closed();
                done = true;
                CHECK_FALSE(session.is_open());
                // A client that missed the end of the CONNECT stream waits a second for it before it closes.
                CHECK(std::chrono::steady_clock::now() - start < 900ms);
                if (reset)
                {
                    CHECK_FALSE(how.clean);
                }
                else
                {
                    CHECK(how.clean);
                    CHECK(how.code == 5);
                    CHECK(how.message == "bye");
                }
            },
            3s
        );
    }
}

TEST_CASE("A WebTransport server sees the client end its CONNECT stream, with its close reason")
{
    for (const bool reset : {false, true})
    {
        CAPTURE(reset);
        fixture test;
        pace::http::router routes;
        std::optional<wt::close_info> seen;
        bool handled = false;
        routes.add(
            "CONNECT",
            "/wt",
            wt::accept_handler(
                [&](wt::session& session) -> pace::task<void>
                {
                    handled = true;
                    auto how = co_await pace::as_result(session.closed());
                    // The reset of the CONNECT stream may also cancel the handler.
                    seen = how ? how.value() : wt::close_info{.code = 0, .message = {}, .clean = false};
                }
            )
        );
        test.serve(std::move(routes));
        test.run(
            [&]() -> pace::task<void>
            {
                auto transport =
                    co_await pace::quic::connect(test.io, test.client, test.listener->local_endpoint(), "localhost");
                std::vector<pace::quic::stream> controls;
                co_await open_raw_controls(transport, controls, false);
                auto stream = co_await transport.open_stream();
                const auto request = raw_connect_request(!reset);
                co_await stream.write_all(pace::as_bytes(request));
                if (reset)
                {
                    // Once the session runs, a RESET_STREAM_AT whose Reliable Size is the final size: a reset, not FIN.
                    std::array<std::byte, 64> head{};
                    const auto answered = co_await stream.read_some(head);
                    CHECK(answered > 0);
                    stream.reset_at(wt::wire::to_http3_error(0), request.size());
                }
                else
                {
                    // WT_CLOSE_SESSION and FIN with the request, before the server's handler runs.
                    stream.finish_write();
                }
                const bool ended = co_await drain_raw(stream);
                CHECK((ended || reset));
                while (!seen)
                {
                    co_await test.io.sleep_for(5ms);
                }
                CHECK(handled);
                if (reset)
                {
                    CHECK_FALSE(seen->clean);
                }
                else
                {
                    CHECK(seen->clean);
                    CHECK(seen->code == 5);
                    CHECK(seen->message == "bye");
                    // The server's FIN is not followed by a reset once its handler returns.
                    co_await test.io.sleep_for(50ms);
                    CHECK_FALSE(stream.peer_reset());
                }
                transport.close();
            },
            3s
        );
    }
}
