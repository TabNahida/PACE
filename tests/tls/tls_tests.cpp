#include <pace/quic/connection.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/tls/stream.hpp>
#include "crypto/hex.hpp"
#include "runtime/reactor_signal.hpp"
#include "support/relay_exchange.hpp"
#include "support/tls_duplex.hpp"
#include "tls/protocol_driver.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include <openssl/pem.h>

using namespace std::chrono_literals;

namespace
{
using pace::test::require;

struct finished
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

enum class replay_prefix
{
    none,
    complete_hello,
    mid_record
};

pace::task<std::string> read_client_hello_prefix(pace::tcp::stream& socket, replay_prefix replay)
{
    std::string prefix = pace::test::text(co_await socket.read_exact(5));
    require(prefix[0] == '\x16', "expected TLS handshake record");
    const auto record_size = (static_cast<unsigned char>(prefix[3]) << 8) | static_cast<unsigned char>(prefix[4]);
    require(record_size > 4 && record_size <= 16384, "unexpected ClientHello record size");
    const bool complete = replay == replay_prefix::complete_hello;
    prefix += pace::as_string_view(co_await socket.read_exact(complete ? record_size : record_size / 2));
    require(prefix[5] == '\x01', "expected ClientHello message");
    if (complete)
    {
        const auto hello_size = (static_cast<unsigned char>(prefix[6]) << 16)
                                | (static_cast<unsigned char>(prefix[7]) << 8) | static_cast<unsigned char>(prefix[8]);
        require(hello_size + 4 == record_size, "test client did not send a complete ClientHello in its first record");
    }
    co_return prefix;
}

pace::task<void> echo_server(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    std::size_t size,
    finished& done,
    replay_prefix replay
)
{
    auto transport = co_await listener.accept();
    std::string prefix;
    if (replay != replay_prefix::none)
    {
        prefix = co_await read_client_hello_prefix(transport, replay);
    }
    pace::tls::stream socket(std::move(transport), config, pace::as_bytes(prefix));
    std::string{}.swap(prefix); // The TLS stream owns its copy before the handshake starts.
    co_await socket.handshake();
    require(socket.selected_protocol() == "h2", "server ALPN preference was not selected");
    std::array<char, 4093> bytes{};
    std::size_t received = 0;
    while (received < size)
    {
        const auto count = co_await socket.read_some(pace::as_writable_bytes(bytes));
        require(count > 0, "TLS echo received early EOF");
        received += count;
        co_await socket.write_all(pace::as_bytes(std::string_view(bytes.data(), count)));
    }
    require(received == size, "TLS echo received too many bytes");
    co_await socket.close_gracefully();
    require(!socket.is_open(), "TLS shutdown did not close transport");
    done.arrive();
}

pace::task<void> echo_client(
    pace::tls::stream& socket,
    pace::tcp::endpoint endpoint,
    std::string name,
    std::size_t size,
    finished& done
)
{
    co_await socket.connect(std::move(endpoint), std::move(name));
    require(socket.peer_verified() && !socket.peer_certificates().empty(), "TLS peer certificate metadata");
    require(socket.selected_protocol() == "h2", "client ALPN negotiation mismatch");
    std::string message(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
    {
        message[i] = static_cast<char>(i * 31 % 251);
    }
    co_await socket.write_all(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(message.data()), message.size())
    );
    std::string received(size, '\0');
    std::size_t offset = 0;
    while (offset < size)
    {
        const auto count = co_await socket.read_some(
            std::span<std::byte>(reinterpret_cast<std::byte*>(received.data() + offset), size - offset)
        );
        require(count > 0, "TLS client received early EOF");
        offset += count;
    }
    require(message == received, "TLS record binary payload mismatch");
    char byte;
    require(
        co_await socket.read_some(pace::as_writable_bytes(std::span<char>(&byte, 1))) == 0,
        "close_notify was not EOF"
    );
    co_await socket.close_gracefully();
    done.arrive();
}

void verified_roundtrip(
    const std::filesystem::path& fixtures,
    std::string name,
    replay_prefix replay = replay_prefix::none
)
{
    pace::io_context io;
    pace::tls::config server;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    server.alpn = {"h2", "http/1.1"};
    // The stream keeps its configuration alive after the public context dies.
    pace::tls::stream client = [&]
    {
        pace::tls::config config;
        pace::tls::load_verify_file(config, (fixtures / "ca.pem").string());
        config.alpn = {"http/1.1", "h2"};
        return pace::tls::stream(io, config);
    }();
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    constexpr std::size_t payload = 96 * 1024 + 13;
    io.spawn(echo_server(listener, server, payload, done, replay));
    io.spawn(echo_client(client, listener.local_endpoint(), std::move(name), payload, done));
    io.run();
    require(done.count == 2, "TLS roundtrip did not complete both peers");
}

pace::task<std::string> read_to_end(pace::tls::stream& socket)
{
    std::string received;
    std::array<char, 64> bytes{};
    while (const auto count = co_await socket.read_some(pace::as_writable_bytes(bytes)))
    {
        received.append(bytes.data(), count);
    }
    co_return received;
}

pace::task<void> half_close_server(pace::tcp::listener& listener, const pace::tls::config& config, finished& done)
{
    pace::tls::stream socket(co_await listener.accept(), config);
    co_await socket.handshake();
    // The client's close_notify ends its direction; this side can still answer.
    require(co_await read_to_end(socket) == "ping", "TLS half-close request mismatch");
    co_await socket.write_all(pace::as_bytes("pong"));
    co_await socket.close_gracefully();
    done.arrive();
}

pace::task<void> half_close_client(pace::tls::stream& socket, pace::tcp::endpoint endpoint, finished& done)
{
    co_await socket.connect(std::move(endpoint), "localhost");
    auto sent = co_await pace::as_result(socket.write_all(pace::as_bytes("ping")));
    require(bool(sent), "TLS write result");
    co_await socket.shutdown_write();
    require(co_await read_to_end(socket) == "pong", "TLS reply after shutdown_write was lost");
    socket.close();
    done.arrive();
}

void tls_half_close(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    pace::tls::config server;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    pace::tls::config client_config;
    pace::tls::load_verify_file(client_config, (fixtures / "ca.pem").string());
    pace::tls::stream client(io, client_config);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    io.spawn(half_close_server(listener, server, done));
    io.spawn(half_close_client(client, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "TLS half-close did not complete both peers");
}

pace::task<void> rejecting_server(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    finished& done,
    bool& rejected
)
{
    pace::tls::stream socket(co_await listener.accept(), config);
    try
    {
        co_await socket.handshake();
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::protocol_error;
    }
    require(rejected && !socket.is_open(), "failed TLS server handshake did not close");
    done.arrive();
}

pace::task<void> rejecting_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::tcp::endpoint endpoint,
    std::string name,
    finished& done,
    bool& rejected
)
{
    pace::tls::stream socket(io, config);
    try
    {
        co_await socket.connect(std::move(endpoint), std::move(name));
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::protocol_error;
    }
    require(rejected && !socket.is_open(), "unverified TLS connection was accepted or left open");
    done.arrive();
}

void rejected_handshake(
    const std::filesystem::path& fixtures,
    std::string name,
    bool trust,
    bool expired,
    bool bad_alpn
)
{
    pace::io_context io;
    pace::tls::config server, client;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / (expired ? "expired.pem" : "localhost.pem")).string(),
        (fixtures / "localhost-key.pem").string()
    );
    if (trust)
    {
        pace::tls::load_verify_file(client, (fixtures / "ca.pem").string());
    }
    if (bad_alpn)
    {
        server.alpn = {"h2"};
        client.alpn = {"http/1.1"};
    }
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    bool server_rejected = false, client_rejected = false;
    io.spawn(rejecting_server(listener, server, done, server_rejected));
    io.spawn(rejecting_client(io, client, listener.local_endpoint(), std::move(name), done, client_rejected));
    io.run();
    require(done.count == 2 && server_rejected && client_rejected, "TLS failure was not contained on both peers");
}

pace::task<void> silent_server(pace::tcp::listener& listener)
{
    auto socket = co_await listener.accept();
    co_await listener.context().sleep_for(5ms);
    listener.context().stop();
}

