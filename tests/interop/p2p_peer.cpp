// Peer for p2p_nat.py. Only the two private test networks and their fixed mappings are allowed.
#include <pace/p2p.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>

#include <cstdlib>
#include <iostream>

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return 2;
    }
    const bool first = std::string_view(argv[1]) == "a";
    try
    {
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                using namespace pace::p2p;
                using namespace std::chrono_literals;
                const auto* requested = std::getenv("PACE_IO_BACKEND");
                const std::string_view backend = pace::to_string(io.backend());
                if (requested && std::string_view(requested) != "automatic" && requested != backend)
                {
                    throw std::runtime_error("requested backend unavailable");
                }
                pace::udp::socket socket(io, {first ? "10.11.0.2" : "10.12.0.2", 0});
                const std::vector<pace::udp::endpoint> servers{{"192.0.2.1", 3478}};
                auto local = co_await gather(socket, servers);
                if (local.candidates.size() != 2 || local.candidates.back().type != "srflx")
                {
                    throw std::runtime_error("no server-reflexive mapping");
                }
                const auto& mapping = local.candidates.back();
                std::cout << local.ice.ufrag << ' ' << local.ice.password << ' ' << local.candidates.front().port << ' '
                          << mapping.address << ' ' << mapping.port << std::endl;
                description remote;
                remote.candidates = local.candidates;
                auto& host = remote.candidates.front();
                auto& peer = remote.candidates.back();
                host.address = first ? "10.12.0.2" : "10.11.0.2";
                if (!(std::cin >> remote.ice.ufrag >> remote.ice.password >> host.port >> peer.address >> peer.port)
                    || peer.address != (first ? "192.0.2.3" : "192.0.2.2") || peer.port != (first ? 41003 : 41002))
                {
                    throw std::runtime_error("unexpected peer mapping");
                }
                const auto role = first ? ice_role::controlling : ice_role::controlled;
                auto session = co_await open_udp(std::move(socket), local, remote, role, 5s);
                const auto& pair = session.pair();
                if (pair.local != mapping || pair.remote != peer || pair.role != role)
                {
                    throw std::runtime_error("unexpected nomination");
                }
                std::cout << backend << " selected " << mapping.address << ':' << mapping.port << " -> " << peer.address
                          << ':' << peer.port << std::endl;
                std::string go;
                if (!(std::cin >> go) || go != "go")
                {
                    throw std::runtime_error("missing synchronization");
                }
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto reader = group.spawn(session.run());
                        // Let both sides perform a real randomized consent check
                        // with the public STUN server already gone.
                        co_await io.sleep_for(6500ms);
                        if (!session.stats().consent_responses)
                        {
                            throw std::runtime_error("no authenticated consent response across NAT");
                        }
                        co_await session.send(pace::as_bytes(first ? "from-a" : "from-b"));
                        auto data = co_await pace::with_deadline(pace::deadline::after(2s), session.receive());
                        if (!data || pace::as_string_view(*data) != (first ? "from-b" : "from-a"))
                        {
                            throw std::runtime_error("incorrect direct datagram");
                        }
                        session.close();
                        co_await std::move(reader);
                    }
                );

                // A separate TCP session. Only B has a forwarded listening port.
                std::optional<pace::tcp::listener> listener;
                if (!first)
                {
                    listener.emplace(io, pace::tcp::endpoint{"10.12.0.2", 42003});
                }
                const auto self = make_credentials();
                std::cout << "direct " << self.ufrag << ' ' << self.password << std::endl;
                credentials other;
                if (!(std::cin >> other.ufrag >> other.password))
                {
                    throw std::runtime_error("missing TCP credentials");
                }
                const pace::tcp::endpoint destination{"192.0.2.3", 42003};
                auto stream =
                    co_await (first ? dial_tcp(destination, self, other, 4s) : accept_tcp(*listener, self, other, 4s));
                co_await stream.write_all(pace::as_bytes(first ? "tcp-a" : "tcp-b"));
                auto bytes = co_await pace::with_deadline(pace::deadline::after(2s), stream.read_exact(5));
                if (pace::as_string_view(bytes) != (first ? "tcp-b" : "tcp-a"))
                {
                    throw std::runtime_error("incorrect direct stream");
                }
                std::cout << "tcp" << std::endl;
            }
        );
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
