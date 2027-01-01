#include <pace/quic/custom_policies.hpp>
#include <pace/quic/listener_group.hpp>
#include <pace/runtime.hpp>
#include <pace/runtime/operation.hpp>
#include "quic/driver.hpp"
#include "quic/transport/workers.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <cerrno>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif

namespace
{
using namespace std::chrono_literals;
namespace quic = pace::quic;
using pace::test::require;

pace::tls::config server_tls()
{
    pace::tls::config config;
    const auto certs = pace::test::certificates();
    config.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    return config;
}

pace::tls::config client_tls()
{
    pace::tls::config config;
    config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(
        (pace::test::certificates() / "ca.pem").string()
    );
    return config;
}

// Counts the Retry packets a client receives and keeps the destination connection ID of the last short header packet
// it sent: the connection ID the server issued.
struct observer
{
    static inline std::atomic<unsigned> retries{0};
    // One destination per client. A late packet from another connection
    // in this io_context must not overwrite the ID under observation.
    std::shared_ptr<std::vector<std::byte>> issued{};
    std::size_t issued_length{};

    bool encode(std::vector<std::byte>& datagram)
    {
        if (!datagram.empty() && (std::to_integer<unsigned>(datagram[0]) & 0x80U) == 0 && issued
            && datagram.size() > issued_length)
        {
            issued->assign(datagram.begin() + 1, datagram.begin() + 1 + static_cast<std::ptrdiff_t>(issued_length));
        }
        return true;
    }

    bool decode(std::vector<std::byte>& datagram)
    {
        // A QUIC v1 Retry: long header, type 3.
        if (!datagram.empty() && (std::to_integer<unsigned>(datagram[0]) & 0xf0U) == 0xf0U)
        {
            ++retries;
        }
        return true;
    }
};

struct observed : quic::default_policies
{
    using packet_transform = observer;
};

struct routed : quic::default_policies
{
    using connection_id = quic::cid::quic_lb;
};

// A listener group on its own runtime: every worker accepts connections and answers each stream the client finishes
// with "<worker> <client port>", as the worker sees them.
template <class Policies = quic::default_policies>
class group_server
{
public:
    template <class Make>
    group_server(std::size_t workers, Make make)
        : runtime_(workers)
        , group_(make(runtime_))
        , accepted_(workers)
    {
        for (std::size_t index = 0; index < workers; ++index)
        {
            runtime_.context(index).spawn(serve((*group_)[index], index));
        }
        thread_ = std::thread(
            [this]
            {
                try
                {
                    runtime_.run();
                }
                catch (const std::exception& e)
                {
                    std::cerr << "listener group runtime: " << e.what() << '\n';
                }
            }
        );
    }

    group_server(const group_server&) = delete;
    group_server& operator=(const group_server&) = delete;

    ~group_server()
    {
        runtime_.stop();
        thread_.join();
        // After the runtime has stopped, as the group requires.
        group_.reset();
    }

    quic::basic_listener_group<Policies>& group()
    {
        return *group_;
    }

    pace::udp::endpoint endpoint() const
    {
        return group_->local_endpoint();
    }

    unsigned accepted(std::size_t worker) const
    {
        return accepted_[worker].load();
    }

    // Runs `work` on worker `index` and waits for it.
    template <class Work>
    void on_worker(std::size_t index, Work work)
    {
        std::promise<void> done;
        runtime_.context(index).post(
            [&]
            {
                work((*group_)[index]);
                done.set_value();
            }
        );
        done.get_future().wait();
    }

private:
    static pace::task<void> respond(quic::basic_connection<Policies> connection, std::size_t worker)
    {
        try
        {
            for (;;)
            {
                auto request = co_await connection.accept_stream();
                std::array<std::byte, 64> buffer{};
                std::string text;
                for (;;)
                {
                    const auto count = co_await request.read_some(buffer);
                    if (count == 0)
                    {
                        break;
                    }
                    text.append(pace::as_string_view(std::span(buffer).first(count)));
                }
                if (text == "bulk")
                {
                    // Four MiB before the answer: more packets than a relay worker may hand over at once.
                    const std::string block(64 * 1024, 'x');
                    for (int i = 0; i < 64; ++i)
                    {
                        co_await request.write_all(pace::as_bytes(block));
                    }
                }
                const auto reply = std::to_string(worker) + " " + std::to_string(connection.remote_endpoint().port);
                co_await request.write_all(pace::as_bytes(reply));
                request.finish_write();
                co_await request.drain();
            }
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): the client went away
        {
        }
    }

    pace::task<void> serve(quic::basic_listener<Policies>& listener, std::size_t worker)
    {
        try
        {
            for (;;)
            {
                auto connection = co_await listener.accept();
                ++accepted_[worker];
                pace::this_context().spawn(respond(std::move(connection), worker));
            }
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): the listener closed
        {
        }
    }