pace::task<void> cancelled_handshake(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::tcp::endpoint endpoint,
    bool& cancelled
)
{
    pace::tls::stream socket(io, config);
    try
    {
        co_await socket.connect(std::move(endpoint), "localhost");
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled && !socket.is_open(), "handshake cancellation must close and unwind");
}

void handshake_cancellation()
{
    pace::io_context io;
    pace::tls::config client;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    bool cancelled = false;
    io.spawn(silent_server(listener));
    io.spawn(cancelled_handshake(io, client, listener.local_endpoint(), cancelled));
    io.run();
    require(cancelled, "pending handshake was not cancelled");
}

pace::task<void> truncated_server(pace::tcp::listener& listener, const pace::tls::config& config, finished& done)
{
    pace::tls::stream socket(co_await listener.accept(), config);
    co_await socket.handshake();
    co_await socket.write_all(pace::as_bytes("authenticated data"));
    socket.close(); // Deliberately omit close_notify.
    done.arrive();
}

pace::task<void> truncated_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::tcp::endpoint endpoint,
    finished& done
)
{
    pace::tls::stream socket(io, config);
    co_await socket.connect(std::move(endpoint), "localhost");
    bool rejected = false;
    std::string received;
    try
    {
        std::array<char, 128> bytes{};
        for (;;)
        {
            const auto count = co_await socket.read_some(pace::as_writable_bytes(bytes));
            require(count != 0, "unclean TLS EOF must not be accepted as authenticated EOF");
            received.append(bytes.data(), count);
        }
    }
    catch (const pace::tls::alert_error&)
    {
        FAIL("bare EOF must not be reported as a TLS alert");
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::protocol_error;
    }
    require(rejected && received == "authenticated data", "TLS truncation handling lost record or error");
    done.arrive();
}

void truncation(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    pace::tls::config server, client;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    pace::tls::load_verify_file(client, (fixtures / "ca.pem").string());
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    io.spawn(truncated_server(listener, server, done));
    io.spawn(truncated_client(io, client, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "truncation test did not finish");
}

pace::task<void> conflicting_reader(pace::tls::stream& socket, bool& rejected)
{
    std::array<char, 1> bytes{};
    try
    {
        co_await socket.read_some(pace::as_writable_bytes(bytes));
    }
    catch (const std::logic_error&)
    {
        rejected = true;
    }
    require(rejected && socket.is_open(), "overlapping TLS operation must reject without closing the active operation");
    socket.context().stop();
}

pace::task<void> waiting_tls_server(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    pace::channel<bool>& server_ready,
    bool& cancelled
)
{
    pace::tls::stream socket(co_await listener.accept(), config);
    co_await socket.handshake();
    // The client can finish its handshake before the server processes its Finished record.
    (void)server_ready.try_send(true);
    try
    {
        char byte;
        co_await socket.read_some(pace::as_writable_bytes(std::span<char>(&byte, 1)));
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled && !socket.is_open(), "server TLS read was not cancelled");
}

pace::task<void> waiting_tls_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::tcp::endpoint endpoint,
    pace::channel<bool>& server_ready,
    bool& rejected,
    bool& cancelled
)
{
    pace::tls::stream socket(io, config);
    co_await socket.connect(std::move(endpoint), "localhost");
    require((co_await server_ready.receive()).value_or(false), "server TLS handshake did not complete");
    io.spawn(conflicting_reader(socket, rejected));
    try
    {
        char byte;
        co_await socket.read_some(pace::as_writable_bytes(std::span<char>(&byte, 1)));
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled && !socket.is_open(), "client TLS read was not cancelled");
}

void read_cancellation_and_serialization(const std::filesystem::path& fixtures)
{
    pace::io_context io;
    pace::tls::config server, client;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    pace::tls::load_verify_file(client, (fixtures / "ca.pem").string());
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    pace::channel<bool> server_ready(io, 1);
    bool server_cancelled = false, client_cancelled = false, rejected = false;
    io.spawn(waiting_tls_server(listener, server, server_ready, server_cancelled));
    io.spawn(waiting_tls_client(io, client, listener.local_endpoint(), server_ready, rejected, client_cancelled));
    io.run();
    require(server_cancelled && client_cancelled && rejected, "TLS active operation contract failed");
}

pace::task<void> shutdown_peer(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    bool& client_finished,
    const bool& shutdown_started,
    bool cancel_shutdown
)
{
    pace::tls::stream socket(co_await listener.accept(), config);
    co_await socket.handshake();
    // Send a record so the client knows both handshakes have completed.
    co_await socket.write_all(pace::as_bytes("ready"));
    if (cancel_shutdown)
    {
        while (!shutdown_started)
        {
            co_await listener.context().sleep_for(1ms);
        }
        co_await listener.context().sleep_for(5ms);
        listener.context().stop();
    }
    else
    {
        // Deliberately do not consume/respond to close_notify.
        while (!client_finished)
        {
            co_await listener.context().sleep_for(1ms);
        }
        listener.context().stop();
    }
}

pace::task<void> bounded_shutdown_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::tcp::endpoint endpoint,
    bool& finished,
    bool& shutdown_started,
    bool cancel_shutdown
)
{
    pace::tls::stream socket(io, config);
    co_await socket.connect(std::move(endpoint), "localhost");
    std::array<char, 5> ready{};
    std::size_t offset = 0;
    while (offset < ready.size())
    {
        const auto count = co_await socket.read_some(pace::as_writable_bytes(std::span<char>(ready).subspan(offset)));
        require(count > 0, "shutdown peer closed before synchronization");
        offset += count;
    }
    require(std::string_view(ready.data(), ready.size()) == "ready", "shutdown synchronization record mismatch");
    shutdown_started = true;
    bool cancelled = false;
    try
    {
        co_await socket.close_gracefully(cancel_shutdown ? 1h : 3ms);
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled == cancel_shutdown && !socket.is_open(), "bounded/cancelled TLS shutdown did not close");
    finished = true;
}

void shutdown_bounds(const std::filesystem::path& fixtures, bool cancel_shutdown)
{
    pace::io_context io;
    pace::tls::config server, client;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    pace::tls::load_verify_file(client, (fixtures / "ca.pem").string());
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    bool finished = false, shutdown_started = false;
    io.spawn(shutdown_peer(listener, server, finished, shutdown_started, cancel_shutdown));
    io.spawn(
        bounded_shutdown_client(io, client, listener.local_endpoint(), finished, shutdown_started, cancel_shutdown)
    );
    io.run();
    require(finished, "TLS bounded shutdown failed to finish");
}

pace::task<void> missing_peer_name(pace::io_context& io, const pace::tls::config& config)
{
    pace::tls::stream socket(io, config);
    bool rejected = false;
    try
    {
        co_await socket.connect({"127.0.0.1", 1}, "");
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected && !socket.is_open(), "anonymous TLS client must be rejected before connecting");
    io.stop();
}

void configuration_errors(const std::filesystem::path& fixtures)
{
    pace::tls::config config;
    config.alpn = {""};
    bool rejected = false;
    try
    {
        (void)pace::tls::session::client(config, "localhost");
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "empty ALPN identifier must reject");
    config.alpn.clear();
    rejected = false;
    try
    {
        pace::tls::load_verify_file(config, (fixtures / "missing-ca.pem").string());
    }
    catch (const std::system_error&)
    {
        rejected = true;
    }
    require(rejected, "missing trust file must reject");
    pace::io_context io;
    io.spawn(missing_peer_name(io, config));
    io.run();
}

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        throw std::runtime_error("cannot read TLS test fixture");
    }
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

