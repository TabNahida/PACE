// Leaving TLS one direction at a time on tls::stream, as XTLS Vision does: leave_read() and read_raw(), leave_write()
// and write_raw(), the two switches at different times, KeyUpdate around them, closing afterwards and the errors.
#include <pace/net/tcp.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/sync.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/runtime/this_context.hpp>
#include <pace/tls/session.hpp>
#include <pace/tls/stream.hpp>
#include "support/pace_test.hpp"

#include <fstream>
#include <iterator>
#include <optional>
#include <string>

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
using namespace pace::tls;
using namespace std::chrono_literals;

std::string fixture(const char* name)
{
    std::ifstream in(pace::test::certificates() / name, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

std::shared_ptr<const credentials> load_credentials(const std::string& pem, const char* key_file)
{
    const auto key = fixture(key_file);
    return std::make_shared<credentials>(
        certificates_from_pem(pem),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
}

config client_config(protocol_version version = protocol_version::automatic)
{
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("ca.pem")).front());
    config result;
    result.trust = std::move(trust);
    result.version = version;
    return result;
}

config server_config(protocol_version version = protocol_version::automatic)
{
    config result;
    result.identity = load_credentials(fixture("localhost.pem"), "localhost-key.pem");
    result.version = version;
    return result;
}

std::string text_of(bytes data)
{
    return std::string(pace::as_string_view(data));
}

// A byte stream that is not a tcp::stream, so that tls::stream uses its generic transport constructor. While
// `cork` is set it collects writes, and the next write after it is cleared sends them and its own bytes in one TCP
// write: a TLS record and the raw bytes after it in one segment. A write finds `gate` set waits for it first.
struct plain_tcp
{
    struct control
    {
        bool cork = false;
        buffer held;
        std::shared_ptr<pace::async_event> gate;
    };

    pace::tcp::stream socket;
    std::shared_ptr<control> state = std::make_shared<control>();

    pace::io_context& context() const noexcept
    {
        return socket.context();
    }

    void close() noexcept
    {
        socket.close();
    }

    pace::task<void> shutdown_write()
    {
        return socket.shutdown_write();
    }

    pace::task<std::size_t> read_some(std::span<std::byte> data)
    {
        return socket.read_some(data);
    }

    pace::task<void> write_all(std::span<const std::byte> data)
    {
        if (state->gate)
        {
            const auto gate = std::exchange(state->gate, {});
            co_await gate->wait();
        }
        state->held.insert(state->held.end(), data.begin(), data.end());
        if (state->cork)
        {
            co_return;
        }
        const auto all = std::exchange(state->held, {});
        co_await socket.write_all(all);
    }
};

pace::task<void> put(stream& secure, std::string_view text)
{
    const std::string owned(text);
    co_await secure.write_all(pace::as_bytes(owned));
}

pace::task<void> put_raw(stream& secure, std::string_view text)
{
    const std::string owned(text);
    co_await secure.write_raw(pace::as_bytes(owned));
}

pace::task<std::string> next_record(stream& secure)
{
    auto record = co_await secure.read_record();
    pace::test::require(record.has_value(), "TLS record expected, not close_notify");
    co_return text_of(*record);
}

// `size` raw bytes: first those leave_read() returned, then read_raw().
pace::task<std::string> raw_bytes(stream& secure, const buffer& unread, std::size_t size)
{
    auto result = text_of(unread);
    pace::test::require(result.size() <= size, "unread bytes beyond the raw payload");
    std::array<std::byte, 4096> input{};
    while (result.size() < size)
    {
        const auto count =
            co_await secure.read_raw(std::span(input).first(std::min(input.size(), size - result.size())));
        pace::test::require(count > 0, "EOF before the raw bytes");
        result += pace::as_string_view(std::span(input).first(count));
    }
    co_return result;
}

pace::task<void> handshake_pair(stream& client, stream& server)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(client.handshake("localhost"));
            co_await server.handshake();
            co_await group.join();
        }
    );
}

pace::task<std::pair<pace::tcp::stream, pace::tcp::stream>> tcp_pair(pace::tcp::listener& listener)
{
    auto socket = co_await pace::tcp::connect(listener.local_endpoint());
    auto accepted = co_await listener.accept();
    co_return std::pair{std::move(socket), std::move(accepted)};
}

