#include <pace/quic/connection.hpp>
#include <pace/quic/custom_policies.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include "quic/driver.hpp"
#include "support/relay_exchange.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace std::chrono_literals;

namespace
{
using pace::test::require;

std::filesystem::path certificates()
{
    return pace::test::certificates();
}

// Interop peer mode runs outside doctest and its per-test-case watchdog, so the
// peer keeps its own bound: abort when one exchange takes longer than 60 s.
struct watchdog
{
    const char* scenario;
    std::mutex mutex;
    std::condition_variable changed;
    bool done = false;
    std::thread thread{[this]
                       {
                           std::unique_lock lock(mutex);
                           if (!changed.wait_for(lock, 60s, [&] { return done; }))
                           {
                               std::cerr << "QUIC watchdog timed out in " << scenario << std::endl;
                               std::abort();
                           }
                       }};

    explicit watchdog(const char* name)
        : scenario(name)
    {
    }

    ~watchdog()
    {
        {
            std::lock_guard lock(mutex);
            done = true;
        }
        changed.notify_one();
        thread.join();
        if (std::uncaught_exceptions())
        {
            std::cerr << "QUIC scenario failed: " << scenario << '\n';
        }
    }
};

struct completion
{
    pace::io_context& io;
    unsigned count = 0, expected = 2;

    void arrive()
    {
        if (++count == expected)
        {
            io.stop();
        }
    }
};

struct configurations
{
    pace::tls::config server, client;
    pace::quic::transport_options server_transport, client_transport;