pace::tls::config sni_configuration(
    const std::filesystem::path& fixtures,
    pace::tls::sni_policy missing = pace::tls::sni_policy::use_default,
    pace::tls::sni_policy unknown = pace::tls::sni_policy::use_default,
    bool broken_localhost = false
)
{
    pace::tls::config server;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    server.alpn = {"default"};
    for (const auto* name : {"a.example", "b.example"})
    {
        pace::tls::config selected;
        pace::tls::use_certificate_chain(
            selected,
            (fixtures / (std::string(name) + ".pem")).string(),
            (fixtures / (std::string(name) + "-key.pem")).string()
        );
        selected.alpn = {name};
        pace::tls::add_server_name(server, name, selected);
        if (std::string_view(name) == "a.example")
        {
            pace::tls::add_server_name(server, "route.example", selected);
        }
        // selected's public object dies here; routing owns its immutable state.
    }
    if (broken_localhost)
    {
        pace::tls::config without_certificate;
        pace::tls::add_server_name(server, "localhost", without_certificate);
    }
    server.missing_sni = missing;
    server.unknown_sni = unknown;
    return server;
}

pace::tls::config application_trust(const std::filesystem::path& fixtures)
{
    pace::tls::config client{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
    // Both roots come from owned memory, never OpenSSL's defaults or a temp file.
    auto pem = read_file(fixtures / "sni-ca.pem") + read_file(fixtures / "ca.pem");
    pace::tls::load_verify_pem(client, pem);
    pace::tls::load_verify_pem(client, pem); // Adding existing roots is harmless.
    client.alpn = {"a.example", "b.example", "default"};
    return client;
}

struct group_finished
{
    pace::io_context& io;
    unsigned total;
    unsigned completed = 0;
    unsigned server_success = 0;
    unsigned server_failure = 0;

    void arrive()
    {
        if (++completed == total)
        {
            io.stop();
        }
    }
};

struct client_case
{
    std::string name;
    std::string protocol;
    bool accept = true;
    std::optional<std::string> server_name = std::nullopt;
};

pace::task<void> selected_server(
    pace::tcp::stream transport,
    const pace::tls::config& configuration,
    bool starttls,
    group_finished& done,
    bool own_configuration = false,
    std::filesystem::path fixtures = {}
)
{
    if (starttls)
    {
        std::array<char, 10> command{};
        co_await pace::read_exact(transport, pace::as_writable_bytes(command));
        require(std::string_view(command.data(), command.size()) == "STARTTLS\r\n", "STARTTLS command mismatch");
        co_await transport.write_all(pace::as_bytes("220 ready\r\n"));
    }
    // This path also proves that the root mapping (not only its targets) can be
    // destroyed before ClientHello arrives while the stream retains everything.
    auto socket = [&]
    {
        if (own_configuration)
        {
            auto temporary = sni_configuration(fixtures);
            return pace::tls::stream(std::move(transport), temporary);
        }
        return pace::tls::stream(std::move(transport), configuration);
    }();
    bool accepted = false;
    try
    {
        co_await socket.handshake();
        accepted = true;
    }
    catch (const std::system_error& error)
    {
        require(
            error.code() == std::errc::protocol_error && !socket.is_open(),
            "SNI failure must only close its connection"
        );
    }
    if (accepted)
    {
        ++done.server_success;
        std::array<char, 1> byte{};
        co_await pace::read_exact(socket, pace::as_writable_bytes(byte));
        co_await socket.write_all(pace::as_bytes(std::string_view(byte.data(), byte.size())));
        co_await socket.close_gracefully();
    }
    else
    {
        ++done.server_failure;
    }
    done.arrive();
}

pace::task<void> selected_acceptor(
    pace::tcp::listener& listener,
    const pace::tls::config& config,
    unsigned count,
    bool starttls,
    group_finished& done,
    bool own_configuration,
    std::filesystem::path fixtures
)
{
    for (unsigned i = 0; i < count; ++i)
    {
        listener.context().spawn(
            selected_server(co_await listener.accept(), config, starttls, done, own_configuration, fixtures)
        );
    }
}

pace::task<void> selected_client(
    pace::io_context& io,
    const pace::tls::config& config,
    pace::tcp::endpoint endpoint,
    client_case test,
    bool starttls,
    group_finished& done
)
{
    pace::tcp::stream transport(io);
    if (starttls)
    {
        co_await transport.connect(endpoint);
        co_await transport.write_all(pace::as_bytes("STARTTLS\r\n"));
        std::array<char, 11> ready{};
        co_await pace::read_exact(transport, pace::as_writable_bytes(ready));
        require(std::string_view(ready.data(), ready.size()) == "220 ready\r\n", "STARTTLS reply mismatch");
    }
    auto settings = config;
    if (test.server_name)
    {
        settings.server_name = *test.server_name;
    }
    pace::tls::stream socket(std::move(transport), std::move(settings), pace::tls::role::client);
    bool accepted = false;
    try
    {
        if (starttls)
        {
            co_await socket.handshake(test.name);
        }
        else
        {
            co_await socket.connect(endpoint, test.name);
        }
        accepted = true;
    }
    catch (const std::system_error& error)
    {
        require(
            error.code() == std::errc::protocol_error && !socket.is_open(),
            "SNI/custom trust rejection must close this client"
        );
    }
    require(accepted == test.accept, "unexpected SNI/custom trust handshake result");
    if (accepted)
    {
        require(socket.selected_protocol() == test.protocol, "SNI selected the wrong context/ALPN");
        co_await socket.write_all(pace::as_bytes("x"));
        std::array<char, 1> reply{};
        co_await pace::read_exact(socket, pace::as_writable_bytes(reply));
        require(reply[0] == 'x', "SNI data exchange mismatch");
        co_await socket.close_gracefully();
    }
    done.arrive();
}

void handshake_group(
    const pace::tls::config& server,
    const pace::tls::config& client,
    std::vector<client_case> cases,
    bool starttls,
    bool own_configuration = false,
    const std::filesystem::path& fixtures = {},
    std::string bind_address = "127.0.0.1"
)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {std::move(bind_address), 0});
    group_finished done{io, static_cast<unsigned>(cases.size() * 2)};
    io.spawn(selected_acceptor(
        listener,
        server,
        static_cast<unsigned>(cases.size()),
        starttls,
        done,
        own_configuration,
        fixtures
    ));
    unsigned accepted = 0;
    for (const auto& test : cases)
    {
        accepted += test.accept;
        io.spawn(selected_client(io, client, listener.local_endpoint(), test, starttls, done));
    }
    io.run();
    require(
        done.completed == done.total && done.server_success == accepted
            && done.server_failure == cases.size() - accepted,
        "SNI failures affected other connections or did not reach both peers"
    );
}