template <class Function>
pace::task<bool> throws_logic_error(Function operation)
{
    try
    {
        co_await operation();
    }
    catch (const std::logic_error&)
    {
        co_return true;
    }
    co_return false;
}

template <class Function>
pace::task<std::error_code> error_of(Function operation)
{
    try
    {
        co_await operation();
    }
    catch (const std::system_error& error)
    {
        co_return error.code();
    }
    co_return std::error_code{};
}

// The Vision exchange: the client switches its write side after its "direct" record and sends raw bytes behind it;
// the server's read side switches there, its write side sends one more record and switches later; the client's
// read side follows. Each side keeps the other direction in TLS until it switches.
template <class Transport>
pace::task<void> vision_exchange(Transport& client_wire, Transport& server_wire)
{
    constexpr bool corking = std::same_as<Transport, plain_tcp>;
    std::shared_ptr<plain_tcp::control> client_cork, server_cork;
    if constexpr (corking)
    {
        client_cork = client_wire.state;
        server_cork = server_wire.state;
    }
    stream client(std::move(client_wire), client_config(), {}, role::client);
    stream server(std::move(server_wire), server_config());
    co_await handshake_pair(client, server);

    const std::string large(20000, 'a');
    const std::string up_first(3000, 'u'), up_second(100 * 1024, 'v');
    const std::string down_first = "raw bytes after the server's switch";
    const std::string down_second(64 * 1024, 'd');
    const buffer none;

    co_await put(client, "hello");
    co_await put(client, large);
    if (client_cork)
    {
        client_cork->cork = true;
    }
    co_await put(client, "direct-up");
    co_await client.leave_write();
    if (client_cork)
    {
        client_cork->cork = false;
    }
    co_await put_raw(client, up_first);

    // The server reads records up to the switch; the raw bytes behind it stay unprocessed.
    std::string upstream;
    for (auto record = co_await next_record(server); record != "direct-up"; record = co_await next_record(server))
    {
        upstream += record;
    }
    CHECK(upstream == "hello" + large);
    const auto server_unread = co_await server.leave_read();
    if (corking)
    {
        // The transport read that returned the last record also returned the raw bytes behind it.
        CHECK_FALSE(server_unread.empty());
    }
    CHECK(co_await raw_bytes(server, server_unread, up_first.size()) == up_first);

    // The server's write side still encrypts, and the client's read side still decrypts.
    co_await put(server, "welcome");
    co_await put(server, large);
    if (server_cork)
    {
        server_cork->cork = true;
    }
    co_await put(server, "direct-down");
    co_await server.leave_write();
    if (server_cork)
    {
        server_cork->cork = false;
    }
    co_await put_raw(server, down_first);

    CHECK(co_await next_record(client) == "welcome");
    std::string downstream;
    for (auto record = co_await next_record(client); record != "direct-down"; record = co_await next_record(client))
    {
        downstream += record;
    }
    CHECK(downstream == large);
    const auto client_unread = co_await client.leave_read();
    if (corking)
    {
        CHECK_FALSE(client_unread.empty());
    }
    CHECK(co_await raw_bytes(client, client_unread, down_first.size()) == down_first);

    // Both directions raw at once, then the transport's FIN in each: no TLS record, no close_notify.
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    co_await put_raw(client, up_second);
                    co_await client.shutdown_write();
                }
            );
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    co_await put_raw(server, down_second);
                    co_await server.shutdown_write();
                }
            );
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    pace::test::require(
                        co_await raw_bytes(server, none, up_second.size()) == up_second,
                        "raw upstream bytes"
                    );
                    std::array<std::byte, 16> rest{};
                    pace::test::require(co_await server.read_raw(rest) == 0, "bytes after the raw upstream");
                }
            );
            pace::test::require(co_await raw_bytes(client, none, down_second.size()) == down_second, "raw downstream");
            std::array<std::byte, 16> rest{};
            pace::test::require(co_await client.read_raw(rest) == 0, "bytes after the raw downstream");
            co_await group.join();
        }
    );
    const std::string late = "late";
    const auto late_error = co_await error_of([&] { return client.write_raw(pace::as_bytes(late)); });
    CHECK(late_error == std::errc::broken_pipe);
    co_await client.close_gracefully();
    co_await server.close_gracefully();
    CHECK_FALSE(client.is_open());
    CHECK_FALSE(server.is_open());
}