    pace::runtime runtime_;
    std::unique_ptr<quic::basic_listener_group<Policies>> group_;
    std::vector<std::atomic<unsigned>> accepted_;
    std::thread thread_;
};

struct answer
{
    std::size_t worker{};
    std::uint16_t port{};
};

// One request on a new stream: which worker answered, and the client port it saw. `bulk` asks for 4 MiB first.
pace::task<answer> ask(quic::connection_base& client, bool bulk = false)
{
    auto request = co_await client.open_stream();
    co_await request.write_all(pace::as_bytes(bulk ? "bulk" : "?"));
    request.finish_write();
    std::string reply;
    std::array<std::byte, 64> buffer{};
    for (;;)
    {
        const auto count = co_await request.read_some(buffer);
        if (count == 0)
        {
            break;
        }
        reply.append(pace::as_string_view(std::span(buffer).first(count)));
    }
    if (bulk)
    {
        require(reply.size() > 4 * 1024 * 1024 && reply.find_first_not_of('x') == 4 * 1024 * 1024, "4 MiB arrived");
        reply.erase(0, 4 * 1024 * 1024);
    }
    const auto space = reply.find(' ');
    require(space != std::string::npos, "a reply names the worker and the port");
    co_return answer{
        std::stoul(reply.substr(0, space)),
        static_cast<std::uint16_t>(std::stoul(reply.substr(space + 1)))
    };
}

template <class Policies = quic::default_policies>
auto make_group(quic::transport_options transport = {}, quic::listener_group_options options = {})
{
    return [transport, options](pace::runtime& workers)
    {
        return std::make_unique<quic::basic_listener_group<Policies>>(
            workers,
            pace::udp::endpoint{"127.0.0.1", 0},
            server_tls(),
            transport,
            options
        );
    };
}

template <class Policies>
std::size_t busy_workers(const group_server<Policies>& server, std::size_t workers)
{
    std::size_t busy = 0;
    for (std::size_t index = 0; index < workers; ++index)
    {
        busy += server.accepted(index) != 0;
    }
    return busy;
}

// Connects `count` clients and checks that every one keeps its worker after moving to a new port. Returns the workers
// that answered.
template <class Policies>
std::set<std::size_t> migrate_clients(group_server<Policies>& server, unsigned count)
{
    std::set<std::size_t> workers;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            for (unsigned i = 0; i < count; ++i)
            {
                quic::connection client(io, client_tls());
                co_await pace::with_deadline(
                    pace::deadline::after(10s),
                    client.connect(server.endpoint(), "localhost")
                );
                const auto before = co_await pace::with_deadline(pace::deadline::after(10s), ask(client));
                co_await pace::with_deadline(pace::deadline::after(10s), client.rebind({"127.0.0.1", 0}));
                const auto after = co_await pace::with_deadline(pace::deadline::after(10s), ask(client));
                require(after.worker == before.worker, "a migrated connection keeps its worker");
                require(after.port == client.local_endpoint().port, "the worker saw the new client port");
                require(after.port != before.port, "the client moved to a new port");
                workers.insert(before.worker);
                client.close();
            }
        }
    );
    return workers;
}
} // namespace

TEST_CASE("a QUIC listener group spreads connections across its workers")
{
    constexpr std::size_t workers = 4;
    group_server server(workers, make_group());
    REQUIRE(server.group().size() == workers);
    CHECK(server.endpoint().port != 0);
    MESSAGE("routing diagnostic: " << server.group().routing_diagnostic());
    std::set<std::size_t> answered;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            std::vector<quic::connection> clients;
            for (int i = 0; i < 16; ++i)
            {
                clients.push_back(
                    co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        quic::connect(io, client_tls(), server.endpoint(), "localhost")
                    )
                );
                const auto reply = co_await pace::with_deadline(pace::deadline::after(10s), ask(clients.back()));
                require(reply.port == clients.back().local_endpoint().port, "the worker saw the client's port");
                answered.insert(reply.worker);
            }
            for (auto& client : clients)
            {
                client.close();
            }
        }
    );
    CHECK(answered.size() >= 2);
    CHECK(busy_workers(server, workers) >= 2);
    bool refused = false;
    server.on_worker(
        1,
        [&](quic::listener& listener)
        {
            try
            {
                (void)listener.set_preferred_address({"127.0.0.1", 0});
            }
            catch (const std::logic_error&)
            {
                refused = true;
            }
        }
    );
    CHECK(refused); // The workers share one port; a preferred address would be one worker's alone.
    unsigned total = 0;
    for (std::size_t index = 0; index < workers; ++index)
    {
        total += server.accepted(index);
    }
    CHECK(total == 16);
}

TEST_CASE("balancing client Initials keeps each established QUIC connection on its worker")
{
    constexpr std::size_t workers = 4;
    group_server server(workers, make_group({}, {.balance_initial = true}));
    const bool steered = server.group().routing() == quic::worker_routing::kernel;
    MESSAGE("initial placement with kernel steering: " << steered);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            std::vector<quic::connection> clients;
            std::array<std::size_t, workers> load{};
            std::array<std::size_t, 3 * workers> owners{};
            for (auto& owner : owners)
            {
                clients.push_back(
                    co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        quic::connect(io, client_tls(), server.endpoint(), "localhost")
                    )
                );
                const auto reply = co_await pace::with_deadline(pace::deadline::after(10s), ask(clients.back()));
                require(reply.worker < workers, "the responding worker exists");
                require(reply.port == clients.back().local_endpoint().port, "handoff preserves the peer address");
                owner = reply.worker;
                ++load[owner];
            }
            if (steered)
            {
                // The client's random ID is 12 bytes. Worker IDs have an extra byte.
                for (const auto count : load)
                {
                    CHECK(count == 3);
                }
            }
            for (std::size_t i = 0; i < clients.size(); ++i)
            {
                const auto again = co_await pace::with_deadline(pace::deadline::after(10s), ask(clients[i]));
                CHECK(again.worker == owners[i]);
                clients[i].close();
            }
        }
    );
    CHECK(server.group().dropped_datagrams() == 0);
}

TEST_CASE("a connection that moves to a new client port stays with its worker")
{
    group_server server(4, make_group());
    CHECK(migrate_clients(server, 8).size() >= 2);
#if defined(__linux__)
    if (server.group().routing() == quic::worker_routing::kernel)
    {
        // The eBPF program steered every datagram to its worker's socket.
        CHECK(server.group().forwarded_datagrams() == 0);
    }
#endif
}