void sni_and_application_trust(const std::filesystem::path& fixtures, bool starttls)
{
    auto client = application_trust(fixtures);
    auto server = sni_configuration(fixtures);
    handshake_group(
        server,
        client,
        {{"a.example", "a.example"},
         {"b.example", "b.example"},
         {"A.Example", "a.example"},
         {"b.example", "b.example"},
         {"localhost", "default"},
         {"127.0.0.1", "default"}},
        starttls
    );
    handshake_group(server, client, {{"b.example", "b.example"}}, starttls, true, fixtures);

    auto strict = sni_configuration(fixtures, pace::tls::sni_policy::reject, pace::tls::sni_policy::reject);
    handshake_group(
        strict,
        client,
        {{"127.0.0.1", "", false}, {"localhost", "", false}, {"a.example", "a.example"}, {"b.example", "b.example"}},
        starttls
    );
    auto missing_only = sni_configuration(fixtures, pace::tls::sni_policy::reject);
    handshake_group(missing_only, client, {{"127.0.0.1", "", false}, {"localhost", "default"}}, starttls);
    auto unknown_only = sni_configuration(fixtures, pace::tls::sni_policy::use_default, pace::tls::sni_policy::reject);
    handshake_group(unknown_only, client, {{"127.0.0.1", "default"}, {"localhost", "", false}}, starttls);

    auto broken =
        sni_configuration(fixtures, pace::tls::sni_policy::use_default, pace::tls::sni_policy::use_default, true);
    // The default certificate is valid for localhost, but an explicitly selected
    // context without a certificate must fail, never silently fall back.
    handshake_group(
        broken,
        client,
        {{"localhost", "", false}, {"a.example", "a.example"}, {"b.example", "b.example"}},
        starttls
    );

    pace::tls::config untrusted{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
    handshake_group(server, untrusted, {{"a.example", "", false}}, starttls);
    untrusted =
        pace::tls::config{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
    pace::tls::load_verify_pem(untrusted, read_file(fixtures / "ca.pem")); // Trust an unrelated CA only.
    handshake_group(server, untrusted, {{"a.example", "", false}}, starttls);
    handshake_group(server, client, {{"wrong.example", "", false}}, starttls);
}

void configuration_snapshot_and_atomicity(const std::filesystem::path& fixtures)
{
    pace::tls::config server, target;
    pace::tls::use_certificate_chain(
        target,
        (fixtures / "a.example.pem").string(),
        (fixtures / "a.example-key.pem").string()
    );
    target.alpn = {"a.example"};
    bool rejected = false;
    try
    {
        pace::tls::use_certificate_chain(
            target,
            (fixtures / "b.example.pem").string(),
            (fixtures / "a.example-key.pem").string()
        );
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "mismatched certificate/key was accepted");
    pace::tls::add_server_name(server, "a.example", target);
    target.alpn = {"changed"};

    for (const auto& name :
         {"a.example", "A.EXAMPLE", "a.*.example", "127.0.0.1", "-a.example", "a..example", "a.example."})
    {
        rejected = false;
        try
        {
            pace::tls::add_server_name(server, name, target);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "duplicate/invalid SNI name was accepted");
    }
    rejected = false;
    try
    {
        pace::tls::add_server_name(server, "self.example", server);
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "self-referential SNI context was accepted");
    pace::tls::config outer;
    rejected = false;
    try
    {
        pace::tls::add_server_name(outer, "nested.example", server);
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "nested SNI table was accepted");

    auto client = application_trust(fixtures);
    // Valid A certificate survives the failed B/key change.
    handshake_group(server, client, {{"a.example", "a.example"}}, false);

    pace::tls::config empty{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
    for (const auto& pem :
         {std::string{},
          std::string(" "),
          std::string("not PEM"),
          read_file(fixtures / "sni-ca.pem") + "trailing garbage"})
    {
        rejected = false;
        try
        {
            pace::tls::load_verify_pem(empty, pem);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "invalid PEM trust bundle was accepted");
    }
    // A valid prefix in an invalid bundle must not partially add trust.
    handshake_group(server, empty, {{"a.example", "", false}}, false);
}

void shared_sni_threads(const std::filesystem::path& fixtures)
{
    auto server = sni_configuration(fixtures);
    auto client = application_trust(fixtures);
    std::array<std::exception_ptr, 4> failures{};
    std::array<std::thread, 4> threads;
    for (std::size_t i = 0; i < threads.size(); ++i)
    {
        threads[i] = std::thread(
            [&, i]
            {
                try
                {
                    handshake_group(
                        server,
                        client,
                        {{"a.example", "a.example"},
                         {"b.example", "b.example"},
                         {"a.example", "a.example"},
                         {"b.example", "b.example"}},
                        i % 2
                    );
                }
                catch (...)
                {
                    failures[i] = std::current_exception();
                }
            }
        );
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    for (const auto& failure : failures)
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }
}

void ipv6_application_trust(const std::filesystem::path& fixtures, bool starttls)
{
    pace::tls::config server;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "a.example.pem").string(),
        (fixtures / "a.example-key.pem").string()
    );
    server.alpn = {"a.example"};
    auto client = application_trust(fixtures);
    // ::1 is an IP SAN, not a DNS name/SNI. The client transport starts as IPv4
    // and connect switches its native descriptor before the socket BIO is used.
    handshake_group(
        server,
        client,
        {{"::1", "a.example"}, {"::2", "", false}, {"a.example", "a.example"}, {"b.example", "", false}},
        starttls,
        false,
        {},
        "::1"
    );
}

void independent_client_sni(const std::filesystem::path& fixtures, bool starttls)
{
    auto server = sni_configuration(fixtures, pace::tls::sni_policy::use_default, pace::tls::sni_policy::reject);
    auto client = application_trust(fixtures);
    handshake_group(
        server,
        client,
        {{"a.example", "a.example", true, "route.example"},
         {"::1", "a.example", true, "route.example"},
         {"b.example", "", false, "route.example"},
         {"localhost", "default", true, ""},
         {"localhost", "", false},
         {"a.example", "", false, ""}},
        starttls
    );
}

std::array<std::byte, 32> decode_pin(std::string_view hex)
{
    std::array<std::byte, 32> pin{};
    require(hex.size() == 2 * pin.size(), "invalid test pin length");
    for (auto& byte : pin)
    {
        unsigned value = 0;
        const auto end = hex.data() + 2;
        const auto result = std::from_chars(hex.data(), end, value, 16);
        require(result.ec == std::errc{} && result.ptr == end, "invalid test pin hex");
        byte = static_cast<std::byte>(value);
        hex.remove_prefix(2);
    }
    return pin;
}

std::vector<std::byte> fixture_der(const std::filesystem::path& path)
{
    const auto pem = read_file(path);
    std::unique_ptr<BIO, decltype(&BIO_free)> input(
        BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())),
        BIO_free
    );
    require(bool(input), "create test PEM reader");
    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr),
        X509_free
    );
    require(bool(certificate), "decode test certificate");
    const int size = i2d_X509(certificate.get(), nullptr);
    require(size > 0, "size test DER certificate");
    std::string der(static_cast<std::size_t>(size), '\0');
    auto* output = reinterpret_cast<unsigned char*>(der.data());
    require(i2d_X509(certificate.get(), &output) == size, "encode test DER certificate");
    return pace::test::owned(der);
}