    explicit configurations(const std::filesystem::path& fixtures)
    {
        server.identity = pace::crypto::credentials::from_pem_files(
            (fixtures / "localhost.pem").string(),
            (fixtures / "localhost-key.pem").string()
        );
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((fixtures / "ca.pem").string());
        server.alpn = {"pace-test", "fallback"};
        client.alpn = {"fallback", "pace-test"};
    }
};

pace::task<std::string> read_to_end(pace::quic::stream& stream)
{
    std::string result;
    std::array<char, 8191> buffer{};
    while (auto count = co_await stream.read_some(pace::as_writable_bytes(buffer)))
    {
        result.append(buffer.data(), count);
        require(result.size() <= 512 * 1024, "QUIC test message grew without bound");
    }
    co_return result;
}

std::string payload(unsigned index)
{
    std::string result(192 * 1024 + 7 + index, '\0');
    for (std::size_t i = 0; i < result.size(); ++i)
    {
        result[i] = static_cast<char>((i * 31 + index) % 251);
    }
    return result;
}

pace::task<void> echo_stream(pace::quic::stream stream, completion& done)
{
    require(!stream.is_unidirectional() && !stream.is_local(), "server accepted wrong stream direction");
    auto message = co_await read_to_end(stream);
    require(message.size() >= 192 * 1024, "short QUIC binary request");
    co_await stream.write_all(pace::as_bytes(message));
    stream.finish_write();
    // Retain the transport until its bytes have actually been acknowledged.
    co_await stream.drain();
    done.arrive();
}

pace::task<void> request_stream(pace::quic::stream stream, unsigned index, completion& done)
{
    require(stream.is_local() && !stream.is_unidirectional(), "client stream metadata mismatch");
    auto message = payload(index);
    co_await stream.write_all(pace::as_bytes(message));
    stream.finish_write();
    require(co_await read_to_end(stream) == message, "QUIC binary stream roundtrip mismatch");
    done.arrive();
}

pace::task<void> server_roundtrip(
    pace::quic::listener& listener,
    std::optional<pace::quic::connection>& peer,
    completion& done
)
{
    auto& connection = peer.emplace(co_await listener.accept());
    require(connection.selected_protocol() == "pace-test", "server ALPN preference not applied");
    std::optional<pace::quic::stream> uni;
    unsigned ids = 0;
    for (unsigned i = 0; i < 5; ++i)
    {
        auto stream = co_await connection.accept_stream();
        if (stream.is_unidirectional())
        {
            require(!uni, "duplicate uni stream");
            uni.emplace(std::move(stream));
        }
        else
        {
            require(
                stream.id() < 16 && stream.id() % 4 == 0 && !(ids & (1U << (stream.id() / 4))),
                "unexpected/duplicate client bidirectional stream ID"
            );
            ids |= 1U << (stream.id() / 4);
            listener.context().spawn(echo_stream(std::move(stream), done));
        }
    }
    require(uni && ids == 15 && !uni->is_local(), "missing concurrent streams");
    require(co_await read_to_end(*uni) == "client uni", "unidirectional request mismatch");
    auto reply = co_await connection.open_stream(pace::quic::stream_type::unidirectional);
    co_await reply.write_all(pace::as_bytes("server uni"));
    reply.finish_write();
    co_await reply.drain();
    done.arrive();
}

pace::task<void> client_roundtrip(
    pace::quic::connection& connection,
    pace::udp::endpoint endpoint,
    std::string name,
    completion& done
)
{
    auto& io = connection.context();
    co_await connection.connect(endpoint, std::move(name));
    require(connection.selected_protocol() == "pace-test", "client ALPN mismatch");
    for (unsigned i = 0; i < 4; ++i)
    {
        io.spawn(request_stream(co_await connection.open_stream(), i, done));
    }
    auto stream = co_await connection.open_stream(pace::quic::stream_type::unidirectional);
    co_await stream.write_all(pace::as_bytes("client uni"));
    stream.finish_write();
    auto reply = co_await connection.accept_stream();
    require(reply.is_unidirectional() && !reply.is_local(), "missing server uni stream");
    require(co_await read_to_end(reply) == "server uni", "unidirectional response mismatch");
    done.arrive();
}

pace::task<void> lossy_relay(pace::udp::socket& socket, pace::udp::endpoint server, unsigned& dropped)
{
    std::array<char, 65536> bytes{};
    std::optional<pace::udp::endpoint> client;
    unsigned to_server = 0, to_client = 0;
    try
    {
        for (;;)
        {
            auto packet = co_await socket.receive_from(pace::as_writable_bytes(bytes));
            const bool reply = packet.sender.port == server.port;
            if (!reply)
            {
                client = packet.sender;
            }
            auto& count = reply ? to_client : to_server;
            ++count;
            // Drop the first Initial to exercise PTO, then lose application
            // packets in both directions to exercise retransmission/ACK storage.
            if ((!reply && count == 1) || count % (reply ? 19 : 17) == 0)
            {
                ++dropped;
                continue;
            }
            if (reply && !client)
            {
                continue;
            }
            co_await socket.send_to(
                pace::as_bytes(std::string_view(bytes.data(), packet.size)),
                reply ? *client : server
            );
        }
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

void roundtrip(
    const std::filesystem::path& fixtures,
    std::string name,
    const char* bind = "127.0.0.1",
    bool loss = false
)
{
    pace::io_context io;
    configurations config(fixtures);
    if (name == "::1")
    {
        config.server.identity = pace::crypto::credentials::from_pem_files(
            (fixtures / "a.example.pem").string(),
            (fixtures / "a.example-key.pem").string()
        );
        config.client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((fixtures / "sni-ca.pem").string());
    }
    pace::quic::listener listener(io, {bind, 0}, config.server, config.server_transport);
    pace::quic::connection client(io, config.client, config.client_transport);
    completion done{io, 0, 10};
    pace::udp::socket relay(io, {bind, 0});
    unsigned dropped = 0;
    if (loss)
    {
        io.spawn(lossy_relay(relay, listener.local_endpoint(), dropped));
    }
    // pending_write_bytes() counts payload. Keep the server alive for a lost FIN
    // until all four clients have observed EOF.
    std::optional<pace::quic::connection> peer;
    io.spawn(server_roundtrip(listener, peer, done));
    io.spawn(
        client_roundtrip(client, loss ? relay.local_endpoint() : listener.local_endpoint(), std::move(name), done)
    );
    io.run();
    require(done.count == 10, "QUIC concurrent streams did not complete");
    if (loss)
    {
        require(dropped > 10, "loss simulation did not exercise retransmission");
    }
}

pace::task<void> accept_failure(pace::quic::listener& listener)
{
    try
    {
        auto connection = co_await listener.accept();
    }
    catch (const std::system_error&)
    {
    } // Peer rejection or stop must unwind.
}

pace::task<void> rejecting_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::udp::endpoint endpoint,
    std::string name,
    bool& rejected
)
{
    pace::quic::connection connection(io, config, {.handshake_timeout = 2s});
    try
    {
        co_await connection.connect(endpoint, std::move(name));
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::protocol_error || error.code() == std::errc::connection_aborted;
    }
    require(rejected && !connection.is_open(), "unverified QUIC peer was accepted or left open");
    io.stop();
}

void rejects(
    const std::filesystem::path& fixtures,
    std::string name,
    bool trusted,
    bool expired,
    bool alpn,
    const char* bind = "127.0.0.1"
)
{
    pace::io_context io;
    pace::tls::config server, client;
    pace::quic::transport_options server_transport, client_transport;
    server.identity = pace::crypto::credentials::from_pem_files(
        (fixtures / (expired ? "expired.pem" : "localhost.pem")).string(),
        (fixtures / "localhost-key.pem").string()
    );
    if (trusted)
    {
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((fixtures / "ca.pem").string());
    }
    if (alpn)
    {
        client.alpn = {"unsupported-protocol"};
    }
    pace::quic::listener listener(io, {bind, 0}, server);
    bool rejected = false;
    io.spawn(accept_failure(listener));
    io.spawn(rejecting_client(io, client, listener.local_endpoint(), std::move(name), rejected));
    io.run();
    require(rejected, "QUIC failed to reject bad credentials");
}

pace::task<void> stop_soon(pace::io_context& io)
{
    co_await io.sleep_for(5ms);
    io.stop();
}

pace::task<void> no_reply(pace::io_context& io, pace::udp::endpoint endpoint, bool cancel, bool& completed)
{
    pace::tls::config config;
    // Without a handshake timeout, only stop_soon's cancellation ends the attempt.
    pace::quic::connection connection(
        io,
        config,
        {.handshake_timeout = cancel ? std::optional<std::chrono::milliseconds>{} : std::optional{15ms}}
    );
    try
    {
        co_await connection.connect(endpoint, "localhost");
    }
    catch (const std::system_error& error)
    {
        completed = error.code() == (cancel ? std::errc::operation_canceled : std::errc::timed_out);
    }
    require(completed && !connection.is_open(), "QUIC handshake timeout/cancellation failed");
    io.stop();
}

void deadlines(bool cancel)
{
    pace::io_context io;
    pace::udp::socket blackhole(io, {"127.0.0.1", 0});
    bool done = false;
    io.spawn(no_reply(io, blackhole.local_endpoint(), cancel, done));
    if (cancel)
    {
        io.spawn(stop_soon(io));
    }
    io.run();
    require(done, "QUIC deadline operation did not unwind");
}

pace::task<void> closing_server(pace::quic::listener& listener, bool close_listener)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    std::array<char, 1> byte{};
    require(co_await stream.read_some(pace::as_writable_bytes(byte)) == 1, "QUIC close synchronization failed");
    if (close_listener)
    {
        listener.close();
        bool cancelled = false;
        try
        {
            co_await stream.read_some(pace::as_writable_bytes(byte));
        }
        catch (const std::system_error& e)
        {
            cancelled = e.code() == std::errc::operation_canceled;
        }
        require(cancelled && !connection.is_open(), "listener close must invalidate accepted streams");
        listener.context().stop();
    }
    else
    {
        connection.close(42);
    }
}

pace::task<void> closed_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::udp::endpoint endpoint,
    bool listener_closed,
    bool& done
)
{
    pace::quic::connection connection(io, config);
    co_await connection.connect(endpoint, "localhost");
    auto stream = co_await connection.open_stream();
    co_await stream.write_all(pace::as_bytes("x"));
    try
    {
        char byte;
        co_await stream.read_some(pace::as_writable_bytes(std::span<char>(&byte, 1)));
    }
    catch (const std::system_error& e)
    {
        done = e.code() == (listener_closed ? std::errc::operation_canceled : std::errc::connection_aborted);
    }
    require(done, "QUIC close did not cancel pending read");
    io.stop();
}

