// The PACE side of tests/interop/webtransport_peers.py: the same exchange as tests/interop/webtransport_go/main.go.
//
//     pace_webtransport_peer server CERTS          prints the UDP port, serves one session on /wt, exits 0 on success
//     pace_webtransport_peer client CERTS HOST:PORT
#include <pace/pace.hpp>

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
namespace wt = webtransport;

// Takes a view, not a std::string: a temporary string for a literal argument would live across the co_await of a
// `check(co_await ..., "...")`, and MSVC then fails to compile the symmetric transfer's tail call (C4737).
void check(bool value, std::string_view what)
{
    if (!value)
    {
        throw std::runtime_error(std::string(what));
    }
}

task<std::string> read_all(wt::stream& stream)
{
    std::string result;
    std::array<std::byte, 4096> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        result += as_string_view(std::span(buffer).first(count));
    }
    co_return result;
}

task<void> serve_session(wt::session& session)
{
    bool reset_seen = false;
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    while (auto datagram = co_await session.receive_datagram())
                    {
                        (void)co_await session.send_datagram(*datagram);
                    }
                }
            );
            (void)group.spawn(
                [&]() -> task<void>
                {
                    while (session.is_open())
                    {
                        std::shared_ptr<wt::stream> incoming;
                        try
                        {
                            incoming = std::make_shared<wt::stream>(co_await session.accept_stream());
                        }
                        catch (const std::system_error&)
                        {
                            co_return; // the session ended
                        }
                        (void)group.spawn(
                            [&session, incoming, &reset_seen]() -> task<void>
                            {
                                std::string text;
                                try
                                {
                                    text = co_await read_all(*incoming);
                                }
                                catch (const std::system_error&)
                                {
                                    // A client stream reset with code 77 must reach this session.
                                    reset_seen = reset_seen || incoming->peer_reset() == 77U;
                                    co_return;
                                }
                                if (incoming->is_unidirectional())
                                {
                                    auto reply = co_await session.open_stream(quic::stream_type::unidirectional);
                                    co_await reply.write_all(as_bytes("uni:" + text));
                                    reply.finish_write();
                                }
                                else
                                {
                                    co_await incoming->write_all(as_bytes(text));
                                    incoming->finish_write();
                                }
                            }
                        );
                    }
                }
            );
            auto pushed = co_await session.open_stream();
            co_await pushed.write_all(as_bytes("from server"));
            pushed.finish_write();
            check(co_await read_all(pushed) == "reply", "server stream reply");
            const auto how = co_await session.closed();
            check(
                how.code == 42 && how.message == "done",
                "session close: code " + std::to_string(how.code) + ", message \"" + how.message + "\""
            );
            check(reset_seen, "the client's stream reset with code 77 did not arrive");
            group.cancel();
        }
    );
}

int run_server(const std::filesystem::path& certs)
{
    bool passed = false;
    pace::run(
        [&](io_context& io) -> task<void>
        {
            tls::config security;
            security.identity = crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h3"};
            quic::listener listener(io, {"127.0.0.1", 0}, security);
            std::cout << listener.local_endpoint().port << std::endl;
            http::router routes;
            routes.add(
                "CONNECT",
                "/wt",
                wt::accept_handler(
                    [&](wt::session& session) -> task<void>
                    {
                        try
                        {
                            check(session.protocol() == "test/1", "selected protocol");
                            co_await serve_session(session);
                            passed = true;
                        }
                        catch (const std::exception& error)
                        {
                            std::cerr << "server session failed: " << error.what() << '\n';
                            throw;
                        }
                    },
                    {.protocols = {"test/1"},
                     .check_origin = [](std::string_view, const http::request&) { return true; }}
                )
            );
            http3::server_options options;
            options.webtransport = true;
            co_await with_task_group(
                {.deadline = deadline::after(20s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes, options); });
                    while (!passed)
                    {
                        co_await io.sleep_for(10ms);
                    }
                    // Let the CONNECT stream's last frames leave.
                    co_await io.sleep_for(200ms);
                    group.cancel();
                }
            );
        }
    );
    return passed ? 0 : 1;
}

int run_client(const std::filesystem::path& certs, const std::string& address)
{
    pace::run(
        [&](io_context& io) -> task<void>
        {
            tls::config trust;
            trust.trust = crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            const auto colon = address.rfind(':');
            auto transport = co_await quic::connect(
                io,
                [&]
                {
                    auto copy = trust;
                    copy.alpn = {"h3"};
                    return copy;
                }(),
                {address.substr(0, colon), static_cast<std::uint16_t>(std::stoi(address.substr(colon + 1)))},
                "localhost"
            );
            auto session = co_await wt::connect(
                std::move(transport),
                "localhost:" + address.substr(colon + 1),
                "/wt",
                {.protocols = {"test/1", "test/2"}}
            );
            check(session.protocol() == "test/1", "selected protocol");
            auto bidi = co_await session.open_stream();
            co_await bidi.write_all(as_bytes("hello"));
            bidi.finish_write();
            check(co_await read_all(bidi) == "hello", "bidirectional echo");
            auto uni = co_await session.open_stream(quic::stream_type::unidirectional);
            co_await uni.write_all(as_bytes("ping"));
            uni.finish_write();
            // The server's own bidirectional stream may arrive before the answer: take both, in either order.
            std::optional<wt::stream> pushed;
            for (bool answered = false; !answered;)
            {
                auto incoming = co_await session.accept_stream();
                if (incoming.is_unidirectional())
                {
                    check(co_await read_all(incoming) == "uni:ping", "unidirectional answer");
                    answered = true;
                }
                else
                {
                    pushed.emplace(std::move(incoming));
                }
            }
            bool echoed = false;
            for (int attempt = 0; attempt < 20 && !echoed; ++attempt)
            {
                (void)co_await session.send_datagram(as_bytes("datagram"));
                try
                {
                    auto datagram = co_await with_deadline(deadline::after(200ms), session.receive_datagram());
                    echoed = datagram && as_string_view(*datagram) == "datagram";
                }
                catch (const std::system_error&)
                {
                }
            }
            check(echoed, "datagram echo");
            if (!pushed)
            {
                pushed.emplace(co_await session.accept_stream());
            }
            check(!pushed->is_unidirectional() && co_await read_all(*pushed) == "from server", "server stream");
            co_await pushed->write_all(as_bytes("reply"));
            pushed->finish_write();
            // A stream reset by the client: the server must still see its session and code.
            auto doomed = co_await session.open_stream();
            co_await doomed.write_all(as_bytes("reset me"));
            doomed.reset(77);
            co_await io.sleep_for(200ms);
            co_await session.close(42, "done");
            (void)co_await with_deadline(deadline::after(2s), session.closed());
        }
    );
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "server" && argc == 3)
        {
            return run_server(argv[2]);
        }
        if (mode == "client" && argc == 4)
        {
            return run_client(argv[2], argv[3]);
        }
        std::cerr << "usage: pace_webtransport_peer server CERTS | client CERTS HOST:PORT\n";
        return 2;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