// After both switches the server sends a large final write, its FIN and closes gracefully while the client's raw
// bytes are still unread: the close must drain them rather than reset the connection and lose queued bytes.
template <class Transport>
pace::task<void> close_with_unread_input(Transport& client_wire, Transport& server_wire)
{
    stream client(std::move(client_wire), client_config(), {}, role::client);
    stream server(std::move(server_wire), server_config());
    co_await handshake_pair(client, server);
    co_await put(client, "direct-up");
    co_await client.leave_write();
    CHECK(co_await next_record(server) == "direct-up");
    const auto server_unread = co_await server.leave_read();
    CHECK(server_unread.empty());
    co_await put(server, "direct-down");
    co_await server.leave_write();
    CHECK(co_await next_record(client) == "direct-down");
    const auto client_unread = co_await client.leave_read();
    CHECK(client_unread.empty());

    const std::string unread(16 * 1024, 'u');
    co_await put_raw(client, unread);
    const std::string last(2 * 1024 * 1024, 'l');
    std::size_t received = 0;
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(
                [&]() -> pace::task<void>
                {
                    co_await put_raw(server, last);
                    co_await server.shutdown_write();
                    co_await server.close_gracefully(10s);
                }
            );
            // Read late, so that the server closes while part of its final write is still queued.
            co_await pace::this_context().sleep_for(100ms);
            std::array<std::byte, 16384> input{};
            for (;;)
            {
                const auto count = co_await client.read_raw(input);
                if (count == 0)
                {
                    break;
                }
                pace::test::require(
                    pace::as_string_view(std::span(input).first(count))
                        == std::string_view(last).substr(received, count),
                    "final raw bytes"
                );
                received += count;
            }
            co_await client.shutdown_write();
            co_await group.join();
        }
    );
    CHECK(received == last.size());
    CHECK_FALSE(server.is_open());
    co_await client.close_gracefully();
}

// A sans-I/O peer over a TCP socket, which shows the exact bytes a stream sends.
struct session_peer
{
    pace::tcp::stream socket;
    session tls;
    buffer input;

    pace::task<void> fill(std::size_t size)
    {
        std::array<std::byte, 16384> chunk{};
        while (input.size() < size)
        {
            const auto count = co_await socket.read_some(chunk);
            pace::test::require(count > 0, "EOF from the stream");
            input.insert(input.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(count));
        }
    }

    // The next complete record from the stream, processed alone.
    pace::task<session_output> record()
    {
        co_await fill(5);
        const auto size = 5 + ((std::to_integer<std::size_t>(input[3]) << 8) | std::to_integer<std::size_t>(input[4]));
        co_await fill(size);
        auto output = tls.receive_record(bytes(input).first(size));
        pace::test::require(output.consumed == size, "one record processed");
        input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(size));
        co_return output;
    }

    pace::task<std::string> raw(std::size_t size)
    {
        co_await fill(size);
        auto result = text_of(bytes(input).first(size));
        input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(size));
        co_return result;
    }

    // Whether the stream ends with EOF after the bytes already read.
    pace::task<bool> at_eof()
    {
        std::array<std::byte, 64> chunk{};
        co_return input.empty() && co_await socket.read_some(chunk) == 0;
    }

    pace::task<void> send(bytes data)
    {
        co_await socket.write_all(data);
    }

    // Handshakes with `other`, a stream in role `side`.
    pace::task<void> handshake(stream& other, role side)
    {
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(side == role::server ? other.handshake() : other.handshake("localhost"));
                if (side == role::server)
                {
                    const auto hello = tls.start();
                    co_await send(hello);
                }
                std::array<std::byte, 16384> chunk{};
                while (!tls.connected())
                {
                    const auto count = co_await socket.read_some(chunk);
                    pace::test::require(count > 0, "EOF during the session handshake");
                    auto output = tls.receive(bytes(chunk).first(count));
                    co_await send(output.outbound);
                }
                co_await group.join();
            }
        );
    }
};

buffer joined(std::initializer_list<bytes> parts)
{
    buffer result;
    for (auto part : parts)
    {
        result.insert(result.end(), part.begin(), part.end());
    }
    return result;
}
} // namespace