void client_verification_modes(const std::filesystem::path& fixtures)
{
    using namespace pace::tls;
    config server;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost-chain.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    server.alpn = {"h2"};
    auto make_client = []
    {
        config client{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
        client.alpn = {"h2"};
        return client;
    };

    // Independently computed from the certificate and SPKI DER with openssl dgst.
    for (const auto& [spki, hex] : std::array{
             std::pair{false, "c3684a2f2b7036538c5984641852cbbacd67923d0ced6d36e1cb360b1935d2dd"},
             std::pair{true, "94ceb5d2a0b41214783f4425e3b3afe36c195c272a7f93b0b0db54ba8314aefa"}
         })
    {
        auto client = make_client();
        auto pin = decode_pin(hex);
        (spki ? client.spki_pin : client.certificate_pin) = pin;
        // An empty peer name relies on the pin alone only when the configuration says so.
        CHECK_THROWS_AS((void)pace::tls::session::client(client, ""), std::invalid_argument);
        client.allow_empty_peer_name = true;
        handshake_group(
            server,
            client,
            {{"", "h2"},
             {"localhost", "h2"},
             {"127.0.0.1", "h2"},
             {"wrong.example", "", false},
             {"127.0.0.2", "", false}},
            false
        );

        auto bad_pin = make_client();
        pace::tls::load_verify_file(bad_pin, (fixtures / "ca.pem").string());
        pin.front() ^= std::byte{1};
        (spki ? bad_pin.spki_pin : bad_pin.certificate_pin) = pin;
        handshake_group(server, bad_pin, {{"localhost", "", false}}, false);
    }

    const std::array expected_chain{fixture_der(fixtures / "localhost.pem"), fixture_der(fixtures / "ca.pem")};
    unsigned calls = 0;
    auto callback_client = make_client();
    callback_client.verify_peer = [&](const pace::crypto::certificate_chain& chain)
    {
        ++calls;
        return std::ranges::equal(chain, expected_chain);
    };
    handshake_group(server, callback_client, {{"localhost", "h2"}, {"wrong.example", "", false}}, false);
    require(calls == 1, "verification callback ran before the peer identity check");

    auto rejecting_client = make_client();
    pace::tls::load_verify_file(rejecting_client, (fixtures / "ca.pem").string());
    rejecting_client.verify_peer = [](const pace::crypto::certificate_chain&) { return false; };
    handshake_group(server, rejecting_client, {{"localhost", "", false}}, false);
    auto throwing_client = make_client();
    throwing_client.verify_peer = [](const pace::crypto::certificate_chain&) -> bool
    { throw std::runtime_error("verifier failure"); };
    handshake_group(server, throwing_client, {{"localhost", "", false}}, false);

    auto insecure_client = make_client();
    insecure_client.insecure_skip_verify = true;
    handshake_group(server, insecure_client, {{"", "h2"}, {"wrong.example", "h2"}}, true);
}

void client_hello_routing(const std::filesystem::path& fixtures)
{
    using namespace pace::tls;
    auto server = sni_configuration(fixtures, sni_policy::use_default, sni_policy::reject);
    auto client = application_trust(fixtures);
    unsigned calls = 0;
    server.on_client_hello = [&](const client_hello& hello)
    {
        ++calls;
        if (hello.server_name == "select.example")
        {
            config target;
            pace::tls::use_certificate_chain(
                target,
                (fixtures / "b.example.pem").string(),
                (fixtures / "b.example-key.pem").string()
            );
            target.alpn = {"b.example"};
            return client_hello_action::select(target);
        }
        if (hello.server_name == "reject.example")
        {
            return client_hello_action::reject();
        }
        if (hello.server_name == "throw.example")
        {
            throw std::runtime_error("inspection failed");
        }
        if (hello.server_name == "handoff.example")
        {
            return client_hello_action::handoff();
        }
        return client_hello_action::proceed();
    };
    handshake_group(
        server,
        client,
        {{"b.example", "b.example", true, "select.example"},
         {"a.example", "a.example"},
         {"127.0.0.1", "default"},
         {"b.example", "", false, "reject.example"},
         {"b.example", "", false, "throw.example"},
         {"b.example", "", false, "handoff.example"},
         {"b.example", "", false, "unknown.example"}},
        false
    );
    require(calls == 7, "ClientHello inspection did not run exactly once per connection");
}

struct client_hello_fixture
{
    std::string message;
    std::string wire;
};

client_hello_fixture fragmented_client_hello()
{
    pace::tls::config configuration;
    configuration.insecure_skip_verify = true;
    configuration.groups = {pace::crypto::named_group::x25519};
    configuration.alpn = {"h2", "http/1.1"};
    auto client = pace::tls::session::client(configuration, "Route.example");
    const auto record = client.start();
    require(record.size() > 48 && record[0] == std::byte{22} && record[5] == std::byte{1}, "expected one ClientHello");
    client_hello_fixture result{pace::test::text(std::span(record).subspan(5)), {}};
    auto add_record = [&](std::string_view payload)
    {
        result.wire.append(pace::as_string_view(std::span(record).first(3)));
        result.wire.push_back(static_cast<char>(payload.size() >> 8));
        result.wire.push_back(static_cast<char>(payload.size() & 0xff));
        result.wire.append(payload);
    };
    const std::string_view message(result.message);
    add_record(message.substr(0, 1)); // Split within the handshake header.
    add_record(message.substr(1, 42));
    add_record(message.substr(43));
    return result;
}

struct pipe_state
{
    explicit pipe_state(pace::io_context& context, std::size_t capacity = 1024)
        : io(context)
        , changed(context)
        , capacity(capacity)
    {
    }

    pace::io_context& io;
    pace::detail::reactor_signal changed;
    const std::size_t capacity;
    std::array<std::string, 2> inbound;
    std::array<bool, 2> closed{};
    std::array<unsigned, 2> shutdown_calls{};
};

template <bool HasShutdown = false>
class pipe_stream
{
public:
    pipe_stream(std::shared_ptr<pipe_state> state, std::size_t side)
        : state_(std::move(state))
        , side_(side)
    {
    }

    pipe_stream(pipe_stream&&) noexcept = default;

    pace::io_context& context() const noexcept
    {
        return state_->io;
    }

    bool is_open() const noexcept
    {
        return !state_->closed[side_];
    }

    void close() noexcept
    {
        if (!is_open())
        {
            return;
        }
        state_->closed[side_] = true;
        state_->changed.notify();
    }

    // This adapter uses close_gracefully for cleanup and relies on close to release the pipe.
    pace::task<void> close_gracefully(std::chrono::milliseconds)
    requires HasShutdown
    {
        ++state_->shutdown_calls[side_];
        co_return;
    }

    // A byte_stream: the pipe has no half-close, so shutdown_write does nothing.
    pace::task<void> shutdown_write()
    {
        co_return;
    }

    pace::task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        auto& queue = state_->inbound[side_];
        while (is_open() && queue.empty() && !state_->closed[1 - side_])
        {
            co_await state_->changed.wait();
        }
        check_open();
        // Split record headers and payloads even when more bytes are available.
        const auto count = std::min({queue.size(), buffer.size(), std::size_t(131)});
        std::copy_n(pace::as_bytes(queue).data(), count, buffer.data());
        queue.erase(0, count);
        state_->changed.notify();
        co_return count;
    }

    pace::task<void> write_all(std::span<const std::byte> data)
    {
        auto bytes = pace::as_string_view(data);
        auto& queue = state_->inbound[1 - side_];
        const auto capacity = state_->capacity;
        while (!bytes.empty())
        {
            while (is_open() && queue.size() == capacity && !state_->closed[1 - side_])
            {
                co_await state_->changed.wait();
            }
            check_open();
            if (state_->closed[1 - side_])
            {
                throw std::system_error(std::make_error_code(std::errc::broken_pipe));
            }
            const auto count = std::min(capacity - queue.size(), bytes.size());
            queue.append(bytes.data(), count);
            bytes.remove_prefix(count);
            state_->changed.notify();
        }
    }

private:
    void check_open() const
    {
        if (!is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
    }

    std::shared_ptr<pipe_state> state_;
    std::size_t side_;
};

template <class Transport>
pace::task<void> check_handoff(
    Transport transport,
    const pace::tls::config& config,
    std::string_view wire,
    std::size_t prefix_size,
    std::size_t expected_captured,
    finished& done
)
{
    auto prefix = co_await pace::read_exact(transport, prefix_size);
    pace::tls::stream stream(std::move(transport), config, prefix);
    auto result = co_await stream.handshake_with_handoff<Transport>();
    require(result && !stream.is_open() && result->transport.is_open(), "ClientHello handoff lost the transport");
    auto& [socket, pre_read] = *result;
    require(
        wire.starts_with(pace::as_string_view(pre_read)) && pre_read.size() >= expected_captured,
        "handoff changed or lost consumed wire bytes"
    );
    const auto rest = co_await pace::read_exact(socket, wire.size() - pre_read.size());
    pre_read.insert(pre_read.end(), rest.begin(), rest.end());
    require(pace::as_string_view(pre_read) == wire, "handoff dropped or duplicated wire bytes");
    co_await socket.write_all(pace::as_bytes("routed"));
    socket.close();
    done.arrive();
}

template <class Transport>
pace::task<void> handoff_peer(Transport socket, std::string_view wire, finished& done)
{
    co_await socket.write_all(pace::as_bytes(wire));
    require(
        pace::as_string_view(co_await pace::read_exact(socket, 6)) == "routed",
        "TLS wrote bytes before handing off the connection"
    );
    socket.close();
    done.arrive();
}

void client_hello_handoffs()
{
    using namespace pace::tls;
    const auto fixture = fragmented_client_hello();
    const auto wire = fixture.wire + "after ClientHello";
    config config;
    unsigned calls = 0;
    bool fields_match = false;
    config.on_client_hello = [&](const client_hello& hello)
    {
        ++calls;
        const std::array<std::string_view, 2> protocols{"h2", "http/1.1"};
        const auto sid_size = static_cast<unsigned char>(fixture.message[38]);
        fields_match =
            pace::as_string_view(hello.raw_message) == fixture.message && hello.server_name == "Route.example"
            && std::ranges::equal(hello.alpn_protocols, protocols) && hello.legacy_version == 0x0303
            && std::ranges::find(hello.supported_versions, 0x0304) != hello.supported_versions.end()
            && std::ranges::find(hello.cipher_suites, 0x1301) != hello.cipher_suites.end()
            && std::ranges::any_of(
                hello.key_shares,
                [](const auto& key) { return key.group == 0x001d && key.key_exchange.size() == 32; }
            )
            && pace::as_string_view(hello.session_id) == std::string_view(fixture.message).substr(39, sid_size);
        return client_hello_action::handoff();
    };
    // Exercise TCP with no prefix, a prefix ending mid-record, and a prefix
    // that already includes bytes beyond the final ClientHello record.
    for (const auto prefix_size : {std::size_t{0}, std::size_t{3}, fixture.wire.size() + 2})
    {
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        finished done{io};
        auto server = [&]() -> pace::task<void>
        {
            co_await check_handoff(
                co_await listener.accept(),
                config,
                wire,
                prefix_size,
                std::max(fixture.wire.size(), prefix_size),
                done
            );
        };
        auto peer = [&]() -> pace::task<void>
        {
            pace::tcp::stream socket(io);
            co_await socket.connect(listener.local_endpoint());
            co_await handoff_peer(std::move(socket), wire, done);
        };
        io.spawn(server());
        io.spawn(peer());
        io.run();
        require(done.count == 2 && fields_match, "TCP ClientHello inspection or handoff failed");
    }
    pace::io_context io;
    auto pipe = std::make_shared<pipe_state>(io, wire.size());
    finished done{io};
    io.spawn(check_handoff(pipe_stream(pipe, 0), config, wire, fixture.wire.size() - 2, fixture.wire.size(), done));
    io.spawn(handoff_peer(pipe_stream(pipe, 1), wire, done));
    io.run();
    require(done.count == 2 && fields_match && calls == 4, "generic ClientHello inspection or handoff failed");
}

struct transport_contexts
{
    pace::tls::config server;
    pace::tls::config client{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};

    explicit transport_contexts(const std::filesystem::path& fixtures)
    {
        pace::tls::use_certificate_chain(
            server,
            (fixtures / "localhost.pem").string(),
            (fixtures / "localhost-key.pem").string()
        );
        server.alpn = {"test-echo"};
        pace::tls::load_verify_file(client, (fixtures / "ca.pem").string());
        client.alpn = {"test-echo"};
    }
};

constexpr std::size_t transport_payload_size = 96 * 1024 + 13;

pace::task<void> transport_echo_exchange(pace::tls::stream& stream, finished& done)
{
    require(stream.selected_protocol() == "test-echo", "server generic TLS ALPN mismatch");
    const auto bytes = co_await pace::read_exact(stream, transport_payload_size);
    co_await stream.write_all(bytes);
    co_await stream.close_gracefully(2s);
    require(!stream.is_open(), "generic TLS server shutdown did not close the stream");
    done.arrive();
}

pace::task<void> transport_echo_server(pace::tls::stream stream, finished& done)
{
    co_await stream.handshake();
    co_await transport_echo_exchange(stream, done);
}

pace::task<void> transport_echo_client(pace::tls::stream stream, finished& done)
{
    co_await stream.handshake("localhost");
    require(stream.selected_protocol() == "test-echo", "client generic TLS ALPN mismatch");
    std::string bytes(transport_payload_size, '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        bytes[i] = static_cast<char>(i * 31 % 251);
    }
    co_await stream.write_all(pace::as_bytes(bytes));
    require(
        pace::as_string_view(co_await pace::read_exact(stream, bytes.size())) == bytes,
        "generic TLS echo changed the payload"
    );
    std::array<char, 1> tail{};
    require(
        (co_await stream.read_some(pace::as_writable_bytes(tail))) == 0,
        "generic TLS peer did not send close_notify"
    );
    co_await stream.close_gracefully(2s);
    require(!stream.is_open(), "generic TLS client shutdown did not close the stream");
    done.arrive();
}

void client_hello_handoff_roundtrip(const transport_contexts& contexts)
{
    using namespace pace::tls;
    config router;
    router.on_client_hello = [](const client_hello&) { return client_hello_action::handoff(); };
    config termination;
    termination.on_client_hello = [&](const client_hello&) { return client_hello_action::select(contexts.server); };
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    auto server = [&]() -> pace::task<void>
    {
        auto socket = co_await listener.accept();
        auto prefix = co_await read_client_hello_prefix(socket, replay_prefix::mid_record);
        stream first(std::move(socket), router, pace::as_bytes(prefix));
        auto result = co_await first.handshake_with_handoff();
        require(result.has_value(), "TLS handshake consumed a routed connection");
        stream upstream(std::move(result->transport), termination, result->pre_read);
        require(!(co_await upstream.handshake_with_handoff()), "TLS handshake handed off a selected connection");
        co_await transport_echo_exchange(upstream, done);
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::tcp::stream socket(io);
        co_await socket.connect(listener.local_endpoint());
        co_await transport_echo_client(stream(std::move(socket), contexts.client, role::client), done);
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "handed-off TCP stream could not complete a TLS handshake");
}

template <bool HasShutdown>
pace::task<void> pipe_echo_server(pipe_stream<HasShutdown> transport, const pace::tls::config& config, finished& done)
{
    // Read a record header and part of its body before wrapping the byte stream.
    std::array<char, 7> prefix{};
    co_await pace::read_exact(transport, pace::as_writable_bytes(prefix));
    co_await transport_echo_server(
        pace::tls::stream(std::move(transport), config, pace::as_bytes(std::string_view(prefix.data(), prefix.size()))),
        done
    );
}

template <bool HasShutdown = false>
void memory_transport(const transport_contexts& contexts, std::size_t capacity)
{
    pace::io_context io;
    auto pipe = std::make_shared<pipe_state>(io, capacity);
    finished done{io};
    const auto deadline = io.call_after(5s, [] { throw std::runtime_error("in-memory TLS roundtrip stalled"); });
    io.spawn(pipe_echo_server(pipe_stream<HasShutdown>(pipe, 0), contexts.server, done));
    io.spawn(transport_echo_client(
        pace::tls::stream(pipe_stream<HasShutdown>(pipe, 1), contexts.client, pace::tls::role::client),
        done
    ));
    io.run();
    require(done.count == 2, "in-memory TLS roundtrip incomplete");
    constexpr unsigned expected = HasShutdown ? 1u : 0u;
    require(pipe->shutdown_calls == std::array{expected, expected}, "unexpected in-memory shutdown hook calls");
    require(pipe->closed[0] && pipe->closed[1], "TLS shutdown left the in-memory transport open");
}

pace::task<void> withhold_transport_shutdown(pace::tls::stream stream)
{
    co_await stream.handshake();
    co_await stream.write_all(pace::as_bytes("ready"));
    try
    {
        co_await stream.context().sleep_for(1h);
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::operation_canceled, "unexpected in-memory peer error");
    }
}

