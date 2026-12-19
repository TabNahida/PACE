// Test-only signaling over pipes. Never connect to non-loopback candidates.
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/webrtc.hpp>

#include <iostream>
#include <iterator>

int main(int argc, char** argv)
{
    using namespace pace::webrtc;
    try
    {
        remote_session remote;
        remote.set_description(std::string(std::istreambuf_iterator<char>(std::cin), {}));
        if (remote.candidates().size() != 1 || remote.candidates()[0].address != "127.0.0.1")
        {
            return 2;
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                pace::udp::socket socket(io, {"127.0.0.1", 0});
                const auto local = co_await gather(socket);
                const auto& data = *remote.description();
                const auto role = data.setup == "actpass" ? ice_role::controlled : ice_role::controlling;
                const auto port = socket.local_endpoint().port;
                const bool dtls = argc == 2 && std::string_view(argv[1]) == "--dtls";
                auto identity = pace::crypto::credentials::self_signed_p256();
                data_description offer{
                    local.ice,
                    data.mid,
                    certificate_fingerprint(identity->chain().front()),
                    role == ice_role::controlling ? "actpass" : "active",
                    5000
                };
                const bool echo = argc == 2 && std::string_view(argv[1]) == "--echo";
                if (echo || dtls)
                {
                    std::cout << format_trickle(offer) << std::endl;
                    std::cout << format_candidate(local, 0) << std::endl;
                }
                else
                {
                    std::cout << format_gathered(offer, local) << std::endl;
                }
                auto session = co_await open_udp(std::move(socket), local, remote.peer(), role);
                const auto& result = session.pair();
                if (result.local.port != port || result.local.address != "127.0.0.1" || result.role != role)
                {
                    throw std::runtime_error("incorrect mapped address");
                }
                if (argc == 1)
                {
                    co_return;
                }
                if (echo || dtls)
                {
                    co_await pace::with_task_group(
                        [&](pace::task_group& group) -> pace::task<void>
                        {
                            auto reader = group.spawn(session.run());
                            if (dtls)
                            {
                                auto channel = co_await open_dtls(session, identity, offer, data);
                                auto bytes = co_await channel.receive();
                                if (!bytes || pace::as_string_view(*bytes) != "from OpenSSL")
                                {
                                    throw std::runtime_error("unexpected DTLS application record");
                                }
                                co_await channel.send(pace::as_bytes("from PACE"));
                                co_await channel.close();
                                session.close();
                                co_await std::move(reader);
                                co_return;
                            }
                            co_await session.send(pace::as_bytes("ready"));
                            auto bytes = co_await session.receive();
                            if (!bytes || pace::as_string_view(*bytes) != "from aioice")
                            {
                                throw std::runtime_error("unexpected peer datagram");
                            }
                            co_await session.send(pace::as_bytes("from PACE"));
                            session.close();
                            co_await std::move(reader);
                        }
                    );
                    co_return;
                }
                const bool expiry = std::string_view(argv[1]) == "--expiry";
                try
                {
                    co_await session.run();
                    throw std::runtime_error("unexpected session close");
                }
                catch (const std::system_error& error)
                {
                    if (error.code() != std::errc::permission_denied || session.writable()
                        || session.stats().consent_responses != (expiry ? 0u : 1u))
                    {
                        throw;
                    }
                }
                try
                {
                    co_await session.send(pace::as_bytes("must not send"));
                }
                catch (const std::system_error& error)
                {
                    if (error.code() == std::errc::permission_denied)
                    {
                        co_return;
                    }
                    throw;
                }
                throw std::runtime_error("sent after losing consent");
            }
        );
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