TEST_CASE("TLS streams leave one direction at a time and carry raw bytes byte for byte")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            co_await vision_exchange(socket, accepted);
            auto [generic, generic_accepted] = co_await tcp_pair(listener);
            plain_tcp generic_client{std::move(generic)}, generic_server{std::move(generic_accepted)};
            co_await vision_exchange(generic_client, generic_server);
        }
    );
}

TEST_CASE("a graceful close after the raw FIN drains unread input and delivers every queued byte")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            co_await close_with_unread_input(socket, accepted);
            auto [generic, generic_accepted] = co_await tcp_pair(listener);
            plain_tcp generic_client{std::move(generic)}, generic_server{std::move(generic_accepted)};
            co_await close_with_unread_input(generic_client, generic_server);
        }
    );
}

TEST_CASE("a KeyUpdate requested before leave_read is answered by the write side that still encrypts")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            stream server(std::move(accepted), server_config());
            session_peer client{std::move(socket), session::client(client_config(), "localhost"), {}};
            co_await client.handshake(server, role::server);

            // A requested KeyUpdate, the switch record and raw bytes in one TCP write.
            const std::string up = "raw bytes from the client";
            const auto flight =
                joined({client.tls.key_update(true), client.tls.write(pace::as_bytes("direct")), pace::as_bytes(up)});
            co_await client.send(flight);
            CHECK(co_await next_record(server) == "direct");
            const auto unread = co_await server.leave_read();
            CHECK(co_await raw_bytes(server, unread, up.size()) == up);

            // The next record carries the KeyUpdate response in a record of its own before it.
            co_await put(server, "reply");
            auto output = co_await client.record();
            CHECK_FALSE(output.application_record);
            CHECK(output.outbound.empty());
            output = co_await client.record();
            CHECK(output.application_record);
            CHECK(text_of(output.application) == "reply");

            co_await put(server, "direct-down");
            co_await server.leave_write();
            const std::string down = "raw bytes from the server";
            co_await put_raw(server, down);
            output = co_await client.record();
            CHECK(text_of(output.application) == "direct-down");
            CHECK(co_await client.raw(down.size()) == down);
            co_await server.close_gracefully(0ms);
            CHECK(co_await client.at_eof());
        }
    );
}

TEST_CASE("leave_write sends no KeyUpdate response, before or after, while reads stay TLS")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            stream server(std::move(accepted), server_config());
            session_peer client{std::move(socket), session::client(client_config(), "localhost"), {}};
            co_await client.handshake(server, role::server);

            // The server's write side switches first; a response owed to an earlier request is dropped.
            const auto first = joined({client.tls.key_update(true), client.tls.write(pace::as_bytes("switch"))});
            co_await client.send(first);
            CHECK(co_await next_record(server) == "switch");
            co_await server.leave_write();
            co_await put_raw(server, "one");

            // The read side still decrypts, across another requested KeyUpdate that is not answered either.
            const auto second = joined({client.tls.key_update(true), client.tls.write(pace::as_bytes("more"))});
            co_await client.send(second);
            CHECK(co_await next_record(server) == "more");
            co_await put_raw(server, "two");
            CHECK_FALSE(server.post_handshake_auth_available());

            // close_notify still ends the read side; shutdown_write() sends the transport's FIN, not close_notify.
            const auto alert = client.tls.close_notify();
            co_await client.send(alert);
            CHECK_FALSE((co_await server.read_record()).has_value());
            co_await server.shutdown_write();
            CHECK(co_await client.raw(6) == "onetwo");
            CHECK(co_await client.at_eof());
            co_await server.close_gracefully();
        }
    );
}