pace::task<void> shutdown_memory_client(pace::tls::stream stream, bool& finished)
{
    co_await stream.handshake("localhost");
    require(
        pace::as_string_view(co_await pace::read_exact(stream, 5)) == "ready",
        "in-memory peer did not complete the handshake"
    );
    co_await stream.close_gracefully(5ms);
    require(!stream.is_open(), "timed-out in-memory shutdown left the stream open");
    finished = true;
    stream.context().stop();
}

void memory_shutdown_timeout(const transport_contexts& contexts)
{
    pace::io_context io;
    auto pipe = std::make_shared<pipe_state>(io);
    bool finished = false;
    io.spawn(withhold_transport_shutdown(pace::tls::stream(pipe_stream(pipe, 0), contexts.server)));
    io.spawn(shutdown_memory_client(
        pace::tls::stream(pipe_stream(pipe, 1), contexts.client, pace::tls::role::client),
        finished
    ));
    io.run();
    require(finished && pipe->closed[1], "in-memory shutdown timeout did not unwind");
}

void simultaneous_memory_shutdown(const transport_contexts& contexts, unsigned layers)
{
    pace::io_context io;
    // One direction cannot buffer even one encrypted close_notify record.
    auto pipe = std::make_shared<pipe_state>(io, 16);
    finished done{io};
    unsigned handshakes = 0;
    const auto peer = [&](std::size_t side, const pace::tls::config& config, std::string peer_name) -> pace::task<void>
    {
        const auto mode = peer_name.empty() ? pace::tls::role::server : pace::tls::role::client;
        pace::tls::stream stream(pipe_stream<true>(pipe, side), config, {}, mode);
        co_await stream.handshake(peer_name);
        for (unsigned layer = 1; layer < layers; ++layer)
        {
            stream = pace::tls::stream(std::move(stream), config, {}, mode);
            co_await stream.handshake(peer_name);
        }
        if (++handshakes == 2)
        {
            pipe->changed.notify();
        }
        while (handshakes != 2)
        {
            co_await pipe->changed.wait();
        }
        co_await stream.close_gracefully(100ms);
        done.arrive();
    };
    io.spawn(peer(0, contexts.server, {}));
    io.spawn(peer(1, contexts.client, "localhost"));
    io.run();
    require(done.count == 2 && pipe->closed[0] && pipe->closed[1], "simultaneous TLS shutdown did not close the pipe");
    require(pipe->shutdown_calls == std::array{1u, 1u}, "simultaneous TLS shutdown timed out before the cleanup hooks");
}