void closure(const std::filesystem::path& fixtures, bool listener_closed)
{
    pace::io_context io;
    configurations config(fixtures);
    pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
    bool done = false;
    io.spawn(closing_server(listener, listener_closed));
    io.spawn(closed_client(io, config.client, listener.local_endpoint(), listener_closed, done));
    io.run();
    require(done, "QUIC close test did not unwind");
}

pace::task<void> conflicting_reader(pace::quic::stream& stream, bool& rejected)
{
    std::array<char, 1> bytes{};
    try
    {
        co_await stream.read_some(pace::as_writable_bytes(bytes));
    }
    catch (const std::logic_error&)
    {
        rejected = true;
    }
    require(rejected, "overlapping QUIC stream reads must reject");
    stream.reset(7);
}

pace::task<void> reset_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::udp::endpoint endpoint,
    bool& rejected,
    bool& cancelled
)
{
    pace::quic::connection connection(io, config);
    co_await connection.connect(endpoint, "localhost");
    auto stream = co_await connection.open_stream();
    co_await stream.write_all(pace::as_bytes("x"));
    io.spawn(conflicting_reader(stream, rejected));
    try
    {
        char byte;
        co_await stream.read_some(pace::as_writable_bytes(std::span<char>(&byte, 1)));
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled, "QUIC stream reset did not unwind its pending read");
    io.stop();
}

pace::task<void> waiting_server(pace::quic::listener& listener)
{
    try
    {
        auto connection = co_await listener.accept();
        auto stream = co_await connection.accept_stream();
        co_await read_to_end(stream);
    }
    catch (const std::system_error&)
    {
    }
}

void serialization_and_reset(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    configurations config(fixtures);
    pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
    bool rejected = false, cancelled = false;
    io.spawn(waiting_server(listener));
    io.spawn(reset_client(io, config.client, listener.local_endpoint(), rejected, cancelled));
    io.run();
    require(rejected && cancelled, "QUIC operation serialization failed");
}

pace::task<void> isolated_client(
    pace::quic::connection& connection,
    pace::udp::endpoint endpoint,
    bool first,
    completion& done
);