TEST_CASE("a listener group forwards datagrams in the process when the kernel does not route them")
{
    group_server server(4, make_group({}, {.kernel_routing = false, .balance_initial = true}));
    CHECK(server.group().routing() == quic::worker_routing::forwarding);
    // The diagnostic names the first reason: without SO_REUSEPORT (Windows) the group always has one socket.
    const auto diagnostic = server.group().routing_diagnostic();
#if defined(_WIN32)
    CHECK(diagnostic.find("one socket") != std::string::npos);
#else
    CHECK(diagnostic.find("disabled") != std::string::npos);
#endif
    CHECK(migrate_clients(server, 8).size() >= 2);
    // Eight clients on two ports each: some datagram reached a socket of another worker.
    CHECK(server.group().forwarded_datagrams() > 0);
}

TEST_CASE("a single-socket listener group receives and sends for every worker from the first one")
{
    // The mode of platforms without SO_REUSEPORT (Windows).
    constexpr std::size_t workers = 3;
    group_server server(workers, make_group({}, {.single_socket = true, .balance_initial = true}));
    CHECK(server.group().routing() == quic::worker_routing::forwarding);
    CHECK(server.group().routing_diagnostic().find("one socket") != std::string::npos);
    CHECK(migrate_clients(server, 8).size() >= 2);
    CHECK(busy_workers(server, workers) >= 2);
    CHECK(server.group().forwarded_datagrams() > 0);
}

TEST_CASE("multipath paths of a listener group's connection reach its worker")
{
    const quic::transport_options transport{.initial_max_path_id = 2};
    for (const bool single : {false, true})
    {
        CAPTURE(single);
        group_server server(4, make_group(transport, {.kernel_routing = false, .single_socket = single}));
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                for (int i = 0; i < 4; ++i)
                {
                    quic::connection client(io, client_tls(), transport);
                    co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        client.connect(server.endpoint(), "localhost")
                    );
                    require(client.multipath_negotiated(), "multipath negotiated");
                    const auto first = co_await pace::with_deadline(pace::deadline::after(10s), ask(client));
                    const auto path = co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        client.add_path({"127.0.0.1", 0}, server.endpoint())
                    );
                    client.set_path_backup(0);
                    const auto second = co_await pace::with_deadline(pace::deadline::after(10s), ask(client));
                    require(second.worker == first.worker, "both paths reach the connection's worker");
                    require(client.statistics(path).has_value(), "the new path is validated");
                    client.close();
                }
            }
        );
    }
}

TEST_CASE("a listener group answers for a worker that closed with a stateless reset the client accepts")
{
    for (const bool single : {false, true})
    {
        CAPTURE(single);
        constexpr std::size_t workers = 4;
        group_server server(workers, make_group({}, {.single_socket = single}));
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                std::vector<quic::connection> clients;
                std::optional<std::size_t> owner;
                for (int i = 0; i < 32 && !owner; ++i)
                {
                    clients.push_back(
                        co_await pace::with_deadline(
                            pace::deadline::after(10s),
                            quic::connect(io, client_tls(), server.endpoint(), "localhost")
                        )
                    );
                    // Worker 0 holds the only socket of a single-socket group.
                    if (const auto reply = co_await ask(clients.back()); reply.worker != 0)
                    {
                        owner = reply.worker;
                    }
                }
                require(owner.has_value(), "a client reached a worker other than the first");
                auto& client = clients.back();
                // The worker forgets its connections without telling the clients.
                server.on_worker(*owner, [](quic::listener& listener) { listener.close(); });
                const auto start = std::chrono::steady_clock::now();
                std::error_code failure;
                try
                {
                    (void)co_await pace::with_deadline(pace::deadline::after(10s), ask(client));
                }
                catch (const std::system_error& error)
                {
                    failure = error.code();
                }
                // The idle timeout is 30 s: only a stateless reset ends the connection this soon.
                require(failure == std::errc::connection_aborted, "the client accepted the stateless reset");
                require(std::chrono::steady_clock::now() - start < 5s, "the reset came at once");
                for (auto& other : clients)
                {
                    other.close();
                }
            }
        );
    }
}

TEST_CASE("Retry and NEW_TOKEN tokens of a listener group validate at every worker")
{
    for (const bool single : {false, true})
    {
        CAPTURE(single);
        constexpr std::size_t workers = 4;
        group_server server(workers, make_group({.require_retry = true}, {.single_socket = single}));
        observer::retries = 0;
        std::set<std::size_t> answered;
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                // Copies of these options share one token cache.
                const quic::transport_options transport;
                unsigned first = 0;
                for (int i = 0; i < 9; ++i)
                {
                    quic::basic_connection<observed> client(io, client_tls(), transport);
                    co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        client.connect(server.endpoint(), "localhost")
                    );
                    // The first client has no token yet and is sent a Retry, one for each datagram of its first
                    // flight; each later one brings the NEW_TOKEN token the connection before it received, from
                    // whichever worker served that one.
                    if (i == 0)
                    {
                        first = observer::retries;
                        require(first >= 1, "the first client was sent a Retry");
                    }
                    require(observer::retries == first, "only the first client was sent a Retry");
                    answered.insert((co_await pace::with_deadline(pace::deadline::after(10s), ask(client))).worker);
                    client.close();
                }
            }
        );
        CHECK(answered.size() >= 2);
    }
}

