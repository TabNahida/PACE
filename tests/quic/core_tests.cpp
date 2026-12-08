// The QUIC protocol core driven directly by a simulated network: no sockets, no io_context and no real time.
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "support/quic_simulator.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <tuple>
#include <vector>

namespace
{
using namespace pace::test::quic_sim;
using core::kind;
using core::role;
namespace quic = pace::quic;
namespace wire = pace::quic::wire;
using buffer = std::vector<std::byte>;

const pace::udp::endpoint server_address{"10.0.0.1", 443}, client_address{"10.0.0.2", 50000};

struct credentials
{
    pace::tls::config server, client;

    credentials()
    {
        const auto certs = pace::test::certificates();
        server.identity = pace::crypto::credentials::from_pem_files(
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        // Trust only the test CA: loading the platform roots would dominate the test's run time.
        client.trust = pace::crypto::trust_store(pace::crypto::trust_roots::none)
                           .with_roots_from_pem_file((certs / "ca.pem").string());
    }
};

const credentials& keys()
{
    static const credentials loaded;
    return loaded;
}

// A client and a server node on one simulated network.
struct pair
{
    quic_network net;
    std::shared_ptr<quic_node> server_node, client_node;
    std::shared_ptr<core::connection_state> client, server;

    explicit pair(
        std::uint64_t seed = 1,
        const quic::transport_options& server_transport = {},
        const quic::transport_options& client_transport = {},
        quic_node::options server_options = {},
        quic_node::options client_options = {}
    )
        : net(seed)
    {
        server_node = net.add(server_address, role::server, keys().server, server_transport, server_options);
        client_node = net.add(client_address, role::client, keys().client, client_transport, client_options);
    }

