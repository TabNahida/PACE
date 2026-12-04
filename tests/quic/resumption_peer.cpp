#include <pace/quic/connection.hpp>
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/task.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace
{
using namespace std::chrono_literals;
namespace quic = pace::quic;
using pace::test::require;

pace::task<void> serve(quic::listener& listener)
{
    for (unsigned i = 0; i < 3; ++i)
    {
        auto peer = co_await listener.accept();
        auto stream = co_await peer.accept_stream();
        require(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "ping", "invalid interop request");
        require(
            stream.received_early_data() == (i == 1),
            "unexpected interop early-data delivery on connection " + std::to_string(i + 1)
        );
        require(peer.resumed() == (i != 0), "unexpected server resumption result");
        std::array<std::byte, 1> tail{};
        require((co_await stream.read_some(tail)) == 0, "duplicated interop early request");
        co_await stream.write_all(pace::as_bytes("pong"));
        stream.finish_write();
        co_await stream.drain();
    }
    listener.context().stop();
}

pace::task<void> request(pace::io_context& io, pace::udp::endpoint remote)
{
    pace::tls::config cfg;
    cfg.max_early_data = 512;
    cfg.groups = {pace::crypto::named_group::x25519};
    std::shared_ptr<const pace::tls::session_ticket> first;
    cfg.on_ticket = [&](auto t)
    {
        if (!first)
        {
            first = std::move(t);
        }
    };
    cfg.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(
        (pace::test::certificates() / "ca.pem").string()
    );
    quic::transport_options transport;
    transport.versions = {pace::quic::version::v2, pace::quic::version::v1};
    for (unsigned i = 0; i < 3; ++i)
    {
        cfg.resume = first;
        quic::connection peer(io, cfg, transport);
        auto stream = co_await peer.connect_early(remote, "localhost", pace::as_bytes("ping"));
        stream.finish_write();
        require(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "pong", "invalid interop response");
        require(
            peer.resumed() == (i != 0) && peer.early_data_accepted() == (i == 1),
            "unexpected client resumption result"
        );
        require(bool(first), "missing session ticket");
        // Keep the receiver available for the peer's delayed ACK before exchanging roles or quitting.
        co_await io.sleep_for(70ms);
    }
    io.stop();
}

pace::task<void> forget_connection(quic::listener& listener)
{
    {
        auto peer = co_await listener.accept();
        auto stream = co_await peer.open_stream();
        co_await stream.write_all(pace::as_bytes("ready"));
        stream.finish_write();
        co_await stream.drain();
    }
    // Keep the UDP listener and its reset key alive after the connection state is gone.
    co_await listener.context().sleep_for(2s);
    listener.context().stop();
}

pace::task<void> expect_reset(pace::io_context& io, pace::tls::config settings, pace::udp::endpoint remote)
{
    quic::connection conn(io, settings);
    co_await conn.connect(remote, "localhost");
    auto ready = co_await conn.accept_stream();
    require(pace::as_string_view(co_await pace::read_exact(ready, 5)) == "ready", "missing reset synchronization");
    co_await io.sleep_for(150ms);
    auto probe = [&]() -> pace::task<void>
    {
        auto stream = co_await conn.open_stream();
        co_await stream.write_all(pace::as_bytes("request after loss of state"));
        std::array<std::byte, 1> byte{};
        co_await stream.read_some(byte);
    };
    auto result = co_await pace::as_result(probe());
    require(!result && result.error() == std::errc::connection_aborted, "peer did not recognize stateless reset");
    io.stop();
}

int run_peer(int argc, char** argv)
{
    try
    {
        pace::io_context io;
        const std::string_view command(argv[1]);
        if (command.ends_with("-server"))
        {
            pace::tls::config cfg;
            cfg.tickets = std::make_shared<pace::tls::ticket_keys>();
            cfg.max_early_data = 512;
            cfg.groups = {pace::crypto::named_group::x25519};
            pace::tls::config settings = cfg;
            const auto dir = pace::test::certificates();
            settings.identity = pace::crypto::credentials::from_pem_files(
                (dir / "localhost.pem").string(),
                (dir / "localhost-key.pem").string()
            );
            quic::transport_options transport;
            transport.require_retry = true;
            transport.versions = {pace::quic::version::v2, pace::quic::version::v1};
            quic::listener listener(io, {"127.0.0.1", 0}, settings, transport);
            std::cout << listener.local_endpoint().port << std::endl;
            io.spawn(command == "--reset-server" ? forget_connection(listener) : serve(listener));
            io.run();
        }
        else
        {
            require(argc == 3, "missing interop server port");
            pace::udp::endpoint remote{"127.0.0.1", static_cast<std::uint16_t>(std::stoul(argv[2]))};
            if (command == "--reset-client")
            {
                pace::tls::config settings;
                settings.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(
                    (pace::test::certificates() / "ca.pem").string()
                );
                io.spawn(expect_reset(io, std::move(settings), std::move(remote)));
            }
            else
            {
                io.spawn(request(io, std::move(remote)));
            }
            io.run();
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

const pace::test::command reset_server{"--reset-server", run_peer};
const pace::test::command reset_client{"--reset-client", run_peer};
const pace::test::command server_command{"--resumption-server", run_peer};
const pace::test::command client_command{"--resumption-client", run_peer};
} // namespace