TEST_CASE("a listener group routes the QUIC-LB connection IDs of its issuer across a rotation")
{
    constexpr std::size_t workers = 4;
    const std::vector<std::byte> first_server{std::byte{0}, std::byte{7}}, second_server{std::byte{0}, std::byte{9}};
    const quic::cid::lb_config first(quic::cid::lb_options{.rotation = 0, .server_id_size = 2, .nonce_size = 8});
    const quic::cid::lb_config second(quic::cid::lb_options{.rotation = 1, .server_id_size = 2, .nonce_size = 8});
    quic::cid::quic_lb issuer(first, first_server);
    group_server<routed> server(
        workers,
        [&](pace::runtime& runtime)
        {
            return std::make_unique<quic::basic_listener_group<routed>>(
                runtime,
                pace::udp::endpoint{"127.0.0.1", 0},
                server_tls(),
                issuer,
                quic::transport_options{},
                quic::listener_group_options{.kernel_routing = false}
            );
        }
    );
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            std::vector<quic::basic_connection<observed>> clients;
            std::set<std::size_t> answered;
            const auto connect = [&](const quic::cid::lb_config& config,
                                     const std::vector<std::byte>& server_id) -> pace::task<void>
            {
                for (int i = 0; i < 6; ++i)
                {
                    auto issued = std::make_shared<std::vector<std::byte>>();
                    clients.emplace_back(io, client_tls(), observer{issued, config.cid_size() + 1});
                    co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        clients.back().connect(server.endpoint(), "localhost")
                    );
                    const auto reply = co_await pace::with_deadline(pace::deadline::after(10s), ask(clients.back()));
                    answered.insert(reply.worker);
                    // Before inspecting the new ID, let an older client send
                    // again. Its ACKs can also race the observed request.
                    if (i == 0 && clients.size() > 1)
                    {
                        (void)co_await pace::with_deadline(pace::deadline::after(10s), ask(clients.front()));
                    }
                    const auto& id = *issued;
                    require(id.size() == config.cid_size() + 1, "the client addressed a routable connection ID");
                    require(config.decode(id) == server_id, "an external load balancer decodes the server ID");
                    require(std::to_integer<std::size_t>(id.back()) == reply.worker, "the last octet names the worker");
                    require(
                        (std::to_integer<unsigned>(id.front()) & 31U) + 1 == id.size(),
                        "the first octet encodes the whole length"
                    );
                }
            };
            co_await connect(first, first_server);
            issuer.rotate(second, second_server);
            co_await connect(second, second_server);
            // The connections from before the rotation still reach their workers.
            for (std::size_t i = 0; i < 6; ++i)
            {
                (void)co_await pace::with_deadline(pace::deadline::after(10s), ask(clients[i]));
            }
            require(answered.size() >= 2, "the connections spread across the workers");
            for (auto& client : clients)
            {
                client.close();
            }
        }
    );
}

TEST_CASE("a listener group rejects what it cannot serve")
{
    pace::runtime workers(2);

    struct long_ids : quic::default_policies
    {
        using connection_id = quic::cid::quic_lb;
    };

    const quic::cid::lb_config twenty(quic::cid::lb_options{.server_id_size = 4, .nonce_size = 15});
    REQUIRE(twenty.cid_size() == 20);
    CHECK_THROWS_AS(
        quic::basic_listener_group<long_ids>(
            workers,
            {"127.0.0.1", 0},
            server_tls(),
            quic::cid::quic_lb(twenty, std::vector<std::byte>(4)),
            {}
        ),
        std::invalid_argument
    );
    pace::runtime too_many(257);
    CHECK_THROWS_AS(quic::listener_group(too_many, {"127.0.0.1", 0}, server_tls()), std::invalid_argument);
    quic::listener_group group(workers, {"127.0.0.1", 0}, server_tls());
    CHECK_THROWS_AS((void)group[2], std::out_of_range);
#if defined(__linux__)
    // On Linux the diagnostic explains a fallback; NAS-style hosts without CAP_BPF report the bpf() error.
    const std::string routing = group.routing() == quic::worker_routing::kernel ? "kernel" : "forwarding";
    MESSAGE("routing: " << routing << ", " << group.routing_diagnostic());
    if (group.routing() == quic::worker_routing::forwarding)
    {
        CHECK(group.routing_diagnostic().find("bpf") != std::string::npos);
    }
    else
    {
        CHECK(group.routing_diagnostic().empty());
    }
#else
    CHECK(group.routing() == quic::worker_routing::forwarding);
    CHECK_FALSE(group.routing_diagnostic().empty());
#endif
}

namespace
{
// The engines of a two-worker group on one context, without listeners.
std::vector<std::shared_ptr<quic::detail::engine>> group_engines(
    pace::io_context& io,
    const std::shared_ptr<quic::detail::worker_group>& group
)
{
    namespace detail = quic::detail;
    std::vector<std::shared_ptr<detail::engine>> workers;
    for (std::size_t index = 0; index < group->members.size(); ++index)
    {
        auto engine = std::make_shared<detail::engine>(
            io,
            index == 0 ? pace::udp::endpoint{"127.0.0.1", 0} : workers.front()->port->local,
            std::make_shared<detail::configuration>(server_tls(), detail::role::server),
            detail::engine_access::factory<quic::default_policies>(
                [] { return quic::cid::random{}; },
                {},
                [] { return quic::transform::identity{}; },
                group->socket_for(index)
            ),
            detail::group_member{group, index}
        );
        group->attach(index, engine);
        workers.push_back(std::move(engine));
    }
    return workers;
}

// A long header packet of `version` and `type` whose destination connection ID has `length` octets, the last `last`.
std::vector<std::byte> long_packet(std::uint32_t version, unsigned type, std::size_t length, std::byte last)
{
    std::vector<std::byte> datagram(1200);
    datagram[0] = static_cast<std::byte>(0xc0U | (type << 4));
    for (int i = 0; i < 4; ++i)
    {
        datagram[1 + i] = static_cast<std::byte>(version >> (24 - 8 * i));
    }
    datagram[5] = static_cast<std::byte>(length);
    datagram[5 + length] = last;
    return datagram;
}
} // namespace