void memory_transport_truncation(const transport_contexts& contexts)
{
    pace::io_context io;
    auto pipe = std::make_shared<pipe_state>(io);
    finished done{io};
    const auto server = [&]() -> pace::task<void>
    {
        pace::tls::stream stream(pipe_stream(pipe, 0), contexts.server);
        co_await stream.handshake();
        co_await stream.write_all(pace::as_bytes("record"));
        stream.close();
        done.arrive();
    };
    const auto client = [&]() -> pace::task<void>
    {
        pace::tls::stream stream(pipe_stream(pipe, 1), contexts.client, {}, pace::tls::role::client);
        co_await stream.handshake("localhost");
        require(
            pace::as_string_view(co_await pace::read_exact(stream, 6)) == "record",
            "in-memory TLS lost an authenticated record"
        );
        std::array<char, 1> byte{};
        bool rejected = false;
        try
        {
            (void)co_await stream.read_some(pace::as_writable_bytes(byte));
        }
        catch (const std::system_error& error)
        {
            rejected = error.code() == std::errc::protocol_error;
        }
        require(rejected && !stream.is_open(), "in-memory TLS accepted unauthenticated EOF");
        done.arrive();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "in-memory TLS truncation test did not finish");
}

pace::task<void> nested_tls_server(pace::tcp::listener& listener, const transport_contexts& contexts, finished& done)
{
    auto outer = co_await pace::tls::accept(co_await listener.accept(), contexts.server);
    co_await transport_echo_server(pace::tls::stream(std::move(outer), contexts.server), done);
}

pace::task<void> nested_tls_client(pace::tcp::listener& listener, const transport_contexts& contexts, finished& done)
{
    auto outer = co_await pace::tls::connect(listener.local_endpoint(), "localhost", {.tls = &contexts.client});
    co_await transport_echo_client(pace::tls::stream(std::move(outer), contexts.client, pace::tls::role::client), done);
}

void nested_tls_transport(const transport_contexts& contexts)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    io.spawn(nested_tls_server(listener, contexts, done));
    io.spawn(nested_tls_client(listener, contexts, done));
    io.run();
    require(done.count == 2, "nested TLS roundtrip incomplete");
}

#ifdef PACE_HAS_QUIC
pace::task<void> quic_tls_server(
    pace::quic::listener& listener,
    std::optional<pace::quic::connection>& connection,
    const pace::tls::config& config,
    finished& done
)
{
    connection.emplace(co_await listener.accept());
    co_await transport_echo_server(pace::tls::stream(co_await connection->accept_stream(), config), done);
}

pace::task<void> quic_tls_client(
    pace::quic::connection& connection,
    pace::udp::endpoint peer,
    const pace::tls::config& config,
    finished& done
)
{
    co_await connection.connect(std::move(peer), "localhost");
    co_await transport_echo_client(
        pace::tls::stream(co_await connection.open_stream(), config, pace::tls::role::client),
        done
    );
}

void quic_transport(const std::filesystem::path& fixtures, const transport_contexts& contexts)
{
    pace::io_context io;
    pace::tls::config server, client;
    server.identity = pace::crypto::credentials::from_pem_files(
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    client.trust =
        pace::crypto::trust_store::system_default()->with_roots_from_pem_file((fixtures / "ca.pem").string());
    pace::quic::listener listener(io, {"127.0.0.1", 0}, server);
    pace::quic::connection client_connection(io, client);
    std::optional<pace::quic::connection> server_connection;
    finished done{io};
    io.spawn(quic_tls_server(listener, server_connection, contexts.server, done));
    io.spawn(quic_tls_client(client_connection, listener.local_endpoint(), contexts.client, done));
    io.run();
    require(done.count == 2, "TLS over QUIC roundtrip incomplete");
}
#endif

std::filesystem::path certs()
{
    return pace::test::certificates();
}
} // namespace

TEST_CASE("verified TLS round trip by host name and by IP address")
{
    verified_roundtrip(certs(), "localhost");
    verified_roundtrip(certs(), "127.0.0.1");
}

TEST_CASE("verified TLS round trip after replaying a complete or partial ClientHello")
{
    verified_roundtrip(certs(), "localhost", replay_prefix::complete_hello);
    verified_roundtrip(certs(), "localhost", replay_prefix::mid_record);
}

TEST_CASE("TLS shutdown_write sends close_notify and keeps reading")
{
    tls_half_close(certs());
}

TEST_CASE("TLS handshake rejects a certificate for another host name")
{
    rejected_handshake(certs(), "wrong.example", true, false, false);
}

TEST_CASE("TLS handshake rejects a server without a trusted CA")
{
    rejected_handshake(certs(), "localhost", false, false, false);
}

TEST_CASE("TLS handshake rejects an expired certificate")
{
    rejected_handshake(certs(), "localhost", true, true, false);
}

TEST_CASE("TLS handshake rejects disjoint ALPN protocols")
{
    rejected_handshake(certs(), "localhost", true, false, true);
}

TEST_CASE("pending TLS handshake is cancelled when its context stops")
{
    handshake_cancellation();
}

TEST_CASE("TLS reports unclean EOF as truncation after delivering authenticated data")
{
    truncation(certs());
}

TEST_CASE("TLS reads are cancelled and overlapping operations are rejected")
{
    read_cancellation_and_serialization(certs());
}

TEST_CASE("TLS shutdown is bounded by its timeout or cancelled with its context")
{
    for (const bool cancel_shutdown : {false, true})
    {
        CAPTURE(cancel_shutdown);
        shutdown_bounds(certs(), cancel_shutdown);
    }
}

TEST_CASE("TLS configuration rejects empty ALPN, missing trust files and anonymous clients")
{
    configuration_errors(certs());
}

TEST_CASE("SNI routing and application trust")
{
    for (const bool starttls : {false, true})
    {
        CAPTURE(starttls);
        sni_and_application_trust(certs(), starttls);
    }
}

TEST_CASE("TLS virtual hosts retain configuration snapshots and failed changes are atomic")
{
    configuration_snapshot_and_atomicity(certs());
}

TEST_CASE("SNI configuration is shared by handshakes on several threads")
{
    shared_sni_threads(certs());
}

TEST_CASE("application trust verifies IPv6 address SANs")
{
    for (const bool starttls : {false, true})
    {
        CAPTURE(starttls);
        ipv6_application_trust(certs(), starttls);
    }
}

TEST_CASE("client SNI is independent of the verified peer name")
{
    for (const bool starttls : {false, true})
    {
        CAPTURE(starttls);
        independent_client_sni(certs(), starttls);
    }
}

TEST_CASE("client verification by pin, callback and insecure mode")
{
    client_verification_modes(certs());
}

TEST_CASE("ClientHello callback selects, rejects, hands off or proceeds")
{
    client_hello_routing(certs());
}

TEST_CASE("ClientHello handoff exposes the parsed hello and keeps every wire byte")
{
    client_hello_handoffs();
}

TEST_CASE("handed-off TCP stream completes a TLS handshake")
{
    const transport_contexts contexts(certs());
    client_hello_handoff_roundtrip(contexts);
}