pace::task<void> isolated_server(
    pace::quic::listener& listener,
    pace::quic::connection& second_client,
    completion& done
)
{
    auto first = co_await listener.accept();
    auto first_stream = co_await first.accept_stream();
    require(co_await read_to_end(first_stream) == "first", "first connection sync failed");
    listener.context().spawn(isolated_client(second_client, listener.local_endpoint(), false, done));
    auto second = co_await listener.accept();
    first.close(9);
    require(second.is_open() && listener.is_open(), "closing a peer closed the shared listener");
    auto stream = co_await second.accept_stream();
    require(co_await read_to_end(stream) == "second", "second connection lost after first close");
    co_await stream.write_all(pace::as_bytes("survived"));
    stream.finish_write();
    co_await stream.drain();
    done.arrive();
}

pace::task<void> isolated_client(
    pace::quic::connection& connection,
    pace::udp::endpoint endpoint,
    bool first,
    completion& done
)
{
    co_await connection.connect(endpoint, "localhost");
    auto stream = co_await connection.open_stream();
    co_await stream.write_all(pace::as_bytes(first ? "first" : "second"));
    stream.finish_write();
    if (first)
    {
        bool closed = false;
        try
        {
            co_await read_to_end(stream);
        }
        catch (const std::system_error& error)
        {
            closed = error.code() == std::errc::connection_aborted;
        }
        require(closed, "first connection did not receive close");
    }
    else
    {
        require(co_await read_to_end(stream) == "survived", "sibling connection failed");
    }
    done.arrive();
}

void connection_isolation(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    configurations config(fixtures);
    pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
    pace::quic::connection first(io, config.client, config.client_transport),
        second(io, config.client, config.client_transport);
    completion done{io, 0, 3};
    io.spawn(isolated_server(listener, second, done));
    io.spawn(isolated_client(first, listener.local_endpoint(), true, done));
    io.run();
    require(done.count == 3, "shared-listener isolation did not complete");
}

pace::task<void> close_acceptor(pace::quic::listener& listener)
{
    co_await listener.context().yield();
    listener.close();
}

pace::task<void> pending_accept(pace::quic::listener& listener, bool& cancelled)
{
    try
    {
        auto connection = co_await listener.accept();
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled && !listener.is_open(), "listener close did not cancel pending accept");
    listener.context().stop();
}

pace::task<void> local_accept_deadline(pace::quic::listener& listener)
{
    bool timed_out = false;
    try
    {
        co_await pace::with_deadline(pace::deadline::after(5ms), [&]() { return listener.accept(); });
    }
    catch (const std::system_error& error)
    {
        timed_out = error.code() == std::errc::timed_out;
    }
    require(timed_out && listener.is_open(), "local deadline must unwind only the pending QUIC accept");
    listener.context().stop();
}

void local_cancellation(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    configurations config(fixtures);
    pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
    io.spawn(local_accept_deadline(listener));
    io.run();
}

void accept_cancellation(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    configurations config(fixtures);
    pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
    bool cancelled = false;
    io.spawn(pending_accept(listener, cancelled));
    io.spawn(close_acceptor(listener));
    io.run();
    require(cancelled, "QUIC accept failed to unwind");
}

pace::task<void> recycle_server(
    pace::quic::listener& listener,
    std::optional<pace::quic::connection>& peer,
    completion& done
)
{
    auto& connection = peer.emplace(co_await listener.accept());
    for (unsigned i = 0; i < 160; ++i)
    {
        auto stream = co_await connection.accept_stream();
        require(
            co_await read_to_end(stream) == std::string(48 * 1024, static_cast<char>(i)),
            "recycled stream data mismatch"
        );
    }
    done.arrive();
}

pace::task<void> recycle_client(pace::quic::connection& connection, pace::udp::endpoint endpoint, completion& done)
{
    co_await connection.connect(endpoint, "localhost");
    for (unsigned i = 0; i < 160; ++i)
    {
        auto stream = co_await connection.open_stream(pace::quic::stream_type::unidirectional);
        const std::string message(48 * 1024, static_cast<char>(i));
        co_await stream.write_all(pace::as_bytes(message));
        stream.finish_write();
        co_await stream.drain();
    }
    done.arrive();
}