TEST_CASE("where the kernel spreads by address, a client's first packets stay with the worker that receives them")
{
    namespace detail = quic::detail;
    pace::io_context io;
    auto group =
        std::make_shared<detail::worker_group>(2, quic::listener_group_options{.kernel_routing = false}, false);
    const auto workers = group_engines(io, group);
    const auto length = group->cid_length;
    const pace::udp::endpoint peer{"127.0.0.1", 9};
    // A client-chosen connection ID of the group's length whose last octet names the second worker.
    const auto v1_initial = long_packet(1, 0, length, std::byte{1});
    const auto v1_early = long_packet(1, 1, length, std::byte{1});
    const auto v2_initial = long_packet(0x6b3343cf, 1, length, std::byte{1});
    const auto handshake = long_packet(1, 2, length, std::byte{1});
    group->spread = false;
    CHECK_FALSE(group->route(0, v1_initial, peer, {}));
    CHECK_FALSE(group->route(0, v1_early, peer, {}));
    CHECK_FALSE(group->route(0, v2_initial, peer, {}));
    CHECK(group->forwarded == 0);
    // A Handshake packet carries a connection ID the server issued.
    CHECK(group->route(0, handshake, peer, {}));
    CHECK(group->forwarded == 1);
    // Where one socket receives every datagram, they go to the worker their connection ID names.
    group->spread = true;
    CHECK(group->route(0, v1_initial, peer, {}));
    CHECK(group->forwarded == 2);
    for (const auto& engine : workers)
    {
        engine->close();
    }
}