    // Runs the handshake until both ends are confirmed.
    bool handshake(microseconds limit = 10s)
    {
        client = client_node->connect(server_address, "localhost");
        return net.run_until(
            [&]
            {
                if (!server)
                {
                    server = server_node->accept();
                }
                return server && server->connected && client->connected && client->confirmed;
            },
            limit
        );
    }
};

buffer pattern(std::size_t size, unsigned seed)
{
    buffer data(size);
    for (std::size_t i = 0; i < size; ++i)
    {
        data[i] = static_cast<std::byte>((i * 131 + seed) % 251);
    }
    return data;
}

// Sends `size` bytes on a new stream from `from` and reads them at `to`; returns what arrived, FIN included.
std::optional<buffer> transfer(
    quic_network& net,
    const std::shared_ptr<core::connection_state>& from,
    const std::shared_ptr<core::connection_state>& to,
    std::size_t size,
    microseconds limit = 60s
)
{
    const auto data = pattern(size, static_cast<unsigned>(size));
    auto out = open_stream(from);
    REQUIRE(out);
    std::size_t offset = 0;
    std::shared_ptr<core::stream_state> in;
    buffer received;
    const bool done = net.run_until(
        [&]
        {
            if (offset < data.size())
            {
                offset = write_some(*out, data, offset);
            }
            if (!in)
            {
                in = accept_stream(to);
            }
            return in && read_all(*in, received);
        },
        limit
    );
    if (!done)
    {
        return std::nullopt;
    }
    return received;
}

// Every datagram's sender and send time, relative to the first. Sizes can differ by a byte: an ECDSA signature in the
// server's flight has a random length.
std::vector<std::pair<std::string, std::int64_t>> trace(const quic_network& net)
{
    std::vector<std::pair<std::string, std::int64_t>> result;
    for (const auto& d : net.sent)
    {
        result.emplace_back(
            d.from.address,
            std::chrono::duration_cast<microseconds>(d.sent - net.sent.front().sent).count()
        );
    }
    return result;
}
} // namespace

TEST_CASE("the QUIC core completes a handshake over a simulated network in virtual time")
{
    pair test;
    REQUIRE(test.handshake());
    CHECK(test.client->negotiated_retry == 0);
    CHECK(test.server->address_valid);
    CHECK(test.client->tls->selected_protocol() == "pace-quic");
    // Two round trips of 10 ms each way, give or take the delayed ACKs: no real time passed.
    CHECK(test.client->srtt >= 20ms);
    CHECK(test.client->srtt < 40ms);
    CHECK(test.client_node->notifications > 0);
}

TEST_CASE("a simulated QUIC exchange repeats exactly for a seed")
{
    const auto run = [](std::uint64_t seed)
    {
        pair test(seed);
        test.net.record = true;
        test.net.defaults.loss = 0.05;
        test.net.defaults.jitter = 3ms;
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 200'000));
        return trace(test.net);
    };
    const auto first = run(7);
    CHECK(first.size() > 100);
    const auto second = run(7);
    CHECK(second == first);
    CHECK(run(8) != first);
}

TEST_CASE("QUIC streams deliver every byte across loss, reordering and duplication")
{
    for (std::uint64_t seed = 1; seed <= 12; ++seed)
    {
        INFO("seed " << seed);
        pair test(seed);
        std::mt19937_64 random(seed);
        test.net.defaults.loss = std::uniform_real_distribution<double>(0, 0.15)(random);
        test.net.defaults.duplicate = std::uniform_real_distribution<double>(0, 0.1)(random);
        test.net.defaults.jitter = microseconds(std::uniform_int_distribution<int>(0, 20'000)(random));
        test.net.defaults.delay = microseconds(std::uniform_int_distribution<int>(500, 40'000)(random));
        REQUIRE(test.handshake(30s));
        const auto upload = transfer(test.net, test.client, test.server, 300'000, 120s);
        REQUIRE(upload);
        CHECK(*upload == pattern(300'000, 300'000));
        const auto download = transfer(test.net, test.server, test.client, 150'000, 120s);
        REQUIRE(download);
        CHECK(*download == pattern(150'000, 150'000));
        CHECK(test.client->open);
        CHECK(test.server->open);
        CHECK(test.client->traffic.packets_lost + test.server->traffic.packets_lost > 0);
    }
}

TEST_CASE("QUIC key updates alternate between the simulated peers while data flows")
{
    pair test;
    REQUIRE(test.handshake());
    for (unsigned update = 0; update < 4; ++update)
    {
        INFO("update " << update);
        auto& initiator = update % 2 ? *test.server : *test.client;
        auto& responder = update % 2 ? *test.client : *test.server;
        // A key update needs an acknowledged packet in the current phase.
        REQUIRE(test.net.run_until([&] { return initiator.phase_acked && responder.phase_acked; }));
        const bool phase = initiator.sent_phase;
        initiator.change_keys();
        initiator.enqueue(kind::application, wire::encode(wire::ping_frame{}));
        REQUIRE(transfer(test.net, test.client, test.server, 40'000));
        CHECK(initiator.sent_phase != phase);
        CHECK(responder.received_phase != phase);
        CHECK(responder.sent_phase == initiator.sent_phase);
    }
    CHECK(test.client->open);
    CHECK(test.server->open);
}

TEST_CASE("a QUIC client migrates to a new local port and the server follows")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    // The client needs a spare connection ID of the server's for the new path.
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    const pace::udp::endpoint moved{"10.0.0.2", 50001};
    auto port = test.client_node->open_port(moved);
    test.client_node->alternate = port;
    auto p = c.start_migration(port, server_address);
    c.probe_path(*p);
    c.refresh();
    REQUIRE(test.net.run_until([&] { return p->completed; }));
    CHECK(test.client_node->port == port);
    REQUIRE(transfer(test.net, test.client, test.server, 50'000));
    CHECK(test.server->peer.port == moved.port);
}

TEST_CASE("a QUIC server validates a NAT rebinding and moves the connection to the new address")
{
    pair test;
    REQUIRE(test.handshake());
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    // The NAT in front of the client changes its public port.
    test.client_node->port->local.port = 40000;
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    REQUIRE(test.net.run_until([&] { return test.server->peer.port == 40000 && !test.server->candidate; }));
    REQUIRE(transfer(test.net, test.server, test.client, 20'000));
}

TEST_CASE("DPLPMTUD converges below a simulated path MTU and recovers the full size without one")
{
    SUBCASE("a tunnel limits UDP payloads to 1350 bytes")
    {
        pair test;
        test.net.defaults.mtu = 1350;
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 400'000));
        REQUIRE(test.net.run_until([&] { return test.client->pmtu.state == core::mtu_discovery::phase::complete; }));
        CHECK(test.client->pmtu.current <= 1350);
        CHECK(test.client->pmtu.current > 1300);
    }
    SUBCASE("an Ethernet path")
    {
        pair test;
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 400'000));
        REQUIRE(test.net.run_until([&] { return test.client->pmtu.state == core::mtu_discovery::phase::complete; }));
        CHECK(test.client->pmtu.current == 1472);
    }
    SUBCASE("ports that cannot set the don't-fragment bit keep the base size")
    {
        pair test(1, {}, {}, {.probe_mtu = false}, {.probe_mtu = false});
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 100'000));
        CHECK(test.client->pmtu.current == core::base_mtu);
    }
}

TEST_CASE("a QUIC server's Retry and NEW_TOKEN validate client addresses in the simulator")
{
    quic::transport_options server_transport;
    server_transport.require_retry = true;
    quic::transport_options client_transport;
    pair test(3, server_transport, client_transport);
    REQUIRE(test.handshake());
    CHECK_FALSE(test.client->retry_id.empty());
    CHECK(test.server->address_valid);
    // The server sends a NEW_TOKEN after the handshake; the client keeps it for its next connection.
    auto& tokens = *test.client_node->config->tokens;
    REQUIRE(test.net.run_until([&] { return !tokens.cached_tokens.empty(); }));
    REQUIRE(transfer(test.net, test.client, test.server, 10'000));
    // The next connection presents the token and skips the Retry.
    auto second = test.client_node->connect(server_address, "localhost");
    std::shared_ptr<core::connection_state> accepted;
    REQUIRE(test.net.run_until(
        [&]
        {
            if (!accepted)
            {
                accepted = test.server_node->accept();
            }
            return accepted && second->confirmed;
        }
    ));
    CHECK(second->retry_id.empty());
    CHECK(accepted->address_valid);
    CHECK(tokens.cached_tokens.size() == 1); // The server sent a fresh one.
    REQUIRE(transfer(test.net, second, accepted, 10'000));
}

namespace
{
// A client and a server with multipath negotiated and a validated path 1 from a second client port.
struct multipath_pair : pair
{
    std::uint32_t id{};
    core::port_ref extra;

    multipath_pair()
        : pair(5, transport(), transport())
    {
        REQUIRE(handshake());
        REQUIRE(client->multipath());
        auto port = client_node->open_port({"10.0.0.3", 50000});
        extra = port;
        REQUIRE(net.run_until(
            [&]
            {
                id = client->claim_path();
                return id != 0;
            }
        ));
        client_node->path_sockets.emplace(id, port);
        client->start_path(id, port, server_address);
        client->extra_event(id, "validating");
        client->probe_path(client->paths.at(id).validation, id);
        client->refresh();
        REQUIRE(net.run_until([&] { return client->usable(id) && server->usable(id); }));
    }

    static quic::transport_options transport()
    {
        quic::transport_options options;
        options.initial_max_path_id = 2;
        return options;
    }
};
} // namespace

TEST_CASE("multipath QUIC keeps the connection whichever side abandons a path first")
{
    multipath_pair test;
    const auto id = test.id;
    REQUIRE(transfer(test.net, test.client, test.server, 100'000));
    SUBCASE("the client abandons the additional path")
    {
        test.client->abandon_extra(id);
    }
    SUBCASE("the server abandons the additional path")
    {
        test.server->retire_data_path(id, "test");
    }
    SUBCASE("both abandon it at once")
    {
        test.client->abandon_extra(id);
        test.server->retire_data_path(id, "test");
    }
    SUBCASE("the client abandons path 0 and continues on path 1")
    {
        test.client->retire_data_path(0, "test");
        REQUIRE(test.net.run_until([&] { return test.server->zero_abandoned; }));
        REQUIRE(transfer(test.net, test.client, test.server, 50'000));
        REQUIRE(transfer(test.net, test.server, test.client, 50'000));
        CHECK(test.client->selected_path == id);
        return;
    }
    REQUIRE(test.net.run_until([&]
                               { return test.client->paths.at(id).abandoned && test.server->paths.at(id).abandoned; }));
    REQUIRE(transfer(test.net, test.client, test.server, 50'000));
    REQUIRE(transfer(test.net, test.server, test.client, 50'000));
    CHECK(test.client->open);
    CHECK(test.server->open);
    CHECK(test.client->usable(0));
}

TEST_CASE("multipath QUIC moves a transfer to the remaining path when one goes silent")
{
    multipath_pair test;
    const auto id = test.id;
    test.net.between({"10.0.0.3", 0}, server_address).loss = 1;
    test.net.between(server_address, {"10.0.0.3", 0}).loss = 1;
    REQUIRE(transfer(test.net, test.client, test.server, 300'000, 120s));
    REQUIRE(transfer(test.net, test.server, test.client, 100'000, 120s));
    CHECK(test.client->open);
    CHECK(test.server->open);
    (void)id;
}

TEST_CASE("the QUIC core survives random authenticated frame sequences on an established multipath connection")
{
    unsigned closed{};
    for (std::uint64_t seed = 0; seed < 60; ++seed)
    {
        multipath_pair test;
        auto& c = *(seed % 2 ? test.server : test.client);
        std::mt19937_64 random(seed);
        const auto next = [&](std::uint64_t bound)
        { return std::uniform_int_distribution<std::uint64_t>(0, bound - 1)(random); };
        const buffer token(8, std::byte{0x5a});
        // One frame of the kinds a peer may send on an established connection, with fields drawn at random from
        // values a conforming peer could send: stream data stays below the final size of a reset, and only CIDs
        // already sent are retired.
        const auto frame = [&]() -> wire::frame
        {
            const auto path = next(3);
            const auto stream = 4 * next(4) + (c.server() ? 0U : 1U);
            switch (next(16))
            {
                case 0:
                    return next(4) ? wire::frame{wire::ping_frame{}} : wire::path_abandon_frame{path, next(4)};
                case 1:
                    return wire::path_status_frame{path, next(8), next(2) == 0};
                case 2:
                    return wire::max_path_id_frame{2};
                case 3:
                    return wire::paths_blocked_frame{next(3)};
                case 4:
                {
                    const auto entry = c.paths.find(static_cast<std::uint32_t>(path));
                    return wire::path_cids_blocked_frame{
                        path,
                        path ? (entry == c.paths.end() ? 0 : entry->second.next_id) : c.next_id
                    };
                }
                case 5:
                    return wire::path_challenge_frame{token};
                case 6:
                    return wire::path_response_frame{token};
                case 7:
                    return wire::stream_frame{stream, next(64), token, false};
                case 8:
                    return wire::reset_stream_frame{stream, next(4), 1024};
                case 9:
                    return wire::stop_sending_frame{stream, next(4)};
                case 10:
                    return wire::max_stream_data_frame{stream, next(1U << 20)};
                case 11:
                    return wire::max_data_frame{next(1U << 24)};
                case 12:
                    return wire::max_streams_frame{next(100), next(2) == 0};
                case 13:
                {
                    for (const auto& [sequence, announcement] : c.id_announcements)
                    {
                        if (announcement->latest_packet && next(2))
                        {
                            return wire::retire_connection_id_frame{sequence};
                        }
                    }
                    return wire::ping_frame{};
                }
                case 14:
                    return wire::datagram_frame{token, true, 10};
                default:
                    return wire::ping_frame{};
            }
        };
        // The injected packets carry numbers the real peer never sent, so its view of the connection no longer
        // holds: cut it off and let only the connection under test, and its timers, run on.
        test.net.defaults.loss = 1;
        std::array<std::uint64_t, 3> numbers{1U << 20, 1U << 20, 1U << 20};
        for (unsigned packet = 0; packet < 40 && c.open; ++packet)
        {
            const auto path = static_cast<std::uint32_t>(next(2) ? 0 : test.id);
            buffer payload;
            for (auto count = 1 + next(4); count; --count)
            {
                auto encoded = wire::encode(frame());
                payload.insert(payload.end(), encoded.begin(), encoded.end());
            }
            const auto& client_port = path ? test.extra : test.client_node->port;
            const auto& peer_port = c.server() ? client_port : test.server_node->port;
            const auto& own_port = c.server() ? test.server_node->port : client_port;
            if (!c.usable(path))
            {
                continue;
            }
            const core::path_view route{own_port, peer_port->local, 0, path, nullptr};
            try
            {
                c.frames<false>(kind::application, {std::move(payload), numbers[path]++, 0}, 1200, route);
            }
            catch (const wire::error&)
            {
                c.fail(std::current_exception());
            }
            test.net.run_for(5ms);
            if (c.open)
            {
                const bool any =
                    c.usable(0)
                    || std::ranges::any_of(c.paths, [&](const auto& entry) { return c.usable(entry.first); });
                INFO("seed " << seed << " packet " << packet);
                REQUIRE((!any || c.usable(c.selected_path)));
            }
        }
        if (!c.open)
        {
            // A connection that closes does so with a QUIC error, or by sending its own CONNECTION_CLOSE when the
            // frames left it no path, never by a stray exception.
            REQUIRE((c.failure || c.closing));
            ++closed;
        }
    }
    CHECK(closed < 60);
    MESSAGE("sequences that closed their connection: " << closed);
}

TEST_CASE("ECN validation follows what the simulated path does to the marks")
{
    SUBCASE("a path that carries marks validates them")
    {
        pair test;
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 100'000));
        CHECK(test.client->ecn == quic::ecn_state::capable);
        CHECK(test.server->spaces[2].received_ecn[0] > 0);
    }
    SUBCASE("a path that clears marks fails validation and the transfer goes on unmarked")
    {
        pair test;
        test.net.defaults.bleach_ecn = true;
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 100'000));
        CHECK(test.client->ecn == quic::ecn_state::failed);
    }
    SUBCASE("congestion marks reach the controller as CE")
    {
        pair test;
        REQUIRE(test.handshake());
        REQUIRE(transfer(test.net, test.client, test.server, 50'000));
        test.net.defaults.congestion = true;
        REQUIRE(transfer(test.net, test.client, test.server, 100'000));
        CHECK(test.client->ecn == quic::ecn_state::capable);
        CHECK(test.client->validated_ecn[2] > 0);
    }
}