void recycle_streams(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    configurations config(fixtures);
    pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
    pace::quic::connection client(io, config.client, config.client_transport);
    completion done{io};
    // The last stream can reach EOF before the peer receives its final ACK.
    // Keep both transports alive until the two tasks have finished.
    std::optional<pace::quic::connection> server;
    io.spawn(recycle_server(listener, server, done));
    io.spawn(recycle_client(client, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "stream or connection flow-control credit was not recycled");
}

template <class Listener>
pace::task<void> interop_server(Listener& listener)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    auto message = co_await read_to_end(stream);
    require(message == payload(0), "cross-backend request mismatch");
    // The client's key update can advance our sending keys while we receive the request.
    // Give it an ack-eliciting packet in that phase before waiting to initiate our own update.
    const auto response = pace::as_bytes(message);
    co_await stream.write_all(response.first(1));
    while (!connection.can_update_keys())
    {
        co_await pace::quic::detail::driver::wait_events(connection);
    }
    connection.update_keys();
    co_await stream.write_all(response.subspan(1));
    stream.finish_write();
    // FIN can travel in a separate packet. Keep the server alive until the client has
    // observed the end of the response, even if its payload was acknowledged first.
    auto receipt = co_await connection.accept_stream();
    require(pace::as_string_view(co_await pace::read_exact(receipt, 2)) == "ok", "missing cross-backend receipt");
    co_await receipt.write_all(pace::as_bytes("ok"));
    co_await receipt.drain();
    listener.context().stop();
}

pace::task<void> interop_client(pace::quic::connection& connection, pace::udp::endpoint endpoint)
{
    co_await connection.connect(endpoint, "localhost");
    auto stream = co_await connection.open_stream();
    const auto message = payload(0);
    const auto data = pace::as_bytes(message);
    const auto half = data.size() / 2;
    co_await stream.write_all(data.first(half));
    while (pace::quic::detail::driver::pending_write_bytes(stream) || !connection.can_update_keys())
    {
        co_await pace::quic::detail::driver::wait_events(stream);
    }
    connection.update_keys();
    co_await stream.write_all(data.subspan(half));
    stream.finish_write();
    require(co_await read_to_end(stream) == message, "cross-backend response mismatch");
    auto receipt = co_await connection.open_stream();
    co_await receipt.write_all(pace::as_bytes("ok"));
    require(pace::as_string_view(co_await pace::read_exact(receipt, 2)) == "ok", "cross-backend receipt mismatch");
    // Allow the delayed final ACK to leave before stopping the UDP reactor.
    co_await connection.context().sleep_for(100ms);
    connection.context().stop();
}

void interop(const std::filesystem::path& fixtures, bool server, uint16_t port, bool trace_rebinding)
{
    watchdog guard{__func__};
    pace::io_context io;
    configurations config(fixtures);
    if (trace_rebinding)
    {
        // Trace to QLOGDIR when the harness sets it.
        config.server_transport.qlog = pace::quic::trace::qlog{};
        pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
        std::cout << listener.local_endpoint().port << std::endl;
        io.spawn(interop_server(listener));
        io.run();
        return;
    }
    if (server)
    {
        pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
        std::cout << listener.local_endpoint().port << std::endl;
        io.spawn(interop_server(listener));
        io.run();
    }
    else
    {
        pace::quic::connection client(io, config.client, config.client_transport);
        io.spawn(interop_client(client, {"127.0.0.1", port}));
        io.run();
    }
}