#if defined(__linux__)
TEST_CASE("classic Linux reuseport steering selects a socket from the QUIC payload")
{
    namespace detail = quic::detail;
    pace::io_context io;
    pace::udp::endpoint local{"127.0.0.1", 0};
    std::vector<pace::udp::socket> receivers;
    std::array<pollfd, 3> slots{};
    for (auto& slot : slots)
    {
        auto& socket =
            receivers.emplace_back(detail::open_group_socket(io, local, {}, detail::group_socket::reuse_port));
        local = socket.local_endpoint();
        slot = {socket.native_handle(), POLLIN, 0};
    }
    const pace::udp::socket sender(io, pace::udp::endpoint{"127.0.0.1", 0});
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(local.port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const auto receive = [&](std::span<const std::byte> packet) -> std::size_t
    {
        const auto sent = ::sendto(
            sender.native_handle(),
            packet.data(),
            packet.size(),
            0,
            reinterpret_cast<const sockaddr*>(&address),
            sizeof(address)
        );
        require(sent == static_cast<ssize_t>(packet.size()), "send loopback datagram");
        require(::poll(slots.data(), slots.size(), 1000) == 1, "one listener received the datagram");
        for (std::size_t i = 0; i < slots.size(); ++i)
        {
            if ((slots[i].revents & POLLIN) != 0)
            {
                std::array<std::byte, 1200> buffer{};
                require(::recv(slots[i].fd, buffer.data(), buffer.size(), MSG_DONTWAIT) == sent, "consume datagram");
                return i;
            }
        }
        return slots.size();
    };
    const auto fallback = receive(long_packet(1, 0, 12, std::byte{}));
    REQUIRE(fallback < slots.size());
    std::vector<std::byte> short_header;
    for (const auto length : {2U, 13U, 20U})
    {
        CAPTURE(length);
        const auto code = detail::attach_index_steering(slots[0].fd, length);
        if (code == ENOPROTOOPT || code == EPERM || code == EACCES || code == EOPNOTSUPP)
        {
            MESSAGE("classic socket selection unavailable on this host, errno " << code);
            return;
        }
        REQUIRE(code == 0);
        short_header.assign(1 + length, std::byte{});
        short_header.front() = std::byte{0x40};
        for (std::size_t i = 0; i < slots.size(); ++i)
        {
            short_header.back() = static_cast<std::byte>(i);
            CHECK(receive(short_header) == i);
            CHECK(receive(long_packet(1, 0, length, short_header.back())) == i);
        }
        CHECK(receive(std::span(short_header).first(length)) == fallback);
        CHECK(receive(long_packet(1, 0, 12, std::byte{1})) == fallback);
        CHECK(receive(long_packet(1, 0, length, std::byte{255})) == fallback);
        const auto packet = long_packet(1, 0, length, std::byte{2});
        CHECK(receive(std::span(packet).first(5 + length)) == fallback);
    }
    // Linux fills the vacant index with the last bound socket.
    receivers[1].close();
    slots[1].fd = -1;
    short_header.back() = std::byte{1};
    CHECK(receive(short_header) == 2);
}
#endif

TEST_CASE("a balanced group rechecks a Retry ID when reuseport delivers it to another worker")
{
    namespace detail = quic::detail;
    pace::io_context io;
    auto group =
        std::make_shared<detail::worker_group>(2, quic::listener_group_options{.kernel_routing = false}, false);
    const auto workers = group_engines(io, group);
    group->spread = false;
    group->initial = std::make_shared<detail::initial_table>();
    group->initial->load.resize(2);
    group->routing = quic::worker_routing::kernel;
    const pace::udp::endpoint peer{"127.0.0.1", 9};
    for (const auto version : {1U, 0x6b3343cfU})
    {
        for (const auto type : {0U, 1U})
        {
            const auto packet = long_packet(version, type + (version == 1 ? 0U : 1U), group->cid_length, std::byte{1});
            CHECK_FALSE(group->route(1, packet, peer, {}));
            CHECK(group->route(0, packet, peer, {}));
        }
    }
    CHECK(group->members[1]->inbox.size() == 4);
    CHECK(group->initial->routes.empty());
    workers[1]->close();
    CHECK_FALSE(group->route(0, long_packet(1, 0, group->cid_length, std::byte{1}), peer, {}));
    workers[0]->close();
}

TEST_CASE("client Initial reservations follow the full ID and release on rejection and queue drop")
{
    namespace detail = quic::detail;
    pace::io_context io;
    auto group =
        std::make_shared<detail::worker_group>(2, quic::listener_group_options{.kernel_routing = false}, false);
    const auto workers = group_engines(io, group);
    REQUIRE_FALSE(group->initial);
    // Exercise kernel steering decisions on hosts without the Linux socket option.
    group->spread = false;
    group->initial = std::make_shared<detail::initial_table>();
    auto& table = *group->initial;
    table.load.resize(2);
    const pace::udp::endpoint peer{"127.0.0.1", 9};
    const auto v1 = long_packet(1, 0, 12, std::byte{11});
    const auto v2 = long_packet(0x6b3343cf, 1, 12, std::byte{22});
    const auto early = long_packet(0x6b3343cf, 2, 12, std::byte{22});
    CHECK_FALSE(group->route(0, v1, peer, {}));
    group->routing = quic::worker_routing::kernel;
    CHECK_FALSE(group->route(0, early, peer, {}));
    CHECK_FALSE(group->route(0, long_packet(1, 0, group->cid_length, std::byte{0}), peer, {}));
    CHECK_FALSE(group->route(0, std::span(v1).first(97), peer, {}));
    CHECK_FALSE(group->route(0, std::span(v1).first(7), peer, {}));
    CHECK(table.routes.empty());

    // The synthetic Initial fails validation. A local rejection releases its slot.
    CHECK(group->route(0, v1, peer, {}));
    CHECK(table.routes.empty());
    // Model one live connection on the receiving worker.
    auto here = group->assign(0, v1);
    REQUIRE(here);
    REQUIRE(table.load[0] == 1);
    CHECK(group->route(0, v2, peer, {}));
    CHECK(group->route(0, v2, peer, {}));
    CHECK(group->route(0, early, peer, {}));
    REQUIRE(group->members[1]->inbox.size() == 3);
    CHECK(table.load[1] == 1);
    CHECK(table.routes.size() == 2);
    auto different = v2;
    different[6] = std::byte{1};
    CHECK(group->route(0, different, peer, {}));
    CHECK(group->members[1]->inbox.size() == 3);
    CHECK(table.routes.size() == 2);
    here.reset();
    CHECK(group->route(0, early, peer, {}));
    REQUIRE(group->members[1]->inbox.size() == 4);
    // Even a full queue must give up its references immediately.
    group->members[1]->inbox.resize(detail::worker_group::queue_limit);
    CHECK(group->route(0, v2, peer, {}));
    CHECK(group->dropped == 1);
    CHECK(table.load[1] == 1);
    // Closing the target discards queued reservations with their datagrams.
    workers[1]->close();
    CHECK(table.load[1] == 0);
    CHECK(table.routes.empty());
    workers[0]->close();
}

TEST_CASE("workers reserve one slot per QUIC client ID under concurrent first flights")
{
    namespace detail = quic::detail;
    constexpr std::size_t count = 4, clients = 32;
    detail::worker_group group(count, {}, false);
    group.initial = std::make_shared<detail::initial_table>();
    auto& table = *group.initial;
    table.load.resize(count);
    for (auto& worker : group.members)
    {
        worker->state = detail::worker_group::member::phase::open;
    }
    std::array<std::vector<std::unique_ptr<detail::initial_assignment>>, count> held;
    auto parallel = [&](auto work)
    {
        std::array<std::future<void>, count> active;
        for (std::size_t i = 0; i < count; ++i)
        {
            active[i] = std::async(std::launch::async, work, i);
        }
        for (auto& future : active)
        {
            future.get();
        }
    };
    parallel(
        [&](std::size_t i)
        {
            for (std::size_t j = 0; j < clients; ++j)
            {
                const auto id = static_cast<std::byte>((j + i) % clients);
                held[i].push_back(group.assign(i, long_packet(1, 0, 12, id)));
            }
        }
    );
    REQUIRE(table.routes.size() == clients);
    for (const auto load : table.load)
    {
        CHECK(load == clients / count);
    }
    for (const auto& route : table.routes)
    {
        CHECK(route.second.references == count);
    }
    parallel([&](std::size_t i) { held[i].clear(); });
    CHECK(table.routes.empty());
    for (const auto load : table.load)
    {
        CHECK(load == 0);
    }
}

TEST_CASE("the other workers of a listener group check a stateless reset the receiving worker cannot match")
{
    namespace detail = quic::detail;
    pace::io_context io;
    auto group =
        std::make_shared<detail::worker_group>(2, quic::listener_group_options{.kernel_routing = false}, false);
    auto workers = group_engines(io, group);
    // A connection of the second worker knows its peer's reset token.
    const pace::udp::endpoint peer{"127.0.0.1", 9};
    auto connection = workers[1]->make_connection(workers[1]);
    connection->peer = peer;
    std::array<std::byte, 16> token{};
    pace::crypto::random_bytes(token);
    (void)workers[1]->register_reset(token, connection);
    // The peer's stateless reset reaches the first worker, under a connection ID that names neither.
    std::vector<std::byte> reset(40);
    pace::crypto::random_bytes(reset);
    reset.front() = std::byte{0x40};
    reset[workers.front()->cid_length] = std::byte{0xff};
    std::ranges::copy(token, reset.end() - 16);
    workers.front()->receive<false>(workers.front()->port, peer, reset, 0);
    io.spawn(
        [](pace::io_context& context) -> pace::task<void>
        {
            co_await context.sleep_for(50ms);
            context.stop();
        }(io)
    );
    io.run();
    CHECK_FALSE(connection->open);
    CHECK(connection->failure);
    for (auto& engine : workers)
    {
        engine->close();
    }
}

namespace
{
// Runs the steering program on one datagram, as the kernel would for its UDP socket lookup: the context's data starts
// at the UDP header. Returns the socket slot the program selected, if it selected one.
std::optional<std::uint32_t> steer(
    const std::vector<quic::detail::bpf_instruction>& program,
    std::span<const std::byte> datagram
)
{
    std::vector<std::byte> packet(8);
    packet.insert(packet.end(), datagram.begin(), datagram.end());
    std::array<std::byte, 512> stack{};
    constexpr std::uint64_t frame = std::uint64_t{1} << 40; // r10: the end of `stack`.
    std::array<std::uint64_t, 11> r{};
    r[10] = frame;
    const auto memory = [&](std::uint64_t address, std::size_t size)
    {
        require(address >= frame - stack.size() && address + size <= frame, "a stack access");
        return std::span(stack).subspan(static_cast<std::size_t>(address - (frame - stack.size())), size);
    };
    std::optional<std::uint32_t> selected;
    for (std::size_t pc = 0; pc < program.size(); ++pc)
    {
        const auto& in = program[pc];
        const auto immediate = static_cast<std::uint64_t>(static_cast<std::int64_t>(in.immediate));
        const auto jump = [&](bool taken)
        {
            if (taken)
            {
                pc += static_cast<std::size_t>(static_cast<std::ptrdiff_t>(in.offset));
            }
        };
        switch (in.code)
        {
            case 0xb7:
                r[in.dst] = immediate;
                break;
            case 0xbf:
                r[in.dst] = r[in.src];
                break;
            case 0x07:
                r[in.dst] += immediate;
                break;
            case 0x57:
                r[in.dst] &= immediate;
                break;
            case 0x71:
                r[in.dst] =
                    std::to_integer<std::uint64_t>(memory(r[in.src] + static_cast<std::uint64_t>(in.offset), 1)[0]);
                break;
            case 0x63:
            {
                const auto value = static_cast<std::uint32_t>(r[in.src]);
                std::memcpy(memory(r[in.dst] + static_cast<std::uint64_t>(in.offset), 4).data(), &value, 4);
                break;
            }
            case 0x18:
                require(in.src == 1 && pc + 1 < program.size(), "a map reference");
                r[in.dst] = 0;
                ++pc;
                break;
            case 0x15:
                jump(r[in.dst] == immediate);
                break;
            case 0x55:
                jump(r[in.dst] != immediate);
                break;
            case 0x35:
                jump(r[in.dst] >= immediate);
                break;
            case 0x85:
                if (in.immediate == 26) // bpf_skb_load_bytes(ctx, offset, to, length)
                {
                    require(r[1] == 0, "the context");
                    if (r[2] + r[4] > packet.size())
                    {
                        r[0] = static_cast<std::uint64_t>(-14); // -EFAULT
                    }
                    else
                    {
                        std::ranges::copy(std::span(packet).subspan(r[2], r[4]), memory(r[3], r[4]).begin());
                        r[0] = 0;
                    }
                }
                else
                {
                    require(in.immediate == 82 && r[1] == 0 && r[4] == 0, "bpf_sk_select_reuseport(ctx, map, key, 0)");
                    std::uint32_t key{};
                    std::memcpy(&key, memory(r[3], 4).data(), 4);
                    selected = key;
                    r[0] = 0;
                }
                for (unsigned clobbered = 1; clobbered <= 5; ++clobbered)
                {
                    r[clobbered] = 0xdead;
                }
                break;
            case 0x95:
                require(r[0] == 1, "SK_PASS");
                return selected;
            default:
                require(false, "a known opcode");
        }
        require(r[10] == frame, "r10 stays read-only");
    }
    require(false, "the program exits");
    return std::nullopt;
}
} // namespace

TEST_CASE("the eBPF steering program picks the worker the connection ID names, as the forwarding path does")
{
    for (const std::size_t cid_length : {std::size_t{9}, std::size_t{13}, std::size_t{20}})
    {
        for (const std::size_t workers : {std::size_t{2}, std::size_t{5}, std::size_t{256}})
        {
            CAPTURE(cid_length);
            CAPTURE(workers);
            const auto program = quic::detail::steering_program(3, cid_length, workers);
            for (const auto& instruction : program)
            {
                // No back edge: kernels before 5.3 reject one.
                const bool jump =
                    (instruction.code & 0x07) == 0x05 && instruction.code != 0x85 && instruction.code != 0x95;
                CHECK((!jump || instruction.offset >= 0));
            }
            quic::detail::worker_group group(workers, {}, false);
            group.cid_length = cid_length;
            std::mt19937 random(static_cast<unsigned>(cid_length * 1000 + workers));
            for (int trial = 0; trial < 2000; ++trial)
            {
                std::vector<std::byte> datagram(random() % 64);
                for (auto& octet : datagram)
                {
                    octet = static_cast<std::byte>(random());
                }
                // Bias towards datagrams that do name a worker.
                if (datagram.size() > 6 + cid_length && random() % 2 == 0)
                {
                    const bool is_long = random() % 2 == 0;
                    datagram[0] = static_cast<std::byte>(is_long ? 0xc0 : 0x40);
                    if (is_long)
                    {
                        datagram[5] = static_cast<std::byte>(cid_length);
                    }
                    datagram[is_long ? 5 + cid_length : cid_length] = static_cast<std::byte>(random() % (workers + 2));
                }
                const auto expected = group.owner_of(datagram);
                const auto selected = steer(program, datagram);
                REQUIRE(selected.has_value() == expected.has_value());
                if (expected)
                {
                    CHECK(*selected == *expected);
                }
            }
        }
    }
}

TEST_CASE("a single-socket listener group drains its workers in any order")
{
    for (const bool first_closes_first : {true, false})
    {
        CAPTURE(first_closes_first);
        constexpr std::size_t workers = 3;
        group_server server(workers, make_group({}, {.single_socket = true}));
        const auto endpoint = server.endpoint();
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                std::vector<quic::connection> clients;
                std::optional<std::size_t> relay;
                for (int i = 0; i < 32 && !relay; ++i)
                {
                    clients.push_back(
                        co_await pace::with_deadline(
                            pace::deadline::after(10s),
                            quic::connect(io, client_tls(), endpoint, "localhost")
                        )
                    );
                    if (const auto reply = co_await ask(clients.back()); reply.worker != 0)
                    {
                        relay = reply.worker;
                    }
                }
                require(relay.has_value(), "a client reached a relay worker");
                auto& client = clients.back();
                if (first_closes_first)
                {
                    // The first worker's socket stays for the relay workers' connections.
                    server.on_worker(0, [](quic::listener& listener) { listener.close(); });
                    bool open = true;
                    server.on_worker(0, [&](quic::listener& listener) { open = listener.is_open(); });
                    require(!open, "the first worker's listener reports closed");
                    const auto reply = co_await pace::with_deadline(pace::deadline::after(10s), ask(client));
                    require(reply.worker == *relay, "the relay worker still serves its connection");
                    // New connections go to the workers that still accept.
                    for (int i = 0; i < 6; ++i)
                    {
                        quic::connection late(io, client_tls());
                        co_await pace::with_deadline(pace::deadline::after(10s), late.connect(endpoint, "localhost"));
                        const auto answer = co_await pace::with_deadline(pace::deadline::after(10s), ask(late));
                        require(answer.worker != 0, "a relay worker took the new connection");
                        late.close();
                    }
                    for (std::size_t index = 1; index < workers; ++index)
                    {
                        server.on_worker(index, [](quic::listener& listener) { listener.close(); });
                    }
                }
                else
                {
                    for (std::size_t index = 1; index < workers; ++index)
                    {
                        server.on_worker(index, [](quic::listener& listener) { listener.close(); });
                    }
                    server.on_worker(0, [](quic::listener& listener) { listener.close(); });
                }
                // Once every worker has closed, the port is free.
                bool released = false;
                for (int attempt = 0; attempt < 100 && !released; ++attempt)
                {
                    try
                    {
                        pace::udp::socket probe(io, endpoint);
                        released = true;
                    }
                    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): still bound; try again
                    {
                    }
                    if (!released)
                    {
                        co_await io.sleep_for(10ms);
                    }
                }
                require(released, "the single socket closed after the last worker");
                for (auto& other : clients)
                {
                    other.close();
                }
            }
        );
    }
}