TEST_CASE("closing after leaving one direction sends close_notify only from a write side that still encrypts")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            {
                // The server left reading only: close_gracefully() sends close_notify and does not wait for one.
                auto [socket, accepted] = co_await tcp_pair(listener);
                stream server(std::move(accepted), server_config());
                session_peer client{std::move(socket), session::client(client_config(), "localhost"), {}};
                co_await client.handshake(server, role::server);
                const auto record = client.tls.write(pace::as_bytes("direct"));
                co_await client.send(record);
                CHECK(co_await next_record(server) == "direct");
                const auto server_unread = co_await server.leave_read();
                CHECK(server_unread.empty());
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(server.close_gracefully(5s));
                        auto output = co_await client.record();
                        pace::test::require(client.tls.peer_closed(), "close_notify from the TLS write side");
                        pace::test::require(output.application.empty(), "no data before close_notify");
                        pace::test::require(co_await client.at_eof(), "EOF after close_notify");
                        // The raw direction ends with the transport's FIN, which ends the server's linger.
                        co_await client.socket.shutdown_write();
                        co_await group.join();
                    }
                );
                CHECK_FALSE(server.is_open());
            }
            {
                // A client that left both directions closes with its FIN alone; the peer reads no TLS byte.
                auto [socket, accepted] = co_await tcp_pair(listener);
                stream client(std::move(socket), client_config(), {}, role::client);
                session_peer server{std::move(accepted), session::server(server_config()), {}};
                co_await server.handshake(client, role::client);
                co_await client.leave_write();
                const auto record = server.tls.write(pace::as_bytes("direct"));
                co_await server.send(record);
                CHECK(co_await next_record(client) == "direct");
                const auto client_unread = co_await client.leave_read();
                CHECK(client_unread.empty());
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.close_gracefully(5s));
                        pace::test::require(co_await server.at_eof(), "only EOF after leaving both directions");
                        co_await server.socket.shutdown_write();
                        co_await group.join();
                    }
                );
                CHECK_FALSE(client.is_open());
            }
        }
    );
}

TEST_CASE("a CertificateRequest after leave_write fails the read without an alert")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            auto cc = client_config();
            cc.post_handshake_auth = true;
            cc.identity =
                load_credentials(fixture("client-ecdsa.pem") + fixture("client-ca.pem"), "client-ecdsa-key.pem");
            auto sc = server_config();
            sc.post_handshake_auth = true;
            auto trust = std::make_shared<trust_store>(trust_roots::none);
            trust->add_root(certificates_from_pem(fixture("client-ca.pem")).front());
            sc.trust = std::move(trust);
            stream client(std::move(socket), std::move(cc), {}, role::client);
            session_peer server{std::move(accepted), session::server(std::move(sc)), {}};
            co_await server.handshake(client, role::client);
            co_await client.leave_write();
            REQUIRE(server.tls.post_handshake_auth_available());
            const auto request = server.tls.request_client_certificate();
            co_await server.send(request);
            const auto failure = co_await error_of([&] { return client.read_record(); });
            CHECK(failure == std::errc::protocol_error);
            CHECK_FALSE(client.is_open());
            CHECK(co_await server.at_eof());
        }
    );
}