// Cross-backend interop peer for tests/quic/quic_interop.py; main() calls it instead of doctest:
//   --interop-server       listen on 127.0.0.1, print the port and a newline to stdout, serve one exchange
//   --interop-client PORT  connect to 127.0.0.1:PORT and run one exchange
// Returns 0 on success; prints the error to stderr and returns 1 on failure.
int run_interop_peer(int argc, char** argv)
{
    try
    {
        const bool rebinding = std::string_view(argv[1]) == "--rebinding-server";
        const bool server = rebinding || std::string_view(argv[1]) == "--interop-server";
        if (!server && argc != 3)
        {
            throw std::invalid_argument("interop client requires port");
        }
        interop(certificates(), server, server ? 0 : static_cast<uint16_t>(std::stoul(argv[2])), rebinding);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

// Run against picoquicdemo -M with the localhost certificate from tests/certs.
int run_multipath_client(int argc, char** argv)
{
    if (argc != 3)
    {
        return 1;
    }
    try
    {
        const pace::udp::endpoint remote{"127.0.0.1", static_cast<std::uint16_t>(std::stoul(argv[2]))};
        configurations config(certificates());
        config.client_transport.initial_max_path_id = 2;
        config.client.alpn = {"hq-interop"};

        // Exercise the public scheduler callback and require interop data on path 1.
        struct secondary_first
        {
            std::uint32_t operator()(std::span<const pace::quic::sched::path_candidate> paths) const
            {
                return paths.back().id;
            }
        };

        struct observed : pace::quic::default_policies
        {
            using scheduler = secondary_first;
        };

        config.client_transport.qlog = pace::quic::trace::qlog{};

        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                pace::quic::basic_connection<observed> client(io, config.client, config.client_transport);
                co_await client.connect(remote, "localhost");
                require(client.multipath_negotiated(), "multipath negotiation");
                require(co_await client.add_path({"127.0.0.1", 0}, remote) == 1, "validate second path");
                auto stream = co_await client.open_stream();
                co_await stream.write_all(pace::as_bytes("GET /100\r\n"));
                co_await stream.shutdown_write();
                require((co_await read_to_end(stream)).size() == 100, "HQ response on established connection");
            }
        );
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

// Coordinated by multipath_netns.py. The harness lowers link 0 after both routes validate.
int run_netns_peer(int argc, char** argv)
{
    require(argc == (std::string_view(argv[1]) == "--netns-server" ? 2 : 3), "unexpected netns peer arguments");
    configurations config(certificates());
    config.server_transport.initial_max_path_id = 1;
    config.client_transport.initial_max_path_id = 1;

    struct standby : pace::quic::default_policies
    {
        using scheduler = pace::quic::sched::primary_backup;
    };

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            if (std::string_view(argv[1]) == "--netns-server")
            {
                pace::quic::basic_listener<standby>
                    server(io, {"0.0.0.0", 4433}, config.server, config.server_transport);
                std::cout << "listening" << std::endl;
                auto peer = co_await server.accept();
                auto stream = co_await peer.accept_stream();
                for (auto expected : {"first", "after"})
                {
                    auto data = co_await pace::read_exact(stream, 5);
                    require(pace::as_string_view(data) == expected, "netns stream payload");
                    co_await stream.write_all(data);
                }
                co_await stream.drain();
            }
            else
            {
                pace::quic::basic_connection<standby> client(io, config.client, config.client_transport);
                co_await client.connect({"192.0.2.2", 4433}, "localhost");
                auto stream = co_await client.open_stream();
                co_await stream.write_all(pace::as_bytes("first"));
                require(pace::as_string_view(co_await pace::read_exact(stream, 5)) == "first", "primary route echo");
                const auto id = co_await client.add_path(
                    {"198.51.100.1", 0},
                    {"198.51.100.2", 4433},
                    static_cast<unsigned>(std::stoul(argv[2]))
                );
                require(id == 1 && client.validated_paths().size() == 2, "secondary route validation");
                std::cout << "validated" << std::endl;
                std::string signal;
                require(std::getline(std::cin, signal) && signal == "down", "expected primary interface down");
                co_await stream.write_all(pace::as_bytes("after"));
                require(pace::as_string_view(co_await pace::read_exact(stream, 5)) == "after", "surviving route echo");
                require(client.validated_paths() == std::vector<std::uint32_t>{1}, "failed route retired");
                co_await stream.drain();
                // Keep the socket live until the peer has seen the ACK for its reply.
                co_await io.sleep_for(100ms);
            }
        }
    );
    return 0;
}

const pace::test::command netns_server_command{"--netns-server", run_netns_peer};
const pace::test::command netns_client_command{"--netns-client", run_netns_peer};
const pace::test::command multipath_client_command{"--multipath-client", run_multipath_client};
const pace::test::command rebinding_server_command{"--rebinding-server", run_interop_peer};
const pace::test::command interop_server_command{"--interop-server", run_interop_peer};
const pace::test::command interop_client_command{"--interop-client", run_interop_peer};
} // namespace

TEST_CASE("QUIC relay forwards binary data and FIN between independent UDP connections")
{
    configurations config(certificates());
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            pace::quic::connection first(io, config.client, config.client_transport),
                second(io, config.client, config.client_transport);
            co_await first.connect(listener.local_endpoint(), "localhost");
            auto ingress = co_await listener.accept();
            co_await second.connect(listener.local_endpoint(), "localhost");
            auto egress = co_await listener.accept();
            auto client = co_await first.open_stream();
            auto server = co_await second.open_stream();
            // A QUIC peer learns about a locally opened stream on its first STREAM frame.
            co_await pace::write(client, "A");
            co_await pace::write(server, "B");
            auto incoming = co_await pace::as_result(ingress.accept_stream());
            require(bool(incoming), "QUIC stream accept result");
            auto left = std::move(incoming).value();
            auto right = co_await egress.accept_stream();
            require(pace::as_string_view(co_await pace::read_exact(left, 1)) == "A", "QUIC ingress setup");
            require(pace::as_string_view(co_await pace::read_exact(right, 1)) == "B", "QUIC egress setup");
            co_await pace::test::relay_exchange(left, right, client, server);
        }
    );
}