TEST_CASE("a relay worker of a single-socket listener group sends a bulk response through the first worker's socket")
{
    constexpr std::size_t workers = 3;
    group_server server(workers, make_group({}, {.single_socket = true}));
    // A small limit, so that the relay worker waits for the first worker's socket as for one that would block.
    auto& shared = quic::detail::listener_group_access::state(server.group());
    shared.relay_limit = 4;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            std::vector<quic::connection> clients;
            for (int i = 0; i < 32; ++i)
            {
                clients.push_back(
                    co_await pace::with_deadline(
                        pace::deadline::after(10s),
                        quic::connect(io, client_tls(), server.endpoint(), "localhost")
                    )
                );
                if ((co_await ask(clients.back())).worker != 0)
                {
                    break;
                }
            }
            const auto reply = co_await pace::with_deadline(pace::deadline::after(30s), ask(clients.back(), true));
            require(reply.worker != 0, "a relay worker sent it");
            for (auto& client : clients)
            {
                client.close();
            }
        }
    );
    CHECK(server.group().dropped_datagrams() == 0);
    CHECK(shared.relay_waits > 0);
}

TEST_CASE("every worker of a listener group applies the group's transport options")
{
    const quic::transport_options transport{.initial_max_streams_bidi = 3, .request_ack_frequency = true};
    group_server server(4, make_group(transport, {.kernel_routing = false}));
    std::set<std::size_t> answered;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            for (int i = 0; i < 12; ++i)
            {
                auto client = co_await pace::with_deadline(
                    pace::deadline::after(10s),
                    quic::connect(io, client_tls(), server.endpoint(), "localhost")
                );
                require(
                    quic::detail::driver::outgoing_bidi_credit(client) == 3,
                    "the worker advertised the group's limit"
                );
                answered.insert((co_await pace::with_deadline(pace::deadline::after(10s), ask(client))).worker);
                client.close();
            }
        }
    );
    CHECK(answered.size() >= 2);
}