TEST_CASE("leaving TLS requires a TLS 1.3 stream, idle directions and no unread plaintext")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            plain_tcp server_wire{std::move(accepted)};
            const auto server_control = server_wire.state;
            stream client(std::move(socket), client_config(), {}, role::client);
            stream server(std::move(server_wire), server_config());
            std::array<std::byte, 8> scratch{};
            const std::string payload = "x";

            // Before the handshake.
            CHECK(co_await throws_logic_error([&] { return server.leave_read(); }));
            CHECK(co_await throws_logic_error([&] { return server.leave_write(); }));
            co_await handshake_pair(client, server);

            // Raw I/O before leaving.
            CHECK(co_await throws_logic_error([&] { return server.read_raw(scratch); }));
            CHECK(co_await throws_logic_error([&] { return server.write_raw(pace::as_bytes(payload)); }));

            // Decrypted plaintext not yet read blocks leave_read.
            co_await put(client, "abcdef");
            CHECK(co_await server.read_some(std::span(scratch).first(2)) == 2);
            CHECK(co_await throws_logic_error([&] { return server.leave_read(); }));
            CHECK(co_await server.read_some(scratch) == 4);

            // A read in flight blocks leave_read but not leave_write, and a write in flight blocks leave_write but
            // not leave_read: the directions are independent.
            bool read_blocked = false, write_blocked = false;
            auto gate = std::make_shared<pace::async_event>(io);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        { pace::test::require(co_await next_record(server) == "go", "record after leave_write"); }
                    );
                    co_await pace::yield();
                    co_await pace::yield();
                    read_blocked = co_await throws_logic_error([&] { return server.leave_read(); });
                    server_control->gate = gate;
                    (void)group.spawn(put(server, "last"));
                    co_await pace::yield();
                    write_blocked = co_await throws_logic_error([&] { return server.leave_write(); });
                    gate->set();
                    co_await put(client, "go");
                    co_await group.join();
                }
            );
            CHECK(read_blocked);
            CHECK(write_blocked);
            CHECK(co_await next_record(client) == "last");
            co_await put(client, "direct");
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    server_control->gate = gate;
                    (void)group.spawn(put(server, "in flight"));
                    co_await pace::yield();
                    pace::test::require(co_await next_record(server) == "direct", "switch record");
                    pace::test::require((co_await server.leave_read()).empty(), "nothing after the switch");
                    gate->set();
                    co_await group.join();
                }
            );
            CHECK(co_await next_record(client) == "in flight");
            co_await server.leave_write();

            // Each switch happens once, and TLS I/O in a direction that left throws.
            CHECK(co_await throws_logic_error([&] { return server.leave_read(); }));
            CHECK(co_await throws_logic_error([&] { return server.leave_write(); }));
            CHECK(co_await throws_logic_error([&] { return server.read_some(scratch); }));
            CHECK(co_await throws_logic_error([&] { return server.read_record(); }));
            CHECK(co_await throws_logic_error([&] { return server.write_all(pace::as_bytes(payload)); }));
            CHECK(co_await throws_logic_error([&] { return server.request_client_certificate(); }));
            CHECK_FALSE(server.post_handshake_auth_available());

            // detach() still works and returns the transport, with no unread bytes after leave_read().
            co_await client.leave_write();
            co_await put_raw(client, "raw");
            const buffer none;
            CHECK(co_await raw_bytes(server, none, 3) == "raw");
            auto detached = co_await server.detach<plain_tcp>();
            CHECK(detached.unread.empty());
            co_await put_raw(client, "end");
            CHECK(pace::as_string_view(co_await pace::read_exact(detached.transport, 3)) == "end");

            // Over TCP, a raw read cancelled while it waits leaves the stream usable.
            auto [second, second_accepted] = co_await tcp_pair(listener);
            stream other_client(std::move(second), client_config(), {}, role::client);
            stream other_server(std::move(second_accepted), server_config());
            co_await handshake_pair(other_client, other_server);
            co_await put(other_client, "direct");
            co_await other_client.leave_write();
            CHECK(co_await next_record(other_server) == "direct");
            CHECK((co_await other_server.leave_read()).empty());
            pace::cancellation_source stop;
            const auto timer = io.call_after(20ms, [&stop] { stop.request_cancellation(); });
            const auto cancelled =
                co_await error_of([&]
                                  { return pace::with_cancellation(stop.token(), other_server.read_raw(scratch)); });
            CHECK(cancelled == std::errc::operation_canceled);
            CHECK(other_server.is_open());
            co_await put_raw(other_client, "raw");
            CHECK(co_await raw_bytes(other_server, none, 3) == "raw");

            // A close_notify already sent closes the write side for good.
            co_await other_server.shutdown_write();
            CHECK(co_await throws_logic_error([&] { return other_server.leave_write(); }));
            CHECK_FALSE((co_await other_client.read_record()).has_value());

            // Any other read failure, here the deadline, closes the stream as a TLS read would.
            const auto expired = co_await error_of(
                [&] { return pace::with_deadline(pace::deadline::after(20ms), other_server.read_raw(scratch)); }
            );
            CHECK(expired == std::errc::timed_out);
            CHECK_FALSE(other_server.is_open());
        }
    );
}

TEST_CASE("TLS 1.2 streams refuse to leave one direction and stay usable")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto [socket, accepted] = co_await tcp_pair(listener);
            stream client(std::move(socket), client_config(protocol_version::tls12), {}, role::client);
            stream server(std::move(accepted), server_config(protocol_version::tls12));
            co_await handshake_pair(client, server);
            CHECK(co_await error_of([&] { return server.leave_read(); }) == std::errc::operation_not_supported);
            CHECK(co_await error_of([&] { return client.leave_write(); }) == std::errc::operation_not_supported);
            co_await put(client, "still TLS");
            CHECK(co_await next_record(server) == "still TLS");
            co_await put(server, "both ways");
            CHECK(co_await next_record(client) == "both ways");
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(client.close_gracefully());
                    co_await server.close_gracefully();
                    co_await group.join();
                }
            );
        }
    );
}