#ifdef PACE_HAS_TLS
TEST_CASE("native QUIC carries ECH, tickets and replay-protected 0-RTT over UDP")
{
    auto load = [](const char* name)
    {
        std::ifstream in(certificates() / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    pace::tls::config sc, cc;
    using pace::crypto::cipher;
    SUBCASE("AES-128-GCM")
    {
        sc.tls13_ciphers = {cipher::aes_128_gcm};
    }
    SUBCASE("AES-256-GCM")
    {
        sc.tls13_ciphers = {cipher::aes_256_gcm};
    }
    SUBCASE("ChaCha20-Poly1305")
    {
        sc.tls13_ciphers = {cipher::chacha20_poly1305};
    }
    cc.tls13_ciphers = sc.tls13_ciphers;
    auto key = load("localhost-key.pem");
    sc.identity = std::make_shared<pace::crypto::credentials>(
        pace::crypto::certificates_from_pem(load("localhost.pem")),
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(load("ca.pem")).front());
    cc.trust = trust;
    sc.alpn = cc.alpn = {"pace-test"};
    sc.tickets = std::make_shared<pace::tls::ticket_keys>();
    sc.decryption_keys = {std::make_shared<pace::tls::ech_key>(17, "public.example", 64, std::array<std::byte, 32>{})};
    cc.ech_configs = pace::tls::ech_config_list(sc.decryption_keys);
    sc.max_early_data = cc.max_early_data = 2048;
    std::shared_ptr<const pace::tls::session_ticket> ticket;
    cc.on_ticket = [&](auto t)
    {
        if (!ticket)
        {
            ticket = std::move(t);
        }
    };
    pace::io_context io;
    auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, sc);
    std::vector<bool> early;
    pace::channel<int> acknowledged(io, 1);
    auto server = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 3; ++i)
        {
            auto conn = co_await listener.accept();
            require(conn.ech_accepted(), "server did not accept ECH");
            require(conn.server_name() == "localhost", "server must report the ECH inner SNI");
            auto stream = co_await conn.accept_stream();
            auto request = co_await pace::read_exact(stream, 4);
            require(pace::as_string_view(request) == "ping", "QUIC request corrupted");
            std::array<std::byte, 1> extra;
            require(co_await stream.read_some(extra) == 0, "duplicate QUIC request bytes");
            early.push_back(stream.received_early_data());
            co_await stream.write_all(pace::as_bytes("pong"));
            stream.finish_write();
            co_await stream.drain();
            co_await acknowledged.send(i);
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 3; ++i)
        {
            cc.resume = ticket;
            pace::quic::connection conn(io, cc);
            auto stream = co_await conn.connect_early(listener.local_endpoint(), "localhost", pace::as_bytes("ping"));
            stream.finish_write();
            require(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "pong", "QUIC response");
            require(conn.ech_accepted() && conn.resumed() == (i != 0), "QUIC ECH or resumption state");
            require(conn.server_name() == "localhost", "client must report the ECH inner SNI");
            require(conn.early_data_accepted() == (i == 1), "QUIC early-data state");
            require(static_cast<bool>(ticket), "QUIC ticket missing");
            require(co_await acknowledged.receive() == i, "QUIC response acknowledgement");
        }
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    CHECK(early == std::vector<bool>{false, true, false});
}

TEST_CASE("QUIC 0-RTT is bounded by remembered flow control, not the server's TLS early-data size")
{
    auto load = [](const char* name)
    {
        std::ifstream in(certificates() / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    pace::tls::config sc, cc;
    auto key = load("localhost-key.pem");
    sc.identity = std::make_shared<pace::crypto::credentials>(
        pace::crypto::certificates_from_pem(load("localhost.pem")),
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(load("ca.pem")).front());
    cc.trust = trust;
    sc.alpn = cc.alpn = {"pace-test"};
    sc.tickets = std::make_shared<pace::tls::ticket_keys>();
    // A QUIC ticket advertises an unlimited early-data size, so the server's TLS setting only
    // enables 0-RTT. The 8 KiB request stays within the remembered stream credit.
    sc.max_early_data = 1024;
    cc.max_early_data = 16384;
    std::shared_ptr<const pace::tls::session_ticket> ticket;
    cc.on_ticket = [&](auto t)
    {
        if (!ticket)
        {
            ticket = std::move(t);
        }
    };
    const std::string request(8192, 'q');
    pace::io_context io;
    auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, sc);
    std::vector<bool> early;
    pace::channel<int> read(io, 1);
    auto server = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 2; ++i)
        {
            auto conn = co_await listener.accept();
            auto stream = co_await conn.accept_stream();
            require(
                pace::as_string_view(co_await pace::read_exact(stream, request.size())) == request,
                "QUIC request corrupted"
            );
            early.push_back(stream.received_early_data());
            co_await stream.write_all(pace::as_bytes("done"));
            stream.finish_write();
            // Keep the connection until the client has read the response; it closes first.
            require(co_await read.receive() == i, "QUIC response read");
        }
    };
    auto client = [&]() -> pace::task<void>
    {
        for (int i = 0; i < 2; ++i)
        {
            cc.resume = ticket;
            pace::quic::connection conn(io, cc);
            auto stream = co_await conn.connect_early(listener.local_endpoint(), "localhost", pace::as_bytes(request));
            stream.finish_write();
            require(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "done", "QUIC response");
            require(conn.early_data_accepted() == (i == 1), "QUIC early-data state");
            require(static_cast<bool>(ticket), "QUIC ticket missing");
            co_await read.send(i);
        }
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    CHECK(early == std::vector<bool>{false, true});
}