TEST_CASE("TLS relay forwards records and close_notify over TCP and a bounded transport")
{
    const transport_contexts contexts(certs());
    for (bool nested : {false, true})
    {
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
                pace::tls::stream client(
                    co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io}),
                    contexts.client,
                    pace::tls::role::client
                );
                pace::tls::stream left(co_await listener.accept(), contexts.server);
                auto pipe = std::make_shared<pipe_state>(io, 1024);
                pace::tls::stream right(pipe_stream(pipe, 0), contexts.client, {}, pace::tls::role::client);
                pace::tls::stream server(pipe_stream(pipe, 1), contexts.server);
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.handshake("localhost"));
                        (void)group.spawn(right.handshake("localhost"));
                        (void)group.spawn(server.handshake());
                        co_await left.handshake();
                        co_await group.join();
                    }
                );
                if (nested)
                {
                    client = pace::tls::stream(std::move(client), contexts.client, pace::tls::role::client);
                    left = pace::tls::stream(std::move(left), contexts.server);
                    co_await pace::with_task_group(
                        [&](pace::task_group& group) -> pace::task<void>
                        {
                            (void)group.spawn(client.handshake("localhost"));
                            co_await left.handshake();
                            co_await group.join();
                        }
                    );
                }
                co_await pace::test::relay_exchange(left, right, client, server);
            }
        );
    }
}

TEST_CASE("TLS relay owns the session and closes both endpoints on truncation or idle timeout")
{
    const transport_contexts contexts(certs());
    for (bool truncate : {true, false})
    {
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                auto pipe = std::make_shared<pipe_state>(io);
                pace::tls::stream client(pipe_stream(pipe, 0), contexts.client, {}, pace::tls::role::client);
                pace::tls::stream left(pipe_stream(pipe, 1), contexts.server);
                auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
                auto right = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
                auto peer = co_await listener.accept();
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.handshake("localhost"));
                        co_await left.handshake();
                        co_await group.join();
                    }
                );
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(
                            [&]() -> pace::task<void>
                            {
                                co_await pace::write(client, "X");
                                require(
                                    pace::as_string_view(co_await pace::read_exact(peer, 1)) == "X",
                                    "TLS relay did not start"
                                );
                                bool exclusive = false;
                                try
                                {
                                    (void)co_await left.read_some({});
                                }
                                catch (const std::logic_error&)
                                {
                                    exclusive = true;
                                }
                                require(exclusive && left.is_open(), "overlapping TLS operation disturbed the relay");
                                if (truncate)
                                {
                                    client.close();
                                }
                            }
                        );
                        std::error_code failure;
                        try
                        {
                            (void)co_await pace::relay(left, right, {.idle_timeout = truncate ? 5s : 100ms});
                        }
                        catch (const std::system_error& error)
                        {
                            failure = error.code();
                        }
                        require(
                            failure == (truncate ? std::errc::protocol_error : std::errc::timed_out),
                            "TLS relay error"
                        );
                        require(!left.is_open() && !right.is_open(), "TLS relay left a failed endpoint open");
                    }
                );
            }
        );
    }
}

TEST_CASE("TLS round trip over an in-memory transport with and without a shutdown hook")
{
    const transport_contexts contexts(certs());
    memory_transport(contexts, 64);
    memory_transport<true>(contexts, 1024);
}

TEST_CASE("TLS shutdown times out over an in-memory transport")
{
    const transport_contexts contexts(certs());
    memory_shutdown_timeout(contexts);
}

TEST_CASE("simultaneous TLS shutdown over a pipe that cannot buffer close_notify")
{
    const transport_contexts contexts(certs());
    for (const unsigned layers : {1u, 2u})
    {
        CAPTURE(layers);
        simultaneous_memory_shutdown(contexts, layers);
    }
}

TEST_CASE("TLS over an in-memory transport rejects unauthenticated EOF")
{
    const transport_contexts contexts(certs());
    memory_transport_truncation(contexts);
}

TEST_CASE("TLS runs nested inside another TLS stream")
{
    const transport_contexts contexts(certs());
    nested_tls_transport(contexts);
}

#ifdef PACE_HAS_QUIC
TEST_CASE("TLS runs over a QUIC stream")
{
    const transport_contexts contexts(certs());
    quic_transport(certs(), contexts);
}
#endif

TEST_CASE("TLS streams read and write concurrently through close_notify")
{
    const transport_contexts contexts(certs());
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            pace::tls::stream client(std::move(socket), contexts.client, pace::tls::role::client);
            pace::tls::stream server(co_await listener.accept(), contexts.server);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(client.handshake("localhost"));
                    co_await server.handshake();
                    co_await group.join();
                }
            );
            co_await pace::test::tls_duplex_echo(client, server);
        }
    );
}

TEST_CASE("TLS releases fully copied input while preserving partial reads and borrowed views")
{
    const transport_contexts contexts(certs());
    using profile = pace::resource_profile;
    for (auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io({}, selected);
        bool complete = false;
        auto run = [&]() -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            pace::tls::stream client(std::move(socket), contexts.client, pace::tls::role::client);
            pace::tls::stream server(co_await listener.accept(), contexts.server);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(client.handshake("localhost"));
                    co_await server.handshake();
                }
            );
            using driver = pace::tls::detail::driver;
            co_await client.write_all(pace::as_bytes("abcdef"));
            std::array<std::byte, 2> part{};
            co_await pace::read_exact(server, part);
            require(pace::as_string_view(part) == "ab", "first part of the record");
            const auto borrowed = co_await driver::read_view(server, 2);
            co_await io.yield();
            require(pace::as_string_view(borrowed) == "cd", "borrowed TLS bytes survived suspension");
            co_await pace::read_exact(server, part);
            require(pace::as_string_view(part) == "ef", "last part of the record");
            if (selected == profile::low_memory || selected == profile::balanced)
            {
                require(driver::record_buffer_bytes(server) == 0, "fully copied input retained a TLS record");
            }
            co_await client.write_all(pace::as_bytes("next"));
            const auto view = co_await driver::read_view(server, 4096);
            co_await server.write_all(pace::as_bytes("ok"));
            co_await pace::read_exact(client, part);
            require(pace::as_string_view(view) == "next", "a second stream overwrote a borrowed record");
            complete = true;
            io.stop();
        };
        io.spawn(run());
        io.run();
        require(complete, "incomplete TLS record test");
    }
}

TEST_CASE("a parked TLS stream retains at most one wire record after bulk reads and writes")
{
    const transport_contexts contexts(certs());
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto exchange = [&](pace::tls::stream& client, pace::tls::stream& server) -> pace::task<void>
            {
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.handshake("localhost"));
                        co_await server.handshake();
                        const std::vector<std::byte> body(64 * 1024, std::byte{0xab});
                        for (auto* sender : {&client, &server})
                        {
                            auto& receiver = sender == &client ? server : client;
                            (void)group.spawn(sender->write_all(body));
                            const auto received = co_await pace::read_exact(receiver, body.size());
                            CHECK(std::ranges::equal(received, body));
                        }
                        std::vector<std::byte> input(body.size());
                        auto parked = group.spawn(server.read_some(input));
                        co_await io.yield();
                        try
                        {
                            (void)co_await server.read_some({});
                            FAIL("the bulk read was not parked");
                        }
                        catch (const std::logic_error&)
                        {
                        }
                        CHECK(pace::tls::detail::driver::record_buffer_bytes(server) <= 16645);
                        co_await client.write_all(std::span(body).first(1));
                        CHECK(co_await std::move(parked) == 1);
                        CHECK(input.front() == body.front());
                        co_await group.join();
                    }
                );
            };
            SUBCASE("native TCP")
            {
                pace::tcp::listener listener(io, {"127.0.0.1", 0});
                auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                pace::tls::stream client(std::move(socket), contexts.client, pace::tls::role::client);
                pace::tls::stream server(co_await listener.accept(), contexts.server);
                co_await exchange(client, server);
            }
            SUBCASE("custom transport")
            {
                auto pipe = std::make_shared<pipe_state>(io);
                pace::tls::stream client(pipe_stream<>(pipe, 1), contexts.client, pace::tls::role::client);
                pace::tls::stream server(pipe_stream<>(pipe, 0), contexts.server);
                co_await exchange(client, server);
            }
        }
    );
}