TEST_CASE("TLS config supplies QUIC credentials, trust, ALPN, pins and traffic logging")
{
    auto load = [](const char* name)
    {
        std::ifstream input(certificates() / name, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto pem = load("localhost-key.pem");
    const auto chain = pace::crypto::certificates_from_pem(load("localhost.pem"));
    pace::tls::config sc, cc;
    sc.identity = std::make_shared<pace::crypto::credentials>(
        chain,
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(pem.data()), pem.size())
    );
    cc.alpn = sc.alpn = {"pace-test"};
    auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(pace::crypto::certificates_from_pem(load("ca.pem")).front());
    cc.trust = trust;
    for (bool pinned : {false, true})
    {
        if (pinned)
        {
            auto digest = pace::crypto::spki_sha256(chain.front());
            std::array<std::byte, 32> pin{};
            std::ranges::copy(digest, pin.begin());
            cc.spki_pin = pin;
        }
        bool logged = false;
        cc.key_log = [&](auto) { logged = true; };
        pace::io_context io;
        auto server_settings = sc;
        auto client_settings = cc;
        if (!pinned)
        {
            server_settings.identity.reset();
            client_settings.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
        }
        pace::tls::config server_context = server_settings;
        pace::tls::config client_context = client_settings;
        if (!pinned)
        {
            CHECK_THROWS_AS(
                (void)client_context.trust->with_roots_from_pem_file((certificates() / "missing.pem").string()),
                std::system_error
            );
            server_context.identity = pace::crypto::credentials::from_pem_files(
                (certificates() / "localhost.pem").string(),
                (certificates() / "localhost-key.pem").string()
            );
            client_context.trust = client_context.trust->with_roots_from_pem_file((certificates() / "ca.pem").string());
            server_context.alpn = {"pace-test"};
        }
        auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_context);
        pace::quic::connection client(io, client_context);
        completion done{io, 0, 10};
        std::optional<pace::quic::connection> peer;
        io.spawn(server_roundtrip(listener, peer, done));
        io.spawn(client_roundtrip(client, listener.local_endpoint(), pinned ? "127.0.0.1" : "localhost", done));
        io.run();
        REQUIRE(done.count == 10);
        CHECK(logged);
    }
}
#endif

TEST_CASE("QUIC concurrent streams round trip with a DNS name")
{
    roundtrip(certificates(), "localhost");
}

TEST_CASE("QUIC concurrent streams round trip with an IPv4 address name")
{
    roundtrip(certificates(), "127.0.0.1");
}

TEST_CASE("QUIC round trip recovers from packet loss in both directions")
{
    roundtrip(certificates(), "localhost", "127.0.0.1", true);
}

TEST_CASE("QUIC concurrent streams round trip over IPv6 with a DNS name")
{
    roundtrip(certificates(), "localhost", "::1");
}

TEST_CASE("QUIC concurrent streams round trip over IPv6 with an IPv6 address name")
{
    roundtrip(certificates(), "::1", "::1");
}

TEST_CASE("QUIC rejects a certificate that does not cover the IPv6 address name")
{
    rejects(certificates(), "::1", true, false, false, "::1");
}

TEST_CASE("QUIC rejects a certificate for the wrong name")
{
    rejects(certificates(), "wrong.example", true, false, false);
}

TEST_CASE("QUIC rejects an untrusted certificate")
{
    rejects(certificates(), "localhost", false, false, false);
}

TEST_CASE("QUIC rejects an expired certificate")
{
    rejects(certificates(), "localhost", true, true, false);
}

TEST_CASE("QUIC rejects a peer without a common ALPN protocol")
{
    rejects(certificates(), "localhost", true, false, true);
}

TEST_CASE("QUIC handshake times out against a silent peer")
{
    deadlines(false);
}

TEST_CASE("QUIC handshake is cancelled when the io_context stops")
{
    deadlines(true);
}

TEST_CASE("QUIC connection close aborts the peer's pending read")
{
    closure(certificates(), false);
}

TEST_CASE("QUIC listener close cancels accepted streams and the peer's pending read")
{
    closure(certificates(), true);
}

TEST_CASE("QUIC rejects overlapping stream reads and a stream reset unwinds the pending read")
{
    serialization_and_reset(certificates());
}

TEST_CASE("QUIC recycles stream and connection flow-control credit")
{
    recycle_streams(certificates());
}

TEST_CASE("closing one QUIC connection leaves its sibling and the shared listener open")
{
    connection_isolation(certificates());
}

TEST_CASE("QUIC listener close cancels a pending accept")
{
    accept_cancellation(certificates());
}

TEST_CASE("a local deadline unwinds only the pending QUIC accept")
{
    local_cancellation(certificates());
}
