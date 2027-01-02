// The QUIC protocol core driven directly by a simulated network: no sockets, no io_context and no real time.
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "support/quic_simulator.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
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

namespace
{
struct observed_bbr : quic::cc::bbr_v1
{
    std::vector<quic::cc::sample> samples;

    void on_ack(const quic::cc::sample& event)
    {
        samples.push_back(event);
        bbr_v1::on_ack(event);
    }
};

struct bbr_policies : quic::default_policies
{
    using congestion_control = observed_bbr;
};
} // namespace

TEST_CASE("BBRv1 starts a bulk upload after small bundled requests and a download on the same path")
{
    quic_node::options options;
    options.make_path = quic::detail::engine_access::factory<bbr_policies>().path;
    quic::transport_options limits;
    limits.initial_max_stream_data = 1024 * 1024;
    pair test(1, limits, limits, options, options);
    for (auto* path :
         {&test.net.between(client_address, server_address), &test.net.between(server_address, client_address)})
    {
        path->delay = 80ms;
        path->bytes_per_second = 12'500'000;
    }
    REQUIRE(test.handshake());
    test.net.run_for(500ms);
    auto& client = *static_cast<observed_bbr*>(test.client->controller_for(0).controller);
    const auto exchange = [&](const auto& sender, const auto& receiver, std::size_t size)
    {
        const auto data = pattern(size, 7);
        std::vector<std::shared_ptr<core::stream_state>> outgoing, incoming;
        std::map<std::uint64_t, buffer> received;
        for (unsigned i = 0; i < 8; ++i)
        {
            auto out = open_stream(sender, quic::stream_type::unidirectional);
            REQUIRE(out);
            REQUIRE(write_some(*out, data, 0) == size);
            outgoing.push_back(std::move(out));
        }
        REQUIRE(test.net.run_until(
            [&]
            {
                while (auto in = accept_stream(receiver))
                {
                    incoming.push_back(std::move(in));
                }
                unsigned complete = 0;
                for (const auto& in : incoming)
                {
                    complete += read_all(*in, received[in->data->id]);
                }
                return complete == 8;
            },
            5s
        ));
        for (const auto& [id, bytes] : received)
        {
            CHECK(bytes == data);
        }
        REQUIRE(test.net.run_until([&] { return sender->in_flight() == 0; }, 1s));
    };
    client.samples.clear();
    for (unsigned round = 0; round < 6; ++round)
    {
        exchange(test.client, test.server, 8);
    }
    REQUIRE_FALSE(client.samples.empty());
    CHECK(std::ranges::all_of(client.samples, &quic::cc::sample::application_limited));
    CHECK(client.state_name(test.net.now()) == "startup");
    exchange(test.server, test.client, 256 * 1024);
    test.net.run_for(2s);
    CHECK(client.state_name(test.net.now()) == "startup");
    client.samples.clear();
    exchange(test.client, test.server, 256 * 1024);
    REQUIRE(client.samples.size() >= 8);
    // Even the later packets of the first flight must exclude the idle two seconds.
    CHECK(client.samples[7].delivery_rate > 40'000);
    CHECK(client.pacing_rate() > 1'000'000);
    CHECK(test.net.dropped == 0);
}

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

namespace
{
// Queues one DATAGRAM frame, as connection_base::send_datagram() does.
void queue_datagram(core::connection_state& c, std::string_view text)
{
    auto frame = core::item::make();
    frame->unreliable = true;
    wire::datagram_frame{{reinterpret_cast<const std::byte*>(text.data()), text.size()}}.write(frame->data);
    c.enqueue_datagram(std::move(frame));
}

bool received_datagram(core::connection_state& c, std::string_view text)
{
    for (std::size_t i = 0; i < c.datagrams.size(); ++i)
    {
        if (std::ranges::equal(c.datagrams[i], pace::as_bytes(text)))
        {
            return true;
        }
    }
    return false;
}

TEST_CASE("QUIC DATAGRAM statistics distinguish an asynchronous send from a rejected write")
{
    for (bool reject : {false, true})
    {
        CAPTURE(reject);
        pair test;
        REQUIRE(test.handshake());
        test.net.run_for(200ms);
        auto& sender = *test.client;
        auto& writer = test.client_node->writer_of(test.client_node->port);
        writer.completion = 60ms;
        writer.result = [reject](const core::outgoing_packet& packet)
        {
            return reject && packet.quic && packet.quic->datagram ? core::output_result::failed
                                                                  : core::output_result::sent;
        };
        queue_datagram(sender, "one");
        REQUIRE(test.net.run_until([&] { return sender.queued_datagrams == 0; }, 1s));
        CHECK(sender.queued_datagram_bytes == 0);
        test.net.run_for(30ms);
        CHECK(sender.datagram_counts.sent == 0);
        CHECK(sender.datagram_counts.rejected_outgoing == 0);
        REQUIRE(test.net.run_until(
            [&] { return sender.datagram_counts.sent + sender.datagram_counts.rejected_outgoing != 0; },
            1s
        ));
        test.net.run_for(100ms);
        CHECK(sender.datagram_counts.sent == (reject ? 0U : 1U));
        CHECK(sender.datagram_counts.rejected_outgoing == (reject ? 1U : 0U));
        CHECK(sender.datagram_counts.lost == 0);
        CHECK(received_datagram(*test.server, "one") == !reject);
        CHECK(sender.open);
    }
}

TEST_CASE("QUIC asks for one writer per busy period and wakes the drained port again")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& sender = *test.client;
    auto& port = *test.client_node->port;
    const auto before = test.client_node->transmit_calls;
    REQUIRE_FALSE(port.writing);
    for (const auto* data : {"one", "two", "three"})
    {
        queue_datagram(sender, data);
        sender.flush<false>();
        REQUIRE(port.writing);
        CHECK(test.client_node->transmit_calls == before + 1);
    }
    CHECK(port.packets.size() == 3);
    REQUIRE(test.net.run_until([&] { return received_datagram(*test.server, "three"); }, 1s));
    REQUIRE_FALSE(port.writing);
    const auto after = test.client_node->transmit_calls;
    queue_datagram(sender, "next");
    sender.flush<false>();
    CHECK(test.client_node->transmit_calls == after + 1);
    REQUIRE(test.net.run_until([&] { return received_datagram(*test.server, "next"); }, 1s));
}

TEST_CASE("QUIC charges the final transformed datagram to the port even after nested sends")
{
    quic_network net;
    auto& sender = *net.add(client_address, role::client, keys().client);
    auto& port = *sender.port;
    port.transformed = true;
    auto& encode = sender.writer_of(sender.port).transform;
    constexpr auto size = core::ethernet_payload;
    constexpr auto limit = core::local_port::limit;
    bool filtered = false;
    const auto send = [&](bool reserved = false)
    {
        return sender.send(
            server_address,
            buffer(size),
            nullptr,
            false,
            false,
            {},
            0,
            nullptr,
            false,
            {},
            &filtered,
            {},
            reserved
        );
    };
    encode = [](buffer& packet)
    {
        packet.push_back(std::byte{});
        return true;
    };
    SUBCASE("growing and shrinking across the slot boundary")
    {
        REQUIRE(send());
        encode = [](buffer& packet)
        {
            packet.pop_back();
            return true;
        };
        REQUIRE(sender.send(server_address, buffer(size + 1)));
        REQUIRE(port.packets.size() == 2);
        CHECK(port.packets.front().payload().size() == size + 1);
        CHECK(port.packets.front().extra_slots == 1);
        CHECK(port.packets.back().payload().size() == size);
        CHECK(port.packets.back().extra_slots == 0);
        CHECK(port.jumbo_slots == 1);
        net.settle();
        CHECK(port.jumbo_slots == 0);
        CHECK(port.finished == 2);
    }
    SUBCASE("a nested packet leaves only one slot for a transformed two-slot packet")
    {
        port.jumbo_slots = limit - 2;
        encode = [&](buffer& packet)
        {
            if (packet.size() == size)
            {
                packet.push_back(std::byte{});
                return sender.send(server_address, buffer(1));
            }
            return true;
        };
        CHECK_FALSE(send());
        CHECK_FALSE(filtered);
        REQUIRE(port.packets.size() == 1);
        CHECK(port.packets.front().payload().size() == 1);
        CHECK(port.jumbo_slots == limit - 2);
        CHECK(port.queued == 1);
        CHECK(sender.transmit_calls == 1);
    }
    SUBCASE("a reserved close still joins a full queue")
    {
        port.jumbo_slots = limit;
        CHECK_FALSE(send());
        REQUIRE(send(true));
        CHECK(port.jumbo_slots == limit + 1);
        net.settle();
        CHECK(port.jumbo_slots == limit);
        CHECK(port.finished == 1);
    }
    SUBCASE("a reserved packet cannot claim more than an entire port in one transform")
    {
        encode = [](buffer& packet)
        {
            packet.resize(core::ethernet_payload * core::local_port::limit + 1);
            return true;
        };
        CHECK_FALSE(send(true));
        CHECK_FALSE(filtered);
        CHECK(port.packets.empty());
        CHECK(port.jumbo_slots == 0);
        CHECK(sender.transmit_calls == 0);
    }
    SUBCASE("a transform closes the endpoint")
    {
        encode = [&](buffer&)
        {
            sender.close();
            return true;
        };
        CHECK_FALSE(send());
        CHECK_FALSE(filtered);
        CHECK(port.queued == 0);
        CHECK(sender.transmit_calls == 0);
    }
}

TEST_CASE("QUIC batch completion counts only DATAGRAMs in the accepted prefix")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& sender = *test.client;
    auto& port = *test.client_node->port;
    REQUIRE(port.packets.empty());
    for (const auto* payload : {"one", "two", "three"})
    {
        queue_datagram(sender, payload);
    }
    // Seal the packets without running the simulated writer. One packet must
    // still take the individual completion path after a partial sendmmsg.
    sender.flush<false>();
    REQUIRE(port.packets.size() == 3);
    CHECK(port.complete_application_prefix(1) == 0);
    CHECK(sender.datagram_counts.sent == 0);
    REQUIRE(port.complete_application_prefix(2) == 2);
    CHECK(sender.datagram_counts.sent == 2);
    REQUIRE(port.packets.size() == 1);
    REQUIRE(test.net.run_until([&] { return received_datagram(*test.server, "three"); }, 1s));
    CHECK(sender.datagram_counts.sent == 3);
    CHECK(sender.datagram_counts.rejected_outgoing == 0);
}

TEST_CASE("QUIC releases the DATAGRAM byte budget on a path MTU reduction")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& sender = *test.client;
    auto& app = sender.space(kind::application);
    REQUIRE(app.pending.empty());
    queue_datagram(sender, std::string(1200, 'x'));
    CHECK(sender.queued_datagram_bytes == 1200);
    const auto content = app.pending.front();
    CHECK_FALSE(sender.fit_application_frame(app, content, 1200));
    CHECK(sender.queued_datagrams == 0);
    CHECK(sender.queued_datagram_bytes == 0);
    CHECK(sender.datagram_counts.rejected_outgoing == 1);
    CHECK(sender.datagram_counts.sent == 0);
    queue_datagram(sender, "after");
    REQUIRE(test.net.run_until([&] { return received_datagram(*test.server, "after"); }, 1s));
    CHECK(sender.datagram_counts.sent == 1);
    CHECK(sender.queued_datagram_bytes == 0);
}

TEST_CASE("QUIC DATAGRAM queue matches FIFO order and byte limits across growth and wraparound")
{
    using pace::quic::datagram_overflow;
    for (const auto policy : {datagram_overflow::drop_newest, datagram_overflow::drop_oldest})
    {
        core::datagram_queue queue;
        std::deque<buffer> model;
        std::mt19937 random(127);
        constexpr std::size_t limit = 13;
        constexpr std::size_t byte_limit = 240;
        std::size_t total = 0;
        for (unsigned step = 0; step < 4000; ++step)
        {
            if (model.empty() || random() % 3)
            {
                const auto length = step % 41 == 0 ? byte_limit + 1 : random() % 34;
                buffer data(length, static_cast<std::byte>(step & 255));
                std::size_t dropped = 0;
                if (length > byte_limit
                    || (policy == datagram_overflow::drop_newest
                        && (total + length > byte_limit || model.size() == limit)))
                {
                    ++dropped;
                }
                else
                {
                    while (total + length > byte_limit || model.size() == limit)
                    {
                        ++dropped;
                        total -= model.front().size();
                        model.pop_front();
                    }
                    model.push_back(data);
                    total += length;
                }
                REQUIRE(queue.push(data, limit, byte_limit, policy) == dropped);
            }
            else
            {
                if (step % 2)
                {
                    REQUIRE(queue.take() == model.front());
                }
                else
                {
                    std::array<std::byte, 19> output{};
                    const auto receipt = queue.take(output);
                    const auto expected = std::min(output.size(), model.front().size());
                    REQUIRE(receipt.size == expected);
                    REQUIRE(receipt.truncated == (expected < model.front().size()));
                    REQUIRE(
                        std::equal(
                            output.begin(),
                            output.begin() + static_cast<std::ptrdiff_t>(expected),
                            model.front().begin()
                        )
                    );
                }
                total -= model.front().size();
                model.pop_front();
            }
            REQUIRE(queue.size() == model.size());
            if (!model.empty())
            {
                REQUIRE(queue[0] == model.front());
                REQUIRE(queue[queue.size() - 1] == model.back());
            }
        }
        queue.clear();
        CHECK(queue.empty());
    }
}

TEST_CASE("QUIC lets a datagram pair through a multi-stream backlog without starving reliable traffic")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(100ms);
    auto& sender = *test.client;
    std::array<std::shared_ptr<core::stream_state>, 4> streams;
    auto data = pattern(65000, 2);
    for (auto& stream : streams)
    {
        stream = open_stream(test.client);
        REQUIRE(stream);
        REQUIRE(write_some(*stream, data, 0) == data.size());
    }
    auto& pending = sender.space(kind::application).pending;
    const auto first = core::stream_buffer::ready_limit;
    REQUIRE(pending.size() >= 4 * first);
    const auto head = pending.front();
    const auto next = pending[first];
    queue_datagram(sender, "a");
    queue_datagram(sender, "b");
    queue_datagram(sender, "c");
    CHECK(pending.front() == head);
    CHECK(pending[first]->unreliable);
    CHECK(pending[first + 1]->unreliable);
    CHECK(pending[first + 2] == next);
    CHECK(pending.back()->unreliable);
    REQUIRE(test.net.run_until([&] { return test.server->datagrams.size() == 3; }, 2s));
    CHECK(sender.queued_datagrams == 0);
    for (std::size_t i = 0; i < 3; ++i)
    {
        CHECK(test.server->datagrams[i] == buffer{static_cast<std::byte>('a' + i)});
    }
}

TEST_CASE("QUIC CUBIC leaves slow start before overflowing a rate-limited queue")
{
    pair test;
    auto& link = test.net.between(client_address, server_address);
    for (auto* path : {&link, &test.net.between(server_address, client_address)})
    {
        path->delay = 45ms;
        path->bytes_per_second = 1'000'000;
    }
    REQUIRE(test.handshake());
    test.net.run_for(100ms);
    link.drop = [&](const datagram&) { return link.available > test.net.now() + 250ms; };
    constexpr std::size_t size = std::size_t{16} * 1024 * 1024;
    const auto received = transfer(test.net, test.client, test.server, size, 20s);
    REQUIRE(received);
    CHECK(*received == pattern(size, static_cast<unsigned>(size)));
    CHECK(test.net.dropped == 0);
}

TEST_CASE("QUIC interleaves saturated streams, a short request and a DATAGRAM under reordering")
{
    constexpr std::size_t size = std::size_t{1024} * 1024;
    quic::transport_options limits;
    limits.initial_max_stream_data = size;
    std::mt19937 random(2);
    pair test(2, limits, limits);
    for (auto* path :
         {&test.net.between(client_address, server_address), &test.net.between(server_address, client_address)})
    {
        path->delay = 30ms;
        path->bytes_per_second = 3'750'000;
        // Five percent of packets bypass propagation delay. No packet is dropped.
        path->drop = [&, path](const datagram&)
        {
            path->delay = random() % 100 < 5 ? 0ms : 30ms;
            return false;
        };
    }
    REQUIRE(test.handshake());
    test.net.run_for(100ms);
    const auto data = pattern(size, 9);
    const auto ping = pattern(24, 5);
    auto a = open_stream(test.server);
    auto b = open_stream(test.server);
    auto request = open_stream(test.server);
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(request);
    REQUIRE(write_some(*a, data, 0) == size);
    REQUIRE(write_some(*b, data, 0) == size);
    REQUIRE(write_some(*request, ping, 0) == ping.size());
    queue_datagram(*test.server, "ping");

    std::shared_ptr<core::stream_state> first, second, short_stream;
    buffer left, right, message;
    auto receive = [&]
    {
        while (auto in = accept_stream(test.client))
        {
            auto& target = in->data->id == a->data->id ? first : in->data->id == b->data->id ? second : short_stream;
            target = std::move(in);
        }
        const bool one = first && read_all(*first, left);
        const bool two = second && read_all(*second, right);
        return one && two;
    };
    REQUIRE(test.net.run_until(
        [&]
        {
            receive();
            return short_stream && received_datagram(*test.client, "ping") && read_all(*short_stream, message);
        },
        1s
    ));
    CHECK(message == ping);
    CHECK(left.size() < size / 4);
    CHECK(right.size() < size / 4);
    REQUIRE(test.net.run_until(
        [&]
        {
            receive();
            return left.size() >= size / 4 && right.size() >= size / 4;
        },
        4s
    ));
    CHECK(left.size() < size / 2);
    CHECK(right.size() < size / 2);
    REQUIRE(test.net.run_until(receive, 5s));
    CHECK(left == data);
    CHECK(right == data);
    CHECK(test.net.dropped == 0);
    CHECK(test.server->traffic.packets_lost < test.server->traffic.packets_sent / 10);
}

TEST_CASE("QUIC short stream and DATAGRAM make progress with a bounded bulk backlog")
{
    quic::transport_options limits;
    constexpr std::size_t total = std::size_t{1024} * 1024;
    limits.initial_max_stream_data = total;
    pair test(1, limits, limits);
    for (auto* path :
         {&test.net.between(client_address, server_address), &test.net.between(server_address, client_address)})
    {
        path->delay = 30ms;
        path->bytes_per_second = 3'750'000;
    }
    REQUIRE(test.handshake());
    auto bulk = open_stream(test.client);
    auto request = open_stream(test.client);
    REQUIRE(bulk);
    REQUIRE(request);
    const auto data = pattern(total, 9);
    const auto ping = pattern(24, 5);
    constexpr std::size_t batch = total / 8;
    auto offset = write_some(*bulk, std::span(data).first(2 * batch), 0, false);
    REQUIRE(offset == 2 * batch);
    REQUIRE(write_some(*request, ping, 0) == ping.size());
    queue_datagram(*test.client, "ping");

    std::shared_ptr<core::stream_state> incoming;
    std::shared_ptr<core::stream_state> echo;
    buffer received;
    buffer message;
    buffer reply;
    bool sent = false;
    bool responded = false;
    REQUIRE(test.net.run_until(
        [&]
        {
            while (auto in = accept_stream(test.server))
            {
                auto& target = in->data->id == bulk->data->id ? incoming : echo;
                target = std::move(in);
            }
            // Mirror drain_to(batch) followed by another batch, without waiting for an empty queue.
            if (offset < data.size() && offset - bulk->data->acknowledged <= batch)
            {
                const auto end = std::min(data.size(), offset + batch);
                offset = write_some(*bulk, std::span(data).first(end), offset, end == data.size());
            }
            if (echo && !sent && read_all(*echo, message))
            {
                REQUIRE(write_some(*echo, message, 0) == message.size());
                sent = true;
            }
            if (!responded && read_all(*request, reply))
            {
                CHECK(received.size() < data.size());
                responded = true;
            }
            return incoming && read_all(*incoming, received) && responded;
        },
        5s
    ));
    CHECK(received_datagram(*test.server, "ping"));
    CHECK(reply == ping);
    CHECK(received == data);
}

// A pair whose server listens on a range of ports and never gets a PATH_RESPONSE to the client, as a quic-go server
// with DisablePathManager never answers PATH_CHALLENGE: it follows a client's new address without probing it. The
// PACE server here still validates the client's new address itself, which the client answers, and so follows it too.
struct mute_pair : pair
{
    static constexpr unsigned ports = 4;
    std::shared_ptr<std::multiset<std::vector<std::byte>>> muted =
        std::make_shared<std::multiset<std::vector<std::byte>>>();

    mute_pair()
    {
        for (unsigned i = 1; i < ports; ++i)
        {
            server_node->extra_ports.push_back(
                server_node->open_port({server_address.address, static_cast<std::uint16_t>(server_address.port + i)})
            );
        }
        // A PATH_RESPONSE may travel alone or behind the server's own PATH_CHALLENGE to a client address that has
        // only probed so far.
        auto mute = [this](const core::outgoing_packet& packet)
        {
            const bool answer = packet.quic
                                && (packet.quic->response
                                    || (packet.quic->purpose == core::packet_probe::validation && server
                                        && server->candidate && !server->candidate->migrating));
            if (answer)
            {
                const auto payload = packet.payload();
                muted->emplace(payload.begin(), payload.end());
            }
            return core::output_result::sent;
        };
        server_node->writer_of(server_node->port).result = mute;
        for (const auto& port : server_node->extra_ports)
        {
            server_node->writer_of(port).result = mute;
        }
        net.defaults.drop = [muted = muted](const datagram& d)
        {
            const auto it = muted->find(d.bytes);
            if (it == muted->end())
            {
                return false;
            }
            muted->erase(it);
            return true;
        };
    }
};
} // namespace

TEST_CASE("a QUIC client switches routes without validation and the previous socket lingers")
{
    mute_pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    bool lingers = true;
    SUBCASE("the previous socket lingers")
    {
    }
    SUBCASE("the previous socket closes at once")
    {
        lingers = false;
    }
    test.net.record = true;
    for (unsigned hop = 0; hop < 6; ++hop)
    {
        INFO("hop " << hop);
        const pace::udp::endpoint local{
            client_address.address,
            static_cast<std::uint16_t>(client_address.port + 1 + hop)
        };
        const pace::udp::endpoint remote{
            server_address.address,
            static_cast<std::uint16_t>(server_address.port + (hop + 1) % mute_pair::ports)
        };
        const auto old = test.client_node->port;
        const auto srtt = c.srtt;
        const auto window = c.controller_for(0).window(c.controller_for(0).controller);
        const auto cid = c.current_id;
        // An answer the server sends before the switch is in flight to the previous socket.
        const auto late = "late " + std::to_string(hop);
        auto sent = test.net.sent.size();
        queue_datagram(*test.server, late);
        test.net.settle();
        REQUIRE(
            std::ranges::any_of(
                std::span(test.net.sent).subspan(sent),
                [&](const datagram& d) { return core::same_endpoint(d.to, old->local); }
            )
        );
        sent = test.net.sent.size();
        auto socket = test.client_node->open_port(local);
        c.switch_route(socket, remote, test.net.now() + (lingers ? 50ms : 0ms));
        c.refresh();
        test.net.settle();
        // At once on the new route, without probing it: no candidate path, and RTT and congestion state kept.
        CHECK(test.client_node->port == socket);
        CHECK(core::same_endpoint(c.peer, remote));
        CHECK_FALSE(c.candidate);
        CHECK(c.srtt == srtt);
        CHECK(c.controller_for(0).window(c.controller_for(0).controller) == window);
        CHECK(c.current_id != cid);
        CHECK(test.client_node->lingers(*old) == lingers);
        // The connection ID the route used retires with the route.
        CHECK(c.peer_ids.contains(cid) == lingers);
        REQUIRE(test.net.sent.size() > sent);
        CHECK(
            std::ranges::all_of(
                std::span(test.net.sent).subspan(sent),
                [&](const datagram& d)
                { return d.from.address != client_address.address || core::same_endpoint(d.from, local); }
            )
        );
        // The server's late answer arrives on the previous socket while it lingers, and is lost without linger.
        test.net.run_for(30ms);
        CHECK(received_datagram(c, late) == lingers);
        // The server follows the client to its new address and port.
        REQUIRE(test.net.run_until(
            [&]
            {
                return core::same_endpoint(test.server->peer, local) && !test.server->candidate
                       && test.server->primary_port()->local.port == remote.port;
            },
            5s
        ));
        test.net.run_for(100ms);
        CHECK_FALSE(test.client_node->holds(*old));
        CHECK_FALSE(c.peer_ids.contains(cid));
        REQUIRE(transfer(test.net, test.client, test.server, 20'000));
        REQUIRE(transfer(test.net, test.server, test.client, 20'000));
        queue_datagram(c, "hop");
        REQUIRE(test.net.run_until([&] { return received_datagram(*test.server, "hop"); }, 1s));
        test.server->datagrams.clear();
    }
    CHECK(c.open);
    CHECK(test.server->open);
}

TEST_CASE("a QUIC client keeps its connection ID and resets RTT when it switches to another address")
{
    mute_pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    // No spare connection ID of the server's: the switch keeps the current one, as a NAT rebinding does.
    c.used_peer_id = c.peer_ids.rbegin()->first;
    const auto cid = c.current_id;
    const pace::udp::endpoint moved{"10.0.0.3", 50000};
    c.switch_route(test.client_node->open_port(moved), server_address, test.net.now() + 1s);
    c.refresh();
    CHECK(c.current_id == cid);
    // A new IP address resets the RTT estimate (RFC 9000, Section 9.4).
    CHECK(c.srtt == 333ms);
    REQUIRE(
        test.net.run_until([&] { return core::same_endpoint(test.server->peer, moved) && !test.server->candidate; }, 5s)
    );
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    REQUIRE(transfer(test.net, test.server, test.client, 20'000));
}

TEST_CASE("a QUIC client answers a PATH_CHALLENGE on the route it left while that socket lingers")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    const pace::udp::endpoint moved{client_address.address, 50001};
    const core::buffer left_cid(c.destination.begin(), c.destination.end());
    c.switch_route(test.client_node->open_port(moved), server_address, test.net.now() + 5s);
    c.refresh();
    REQUIRE(c.destination != left_cid);
    REQUIRE(
        test.net.run_until([&] { return core::same_endpoint(test.server->peer, moved) && !test.server->candidate; }, 5s)
    );
    // The server probes the client's previous address.
    auto& s = *test.server;
    auto probe = std::make_shared<core::path_validation>();
    probe->initiated = true;
    probe->id = ++s.next_route_id;
    probe->peer = client_address;
    probe->socket = test.server_node->port;
    probe->cid = s.current_id;
    probe->deadline = test.net.now() + 3s;
    probe->retry_at = test.net.now();
    s.candidate = probe;
    test.net.record = true;
    s.probe_path(*probe);
    s.refresh();
    REQUIRE(test.net.run_until([&] { return probe->validated; }, 3s));
    // The answer leaves from the previous socket with the connection ID that route used, not the new route's, so
    // that no connection ID links the two routes.
    const auto answer = std::ranges::find_if(
        test.net.sent,
        [&](const datagram& d)
        { return core::same_endpoint(d.from, client_address) && d.bytes.size() >= core::base_mtu; }
    );
    REQUIRE(answer != test.net.sent.end());
    REQUIRE(answer->bytes.size() > 1 + left_cid.size());
    const auto dcid = std::span(answer->bytes).subspan(1, left_cid.size());
    CHECK(std::ranges::equal(dcid, left_cid));
    CHECK_FALSE(std::ranges::equal(dcid, std::span(c.destination).first(left_cid.size())));
    CHECK(
        std::ranges::none_of(
            test.net.sent,
            [&](const datagram& d)
            {
                return core::same_endpoint(d.from, client_address) && d.bytes.size() > c.destination.size()
                       && std::ranges::equal(std::span(d.bytes).subspan(1, c.destination.size()), c.destination);
            }
        )
    );
}

TEST_CASE("a lingering QUIC route takes packets only from the server address it led to")
{
    pair test;
    const pace::udp::endpoint other_port{server_address.address, 444};
    test.server_node->extra_ports.push_back(test.server_node->open_port(other_port));
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    bool same_socket = true;
    SUBCASE("only the server port changes")
    {
    }
    SUBCASE("a new socket and server port")
    {
        same_socket = false;
    }
    const auto old = test.client_node->port;
    // The server's datagrams to the client, a DATAGRAM frame among them, are held in flight.
    std::vector<datagram> held;
    test.net.defaults.drop = [&](const datagram& d)
    {
        if (!core::same_endpoint(d.to, client_address))
        {
            return false;
        }
        held.push_back(d);
        return true;
    };
    queue_datagram(*test.server, "late");
    test.net.settle();
    REQUIRE_FALSE(held.empty());
    test.net.defaults.drop = nullptr;
    auto socket = same_socket ? old : test.client_node->open_port({client_address.address, 50001});
    c.switch_route(socket, other_port, test.net.now() + 1s);
    c.refresh();
    CHECK(test.client_node->port == socket);
    CHECK(core::same_endpoint(c.peer, other_port));
    // From another address they are refused; from the address the route led to, taken.
    const pace::udp::endpoint stranger{"10.0.0.9", 443};
    for (const auto& d : held)
    {
        test.client_node->receive<false>(old, stranger, d.bytes, 0);
    }
    CHECK_FALSE(received_datagram(c, "late"));
    for (const auto& d : held)
    {
        test.client_node->receive<false>(old, server_address, d.bytes, 0);
    }
    CHECK(received_datagram(c, "late"));
    REQUIRE(test.net.run_until([&] { return core::same_endpoint(test.server->peer, c.primary_port()->local); }, 5s));
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    REQUIRE(transfer(test.net, test.server, test.client, 20'000));
    // After the linger the previous server address is a stranger too.
    test.net.run_for(1s);
    CHECK(test.client_node->lingering(*old, server_address) == nullptr);
}

TEST_CASE("fast QUIC route switches with a long linger keep using fresh connection IDs")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    std::set<std::uint64_t> used{c.current_id};
    for (unsigned hop = 0; hop < 10; ++hop)
    {
        INFO("hop " << hop);
        auto socket = test.client_node->open_port({client_address.address, static_cast<std::uint16_t>(50001 + hop)});
        // A linger far longer than the interval: the lingering routes would hold every connection ID the client
        // allows the server to issue.
        c.switch_route(socket, server_address, test.net.now() + 10s);
        c.refresh();
        CHECK(used.insert(c.current_id).second);
        CHECK(c.peer_ids.size() <= c.local.cid_limit);
        test.net.run_for(60ms);
    }
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    REQUIRE(transfer(test.net, test.server, test.client, 20'000));
}

TEST_CASE("a connection ID two lingering QUIC routes share retires only with the last of them")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    const auto shared = c.current_id;
    const auto used = c.used_peer_id;
    // No spare connection ID for the first two switches: the routes they leave both hold the current one.
    c.used_peer_id = c.peer_ids.rbegin()->first;
    c.switch_route(
        test.client_node->open_port({client_address.address, 50001}),
        server_address,
        test.net.now() + 100ms
    );
    c.switch_route(test.client_node->open_port({client_address.address, 50002}), server_address, test.net.now() + 1s);
    REQUIRE(c.current_id == shared);
    // A spare one for the third: the route it leaves holds the shared ID too, and the connection moves on.
    c.used_peer_id = used;
    c.switch_route(test.client_node->open_port({client_address.address, 50003}), server_address, test.net.now() + 1s);
    c.refresh();
    REQUIRE(c.current_id != shared);
    REQUIRE(test.client_node->lingering_routes.size() == 3);
    // The first route closes; the others still answer with the shared ID.
    test.net.run_for(200ms);
    CHECK(test.client_node->lingering_routes.size() == 2);
    CHECK(c.peer_ids.contains(shared));
    test.net.run_for(1s);
    CHECK(test.client_node->lingering_routes.empty());
    CHECK_FALSE(c.peer_ids.contains(shared));
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
}

TEST_CASE("a closing QUIC client ends the routes it left at once")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    const auto old = test.client_node->port;
    c.switch_route(test.client_node->open_port({client_address.address, 50001}), server_address, test.net.now() + 1h);
    c.refresh();
    REQUIRE(test.client_node->lingers(*old));
    c.close(0, true, {});
    CHECK_FALSE(test.client_node->lingers(*old));
    CHECK_FALSE(test.client_node->holds(*old));
}

TEST_CASE("a validated QUIC migration gives up against a server that never answers PATH_CHALLENGE")
{
    mute_pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    const auto original = test.client_node->port;
    auto port = test.client_node->open_port({client_address.address, 50001});
    test.client_node->alternate = port;
    auto p = c.start_migration(port, {server_address.address, static_cast<std::uint16_t>(server_address.port + 1)});
    c.probe_path(*p);
    c.refresh();
    const auto deadline = p->deadline;
    test.net.run_until([&] { return test.net.now() >= deadline; }, 10s);
    CHECK_FALSE(p->completed);
    CHECK(p->probes.size() >= 2);
    // What connection_base::migrate() does when validation times out.
    c.abandon_path();
    CHECK(test.client_node->port == original);
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    CHECK(core::same_endpoint(test.server->peer, client_address));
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
                        if (announcement->transmitted() && next(2))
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

namespace
{
// The datagrams `from` sent at exactly `when`, and from `when` on.
std::size_t sent_at(const quic_network& net, const pace::udp::endpoint& from, stamp when)
{
    return static_cast<std::size_t>(std::ranges::count_if(
        net.sent,
        [&](const datagram& d) { return d.from.address == from.address && d.from.port == from.port && d.sent == when; }
    ));
}

std::size_t sent_since(const quic_network& net, const pace::udp::endpoint& from, stamp when)
{
    return static_cast<std::size_t>(std::ranges::count_if(
        net.sent,
        [&](const datagram& d) { return d.from.address == from.address && d.from.port == from.port && d.sent >= when; }
    ));
}

// Has `c` queue `count` separate ack-eliciting packets; one PING each.
void elicit(quic_network& net, core::connection_state& c, unsigned count, core::buffer frame = {})
{
    for (unsigned i = 0; i < count; ++i)
    {
        c.enqueue(kind::application, frame.empty() ? wire::encode(wire::ping_frame{}) : frame);
        net.run_for(100us);
    }
}

std::uint64_t transport_error(const std::exception_ptr& failure)
{
    if (!failure)
    {
        return 0;
    }
    try
    {
        std::rethrow_exception(failure);
    }
    catch (const wire::error& e)
    {
        return e.code;
    }
    catch (...)
    {
        return 0;
    }
}
} // namespace

TEST_CASE("an ACK that waits for a blocked QUIC writer counts the wait in its ACK Delay")
{
    pair test;
    REQUIRE(test.handshake());
    REQUIRE(transfer(test.net, test.server, test.client, 20'000));
    auto& server = *test.server;
    const auto port = test.client_node->port;
    auto& writer = test.client_node->writer_of(port);
    bool data_ahead = false;
    SUBCASE("the ACK is sealed into an idle queue and the socket then blocks")
    {
    }
    SUBCASE("the ACK waits behind the client's own data")
    {
        data_ahead = true;
    }
    for (unsigned round = 0; round < 12; ++round)
    {
        INFO("round " << round);
        writer.blocked = true;
        if (data_ahead)
        {
            auto out = open_stream(test.client);
            REQUIRE(out);
            const auto data = pattern(3000, round);
            REQUIRE(write_some(*out, data, 0) == data.size());
        }
        const auto start = test.net.now();
        // Two ack-eliciting packets: the client acknowledges at once, but its writer holds the ACK for 15 ms.
        elicit(test.net, server, 2);
        test.net.run_until([&] { return test.net.now() >= start + 25ms; });
        test.client_node->unblock(port);
        test.net.run_for(40ms);
    }
    // Each sample spans 35 ms, 15 of them in the client's queue: an ACK Delay that counts them keeps the 20 ms path
    // RTT. Without them the estimate would approach 35 ms.
    CHECK(server.srtt < 22ms);
    CHECK(server.open);
    CHECK(test.client->open);
}

TEST_CASE("a full QUIC transmit queue still takes a connection's first CONNECTION_CLOSE")
{
    pair test;
    REQUIRE(test.handshake());
    // Until the server has nothing left to send.
    test.net.run_for(2s);
    const auto port = test.client_node->port;
    test.client_node->writer_of(port).blocked = true;
    // Datagrams of no connection fill the client's queue: the server drops them.
    while (port->has_room(1))
    {
        core::outgoing_packet junk{};
        junk.route = core::route_pin::make(server_address, nullptr, std::weak_ptr<core::connection_state>{});
        junk.data = buffer(1);
        port->packets.emplace_back(std::move(junk));
        ++port->queued;
    }
    test.client->close(0x42, true);
    test.client_node->unblock(port);
    // The server is silent, so only that first CONNECTION_CLOSE can tell it.
    REQUIRE(test.net.run_until([&] { return !test.server->open; }, 1s));
    CHECK(test.server->peer_application_error == 0x42);
}

TEST_CASE("a PATH_RESPONSE queued on a QUIC client's retired port still leaves")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.peer_ids.upper_bound(c.used_peer_id) != c.peer_ids.end(); }));
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
    const auto old = test.client_node->port;
    // A NAT rebinding: the server validates the new tuple, and its PATH_CHALLENGE reaches the client's port while the
    // client's writer is blocked, so the PATH_RESPONSE waits in that port's queue.
    old->local.port = 40000;
    c.enqueue(kind::application, wire::encode(wire::ping_frame{}));
    REQUIRE(test.net.run_until([&] { return test.server->candidate != nullptr; }));
    test.client_node->writer_of(old).blocked = true;
    test.net.run_for(15ms);
    // The client moves to another port and retires the old one. (The server, busy validating the NAT tuple, would
    // ignore the client's own probes until that validation timed out: activate the new path directly.)
    const pace::udp::endpoint moved{"10.0.0.2", 50001};
    auto fresh = test.client_node->open_port(moved);
    test.client_node->alternate = fresh;
    auto p = c.start_migration(fresh, server_address);
    p->validated = true;
    c.activate_path();
    REQUIRE(p->completed);
    REQUIRE(test.client_node->port == fresh);
    CHECK(test.client_node->retires(*old));
    test.net.record = true;
    const auto resumed = test.net.now();
    test.client_node->unblock(old);
    test.net.settle();
    // The response leaves on the tuple its challenge arrived on; the stale data behind it does not.
    CHECK(sent_since(test.net, old->local, resumed) == 1);
    // The port is released as soon as its writer has nothing left to do.
    CHECK_FALSE(test.client_node->retires(*old));
    REQUIRE(transfer(test.net, test.client, test.server, 20'000));
}

TEST_CASE("an ACK for a QUIC packet whose asynchronous write is in progress waits for the write's result")
{
    pair test;
    REQUIRE(test.handshake());
    const auto port = test.client_node->port;
    auto& writer = test.client_node->writer_of(port);
    // Each write completes 40 ms after its submission, after the 20 ms round trip of its packet.
    writer.completion = 40ms;
    SUBCASE("the peer acknowledges what left")
    {
        const auto received = transfer(test.net, test.client, test.server, 30'000);
        REQUIRE(received);
        CHECK(*received == pattern(30'000, 30'000));
        CHECK(test.client->open);
        CHECK(test.client->spaces[2].acked_submitting.empty());
    }
    SUBCASE("an ACK names a packet whose write then fails")
    {
        test.net.run_for(200ms);
        bool fail_next = true;
        writer.result = [&](const core::outgoing_packet& packet)
        {
            if (fail_next && packet.quic && packet.quic->paced)
            {
                fail_next = false;
                return core::output_result::failed;
            }
            return core::output_result::sent;
        };
        auto out = open_stream(test.client);
        REQUIRE(out);
        const auto data = pattern(1000, 1);
        REQUIRE(write_some(*out, data, 0, false) == data.size());
        REQUIRE(test.net.run_until([&] { return !fail_next; }, 1s));
        // The packet never left, but an ACK names it before its write reports the failure.
        auto& c = *test.client;
        REQUIRE(c.spaces[2].submitting.size() == 1);
        const auto number = c.spaces[2].submitting.front();
        wire::ack_frame forged;
        forged.ranges = {{number, number}};
        c.ack<false>(kind::application, forged, true);
        test.net.run_for(60ms);
        // The STREAM data was never taken as delivered, and the connection closed with PROTOCOL_VIOLATION.
        CHECK(out->data->acknowledged == 0);
        CHECK_FALSE(c.open);
        CHECK(transport_error(c.failure) == 10);
    }
}

namespace
{
// A congestion controller whose window the test sets.
struct adjustable_window
{
    static inline std::uint64_t window = std::uint64_t{1} << 20;

    void on_packet_sent(const pace::quic::cc::sample&)
    {
    }

    void on_ack(const pace::quic::cc::sample&)
    {
    }

    void on_loss(const pace::quic::cc::sample&)
    {
    }

    void on_persistent_congestion(const pace::quic::cc::sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return window;
    }

    std::uint64_t pacing_rate() const
    {
        return std::uint64_t{100} * 1000 * 1000;
    }
};

struct adjustable_policies : quic::default_policies
{
    using congestion_control = adjustable_window;
};
} // namespace

TEST_CASE("a QUIC packet the socket deferred is checked against the congestion window when retried")
{
    quic_node::options adjustable;
    adjustable.make_path = pace::quic::detail::engine_access::factory<adjustable_policies>().path;
    pair test(1, {}, {}, {}, adjustable);
    REQUIRE(test.handshake());
    const auto port = test.client_node->port;
    auto& writer = test.client_node->writer_of(port);
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(100'000, 7);
    std::size_t offset = 0;
    writer.blocked = true;
    offset = write_some(*out, data, offset);
    test.net.run_for(5ms);
    // The window shrinks while the writer waits for the socket: what it holds may no longer leave.
    adjustable_window::window = 0;
    test.net.record = true;
    const auto resumed = test.net.now();
    test.client_node->unblock(port);
    test.net.settle();
    CHECK(
        std::ranges::none_of(
            test.net.sent,
            [&](const datagram& d)
            { return d.from.port == client_address.port && d.sent >= resumed && d.bytes.size() > 200; }
        )
    );
    adjustable_window::window = std::uint64_t{1} << 20;
    std::shared_ptr<core::stream_state> in;
    buffer received;
    REQUIRE(test.net.run_until(
        [&]
        {
            if (offset < data.size())
            {
                offset = write_some(*out, data, offset);
            }
            if (!in)
            {
                in = accept_stream(test.server);
            }
            return in && read_all(*in, received);
        }
    ));
    CHECK(received == data);
}

TEST_CASE("a QUIC writer stall neither runs probe timeouts nor frees a second burst")
{
    pair test;
    REQUIRE(test.handshake());
    REQUIRE(transfer(test.net, test.client, test.server, 300'000));
    auto& c = *test.client;
    const auto port = test.client_node->port;
    auto& writer = test.client_node->writer_of(port);
    SUBCASE("a stalled writer holds a small write for seconds")
    {
        writer.blocked = true;
        auto out = open_stream(test.client);
        REQUIRE(out);
        const auto data = pattern(1000, 3);
        REQUIRE(write_some(*out, data, 0) == data.size());
        // Probe timeouts would expire every few tens of milliseconds and admit probes into the blocked queue.
        test.net.run_for(3s);
        CHECK(c.backoff == 0);
        test.client_node->unblock(port);
        std::shared_ptr<core::stream_state> in;
        buffer received;
        REQUIRE(test.net.run_until(
            [&]
            {
                if (!in)
                {
                    in = accept_stream(test.server);
                }
                return in && read_all(*in, received);
            }
        ));
        CHECK(received == data);
        CHECK(c.backoff == 0);
    }
    SUBCASE("a stalled writer releases its queue in one burst, not two")
    {
        auto out = open_stream(test.client);
        REQUIRE(out);
        const auto data = pattern(2'000'000, 5);
        std::size_t offset = write_some(*out, data, 0);
        REQUIRE(test.net.run_until(
            [&]
            {
                offset = write_some(*out, data, offset);
                return c.traffic.bytes_sent > 500'000;
            }
        ));
        writer.blocked = true;
        test.net.run_until(
            [&]
            {
                offset = write_some(*out, data, offset);
                return false;
            },
            200ms
        );
        test.net.record = true;
        const auto resumed = test.net.now();
        test.client_node->unblock(port);
        test.net.settle();
        // The queue holds at most one pacing burst (12,000 bytes) of datagrams, which leave at once; what follows is
        // paced from then on. Pacing from before the stall would release another burst at once.
        const auto burst = sent_at(test.net, client_address, resumed);
        MESSAGE("datagrams at the end of the stall: " << burst);
        CHECK(burst <= 13);
    }
}

TEST_CASE("resetting QUIC streams with data in flight returns their send buffer at once")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    std::vector<std::shared_ptr<core::stream_state>> streams;
    const auto data = pattern(60'000, 9);
    for (unsigned i = 0; i < 8; ++i)
    {
        streams.push_back(open_stream(test.client));
        REQUIRE(streams.back());
        REQUIRE(write_some(*streams.back(), data, 0, i % 2 == 0) == data.size());
    }
    REQUIRE(c.buffered_send == 8 * data.size());
    test.net.run_for(25ms);
    // Drop the odd streams without finishing them: each is reset, with data queued and in flight.
    std::uint64_t kept{};
    for (unsigned i = 1; i < streams.size(); i += 2)
    {
        streams[i].reset();
    }
    for (unsigned i = 0; i < streams.size(); i += 2)
    {
        kept += streams[i]->data->unsettled;
    }
    CHECK(c.buffered_send == kept);
    // The finished streams arrive whole; the reset ones end with RESET_STREAM.
    std::vector<std::shared_ptr<core::stream_state>> incoming;
    std::map<std::uint64_t, buffer> received;
    unsigned complete = 0, reset = 0;
    REQUIRE(test.net.run_until(
        [&]
        {
            while (auto in = accept_stream(test.server))
            {
                incoming.push_back(std::move(in));
            }
            complete = reset = 0;
            for (const auto& in : incoming)
            {
                if (in->data->peer_reset)
                {
                    ++reset;
                    continue;
                }
                auto& bytes = received[in->data->id];
                complete += read_all(*in, bytes);
            }
            return complete == 4 && reset == 4;
        }
    ));
    for (const auto& [id, bytes] : received)
    {
        if (id % 8 == 0)
        {
            CHECK(bytes == data);
        }
    }
    REQUIRE(test.net.run_until([&] { return c.buffered_send == 0; }));
    CHECK(c.open);
}

TEST_CASE("QUIC flow-control windows and stream limits follow the transport options")
{
    quic::transport_options small;
    small.initial_max_data = 64 * 1024;
    small.max_data_window = 64 * 1024;
    small.initial_max_stream_data = 16 * 1024;
    small.max_stream_data_window = 16 * 1024;
    small.initial_max_streams_bidi = 3;
    small.initial_max_streams_uni = 1;
    pair test(1, small, {});
    REQUIRE(test.handshake());
    auto& c = *test.client;
    CHECK(c.remote.max_data == 64 * 1024);
    CHECK(c.remote.bidi_local == 16 * 1024);
    CHECK(c.remote.bidi_remote == 16 * 1024);
    CHECK(c.remote.uni == 16 * 1024);
    CHECK(c.remote.max_bidi == 3);
    CHECK(c.remote.max_uni == 1);
    // The client's own defaults bound what the server may send it.
    CHECK(test.server->remote.max_data == quic::transport_options{}.initial_max_data);
    CHECK(test.server->remote.max_bidi == 64);
    // A transfer proceeds in 16 KiB windows that never grow.
    const auto received = transfer(test.net, test.client, test.server, 200'000);
    REQUIRE(received);
    CHECK(*received == pattern(200'000, 200'000));
    CHECK(test.server->window.size == 64 * 1024);
    test.server->streams.for_each([](const core::stream_buffer& stream) { CHECK(stream.window.size == 16 * 1024); });
    // Three bidirectional streams in all, the transfer's included, and one unidirectional.
    std::vector<std::shared_ptr<core::stream_state>> open;
    for (unsigned i = 0; i < 2; ++i)
    {
        open.push_back(open_stream(test.client));
        REQUIRE(open.back());
    }
    CHECK_FALSE(open_stream(test.client));
    open.push_back(open_stream(test.client, quic::stream_type::unidirectional));
    CHECK(open.back());
    CHECK_FALSE(open_stream(test.client, quic::stream_type::unidirectional));

    // A larger send buffer: one write takes up to the stream window.
    quic::transport_options large;
    large.initial_max_stream_data = 1024 * 1024;
    large.max_stream_data_window = 4 * 1024 * 1024;
    large.initial_max_data = 8 * 1024 * 1024;
    large.max_data_window = 32 * 1024 * 1024;
    pair wide(2, large, large);
    REQUIRE(wide.handshake());
    auto out = open_stream(wide.client);
    REQUIRE(out);
    const auto data = pattern(2'000'000, 4);
    CHECK(write_some(*out, data, 0) == 1024 * 1024);
}

TEST_CASE("QUIC rejects flow-control, stream-limit and min_ack_delay options out of range")
{
    const auto rejects = [](auto change)
    {
        quic::transport_options options;
        change(options);
        CHECK_THROWS_AS(core::configuration(keys().client, role::client, options), std::invalid_argument);
    };
    rejects([](auto& o) { o.initial_max_data = 1199; });
    rejects([](auto& o) { o.initial_max_stream_data = 0; });
    rejects([](auto& o) { o.max_data_window = o.initial_max_data - 1; });
    rejects([](auto& o) { o.max_stream_data_window = o.initial_max_stream_data - 1; });
    rejects([](auto& o) { o.max_data_window = std::uint64_t{1} << 62; });
    rejects([](auto& o) { o.initial_max_streams_bidi = (std::uint64_t{1} << 60) + 1; });
    rejects([](auto& o) { o.initial_max_streams_uni = (std::uint64_t{1} << 60) + 1; });
    rejects([](auto& o) { o.min_ack_delay = std::chrono::microseconds(0); });
    rejects([](auto& o) { o.min_ack_delay = std::chrono::microseconds(25'001); });
    quic::transport_options edge;
    edge.initial_max_data = edge.initial_max_stream_data = 1200;
    edge.max_data_window = edge.max_stream_data_window = wire::maximum;
    edge.initial_max_streams_bidi = edge.initial_max_streams_uni = std::uint64_t{1} << 60;
    edge.min_ack_delay = 25ms;
    CHECK_NOTHROW(core::configuration(keys().client, role::client, edge));
    edge.min_ack_delay.reset();
    CHECK_NOTHROW(core::configuration(keys().client, role::client, edge));
}

TEST_CASE("a QUIC receiver follows the ACK_FREQUENCY and IMMEDIATE_ACK frames of draft-ietf-quic-ack-frequency-14")
{
    pair test;
    REQUIRE(test.handshake());
    REQUIRE(transfer(test.net, test.server, test.client, 10'000));
    auto& server = *test.server;
    auto& client = *test.client;
    REQUIRE(client.local.min_ack_delay == 1000U);
    REQUIRE(server.remote.min_ack_delay == 1000U);
    test.net.run_for(100ms);
    test.net.record = true;
    const auto acks_after = [&](unsigned packets, core::buffer frame = {})
    {
        test.net.sent.clear();
        const auto start = test.net.now();
        elicit(test.net, server, packets, std::move(frame));
        // Past the arrival of the last packet, before any delayed ACK.
        test.net.run_until([&] { return test.net.now() >= start + 10ms + packets * 100us + 500us; });
        return sent_since(test.net, client_address, start);
    };
    // RFC 9000: every second ack-eliciting packet, and any packet after a gap.
    CHECK(acks_after(5) >= 2);
    test.net.run_for(100ms);
    // At most four unacknowledged ack-eliciting packets, and no reordering trigger.
    server.enqueue(kind::application, wire::encode(wire::ack_frequency_frame{1, 4, 2000, 0}));
    test.net.run_for(100ms);
    CHECK(client.ack_rate.received_sequence == 1U);
    CHECK(client.ack_rate.threshold == 4);
    CHECK(client.ack_rate.max_delay == 2ms);
    CHECK(acks_after(5) == 1);
    test.net.run_for(100ms);
    // The requested max ack delay bounds a lone packet's wait.
    {
        test.net.sent.clear();
        const auto start = test.net.now();
        elicit(test.net, server, 1);
        test.net.run_until([&] { return sent_since(test.net, client_address, start) > 0; });
        CHECK(test.net.now() - start <= 10ms + 100us + 2ms);
    }
    test.net.run_for(100ms);
    // IMMEDIATE_ACK asks for an ACK at once.
    CHECK(acks_after(1, wire::encode(wire::immediate_ack_frame{})) == 1);
    test.net.run_for(100ms);
    // An older sequence number is ignored.
    server.enqueue(kind::application, wire::encode(wire::ack_frequency_frame{0, 0, 25000, 1}));
    test.net.run_for(100ms);
    CHECK(client.ack_rate.threshold == 4);
    // A Requested Max Ack Delay below the advertised min_ack_delay is a PROTOCOL_VIOLATION.
    server.enqueue(kind::application, wire::encode(wire::ack_frequency_frame{2, 1, 999, 1}));
    REQUIRE(test.net.run_until([&] { return !client.open; }));
    CHECK(transport_error(client.failure) == 10);
}

TEST_CASE("an endpoint that does not advertise min_ack_delay rejects ACK Frequency frames")
{
    quic::transport_options none;
    none.min_ack_delay.reset();
    pair test(1, {}, none);
    REQUIRE(test.handshake());
    CHECK_FALSE(test.client->local.min_ack_delay);
    CHECK_FALSE(test.server->remote.min_ack_delay);
    SUBCASE("ACK_FREQUENCY")
    {
        test.server->enqueue(kind::application, wire::encode(wire::ack_frequency_frame{0, 1, 25000, 1}));
    }
    SUBCASE("IMMEDIATE_ACK")
    {
        test.server->enqueue(kind::application, wire::encode(wire::immediate_ack_frame{}));
    }
    REQUIRE(test.net.run_until([&] { return !test.client->open; }));
    CHECK(transport_error(test.client->failure) == 10);
}

TEST_CASE("a QUIC receiver with a reordering threshold acknowledges gaps the sender could declare lost")
{
    // draft-ietf-quic-ack-frequency-14, Section 6.2.1, with a Reordering Threshold of 3.
    core::packet_space s;
    const auto now = core::clock::now();
    const auto receive = [&](std::uint64_t number)
    {
        REQUIRE(s.remember(number, now));
        return s.reordered(number, 3);
    };
    CHECK_FALSE(receive(0));
    CHECK_FALSE(receive(1));
    CHECK_FALSE(receive(3)); // 2 is missing: 3 - 2 < 3.
    CHECK_FALSE(receive(4));
    CHECK(receive(5)); // 5 - 2 >= 3: the sender may declare 2 lost.
    s.sent_ack({});
    CHECK(s.largest_reported == 5);
    CHECK_FALSE(receive(6));
    CHECK_FALSE(receive(7));
    CHECK(receive(2)); // 2 <= 5 - 3: the sender may have declared it lost already.
    s.sent_ack({});
    CHECK_FALSE(receive(9)); // 8 is missing, but above Largest Reported Missing by less than the threshold.
    CHECK_FALSE(receive(10));
    CHECK(receive(11));
}

TEST_CASE("QUIC requests prompt feedback for recent small-window loss and restores normal ACK timing")
{
    pair test;
    REQUIRE(test.handshake());
    auto& sender = *test.client;
    REQUIRE(sender.remote.min_ack_delay);
    const auto now = test.net.now();
    // Handshake packet sizes vary. Force an eight-packet window at the base MTU.
    sender.path.window = [](void*) -> std::uint64_t { return 8 * 1200; };
    sender.srtt = 64ms;
    sender.minimum = 60ms;
    sender.update_ack_frequency(now);
    CHECK(sender.ack_rate.next_sequence == 0);
    sender.reordering.lost(10, now);
    SUBCASE("loss shortens the timer without reducing packet aggregation")
    {
        sender.path.window = [](void*) -> std::uint64_t { return 24 * 1200; };
        sender.update_ack_frequency(now);
        CHECK(sender.ack_rate.reduced());
        CHECK(sender.ack_rate.requested_delay == 8ms);
        const auto threshold = sender.ack_rate.requested_threshold;
        sender.update_ack_frequency(now + 2s);
        CHECK(sender.ack_rate.requested_threshold == threshold);
        CHECK(sender.ack_rate.requested_delay == 16ms);
        return;
    }
    SUBCASE("a large window retains ACK aggregation")
    {
        sender.path.window = [](void*) -> std::uint64_t { return 1024 * 1024; };
        sender.update_ack_frequency(now);
        CHECK(sender.ack_rate.reduced());
        CHECK(sender.ack_rate.requested_delay == 16ms);
        return;
    }
    SUBCASE("the peer did not negotiate the extension")
    {
        sender.remote.min_ack_delay.reset();
        sender.update_ack_frequency(now);
        CHECK(sender.ack_rate.next_sequence == 0);
        return;
    }
    SUBCASE("a proven reordering event suppresses the loss hint")
    {
        sender.reordering.observe(10, 15, now);
        sender.update_ack_frequency(now);
        CHECK(sender.ack_rate.next_sequence == 0);
        return;
    }
    SUBCASE("peer delay floor")
    {
        sender.remote.min_ack_delay = 10000;
    }
    SUBCASE("normal peer")
    {
    }
    sender.update_ack_frequency(now);
    REQUIRE(sender.ack_rate.next_sequence == 1);
    CHECK(sender.ack_rate.requested_threshold == 1);
    CHECK(sender.ack_rate.requested_reordering == 1);
    CHECK(sender.ack_rate.requested_delay == std::max(8000us, microseconds(*sender.remote.min_ack_delay)));
    sender.update_ack_frequency(now + 1ms);
    CHECK(sender.ack_rate.next_sequence == 1);
    sender.update_ack_frequency(now + 2s);
    CHECK(sender.ack_rate.next_sequence == 2);
    CHECK(sender.ack_rate.requested_delay == 16ms);
}

TEST_CASE("a QUIC sender asks for fewer ACKs during a bulk transfer when request_ack_frequency is set")
{
    const auto run = [](bool request)
    {
        quic::transport_options sender;
        sender.request_ack_frequency = request;
        pair test(1, sender, {});
        REQUIRE(test.handshake());
        test.net.record = true;
        const auto start = test.net.now();
        const auto received = transfer(test.net, test.server, test.client, 3'000'000);
        REQUIRE(received);
        CHECK(*received == pattern(3'000'000, 3'000'000));
        CHECK(test.server->open);
        if (request)
        {
            const auto& rate = test.client->ack_rate;
            REQUIRE(rate.received_sequence);
            CHECK(rate.threshold > 1);
            CHECK(rate.threshold <= 9);
            CHECK(rate.reordering == 3);
            CHECK(rate.max_delay >= 1ms);
            CHECK(rate.max_delay <= 25ms);
            CHECK(test.server->ack_rate.reduced());
        }
        else
        {
            CHECK_FALSE(test.client->ack_rate.received_sequence);
        }
        return std::pair{sent_since(test.net, client_address, start), test.net.now() - start};
    };
    const auto [acks_off, time_off] = run(false);
    const auto [acks_on, time_on] = run(true);
    MESSAGE(
        "client datagrams: " << acks_off << " without, " << acks_on << " with ACK_FREQUENCY; transfer "
                             << std::chrono::duration_cast<microseconds>(time_off).count() << " us and "
                             << std::chrono::duration_cast<microseconds>(time_on).count() << " us"
    );
    CHECK(acks_on * 2 < acks_off);
}

TEST_CASE("a QUIC RESET_STREAM_AT delivers its reliable bytes before the peer reads the reset")
{
    for (std::uint64_t seed = 1; seed <= 4; ++seed)
    {
        INFO("seed " << seed);
        pair test(seed);
        REQUIRE(test.handshake());
        REQUIRE(test.client->remote.reset_stream_at);
        REQUIRE(test.server->remote.reset_stream_at);
        test.net.defaults.loss = 0.05 * static_cast<double>(seed - 1);
        auto& c = *test.client;
        auto out = open_stream(test.client);
        REQUIRE(out);
        const auto data = pattern(150'000, 11);
        REQUIRE(write_some(*out, data, 0, false) == data.size());
        test.net.run_for(30ms);
        std::uint64_t reliable = 60'000;
        c.reset_sending(*out->data, 9, reliable);
        SUBCASE("one Reliable Size")
        {
        }
        SUBCASE("a lower Reliable Size follows")
        {
            test.net.run_for(5ms);
            reliable = 20'000;
            c.reset_sending(*out->data, 9, reliable);
            // A higher one is ignored.
            c.reset_sending(*out->data, 9, 50'000);
            CHECK(out->data->reliable_size == reliable);
        }
        CHECK_THROWS_AS(write_some(*out, data, 0), std::system_error);
        // The server reads the reliable bytes, then the reset.
        std::shared_ptr<core::stream_state> in;
        buffer received;
        bool reset = false;
        REQUIRE(test.net.run_until(
            [&]
            {
                if (!in)
                {
                    in = accept_stream(test.server);
                }
                if (in && !reset)
                {
                    try
                    {
                        read_all(*in, received);
                    }
                    catch (const std::system_error& e)
                    {
                        CHECK(e.code() == std::errc::operation_canceled);
                        reset = true;
                    }
                }
                return reset;
            },
            120s
        ));
        CHECK(in->data->peer_reset == 9U);
        // At least the reliable bytes; the server may have read further before a lower Reliable Size arrived.
        REQUIRE(received.size() >= reliable);
        CHECK(received.size() <= 60'000);
        CHECK(std::equal(received.begin(), received.end(), data.begin()));
        // Everything the client buffered returns, and both ends forget the stream.
        REQUIRE(test.net.run_until([&] { return c.buffered_send == 0 && out->data->acknowledged >= reliable; }, 60s));
        CHECK(c.open);
        CHECK(test.server->open);
        out.reset();
        in.reset();
        REQUIRE(test.net.run_until([&] { return c.streams.empty() && test.server->streams.empty(); }, 60s));
    }
}

TEST_CASE("a smaller QUIC path MTU returns all send credit after RESET_STREAM_AT")
{
    for (const auto shared : {false, true})
    {
        pair test(42);
        REQUIRE(test.handshake());
        test.net.run_for(200ms);
        auto out = open_stream(test.client);
        REQUIRE(out);
        auto& c = *test.client;
        c.pmtu.current = 1472;
        const auto before = c.buffered_send;
        const auto data = pattern(48000, 7);
        auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
        REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), false, shared ? &body : nullptr) == data.size());
        body.reset();
        // Keep one byte of the first private frame. Repacketizing at the
        // smaller MTU must not leave a charge for the abandoned suffix.
        auto& stream = *out->data;
        REQUIRE(stream.backlog);
        const auto reliable = stream.backlog->front()->offset + 1;
        c.reset_sending(stream, 9, reliable);
        c.pmtu.current = core::base_mtu;
        std::shared_ptr<core::stream_state> in;
        buffer received;
        bool reset = false;
        REQUIRE(test.net.run_until(
            [&]
            {
                if (!in)
                {
                    in = accept_stream(test.server);
                }
                if (in && !reset)
                {
                    try
                    {
                        read_all(*in, received);
                    }
                    catch (const std::system_error& e)
                    {
                        CHECK(e.code() == std::errc::operation_canceled);
                        reset = true;
                    }
                }
                return reset && stream.acknowledged >= reliable;
            },
            10s
        ));
        test.net.run_for(200ms);
        CHECK(received.size() == reliable);
        CHECK(std::ranges::equal(received, std::span(data).first(static_cast<std::size_t>(reliable))));
        CHECK(stream.total == data.size());
        CHECK(stream.unsettled == 0);
        CHECK(c.buffered_send == before);
        CHECK(stream.ready_frames == 0);
        CHECK(c.open);
    }
}

TEST_CASE("STOP_SENDING lowers a QUIC RESET_STREAM_AT to a RESET_STREAM")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(200'000, 2);
    REQUIRE(write_some(*out, data, 0, false) == data.size());
    test.net.run_for(15ms);
    c.reset_sending(*out->data, 4, 150'000);
    std::shared_ptr<core::stream_state> in;
    REQUIRE(test.net.run_until(
        [&]
        {
            in = in ? in : accept_stream(test.server);
            return in != nullptr;
        }
    ));
    // The server stops reading: the client sends no more than it already has, and resets with the same code.
    in.reset();
    REQUIRE(test.net.run_until([&] { return out->data->reliable_size == 0 && out->data->peer_stop; }));
    CHECK(out->data->reset_code == 4U);
    REQUIRE(test.net.run_until([&] { return c.buffered_send == 0; }));
    CHECK(c.open);
    CHECK(test.server->open);
}

TEST_CASE("a QUIC peer that changes the error code of a stream reset violates STREAM_STATE")
{
    pair test;
    REQUIRE(test.handshake());
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(10'000, 3);
    REQUIRE(write_some(*out, data, 0, false) == data.size());
    test.client->enqueue(
        kind::application,
        wire::encode(wire::reset_stream_at_frame{out->data->id, 1, data.size(), 5000})
    );
    test.client->enqueue(kind::application, wire::encode(wire::reset_stream_frame{out->data->id, 2, data.size()}));
    REQUIRE(test.net.run_until([&] { return !test.server->open; }));
    CHECK(transport_error(test.server->failure) == 5);
}

TEST_CASE("a QUIC writer stall ends with one burst also when the datagram that waited carried a stale ACK")
{
    pair test;
    REQUIRE(test.handshake());
    REQUIRE(transfer(test.net, test.client, test.server, 300'000));
    auto& c = *test.client;
    const auto port = test.client_node->port;
    auto& writer = test.client_node->writer_of(port);
    // Two PINGs draw an immediate ACK, sealed into the idle queue; it is the datagram the blocked writer takes and
    // waits on. When the writer resumes the ACK is dropped as stale, and the stall must still end as if a datagram
    // had left.
    test.net.run_for(50ms);
    writer.blocked = true;
    elicit(test.net, *test.server, 2);
    test.net.run_for(12ms);
    REQUIRE(c.stalled_since != core::never);
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(2'000'000, 6);
    std::size_t offset = 0;
    test.net.run_until(
        [&]
        {
            offset = write_some(*out, data, offset);
            return false;
        },
        200ms
    );
    REQUIRE(c.stalled_since != core::never);
    test.net.record = true;
    const auto resumed = test.net.now();
    test.client_node->unblock(port);
    test.net.settle();
    const auto burst = sent_at(test.net, client_address, resumed);
    MESSAGE("datagrams at the end of the stall: " << burst);
    CHECK(burst <= 13);
    CHECK(c.stalled_since == core::never);
    // What waited counts as sent now, for the probe timer, RTT samples and loss detection.
    REQUIRE_FALSE(c.spaces[2].sent.empty());
    CHECK(std::ranges::all_of(c.spaces[2].sent, [&](const auto& entry) { return entry.second.time >= resumed; }));
    CHECK(c.spaces[2].last_sent >= resumed);
}

TEST_CASE("multipath QUIC fails a path whose writer stays blocked and moves its data to the others")
{
    multipath_pair test;
    const auto id = test.id;
    REQUIRE(transfer(test.net, test.client, test.server, 100'000));
    // The extra path's socket never becomes writable again: without a bound on the stall, its queued and in-flight
    // data would wait forever while path 0 keeps the connection alive.
    test.client_node->writer_of(test.extra).blocked = true;
    const auto received = transfer(test.net, test.client, test.server, 300'000, 60s);
    REQUIRE(received);
    CHECK(*received == pattern(300'000, 300'000));
    CHECK(test.client->paths.at(id).abandoned);
    CHECK(test.client->open);
    CHECK(test.server->open);
}

TEST_CASE("an ACK for a QUIC packet the socket then refused to take is a protocol violation")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    const auto port = test.client_node->port;
    // The write completes later, as with a completion-based socket: the packet is submitted, not yet sent.
    test.client_node->writer_of(port).completion = 40ms;
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(1000, 8);
    REQUIRE(write_some(*out, data, 0, false) == data.size());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return !c.spaces[2].submitting.empty(); }, 1s));
    const auto number = c.spaces[2].submitting.front();
    wire::ack_frame forged;
    forged.ranges = {{number, number}};
    c.ack<false>(kind::application, forged, true);
    REQUIRE(c.spaces[2].acked_submitting.size() == 1);
    // The socket then reports that it would block: the datagram the ACK named never left.
    core::queued_packet deferred{};
    deferred.level = kind::application;
    deferred.number = number;
    deferred.generation = c.send_generation;
    c.output_deferred(deferred, 0);
    CHECK(c.spaces[2].acked_submitting.empty());
    CHECK_FALSE(c.open);
    CHECK(transport_error(c.failure) == 10);
    CHECK(out->data->acknowledged == 0);
}

TEST_CASE("two QUIC RESET_STREAM frames with different codes keep the first one")
{
    pair test;
    REQUIRE(test.handshake());
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(1000, 4);
    REQUIRE(write_some(*out, data, 0, false) == data.size());
    // RFC 9000 does not forbid it; only draft-ietf-quic-reliable-stream-reset does, once RESET_STREAM_AT is used.
    test.client->enqueue(kind::application, wire::encode(wire::reset_stream_frame{out->data->id, 1, data.size()}));
    test.client->enqueue(kind::application, wire::encode(wire::reset_stream_frame{out->data->id, 2, data.size()}));
    std::shared_ptr<core::stream_state> in;
    REQUIRE(test.net.run_until(
        [&]
        {
            in = in ? in : accept_stream(test.server);
            return in && in->data->peer_reset;
        }
    ));
    test.net.run_for(100ms);
    CHECK(in->data->peer_reset == 1U);
    CHECK(test.server->open);
}

TEST_CASE("QUIC short flights need no index and preserve holes until the last ACK")
{
    using history = core::sent_history<std::uint64_t>;
    history sent;
    for (std::uint64_t n = 19; n < 27; ++n)
    {
        sent[n] = n;
    }
    sent.erase(sent.find(21));
    sent.erase(sent.find(22));
    CHECK_FALSE(sent.contains(21));
    CHECK_THROWS_AS(sent.at(22), std::out_of_range);
    REQUIRE(sent.lower_bound(21) != sent.end());
    CHECK(sent.lower_bound(21)->first == 23);
    CHECK(sent.upper_bound(20) == sent.find(23));
    CHECK(sent.upper_bound(26) == sent.end());
    CHECK(sent.at(25) == 25);
    while (!sent.empty())
    {
        sent.erase(sent.begin());
    }
    CHECK(history::retained_slots() == 0);
}

TEST_CASE("QUIC bursts recycle send nodes above the inline stack and trim them while a packet stays live")
{
    struct record
    {
        std::shared_ptr<unsigned> payload;
    };

    pace::detail::cache_maintenance worker{0ms};
    core::flight_allocator<record> cache;
    auto payload = std::make_shared<unsigned>(37);
    auto* pinned = std::construct_at(cache.allocate(1), payload);
    const auto burst = [&](unsigned count)
    {
        std::vector<record*> records(count);
        for (auto& packet : records)
        {
            packet = std::construct_at(cache.allocate(1), payload);
        }
        CHECK(payload.use_count() == count + 2);
        for (auto* packet : records)
        {
            REQUIRE(packet->payload == payload);
            std::destroy_at(packet);
            cache.deallocate(packet, 1);
        }
        CHECK(payload.use_count() == 2);
    };
    for (int i = 0; i < 2; ++i)
    {
        burst(2050);
        CHECK(cache.retained() == 2048);
        CHECK(worker.poll_timeout(-1) == 0);
        burst(1500);
        CHECK(worker.poll_timeout(-1) == 0);
        CHECK(cache.retained() == 1500);
        burst(17);
        CHECK(worker.poll_timeout(-1) == 0);
        CHECK(cache.retained() == 17);
        CHECK(worker.poll_timeout(-1) == -1);
        CHECK(cache.retained() == 0);
        CHECK(*pinned->payload == 37);
    }
    std::destroy_at(pinned);
    cache.deallocate(pinned, 1);
    CHECK(payload.use_count() == 1);
}

TEST_CASE("QUIC returns a late packet directly when its worker pool has retired")
{
    using packet = std::shared_ptr<int>;
    using pool = core::flight_allocator<packet>;
    const auto body = std::make_shared<int>(17);
    std::size_t before{};
    bool bypassed{};
    std::thread worker(
        [&]
        {
            // Initialize the last owner before its worker pool so it
            // releases the frame only after that pool has been destroyed.
            const auto release = [result = &bypassed](packet* frame)
            {
                std::destroy_at(frame);
                pool{}.deallocate(frame, 1);
                *result = pool::retained() == 0;
            };
            static thread_local std::unique_ptr<packet, decltype(release)> last(nullptr, release);
            last.reset(std::construct_at(pool{}.allocate(1), body));
            auto* spare = pool{}.allocate(1);
            pool{}.deallocate(spare, 1);
            before = pool::retained();
        }
    );
    worker.join();
    CHECK(before == 1);
    CHECK(bypassed);
    CHECK(body.use_count() == 1);
}

TEST_CASE("QUIC widens only dense recovery indexes and releases them with a small tail still in flight")
{
    using history = core::sent_history<unsigned>;
    const auto base = quic::wire::maximum - 6000;
    history dense;
    history sparse;
    for (unsigned i = 0; i <= 1024; ++i)
    {
        if (i % 4 != 3)
        {
            dense[base + i] = i;
            if (i != 2)
            {
                sparse[base + i] = i;
            }
        }
    }
    CHECK(dense.indexed_slots() == 2048);
    CHECK(sparse.indexed_slots() == 0);
    CHECK_FALSE(sparse.contains(base + 2));
    REQUIRE(sparse.lower_bound(base + 2) != sparse.end());
    CHECK(sparse.lower_bound(base + 2)->second == 4);

    const auto first = dense.begin();
    for (unsigned i = 1025; i < 4096; ++i)
    {
        dense[base + i] = i;
    }
    CHECK(dense.indexed_slots() == 4096);
    CHECK_FALSE(dense.contains(base + 1023));
    REQUIRE(dense.lower_bound(base + 1023) != dense.end());
    CHECK(dense.lower_bound(base + 1023)->second == 1024);
    const auto last = dense.find(base + 4095);
    REQUIRE(last != dense.end());
    for (auto it = std::next(first); it != last;)
    {
        it = dense.erase(it);
    }
    CHECK(dense.indexed_slots() == 0);
    CHECK(dense.find(base) == first);
    CHECK(dense.lower_bound(base + 1) == last);
    dense[base + 4096] = 4096;
    CHECK(dense.indexed_slots() == 0);
    CHECK(dense.at(base + 4096) == 4096);
    CHECK(last->second == 4095);
    CHECK(first->second == 0);
}

TEST_CASE("QUIC short flight iterators survive promotion and a sparse index shrinking to one live packet")
{
    core::sent_history<core::sent_packet> sent;
    for (std::uint64_t n = 10; n <= 17; ++n)
    {
        sent[n].size = 1200;
    }
    const auto held = sent.find(17);
    REQUIRE(held != sent.end());
    const auto* address = &held->second;
    sent[18].size = 1201;
    CHECK(&sent.at(17) == address);
    sent[2048].size = 1202;
    sent.erase(sent.find(18));
    sent.erase(sent.find(2048));
    while (sent.begin() != held)
    {
        sent.erase(sent.begin());
    }
    REQUIRE(sent.size() == 1);
    sent[18].size = 1203;
    sent[16].size = 1204;
    REQUIRE(sent.upper_bound(17) != sent.end());
    CHECK(sent.upper_bound(17)->second.size == 1203);
    CHECK(sent.at(16).size == 1204);
    CHECK(&sent.at(17) == address);
    CHECK(held->second.size == 1200);
}

TEST_CASE("QUIC ordered ACKs and one later ACK range need no secondary packet storage")
{
    using history = core::loss_history;
    history h;
    const core::stamp at{};
    CHECK_FALSE(h.try_acknowledge(0));
    CHECK_FALSE(h.try_acknowledge(1));
    const auto first = h.sent();
    REQUIRE_FALSE(h.resolve(first, at, history::outcome::lost, 2s));
    const auto gap = h.sent();
    for (int i = 0; i < 2048; ++i)
    {
        REQUIRE(h.try_acknowledge(h.sent()));
    }
    CHECK_FALSE(h.deferred);
    CHECK(h.start == at);
    CHECK(h.base == gap);
    CHECK_FALSE(h.try_acknowledge(gap - 1));
    CHECK_FALSE(h.try_acknowledge(h.next));
    SUBCASE("the missing packet is acknowledged")
    {
        CHECK(h.try_acknowledge(gap));
    }
    SUBCASE("loss is declared before settling the later acknowledgements")
    {
        CHECK(h.resolve(gap, at + 3s, history::outcome::lost, 2s));
    }
    REQUIRE(h.empty());
    CHECK_FALSE(h.deferred);
    CHECK_FALSE(h.start.has_value());
    CHECK(h.try_acknowledge(h.sent()));
}

TEST_CASE("QUIC disjoint ACK ranges still break persistent loss runs in send order")
{
    using history = core::loss_history;
    using outcome = history::outcome;
    history h;
    const core::stamp at{};
    const auto first = h.sent();
    const auto lost = h.sent();
    REQUIRE(h.try_acknowledge(h.sent()));
    REQUIRE(h.try_acknowledge(h.sent()));
    const auto gap = h.sent();
    const auto last = h.sent();
    REQUIRE(h.try_acknowledge(last));
    CHECK_FALSE(h.deferred);
    CHECK_FALSE(h.resolve(gap, at + 7s, outcome::lost, 3s));
    CHECK_FALSE(h.resolve(lost, at + 2s, outcome::lost, 3s));
    CHECK_FALSE(h.resolve(first, at, outcome::lost, 3s));
    CHECK_FALSE(h.start.has_value());
    REQUIRE(h.empty());
    CHECK(h.try_acknowledge(h.sent()));
}

TEST_CASE("QUIC delayed ACKs survive bitmap rotation and expansion past its high bit")
{
    core::loss_history h;
    using outcome = core::loss_history::outcome;
    const core::stamp at{};
    for (int i = 0; i < 132; ++i)
    {
        h.sent();
    }
    const auto base = h.base;
    REQUIRE(h.try_acknowledge(base + 64));
    REQUIRE(h.try_acknowledge(base + 65));
    REQUIRE(h.try_acknowledge(base + 66));
    REQUIRE(h.try_acknowledge(base));
    CHECK_FALSE(h.deferred);
    SUBCASE("retire through the first distant range")
    {
        for (auto i = base + 1; i < base + 64; ++i)
        {
            REQUIRE(h.try_acknowledge(i));
        }
        CHECK(h.base == base + 67);
        CHECK_FALSE(h.deferred);
    }
    SUBCASE("another distant range needs individual outcomes")
    {
        REQUIRE_FALSE(h.try_acknowledge(base + 131));
        CHECK_FALSE(h.resolve(base + 131, at + 10s, outcome::lost, 3s));
        for (auto i = base + 1; i < base + 64; ++i)
        {
            CHECK_FALSE(h.resolve(i, at, outcome::lost, 3s));
        }
        CHECK(h.base == base + 67);
        CHECK_FALSE(h.start.has_value());
        for (auto i = base + 67; i < base + 131; ++i)
        {
            CHECK_FALSE(h.resolve(i, at, outcome::rejected, 3s));
        }
        CHECK(h.start == at + 10s);
        CHECK(h.empty());
    }
}

TEST_CASE("QUIC repeated socket stalls preserve original times for persistent loss only")
{
    using outcome = core::loss_history::outcome;
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.history.empty(); }));
    const auto at = test.net.now();
    core::packet_space packets;
    auto& first = packets.sent[11];
    first.time = at;
    first.send_order = c.history.sent();
    auto& next = packets.sent[12];
    next.time = at + 4s;
    next.send_order = c.history.sent();
    packets.awaiting_send.push_back(11);
    packets.submitting.push_back(12);
    for (auto delta : {5s, 6s})
    {
        c.stalled_since = at + delta - 1s;
        c.resume_output(packets, 0, at + delta);
        CHECK(first.time == at + delta);
        CHECK(next.time == at + delta);
        CHECK(packets.last_sent == at + delta);
    }
    CHECK_FALSE(c.history.resolve(next.send_order, next.time, outcome::lost, 3s));
    CHECK(c.history.resolve(first.send_order, first.time, outcome::lost, 3s));
    CHECK(c.history.empty());
}

TEST_CASE("QUIC persistent congestion spans a packet number space discarded in between")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    REQUIRE(test.net.run_until([&] { return c.history.empty(); }));
    const auto& cc = c.controller_for(0);
    const auto before = cc.window(cc.controller);
    REQUIRE(before > 2 * quic::cc::cubic::mss);
    // A 1-RTT packet, a Handshake packet and another 1-RTT packet, a second apart: far longer than the persistent
    // congestion period. Both 1-RTT packets are lost, and the Handshake one is discarded with its space.
    const auto start = test.net.now();
    core::sent_packet first, discarded, last;
    first.time = start;
    first.send_order = c.history.sent();
    discarded.time = start + 1s;
    discarded.send_order = c.history.sent();
    last.time = start + 2s;
    last.send_order = c.history.sent();
    c.space(kind::handshake).sent[0] = discarded;
    c.discard(kind::handshake);
    CHECK(cc.window(cc.controller) == before);
    // A discarded packet was not acknowledged (RFC 9002, Sections 6.4 and 7.6.2): it does not break the run.
    c.resolve(first, core::loss_history::outcome::lost, start + 3s);
    c.resolve(last, core::loss_history::outcome::lost, start + 3s);
    CHECK(cc.window(cc.controller) == 2 * quic::cc::cubic::mss);
    CHECK(c.history.empty());
}

namespace
{
// Whether `d` is a 1-RTT datagram from `client` that carries the byte at `offset` of `stream`, read with the server's
// keys. Connection IDs are 12 bytes long in the simulator.
bool carries(
    core::connection_state& server,
    const core::connection_state& client,
    const datagram& d,
    std::uint64_t stream,
    std::uint64_t offset
)
{
    auto& keys = server.key(kind::application).rx;
    if (d.bytes.empty() || (pace::crypto::detail::as_uint(d.bytes.front()) & 0x80) != 0 || !keys)
    {
        return false;
    }
    const auto plain = keys->open(d.bytes, 1 + 12, client.spaces[2].next);
    if (!plain)
    {
        return false;
    }
    wire::reader frames{plain->payload};
    while (!frames.rest.empty())
    {
        const auto frame = wire::read_frame(frames, kind::application);
        if (const auto* data = std::get_if<wire::stream_frame>(&frame);
            data && data->stream_id == stream && data->offset <= offset && offset < data->offset + data->data.size())
        {
            return true;
        }
    }
    return false;
}

// Runs `test` for up to `limit` or until `done` holds, and returns whether it did. Every `interval` each side writes
// `chunk` bytes on a stream of its own, which the other reads.
template <class Predicate>
bool chatter(pair& test, std::size_t chunk, microseconds interval, microseconds limit, Predicate done)
{
    struct direction
    {
        std::shared_ptr<core::connection_state> from, to;
        std::shared_ptr<core::stream_state> out, in{};
        std::size_t written = 0;
        buffer received{};
    };

    std::array<direction, 2> directions{
        direction{test.client, test.server, open_stream(test.client)},
        direction{test.server, test.client, open_stream(test.server)}
    };
    const auto end = test.net.now() + limit;
    while (test.net.now() < end)
    {
        for (auto& d : directions)
        {
            REQUIRE(d.out);
            if (d.from->open)
            {
                d.written += write_some(*d.out, pattern(chunk, static_cast<unsigned>(d.written)), 0, false);
            }
        }
        const bool finished = test.net.run_until(
            [&]
            {
                for (auto& d : directions)
                {
                    d.in = d.in ? d.in : accept_stream(d.to);
                    if (d.in && d.to->open)
                    {
                        read_all(*d.in, d.received);
                    }
                }
                return done();
            },
            interval
        );
        if (finished)
        {
            return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE("a QUIC sender closes the connection when its peer never acknowledges one range of stream data")
{
    // The client's window stays open, so that it sends more than the lost frame and the server acknowledges that.
    struct restore
    {
        std::uint64_t window = adjustable_window::window;

        ~restore()
        {
            adjustable_window::window = window;
        }
    } restore_window;

    adjustable_window::window = std::uint64_t{1} << 20;
    quic_node::options open_window;
    open_window.make_path = pace::quic::detail::engine_access::factory<adjustable_policies>().path;
    pair test(1, {}, {}, {}, open_window);
    REQUIRE(test.handshake());
    auto stuck = open_stream(test.client);
    REQUIRE(stuck);
    const auto data = pattern(4000, 9);
    REQUIRE(write_some(*stuck, data, 0, false) == data.size());
    const auto id = stuck->data->id;
    // The server acknowledges every packet the client sends, except each one that carries byte 2000 of the stream: as
    // if it dropped them. A stream each way keeps packets coming and going: the idle timer never expires.
    test.net.between(client_address, server_address).drop = [&](const datagram& d)
    { return carries(*test.server, *test.client, d, id, 2000); };
    const auto start = test.net.now();
    REQUIRE(chatter(test, 500, 100ms, 5min, [&] { return !test.client->open; }));
    const auto elapsed = test.net.now() - start;
    // Sixteen losses of the frame, over as long as the idle timeout (30 s by default).
    CHECK(elapsed >= 30s);
    CHECK(elapsed < 40s);
    try
    {
        std::rethrow_exception(test.client->failure);
    }
    catch (const std::system_error& e)
    {
        CHECK(e.code() == std::errc::timed_out);
    }
    // The server hears a CONNECTION_CLOSE with NO_ERROR.
    REQUIRE(test.net.run_until([&] { return !test.server->open; }, 1s));
    CHECK(test.server->peer_transport_error == 0U);
}

TEST_CASE("a lossy QUIC path that delivers every frame eventually keeps its connection")
{
    pair test(5);
    test.net.defaults.loss = 0.15;
    test.net.defaults.delay = 40ms;
    test.net.defaults.jitter = 10ms;
    REQUIRE(test.handshake(30s));
    // A minute of a steady stream across 15% loss: some frames are lost several times over, none for good.
    CHECK_FALSE(chatter(test, 1000, 20ms, 60s, [] { return false; }));
    CHECK(test.client->open);
    CHECK(test.server->open);
    CHECK(test.client->traffic.packets_lost > 100);
}

TEST_CASE("QUIC completes an unsent private STREAM tail across bulk writes without consuming another ready slot")
{
    for (const auto& [length, framing] : {std::pair{7U, 0U}, std::pair{1025U, 0U}, std::pair{1025U, 5U}})
    {
        pair test(14);
        REQUIRE(test.handshake());
        test.net.run_for(200ms);
        auto out = open_stream(test.client);
        REQUIRE(out);
        auto& c = *test.client;
        auto& stream = *out->data;
        const auto packet = c.largest_send_mtu() - core::short_header_budget;
        const auto before = c.buffered_send;
        const auto sent = c.total_sent;
        buffer expected;
        const auto start = pattern(900, 8);
        for (unsigned i = 0; i < core::stream_buffer::ready_limit; ++i)
        {
            c.send_stream(out->data, start, false);
            wire::append(expected, start);
        }
        auto previous = std::make_shared<const std::string>(length, 'x');
        const auto prefix = pattern(framing, 71);
        c.send_stream(out->data, prefix, false, kind::application, pace::as_bytes(*previous), c.pin_body(previous));
        wire::append(expected, prefix);
        wire::append(expected, pace::as_bytes(*previous));
        previous.reset();
        REQUIRE(stream.backlog);
        REQUIRE(stream.backlog->size() == 1);
        const auto offset = expected.size() - length - prefix.size();
        const auto head = pattern(17, 31);
        auto body = std::make_shared<const std::string>(8192, 'y');
        REQUIRE(core::write_stream(*out, head, pace::as_bytes(*body), true, &body) == head.size() + body->size());
        wire::append(expected, head);
        wire::append(expected, pace::as_bytes(*body));
        body.reset();
        REQUIRE(stream.backlog);
        REQUIRE_FALSE(stream.backlog->empty());
        const auto& joined = *stream.backlog->front();
        CHECK(joined.offset == offset);
        CHECK_FALSE(joined.fin);
        CHECK(joined.encoded_size() == packet);
        CHECK(stream.ready_frames == core::stream_buffer::ready_limit);
        CHECK(stream.total == expected.size());
        CHECK(stream.unsettled == expected.size());
        CHECK(c.buffered_send == before + expected.size());
        CHECK(c.total_sent == sent + expected.size());

        std::shared_ptr<core::stream_state> incoming;
        buffer received;
        bool complete = false;
        REQUIRE(test.net.run_until(
            [&]
            {
                if (!incoming)
                {
                    incoming = accept_stream(test.server);
                }
                if (incoming && !complete)
                {
                    complete = read_all(*incoming, received);
                }
                return complete && stream.fin_acked && stream.unsettled == 0;
            },
            5s
        ));
        CHECK(received == expected);
        CHECK(c.buffered_send == before);
    }
}

TEST_CASE("QUIC extends a queued immutable tail only across contiguous writes from the same body")
{
    for (const std::size_t gap : {0U, 1U})
    {
        pair test(45);
        REQUIRE(test.handshake());
        test.net.run_for(200ms);
        auto out = open_stream(test.client);
        REQUIRE(out);
        auto& c = *test.client;
        auto& stream = *out->data;
        const auto before = c.buffered_send;
        const auto room = c.largest_send_mtu() - core::short_header_budget;
        std::size_t offset = 0;
        for (unsigned i = 0; i < core::stream_buffer::ready_limit + 2; ++i)
        {
            offset += room - wire::stream_frame::header_size(stream.id, offset, room);
        }
        // Start with a one-byte length encoding. Filling the packet has
        // to update the header even though the backing stays the same.
        const auto first = offset + 17;
        const auto data = pattern(first + 8192, 71);
        auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
        std::weak_ptr<const std::string> lease = body;
        const auto input = pace::as_bytes(*body);
        REQUIRE(core::write_stream(*out, {}, input.first(first), false, &body) == first);
        REQUIRE(stream.backlog);
        const auto* pending = stream.backlog->runs.back().first.get();
        REQUIRE(pending->shared_payload);
        REQUIRE(pending->offset == offset);
        REQUIRE(pending->bytes == 17);
        const auto rest = input.subspan(first + gap);
        REQUIRE(core::write_stream(*out, {}, rest, true, &body) == rest.size());
        CHECK(bool(pending->shared_payload) == (gap == 0));
        CHECK(pending->encoded_size() == room);
        CHECK(c.buffered_send == before + data.size() - gap);
        body.reset();

        auto expected = data;
        if (gap)
        {
            expected.erase(expected.begin() + static_cast<buffer::difference_type>(first));
        }
        std::shared_ptr<core::stream_state> incoming;
        buffer received;
        bool complete = false;
        REQUIRE(test.net.run_until(
            [&]
            {
                if (!incoming)
                {
                    incoming = accept_stream(test.server);
                }
                if (incoming && !complete)
                {
                    complete = read_all(*incoming, received);
                }
                return complete && stream.fin_acked && !stream.unsettled;
            },
            5s
        ));
        CHECK(received == expected);
        CHECK(lease.expired());
        CHECK(c.buffered_send == before);
    }
}

TEST_CASE("an empty FIN completes a queued shared QUIC slice without a separate header allocation")
{
    pair test(15);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& pending = c.space(kind::application).pending;
    const auto body = std::make_shared<const std::string>(1024, 'q');
    const auto before = pending.size();
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), false, &body) == body->size());
    REQUIRE(pending.size() == before + 1);
    REQUIRE(pending.back()->shared_payload);
    CHECK(pending.back()->data.capacity() == 0);
    CHECK_FALSE(pending.back()->fin);
    CHECK(core::write_stream(*out, {}, {}, true) == 0);
    REQUIRE(pending.size() == before + 1);
    CHECK(pending.back()->fin);
    buffer actual;
    pending.back()->append_to(actual);
    CHECK(actual == wire::encode(wire::stream_frame{out->data->id, 0, pace::as_bytes(*body), true}));
}

TEST_CASE("QUIC retries the same single STREAM after the port runs out of room")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& sender = *test.client;
    auto& port = *sender.primary_port();
    auto& space = sender.space(kind::application);
    REQUIRE(space.pending.empty());
    REQUIRE(port.packets.empty());
    auto data = pattern(1100, 27);
    REQUIRE(core::write_stream(*out, data, {}, true) == data.size());
    REQUIRE(space.pending.size() == 1);
    const auto* queued = space.pending.front().get();
    port.jumbo_slots = core::local_port::limit;
    sender.flush<false>();
    REQUIRE(space.pending.size() == 1);
    REQUIRE(space.pending.front().get() == queued);
    CHECK(space.pending.front().use_count() == 1);
    CHECK(queued->queued);
    CHECK_FALSE(queued->transmitted());
    port.jumbo_slots = 0;
    port.available();
    sender.flush<false>();
    CHECK(space.pending.empty());
    REQUIRE_FALSE(space.sent.empty());
    const auto& sent = space.sent.rbegin()->second.content;
    REQUIRE(sent.get() == queued);
    CHECK_FALSE(sent->queued);
    CHECK(sent->fin);
    CHECK(sent->bytes == data.size());
    CHECK(sent->latest_packet == space.sent.rbegin()->first);
}

TEST_CASE("QUIC rotates released streams and retires each only after its last ACK gap closes")
{
    pair test(103);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    REQUIRE(space.pending.empty());
    const auto before = c.buffered_send;
    const auto consumed = c.window.consumed;
    constexpr auto ready = core::stream_buffer::ready_limit;
    const auto data = pattern(13, 4);
    const auto queue = [&]
    {
        auto out = open_stream(test.client, quic::stream_type::unidirectional);
        REQUIRE(out);
        for (unsigned i = 0; i < ready + 2; ++i)
        {
            c.send_stream(out->data, data, i == ready + 1);
        }
        return out->data;
    };
    // The application has finished both writes before the first packet leaves.
    const auto a = queue();
    const auto b = queue();
    REQUIRE(a->released);
    REQUIRE(b->released);
    core::item missing;
    const auto rotate = [&](const auto& stream, unsigned first, unsigned count)
    {
        for (auto i = first; i < first + count; ++i)
        {
            REQUIRE_FALSE(space.pending.empty());
            auto frame = space.pending.front();
            CHECK(frame->stream.get() == stream.get());
            CHECK(frame->offset == i * data.size());
            space.pop_pending();
            if (stream == a && i == 0)
            {
                missing = std::move(frame);
            }
            else
            {
                c.settle(frame);
            }
        }
    };
    rotate(a, 0, ready);
    rotate(b, 0, ready);
    rotate(a, ready, 2);
    rotate(b, ready, 2);
    REQUIRE(missing);
    CHECK(space.pending.empty());
    CHECK(a->fin_acked);
    CHECK(a->acknowledged == 0);
    CHECK_FALSE(c.stream_closed(a->id));
    CHECK(c.stream_closed(b->id));
    CHECK(c.buffered_send == before + data.size());
    c.settle(missing);
    CHECK(a->acknowledged == a->total);
    CHECK(c.stream_closed(a->id));
    CHECK(c.window.consumed == consumed);
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC rotates short private queues and trims their spilled suffix on reliable reset")
{
    pair test(64);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& stream = *out->data;
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    REQUIRE(space.pending.empty());
    const auto before = c.buffered_send;
    constexpr std::size_t ready = core::stream_buffer::ready_limit;
    auto append = [&]
    {
        auto data = std::byte{static_cast<unsigned char>(stream.total)};
        REQUIRE(core::write_stream(*out, std::span{&data, 1}, {}, false) == 1);
    };
    std::size_t next = 0;
    auto send = [&]
    {
        REQUIRE_FALSE(space.pending.empty());
        const auto frame = space.pending.front();
        REQUIRE(frame->offset == next);
        REQUIRE(frame->bytes == 1);
        CHECK(frame->data.back() == std::byte{static_cast<unsigned char>(next)});
        ++next;
        space.pop_pending();
        c.settle(frame);
    };

    for (std::size_t i = 0; i < ready + 1; ++i)
    {
        append();
    }
    REQUIRE(stream.backlog);
    auto& runs = stream.backlog->runs;
    const auto capacity = runs.local.size();
    for (std::size_t i = 1; i < capacity; ++i)
    {
        append();
    }
    for (std::size_t i = 0; i < capacity + 3; ++i)
    {
        send();
        append();
    }
    CHECK_FALSE(runs.overflow);
    CHECK(runs.size() == capacity);
    CHECK(c.buffered_send == before + ready + capacity);
    for (std::size_t i = 0; i < capacity * 2; ++i)
    {
        append();
    }
    REQUIRE(runs.overflow);
    REQUIRE(runs.size() == capacity * 3);
    for (std::size_t i = 0; i < runs.size(); ++i)
    {
        CHECK(runs[i].first->offset == next + ready + i);
    }
    SUBCASE("front rotation crosses into the overflow without reordering")
    {
        REQUIRE(core::write_stream(*out, {}, {}, true) == 0);
        while (!space.pending.empty())
        {
            send();
        }
        CHECK(next == stream.total);
        CHECK(stream.fin_acked);
        CHECK_FALSE(stream.backlog);
        CHECK(c.buffered_send == before);
    }
    SUBCASE("trimming first removes the overflow, then the wrapped slots")
    {
        const auto keep = next + ready + capacity;
        c.reset_sending(stream, 1, keep);
        REQUIRE(stream.backlog);
        REQUIRE(runs.size() == capacity);
        CHECK_FALSE(runs.overflow);
        CHECK(runs.back().first->offset == keep - 1);
        c.reset_sending(stream, 1, keep - 1);
        REQUIRE(stream.backlog);
        CHECK(runs.back().first->offset == keep - 2);
        CHECK(c.buffered_send == before + ready + capacity - 1);
        c.reset_sending(stream, 1, 0);
        CHECK_FALSE(stream.backlog);
        CHECK(c.buffered_send == before);
    }
}

TEST_CASE("QUIC coalesces adjacent immutable runs without skipping another stream's queue order")
{
    for (const bool interleave : {false, true})
    {
        pair test(17);
        REQUIRE(test.handshake());
        test.net.run_for(200ms);
        auto out = open_stream(test.client);
        REQUIRE(out);
        auto& c = *test.client;
        auto& space = c.space(kind::application);
        REQUIRE(space.pending.empty());
        const auto before = c.buffered_send;
        auto& stream = *out->data;
        const auto room = c.largest_send_mtu() - core::short_header_budget;
        std::size_t cut = 0;
        std::size_t size = 0;
        for (unsigned n = 0; n < 40; ++n)
        {
            size += room - wire::stream_frame::header_size(stream.id, size, room);
            if (n == 23)
            {
                cut = size;
            }
        }
        const auto data = pattern(size, 23);
        auto file = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
        const auto input = pace::as_bytes(*file);
        REQUIRE(core::write_stream(*out, {}, input.first(cut), false, &file) == cut);
        REQUIRE(stream.backlog);
        const auto runs = stream.backlog->runs.size();
        const auto sequence = c.frames_queued;
        std::shared_ptr<core::stream_state> other;
        if (interleave)
        {
            other = open_stream(test.client);
            REQUIRE(other);
            REQUIRE(core::write_stream(*other, input.first(1), {}, true) == 1);
        }
        REQUIRE(core::write_stream(*out, {}, input.subspan(cut), true, &file) == size - cut);
        REQUIRE(stream.backlog);
        CHECK(stream.backlog->runs.size() == runs + (interleave ? 1 : 0));
        CHECK(c.frames_queued == sequence + (interleave ? 17 : 16));
        CHECK(stream.backlog->size() + stream.ready_frames == 40);
        CHECK(c.buffered_send == before + size + (interleave ? 1 : 0));
        file.reset();
        buffer received;
        while (!space.pending.empty())
        {
            auto current = space.pending.front();
            if (current->stream.get() == out->data.get())
            {
                REQUIRE(current->offset == received.size());
                if (current->offset == cut)
                {
                    CHECK(current->order == sequence + (interleave ? 1 : 0));
                }
                current->append_stream_data(received);
                CHECK(current->fin == (received.size() == size));
            }
            space.pop_pending();
            c.settle(current);
        }
        CHECK(stream.fin_acked);
        CHECK(received == data);
        CHECK(c.buffered_send == before);
    }
}

TEST_CASE("QUIC rotates a shared STREAM into the space left by short ready frames")
{
    pair test(68);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    auto other = open_stream(test.client);
    REQUIRE(out);
    REQUIRE(other);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    REQUIRE(space.pending.empty());
    c.pmtu.current = core::ethernet_payload;
    const auto before = c.buffered_send;
    const auto room = c.largest_send_mtu() - core::short_header_budget;
    const auto data = pattern(64000, 19);
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), true, &body) == data.size());
    body.reset();
    auto& stream = *out->data;
    REQUIRE(stream.backlog);
    REQUIRE(stream.backlog->size() > core::pacing_batch_packets / 2);
    REQUIRE(stream.backlog->size() <= core::pacing_batch_packets);
    const auto append = [&](std::size_t length)
    {
        c.send_stream(other->data, pattern(length, 4), false);
        return space.pending.back()->encoded_size();
    };
    std::size_t used = 0;
    SUBCASE("two short frames")
    {
        used = append(600);
        used += append(250);
    }
    SUBCASE("the third frame starts another packet")
    {
        append(800);
        append(500);
        used = append(200);
    }
    SUBCASE("all three fit")
    {
        used = append(350);
        used += append(320);
        used += append(310);
    }
    SUBCASE("a longer chain keeps its original slices")
    {
        for (unsigned i = 0; i < 4; ++i)
        {
            append(175);
        }
    }
    SUBCASE("a retransmission is not a fresh prefix")
    {
        append(500);
        space.pending.back()->latest_packet = 0;
        append(250);
    }
    const auto charged = c.buffered_send;
    auto held = space.pop_pending(room);
    CHECK(space.pending.back()->encoded_size() == room - used);
    CHECK(stream.ready_frames == core::stream_buffer::ready_limit);
    CHECK(c.buffered_send == charged);
    buffer received;
    held->append_stream_data(received);
    while (!space.pending.empty())
    {
        auto frame = space.pop_pending(room);
        if (frame->stream.get() == &stream)
        {
            CHECK(frame->offset == received.size());
            frame->append_stream_data(received);
            CHECK(frame->fin == (received.size() == data.size()));
        }
        c.settle(frame);
    }
    CHECK(received == data);
    CHECK(stream.acknowledged == 0);
    c.settle(held);
    CHECK(stream.fin_acked);
    CHECK(stream.acknowledged == data.size());
    CHECK(stream.unsettled == 0);
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC settles a shifted private run after a reliable reset and a smaller MTU")
{
    pair test(61);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    auto other = open_stream(test.client);
    REQUIRE(out);
    REQUIRE(other);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    REQUIRE(space.pending.empty());
    c.pmtu.current = core::ethernet_payload;
    const auto before = c.buffered_send;
    const auto data = pattern(48000, 19);
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), false, &body) == data.size());
    body.reset();
    auto& stream = *out->data;
    REQUIRE(stream.backlog);
    REQUIRE(stream.backlog->runs.front().count >= 2);
    const auto original = stream.backlog->size();
    c.send_stream(other->data, pattern(1230, 1), true);
    const auto room = core::ethernet_payload - core::short_header_budget;
    const auto tail = space.pending.back()->encoded_size();
    auto held = space.pending.front();
    space.pop_pending(room);
    REQUIRE(space.pending.back()->encoded_size() + tail == room);
    REQUIRE(stream.backlog);
    CHECK(stream.backlog->size() == original);
    CHECK(stream.ready_frames == core::stream_buffer::ready_limit);
    REQUIRE(stream.backlog->runs.size() >= 2);
    const auto& run = stream.backlog->runs.front();
    const auto& end = stream.backlog->runs[1].first;
    REQUIRE(end->offset == run.first->offset + run.count * run.first->bytes);
    const auto reliable = end->offset + 1;
    c.reset_sending(stream, 9, reliable);
    c.pmtu.current = core::base_mtu;
    buffer bytes;
    held->append_stream_data(bytes);
    while (!space.pending.empty())
    {
        auto frame = space.pending.front();
        if (!frame->done && !c.fit_application_frame(space, frame, c.pmtu.current))
        {
            continue;
        }
        if (!frame->done && frame->stream.get() == out->data.get())
        {
            CHECK(frame->offset == bytes.size());
            frame->append_stream_data(bytes);
            CHECK_FALSE(frame->fin);
        }
        space.pop_pending(c.pmtu.current - core::short_header_budget);
        c.settle(frame);
        c.settle(frame);
    }
    CHECK(stream.acknowledged == 0);
    c.settle(held);
    c.settle(held);
    CHECK(stream.acknowledged == reliable);
    CHECK(bytes.size() == reliable);
    CHECK(std::ranges::equal(bytes, std::span(data).first(static_cast<std::size_t>(reliable))));
    CHECK(stream.unsettled == 0);
    CHECK(stream.ready_frames == 0);
    CHECK_FALSE(stream.backlog);
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC shifts a pinned run twice across an offset width change before an MTU reduction")
{
    pair test(61);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    auto other = open_stream(test.client);
    REQUIRE(out);
    REQUIRE(other);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    REQUIRE(space.pending.empty());
    const auto before = c.buffered_send;
    // A one-byte offset fits one extra byte in the first frame. Frame 14 starts at 16381.
    c.pmtu.current = 1307;
    const auto data = pattern(14 * 1260 + 1, 19);
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), true, &body) == data.size());
    body.reset();
    auto& stream = *out->data;
    REQUIRE(stream.backlog);
    const auto count = stream.backlog->runs.front().count;
    REQUIRE(count >= 3);

    std::deque<core::item> sent;
    buffer bytes;
    const auto rotate = [&]
    {
        const auto& frame = sent.emplace_front(space.pending.front());
        if (frame->stream.get() == out->data.get())
        {
            CHECK(frame->offset == bytes.size());
            frame->append_stream_data(bytes);
            CHECK(frame->fin == (bytes.size() == data.size()));
        }
        space.pop_pending(c.pmtu.current - core::short_header_budget);
    };
    // Each sibling tail leaves a smaller gap, splitting the same run twice.
    for (const auto size : {960U, 1060U})
    {
        c.send_stream(other->data, pattern(size, 1), size == 1060);
        const auto tail = space.pending.back()->encoded_size();
        rotate();
        CHECK(space.pending.back()->encoded_size() + tail == c.pmtu.current - core::short_header_budget);
    }
    REQUIRE(stream.backlog);
    CHECK(stream.backlog->runs.front().count == count - 2);
    CHECK(stream.unsettled == data.size());
    const auto& last = *stream.backlog->runs.back().first;
    CHECK(last.offset >= 16384);
    CHECK(last.shared_header_size == wire::stream_frame::header_size(stream.id, last.offset, last.bytes));

    c.pmtu.current = core::base_mtu;
    while (!space.pending.empty())
    {
        auto frame = space.pending.front();
        if (c.fit_application_frame(space, frame, c.pmtu.current))
        {
            rotate();
        }
    }
    CHECK(bytes == data);
    for (const auto& frame : sent)
    {
        c.settle(frame);
        c.settle(frame);
    }
    CHECK(stream.acknowledged == data.size());
    CHECK(stream.fin_acked);
    CHECK(stream.unsettled == 0);
    CHECK(stream.ready_frames == 0);
    CHECK_FALSE(stream.backlog);
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC aligns only consecutive slices of a private immutable stream")
{
    for (bool interleave : {false, true})
    {
        pair test(41);
        REQUIRE(test.handshake());
        test.net.run_for(200ms);
        auto out = open_stream(test.client);
        auto other = open_stream(test.client);
        REQUIRE(out);
        REQUIRE(other);
        auto& c = *test.client;
        auto& stream = *out->data;
        for (unsigned i = 0; i < core::stream_buffer::ready_limit; ++i)
        {
            c.send_stream(out->data, pace::as_bytes("x"), false);
        }
        auto body = std::make_shared<const std::string>(2100, 'b');
        const auto pinned = c.pin_body(body);
        REQUIRE(pinned);
        const auto payload = pace::as_bytes(*body);
        c.send_stream(out->data, {}, false, kind::application, payload.first(1050), pinned);
        if (interleave)
        {
            c.send_stream(other->data, pace::as_bytes("y"), true);
        }
        c.send_stream(out->data, {}, true, kind::application, payload.subspan(1050), pinned);
        REQUIRE(stream.backlog);
        REQUIRE(stream.backlog->size() == 2);
        constexpr auto room = core::ethernet_payload - core::short_header_budget;
        auto first = stream.backlog->take_aligned(room);
        CHECK(first->encoded_size() == (interleave ? 1050 + first->shared_header_size : room));
        CHECK_FALSE(first->fin);
        REQUIRE(stream.backlog->size() == 1);
        auto last = stream.backlog->take_aligned(room);
        CHECK(last->fin);
        CHECK(first->offset + first->bytes == last->offset);
        CHECK(first->bytes + last->bytes == body->size());
        CHECK(last->shared_payload.get() == payload.data() + first->bytes);
        CHECK(stream.backlog->empty());
        stream.backlog.reset();
    }
}

TEST_CASE("QUIC schedules one ready slot per packet of a deferred immutable write")
{
    pair test(61);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& stream = *out->data;
    auto& packets = c.space(kind::application);
    REQUIRE(packets.pending.empty());
    const auto packet = c.largest_send_mtu() - core::short_header_budget;
    auto body = std::make_shared<const std::string>(96 * 1024, 'a');
    const auto before = c.buffered_send;
    const auto sent = c.total_sent;
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), true, &body) == body->size());
    REQUIRE(stream.backlog);
    constexpr auto ready = core::stream_buffer::ready_limit;
    REQUIRE(packets.pending.size() == ready);
    REQUIRE(stream.backlog->size() > 24);
    CHECK(stream.backlog->runs.size() <= 3);
    CHECK(c.buffered_send == before + body->size());
    CHECK(c.total_sent == sent + body->size());

    SUBCASE("a reliable reset retains exactly the slots intersecting the prefix")
    {
        const auto& run = stream.backlog->runs.front();
        REQUIRE(run.count >= 3);
        const auto start = run.first->offset;
        const auto width = run.first->bytes;
        c.reset_sending(stream, 1, start + width + 1);
        REQUIRE(stream.backlog);
        REQUIRE(stream.backlog->size() == 2);
        CHECK(stream.unsettled == start + 2 * width);
        CHECK(c.buffered_send == before + stream.unsettled);
        c.reset_sending(stream, 1, start);
        CHECK_FALSE(stream.backlog);
        CHECK(stream.unsettled == start);
        c.reset_sending(stream, 1, 0);
        CHECK(c.buffered_send == before);
        CHECK(stream.unsettled == 0);
    }

    SUBCASE("each rotation owns independent reliable bytes")
    {
        // Rotate exactly as flush does. Hold an independent record until all
        // later rotations finish, as recovery would for a missing ACK.
        const auto count = packets.pending.size() + stream.backlog->size();
        std::size_t offset = 0;
        core::item held;
        for (std::size_t i = 0; i < count; ++i)
        {
            REQUIRE(packets.pending.size() == std::min<std::size_t>(ready, count - i));
            const auto& frame = packets.pending.front();
            CHECK(frame->offset == offset);
            CHECK(frame->fin == (i + 1 == count));
            if (i + 1 < count)
            {
                REQUIRE(frame->shared_payload);
                CHECK(frame->shared_payload.get() == pace::as_bytes(*body).data() + offset);
                CHECK(frame->encoded_size() == packet);
                CHECK(frame->shared_header_size == wire::stream_frame::header_size(stream.id, offset, frame->bytes));
            }
            if (i == ready)
            {
                held = frame;
            }
            offset += frame->bytes;
            packets.pop_pending();
        }
        REQUIRE(held);
        CHECK(held->shared_payload.get() == pace::as_bytes(*body).data() + held->offset);
        CHECK_FALSE(held->fin);
        CHECK_FALSE(held->queued);
        CHECK(offset == body->size());
        CHECK_FALSE(stream.backlog);
        CHECK(stream.ready_frames == 0);
        CHECK(packets.pending.empty());
    }
}

TEST_CASE("QUIC joins a short final write only to an unsent end of the same pinned extent")
{
    pair test(67);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    REQUIRE(space.pending.empty());
    auto& stream = *out->data;
    const auto before = c.buffered_send;
    const auto room = c.largest_send_mtu() - core::short_header_budget;
    std::size_t cut = 0;
    for (unsigned i = 0; i <= core::stream_buffer::ready_limit; ++i)
    {
        cut += room - wire::stream_frame::header_size(stream.id, cut, room);
    }
    constexpr auto suffix = 97U;
    cut += 320;
    const auto data = pattern(cut + suffix, 13);
    auto file = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    stream.send_limit = cut;
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*file), true, &file) == cut);
    REQUIRE_FALSE(stream.finish);
    REQUIRE(stream.backlog);
    REQUIRE(stream.backlog->runs.back().first->shared_payload);
    const auto sequence = c.frames_queued;
    stream.send_limit += suffix;
    bool join = false;
    buffer collected;
    core::item retained;
    SUBCASE("the private tail can reuse its pin")
    {
        join = true;
    }
    SUBCASE("the tail can still finish after rotating into the ready queue")
    {
        while (stream.backlog)
        {
            auto frame = space.pending.front();
            frame->append_stream_data(collected);
            space.pop_pending();
            c.settle(frame);
        }
        join = true;
    }
    SUBCASE("a different immutable extent starts a fresh frame")
    {
        file = std::make_shared<const std::string>(file->substr(cut));
    }
    SUBCASE("a retained frame cannot grow under its observer")
    {
        retained = stream.backlog->runs.back().first;
    }
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*file).last(suffix), true, &file) == suffix);
    CHECK(stream.finish);
    CHECK(c.frames_queued == sequence + (join ? 0 : 1));
    CHECK(c.buffered_send == before + data.size() - collected.size());
    file.reset();
    while (!space.pending.empty())
    {
        auto frame = space.pending.front();
        CHECK(frame->offset == collected.size());
        frame->append_stream_data(collected);
        CHECK(frame->fin == (collected.size() == data.size()));
        if (frame->fin)
        {
            CHECK(frame->bytes == (join ? 320 + suffix : suffix));
        }
        space.pop_pending();
        c.settle(frame);
    }
    CHECK(stream.fin_acked);
    CHECK(collected == data);
    CHECK(stream.unsettled == 0);
    CHECK(c.buffered_send == before);
}

TEST_CASE("an empty QUIC finish attaches only to the last slot of an immutable run across an MTU reduction")
{
    pair test(26);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& stream = *out->data;
    const auto before = c.buffered_send;
    c.pmtu.current = 1472;
    const auto room = c.largest_send_mtu() - core::short_header_budget;
    std::size_t size = 0;
    for (unsigned n = 0; n < 24; ++n)
    {
        size += room - wire::stream_frame::header_size(stream.id, size, room);
    }
    const auto data = pattern(size, 7);
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    std::weak_ptr<const std::string> lifetime = body;
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body), false, &body) == size);
    REQUIRE(stream.backlog);
    REQUIRE(stream.backlog->runs.back().count > 1);
    REQUIRE(core::write_stream(*out, {}, {}, true) == 0);
    CHECK(stream.backlog->size() + stream.ready_frames == 24);
    CHECK(stream.backlog->runs.back().first->fin);
    body.reset();
    c.pmtu.current = core::base_mtu;
    test.net.defaults.mtu = core::base_mtu;
    std::shared_ptr<core::stream_state> incoming;
    buffer received;
    bool complete = false;
    REQUIRE(test.net.run_until(
        [&]
        {
            if (!incoming)
            {
                incoming = accept_stream(test.server);
            }
            if (incoming && !complete)
            {
                complete = read_all(*incoming, received);
            }
            return complete && stream.fin_acked && stream.unsettled == 0;
        },
        10s
    ));
    CHECK(received == data);
    CHECK(lifetime.expired());
    CHECK(stream.acknowledged == size);
    CHECK(stream.ready_frames == 0);
    CHECK_FALSE(stream.backlog);
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC retains immutable stream slices through loss and releases them on ACK")
{
    pair test(14);
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(std::size_t{48} * 1024, 73);
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    std::weak_ptr<const std::string> lifetime = body;
    const std::string_view prefix = "DATA";
    SUBCASE("the batched packet writer also retains the first body slice")
    {
        test.client->primary_port()->batched = true;
    }
    SUBCASE("the ordinary packet writer retains the first body slice")
    {
        test.client->primary_port()->batched = false;
    }
    const auto before = test.client->buffered_send;
    REQUIRE(
        core::write_stream(*out, pace::as_bytes(prefix), pace::as_bytes(*body), true, &body)
        == prefix.size() + data.size()
    );
    CHECK(test.client->buffered_send == before + prefix.size() + data.size());
    {
        const auto& pending = test.client->space(kind::application).pending;
        REQUIRE_FALSE(pending.empty());
        const auto& first = *pending.front();
        REQUIRE(first.shared_payload);
        CHECK(first.shared_payload.get() == pace::as_bytes(*body).data());
        CHECK(std::ranges::equal(first.data, pace::as_bytes(prefix)));
        CHECK(first.payload_tail().size() == first.bytes - prefix.size());
    }
    REQUIRE(out->data->backlog);
    REQUIRE_FALSE(out->data->backlog->empty());
    {
        const auto& queued = out->data->backlog->front();
        CHECK(queued.use_count() == 1);
        REQUIRE(queued->shared_payload);
        REQUIRE(queued->offset >= prefix.size());
        REQUIRE(queued->offset - prefix.size() < body->size());
        const auto position = static_cast<std::size_t>(queued->offset - prefix.size());
        CHECK(queued->shared_payload.get() == pace::as_bytes(*body).subspan(position).data());
    }
    body.reset();
    REQUIRE_FALSE(lifetime.expired());

    auto& path = test.net.between(client_address, server_address);
    const auto until = test.net.now() + 80ms;
    path.drop = [&](const datagram&) { return test.net.now() < until; };
    std::shared_ptr<core::stream_state> in;
    buffer received;
    bool complete = false;
    REQUIRE(test.net.run_until(
        [&]
        {
            if (!in)
            {
                in = accept_stream(test.server);
            }
            if (in && !complete)
            {
                complete = read_all(*in, received);
            }
            return complete && out->data->fin_acked && lifetime.expired();
        },
        10s
    ));
    CHECK(test.client->traffic.packets_lost > 0);
    REQUIRE(received.size() == prefix.size() + data.size());
    CHECK(std::ranges::equal(std::span(received).first(prefix.size()), pace::as_bytes(prefix)));
    CHECK(std::ranges::equal(std::span(received).subspan(prefix.size()), data));
    CHECK(test.client->buffered_send == before);
}

TEST_CASE("QUIC copied STREAM payloads preserve both spans across header widths")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& c = *test.client;
    auto& packets = c.space(kind::application);
    REQUIRE(packets.pending.empty());
    const auto before = c.buffered_send;
    const auto data = pattern(1200, 43);
    constexpr std::array<std::uint64_t, 8>
        widths{0, 63, 64, 16383, 16384, (1U << 30) - 1, 1U << 30, wire::maximum - 1200};
    for (auto id : widths)
    {
        for (auto offset : widths)
        {
            for (unsigned n : {0U, 1U, 63U, 64U, 1200U})
            {
                auto stream = std::make_shared<core::stream_buffer>();
                stream->id = id;
                stream->total = stream->acknowledged = offset;
                const auto bytes = std::span(data).first(n);
                const bool fin = !n || n % 2 != 0;
                c.send_stream(stream, bytes.first(n / 2), fin, kind::application, bytes.subspan(n / 2));
                REQUIRE(packets.pending.size() == 1);
                auto frame = packets.pending.front();
                packets.pop_pending();
                CHECK(frame->data == wire::encode(wire::stream_frame{id, offset, bytes, fin}));
                c.settle(frame);
            }
        }
    }
    auto invalid = std::make_shared<core::stream_buffer>();
    invalid->id = wire::maximum + 1;
    CHECK_THROWS_AS(c.send_stream(invalid, data, false), std::length_error);
    CHECK(packets.pending.empty());
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC borrows short ready STREAM slices from an existing immutable extent")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& stream = *out->data;
    auto& packets = c.space(kind::application);
    REQUIRE(packets.pending.empty());
    const auto before = c.buffered_send;
    const auto room = c.largest_send_mtu() - core::short_header_budget;
    const auto first = room - wire::stream_frame::header_size(stream.id, 0, room);
    const auto second = room - wire::stream_frame::header_size(stream.id, first, room);
    REQUIRE(first > 791);
    const auto prefix = pattern(first - 791, 17);
    constexpr auto suffix = 11U;
    const auto data = pattern(791 + second + 17 + suffix, 29);
    auto input = prefix;
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(data.data()), data.size());
    std::weak_ptr<const std::string> lifetime = body;
    stream.send_limit = prefix.size() + data.size() - suffix;
    REQUIRE(core::write_stream(*out, input, pace::as_bytes(*body), true, &body) == stream.send_limit);
    REQUIRE(packets.pending.size() == 3);
    REQUIRE(packets.pending.front()->shared_payload);
    CHECK(packets.pending.front()->data == prefix);
    REQUIRE(packets.pending.back()->shared_payload);
    CHECK(packets.pending.back()->data.empty());
    CHECK(packets.pending.back()->bytes == 17);
    CHECK_FALSE(packets.pending.back()->fin);
    // The remaining contiguous bytes and FIN fit in the same unsent frame.
    const auto sequence = c.frames_queued;
    stream.send_limit += suffix;
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*body).last(suffix), true, &body) == suffix);
    CHECK(c.frames_queued == sequence);
    REQUIRE(packets.pending.size() == 3);
    CHECK(packets.pending.back()->bytes == 17 + suffix);
    CHECK(packets.pending.back()->fin);
    CHECK(c.buffered_send == before + prefix.size() + data.size());
    // The prefix can immediately be reused, even if the final slice is ACKed first.
    std::ranges::fill(input, std::byte{});
    body.reset();
    auto first_frame = packets.pop_pending();
    auto middle = packets.pop_pending();
    auto last = packets.pop_pending();
    buffer expected = prefix;
    wire::append(expected, data);
    buffer actual;
    for (const auto* part : {first_frame.get(), middle.get(), last.get()})
    {
        part->append_stream_data(actual);
    }
    CHECK(actual == expected);
    c.settle(last);
    last.reset();
    CHECK(stream.fin_acked);
    CHECK(stream.acknowledged == 0);
    c.settle(first_frame);
    first_frame.reset();
    CHECK(stream.acknowledged == first);
    CHECK_FALSE(lifetime.expired());
    c.settle(middle);
    middle.reset();
    CHECK(lifetime.expired());
    CHECK(stream.acknowledged == expected.size());
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC short final writes reuse a scrubbed frame across lengths and pinned prefixes")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& c = *test.client;
    auto& packets = c.space(kind::application);
    REQUIRE(packets.pending.empty());
    const auto before = c.buffered_send;
    const auto data = pattern(129, 43);

    for (const auto n : {128U, 128U, 1U, 63U, 64U, 0U, 129U, 127U})
    {
        auto out = open_stream(test.client, quic::stream_type::unidirectional);
        REQUIRE(out);
        const auto input = std::span(data).first(n);
        REQUIRE(core::write_stream(*out, input.first(n / 2), input.subspan(n / 2), true) == n);
        REQUIRE(packets.pending.size() == 1);
        auto frame = packets.pending.front();
        CHECK(frame->scheduled);
        packets.pop_pending();
        CHECK(frame->data == wire::encode(wire::stream_frame{out->data->id, 0, input, true}));
        CHECK(out->data->finish);
        CHECK(c.buffered_send == before + n);
        c.settle(frame);
        CHECK(out->data->fin_acked);
        CHECK(c.buffered_send == before);
    }

    // This path appends a prefix to a recycled buffer before the pinned range.
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto body = std::make_shared<const std::string>(1024, 'q');
    const auto prefix = pace::as_bytes("prefix");
    c.send_stream(out->data, prefix, true, kind::application, pace::as_bytes(*body), c.pin_body(body));
    REQUIRE(packets.pending.size() == 1);
    const auto& frame = packets.pending.front();
    REQUIRE(frame->shared_payload);
    CHECK(std::ranges::equal(frame->data, prefix));
}

TEST_CASE("QUIC short final writes keep the FIN behind the remaining flow-controlled bytes")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& packets = c.space(kind::application);
    REQUIRE(packets.pending.empty());
    const auto before = c.buffered_send;
    const auto data = pace::as_bytes("prefix+tail");
    out->data->send_limit = 7;
    REQUIRE(core::write_stream(*out, data.first(6), data.subspan(6), true) == 7);
    REQUIRE(packets.pending.size() == 1);
    CHECK_FALSE(out->data->finish);
    auto frame = packets.pending.front();
    packets.pop_pending();
    CHECK(frame->data == wire::encode(wire::stream_frame{out->data->id, 0, data.first(7), false}));
    c.settle(frame);
    out->data->send_limit = data.size();
    REQUIRE(core::write_stream(*out, {}, data.subspan(7), true) == data.size() - 7);
    REQUIRE(packets.pending.size() == 1);
    frame = packets.pending.front();
    packets.pop_pending();
    CHECK(frame->data == wire::encode(wire::stream_frame{out->data->id, 7, data.subspan(7), true}));
    c.settle(frame);
    CHECK(out->data->fin_acked);
    CHECK(c.buffered_send == before);
}

TEST_CASE("QUIC reclaims cold STREAM buffers without disturbing active or retained frames")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& packets = c.space(kind::application);
    REQUIRE(packets.pending.empty());
    pace::detail::cache_maintenance worker{0ms};
    const auto cached = core::stream_buffer::retained_send_buffers;
    const auto send = [&] { c.send_stream(out->data, pace::as_bytes("queued bytes"), false); };
    const auto settle = [&]
    {
        auto frame = packets.pending.front();
        packets.pop_pending();
        c.settle(frame);
    };

    // Drain any spares from earlier connections, then fill this worker's cache.
    for (unsigned i = 0; i < 128; ++i)
    {
        send();
    }
    CHECK(cached() == 0);
    while (!packets.pending.empty())
    {
        settle();
    }
    REQUIRE(cached() == 128);
    (void)worker.poll_timeout(-1);
    CHECK(cached() == 128);

    // A gap delays the first ACK. The other three returned buffers stay hot.
    for (unsigned i = 0; i < 4; ++i)
    {
        send();
    }
    REQUIRE(packets.pending.size() == 4);
    auto held = packets.pending.front();
    packets.pop_pending();
    const auto bytes = held->data;
    const auto* recent = packets.pending.back()->data.data();
    while (!packets.pending.empty())
    {
        settle();
    }
    (void)worker.poll_timeout(-1);
    CHECK(cached() == 3);
    send();
    REQUIRE(packets.pending.size() == 1);
    CHECK(packets.pending.front()->data.data() == recent);
    (void)worker.poll_timeout(-1);
    CHECK(cached() == 0);
    CHECK(held->data == bytes);
    settle();
    c.settle(held);
    CHECK(out->data->unsettled == 0);
    CHECK(cached() == 2);
    (void)worker.poll_timeout(-1);
    (void)worker.poll_timeout(-1);
    CHECK(cached() == 0);
}

TEST_CASE("QUIC packet recovery pins survive bundle replacement and the last stream owner")
{
    core::item probe;
    std::weak_ptr<const std::string> backing;
    {
        core::body_slice::pins pins;
        auto data = std::make_shared<const std::string>(4096, 'q');
        backing = data;
        auto frame = core::item::make();
        frame->bytes = data->size();
        frame->shared_payload = pins.acquire(data, data->capacity());
        REQUIRE(frame->shared_payload);
        core::sent_packet packet{.content = frame};
        probe = core::item::make();
        probe->parts.push_back(std::move(frame));
        REQUIRE(packet.content.use_count() == 2);
        CHECK(probe->parts.front() == packet.content);
        // A retransmission is still holding the frame after the original
        // packet and the connection's body lookup slots have gone away.
        packet.content.reset();
        CHECK_FALSE(packet.content);
        CHECK(packet.content.use_count() == 0);
        REQUIRE(probe->parts.front().use_count() == 1);
    }

    REQUIRE_FALSE(backing.expired());
    SUBCASE("copy a part before dropping the containing probe")
    {
        probe = probe->parts.front();
    }
    SUBCASE("move a part before dropping the containing probe")
    {
        probe = std::move(probe->parts.front());
    }
    REQUIRE(probe);
    REQUIRE(probe.use_count() == 1);
    REQUIRE(probe->payload_tail().size() == 4096);
    CHECK(probe->payload_tail().front() == std::byte{'q'});
    auto retransmission = probe;
    probe->done = true;
    probe.reset();
    CHECK(retransmission->done);
    CHECK_FALSE(backing.expired());
    retransmission.reset();
    CHECK(backing.expired());
    const auto next = core::item::make();
    CHECK(next.use_count() == 1);
    CHECK(next->queued);
    CHECK_FALSE(next->done);
    CHECK_FALSE(next->shared_payload);
    CHECK(next->parts.empty());
}

TEST_CASE("QUIC recycles private queue storage without retaining unsent STREAM frames")
{
    using backlog = core::stream_backlog;
    pace::detail::cache_maintenance worker{0ms};
    auto queue = std::make_unique<backlog>();
    const auto cached = backlog::storage::retained();
    for (std::size_t i = 0; i <= queue->runs.local.size(); ++i)
    {
        queue->runs.push_back({core::item::make(), 1});
        ++queue->frames;
    }
    REQUIRE(queue->runs.overflow);
    const auto first = queue->front();
    const auto last = queue->runs.back().first;
    CHECK(first.use_count() == 2);
    CHECK(last.use_count() == 2);
    queue.reset();
    CHECK(first.use_count() == 1);
    CHECK(last.use_count() == 1);
    CHECK(backlog::storage::retained() == cached + 1);
    queue = std::make_unique<backlog>();
    CHECK(backlog::storage::retained() == cached);
    CHECK(queue->empty());
    CHECK(queue->runs.size() == 0);
    CHECK_FALSE(queue->runs.overflow);
    queue.reset();
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(backlog::storage::retained() == 0);
}

TEST_CASE("QUIC offers spare MAX_STREAMS credit one dispatch turn to join a response")
{
    pair test(37, {.initial_max_streams_bidi = 8});
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto& c = *test.server;
    auto& app = c.space(kind::application);

    // Retire one earlier stream. The next open reaches half the limit.
    const auto previous = c.stream_for(0, true);
    previous->final_size = 0;
    previous->finish = previous->fin_acked = true;
    c.release(*previous);
    REQUIRE(app.pending.empty());
    const auto limit = c.local.max_bidi;
    const auto request = [&](std::uint64_t ordinal)
    {
        c.receive_stream(ordinal * 4, 0, pace::as_bytes("ready"), true, {}, false);
        REQUIRE(c.incoming.size() == 1);
        REQUIRE(c.local.max_bidi == limit + 1);
        REQUIRE(app.pending.size() == 1);
        REQUIRE(c.queued);
        app.ack_at = c.now() + 20ms;
    };
    unsigned flushes = 0;
    const auto run = [&] { c.run_scheduled([&] { ++flushes; }); };
    SUBCASE("a peer using its last slot gets credit immediately")
    {
        request(7);
    }
    SUBCASE("a peer with spare slots")
    {
        request(3);
        SUBCASE("an immediate ACK cannot wait")
        {
            app.ack_at = c.now();
        }
        SUBCASE("another open used the last previously advertised slot before dispatch")
        {
            c.receive_stream((limit - 1) * 4, 0, pace::as_bytes("last"), true, {}, false);
        }
        SUBCASE("an explicit blocked notice cannot wait")
        {
            auto payload = wire::encode(wire::streams_blocked_frame{limit, false});
            c.frames<false>(kind::application, {std::move(payload), app.expected(), 0}, 64, {c.primary_port(), c.peer});
            app.ack_at = c.now() + 20ms;
        }
        SUBCASE("an existing response goes out on the first turn")
        {
            c.send_stream(c.incoming.front(), pace::as_bytes("reply"), true);
        }
        SUBCASE("a waiting application can add its response without another flight")
        {
            run();
            CHECK(flushes == 0);
            REQUIRE(c.queued);
            auto stream = accept_stream(test.server);
            REQUIRE(stream);
            c.send_stream(stream->data, pace::as_bytes("reply"), true);
            REQUIRE(app.pending.size() == 2);
        }
        SUBCASE("an absent application cannot defer the grant again")
        {
            run();
            CHECK(flushes == 0);
            REQUIRE(c.queued);
        }
    }
    run();
    CHECK(flushes == 1);
    CHECK_FALSE(c.queued);
}

TEST_CASE("QUIC stream credit leaves a retained STREAM prefix resembling MAX_STREAMS intact")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(200ms);
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    const auto prefix = wire::encode(wire::max_streams_frame{77, true});
    auto body = std::make_shared<const std::string>(2048, 'a');
    const auto& pending = c.space(kind::application).pending;
    const auto before = pending.size();
    c.send_stream(out->data, prefix, true, kind::application, pace::as_bytes(*body), c.pin_body(body));
    REQUIRE(pending.size() == before + 1);
    REQUIRE(pending.back()->shared_payload);
    const auto limit = c.local.max_uni;
    c.released_slots[true] = 1;
    c.advertise_stream_credit(true, true);
    REQUIRE(pending.size() == before + 2);
    CHECK(pending[before]->data == prefix);
    CHECK(pending.back()->data == wire::encode(wire::max_streams_frame{limit + 1, true}));
}

TEST_CASE("QUIC charges retained file allocations once per connection and falls back when full")
{
    quic::transport_options options;
    options.initial_max_data = options.initial_max_stream_data = std::uint64_t{32} * 1024;
    pair test(1, {}, options);
    REQUIRE(test.handshake());
    auto& c = *test.client;
    const auto first = std::make_shared<const std::string>(std::size_t{24} * 1024, 'a');
    const auto other = std::make_shared<const std::string>(std::size_t{24} * 1024, 'b');
    auto pin = c.pin_body(first);
    REQUIRE(pin);
    auto again = c.pin_body(first);
    REQUIRE(again);
    CHECK(pin.shares(again));
    CHECK_FALSE(c.pin_body(other));
    pin.reset();
    CHECK_FALSE(c.pin_body(other));
    auto out = open_stream(test.client);
    REQUIRE(out);
    REQUIRE(core::write_stream(*out, {}, pace::as_bytes(*other), true, &other) == other->size());
    const auto& pending = c.space(kind::application).pending;
    REQUIRE_FALSE(pending.empty());
    CHECK(std::ranges::none_of(pending, [](const auto& item) { return bool(item->shared_payload); }));
    again.reset();
    CHECK(c.pin_body(other));
}

TEST_CASE("QUIC immutable slices keep data alive when the connection or a different slice goes away")
{
    using quic::detail::body_slice;
    std::weak_ptr<const std::string> observed;
    body_slice tail;
    {
        pair test;
        REQUIRE(test.handshake());
        const auto owner = std::make_shared<const std::string>(2048, 'z');
        observed = owner;
        auto first = test.client->pin_body(owner);
        REQUIRE(first);
        auto copy = first;
        REQUIRE(copy.shares(first));
        tail = copy.at(pace::as_bytes(*owner).data() + 31);
        copy.advance(4);
        CHECK(first.get() == pace::as_bytes(*owner).data());
        CHECK(copy.get() == first.get() + 4);
        auto moved = std::move(copy);
        CHECK(moved.shares(tail));
        first.reset();
        CHECK(tail.get() == moved.get() + 27);
        auto remote = test.server->pin_body(owner);
        REQUIRE(remote);
        CHECK_FALSE(remote.shares(tail));
    }
    REQUIRE_FALSE(observed.expired());
    REQUIRE(tail);
    CHECK(tail.get()[0] == std::byte{'z'});
    auto last = tail;
    tail.reset();
    REQUIRE_FALSE(observed.expired());
    last.reset();
    CHECK(observed.expired());
}

TEST_CASE("QUIC reuses live file pins past expired slots without retaining unrelated bodies")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    std::array<quic::detail::body_slice, 32> leases;
    std::weak_ptr<const std::string> first;
    const auto repeated = std::make_shared<const std::string>(1024, 'x');
    for (std::size_t i = 0; i < leases.size(); ++i)
    {
        const auto body = i + 1 == leases.size() ? repeated : std::make_shared<const std::string>(1024, 'x');
        if (i == 0)
        {
            first = body;
        }
        leases[i] = c.pin_body(body);
        REQUIRE(leases[i]);
        CHECK(leases[i].get() == pace::as_bytes(*body).data());
    }
    const auto next = std::make_shared<const std::string>(1024, 'x');
    CHECK_FALSE(c.pin_body(next));
    leases.front().reset();
    CHECK(first.expired());
    auto hit = c.pin_body(repeated);
    REQUIRE(hit);
    CHECK(hit.shares(leases.back()));
    auto reused = c.pin_body(next);
    REQUIRE(reused);
    CHECK(reused.get() == pace::as_bytes(*next).data());
    leases.back().reset();
    CHECK_FALSE(c.pin_body(std::make_shared<const std::string>(1024, 'z')));
    hit.reset();
    CHECK(c.pin_body(std::make_shared<const std::string>(1024, 'z')));
}

TEST_CASE("QUIC releases acknowledged file slices while another copy is still in flight")
{
    pair test;
    REQUIRE(test.handshake());
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    space.pending.clear();
    const auto before = c.buffered_send;
    auto body = std::make_shared<const std::string>(512 * 1024, 'f');
    const std::weak_ptr<const std::string> lifetime = body;
    const auto prefix = pattern(11, 7);
    constexpr std::size_t bytes = 1100;
    c.send_stream(out->data, prefix, false, kind::application, pace::as_bytes(*body).first(bytes), c.pin_body(body));
    c.send_stream(out->data, {}, true, kind::application, pace::as_bytes(*body).last(bytes), c.pin_body(body));
    body.reset();
    REQUIRE(space.pending.size() == 2);
    auto first = space.pending.front();
    space.pop_pending();
    auto last = space.pending.front();
    space.pop_pending();
    REQUIRE(first->shared_payload);
    REQUIRE(last->shared_payload);
    const auto probe = c.immediate_probe(first);
    const auto last_probe = c.immediate_probe(last);

    SUBCASE("the original is acknowledged first")
    {
        c.settle(first);
        c.settle(probe);
    }
    SUBCASE("the probe is acknowledged first")
    {
        c.settle(probe);
    }
    CHECK_FALSE(first->shared_payload);
    CHECK_FALSE(lifetime.expired());
    CHECK(first->data == prefix);
    CHECK(c.buffered_send == before + bytes);
    buffer tail;
    last->append_stream_data(tail);
    CHECK(tail == buffer(bytes, std::byte{'f'}));

    c.settle(last_probe);
    CHECK(lifetime.expired());
    CHECK(c.buffered_send == before);
    CHECK(out->data->fin_acked);
    c.settle(first);
    c.settle(last);
    CHECK(c.buffered_send == before);
    CHECK(out->data->unsettled == 0);
    CHECK(out->data->acknowledged == prefix.size() + bytes * 2);
}

TEST_CASE("retained QUIC STREAM slices preserve their wire ID after the stream buffer is retired")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    auto& packets = c.space(kind::application);
    auto stream = std::make_shared<core::stream_buffer>();
    constexpr auto id = (std::uint64_t{1} << 34) + 4;
    stream->id = id;
    const auto body = std::make_shared<const std::string>(1024, 'u');
    const auto data = pace::as_bytes(*body);
    const auto first = packets.pending.size();
    constexpr auto ready = core::stream_buffer::ready_limit;
    for (unsigned i = 0; i <= ready; ++i)
    {
        c.send_stream(stream, {}, i == ready, kind::application, data, c.pin_body(body));
    }
    REQUIRE(packets.pending.size() == first + ready);
    REQUIRE(stream->backlog);
    const auto head = packets.pending[first];
    const auto tail = stream->backlog->front();
    REQUIRE(head->shared_payload);
    REQUIRE(tail->shared_payload);
    const std::weak_ptr<core::stream_buffer> owner = stream;
    stream.reset();
    REQUIRE(owner.expired());
    CHECK(head->abandoned());
    CHECK(tail->abandoned());
    buffer observed;
    head->append_to(observed);
    CHECK(observed == wire::encode(wire::stream_frame{id, 0, data, false}));
    observed.clear();
    tail->append_to(observed);
    CHECK(observed == wire::encode(wire::stream_frame{id, ready * data.size(), data, true}));
}

TEST_CASE("QUIC includes the retained slice in probes and splits it after MTU reduction")
{
    pair test;
    REQUIRE(test.handshake());
    auto out = open_stream(test.client);
    REQUIRE(out);
    auto& c = *test.client;
    auto& space = c.space(kind::application);
    const auto bytes = pattern(3000, 18);
    auto body = std::make_shared<const std::string>(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::weak_ptr<const std::string> lifetime = body;
    space.pending.clear();
    SUBCASE("a retained payload")
    {
        c.send_stream(out->data, {}, true, kind::application, pace::as_bytes(*body), c.pin_body(body));
    }
    SUBCASE("a temporary prefix and a retained payload with a later FIN")
    {
        auto prefix = pattern(29, 18);
        const auto tail = pace::as_bytes(*body).subspan(prefix.size());
        c.send_stream(out->data, prefix, false, kind::application, tail, c.pin_body(body));
        std::ranges::fill(prefix, std::byte{});
        c.send_stream(out->data, {}, true);
    }
    body.reset();
    REQUIRE(space.pending.size() == 1);
    auto frame = space.pending.front();
    REQUIRE(frame->shared_payload);
    const auto reference = wire::encode(wire::stream_frame{out->data->id, 0, bytes, true});
    CHECK(frame->frame_size() == reference.size());
    buffer materialized;
    frame->append_to(materialized);
    CHECK(materialized == reference);
    {
        const auto wrapped = c.immediate_probe(frame);
        wire::reader input{wrapped->data};
        const auto first = std::get<wire::stream_frame>(wire::read_frame(input, kind::application));
        CHECK(first.fin);
        CHECK(std::ranges::equal(first.data, bytes));
        CHECK(std::holds_alternative<wire::immediate_ack_frame>(wire::read_frame(input, kind::application)));
        CHECK(input.rest.empty());
    }
    frame->losses = 3;
    REQUIRE_FALSE(c.fit_application_frame(space, frame, core::base_mtu));
    CHECK(lifetime.expired());
    buffer assembled;
    for (const auto& part : space.pending)
    {
        CHECK(part->losses == 3);
        CHECK(part->frame_size() + core::short_header_budget <= core::base_mtu);
        wire::reader input{part->data};
        const auto split = std::get<wire::stream_frame>(wire::read_frame(input, kind::application));
        CHECK(split.offset == assembled.size());
        wire::append(assembled, split.data);
        CHECK(split.fin == (assembled.size() == bytes.size()));
    }
    CHECK(assembled == bytes);
}

TEST_CASE("a QUIC STREAM frame split for a smaller MTU keeps its loss count")
{
    pair test;
    REQUIRE(test.handshake());
    auto& c = *test.client;
    auto& s = c.spaces[2];
    const auto data = pattern(3000, 5);
    auto frame = core::item::make(
        core::transmission{wire::encode(wire::stream_frame{0, 0, data, false}), {}, data.size(), 0, false}
    );
    frame->losses = 5;
    frame->first_loss = test.net.now() - 10s;
    s.pending.push_front(frame);
    CHECK_FALSE(c.fit_application_frame(s, frame, core::base_mtu));
    std::size_t parts = 0;
    for (const auto& part : s.pending)
    {
        if (part->bytes && part != frame)
        {
            ++parts;
            CHECK(part->losses == 5);
            CHECK(part->first_loss == frame->first_loss);
        }
    }
    CHECK(parts == 3);
}

TEST_CASE("a QUIC server buffers a large client Certificate at the Handshake level only when it asked for one")
{
    for (const auto mode : {pace::tls::client_authentication::none, pace::tls::client_authentication::request})
    {
        const bool requested = mode != pace::tls::client_authentication::none;
        INFO("requested " << requested);
        auto server_tls = keys().server;
        server_tls.client_auth = mode;
        server_tls.trust = keys().client.trust; // Client certificates verify under the test CA.
        quic_network net;
        auto server_node = net.add(server_address, role::server, server_tls);
        auto client_node = net.add(client_address, role::client, keys().client);
        const auto keyed = [&]
        { return !server_node->handshakes.empty() && server_node->handshakes.front()->key(kind::handshake).rx; };
        // The client's own Handshake flight never arrives: the server waits for it at the Handshake level.
        net.between(client_address, server_address).drop = [&](const datagram&) { return keyed(); };
        auto client = client_node->connect(server_address, "localhost");
        REQUIRE(net.run_until([&] { return keyed() && client->key(kind::handshake).rx; }));
        auto& c = *server_node->handshakes.front();
        // A Certificate header that claims 200 KiB, above the 128 KiB hello limit.
        const std::array<std::byte, 4> header{std::byte{11}, std::byte{0x03}, std::byte{0x20}, std::byte{0}};
        std::uint64_t error = 0;
        try
        {
            c.receive_crypto(kind::handshake, wire::crypto_frame{0, header});
        }
        catch (const wire::error& e)
        {
            error = e.code;
        }
        CHECK(error == (requested ? 0U : 0xdU));
    }
}

TEST_CASE("a QUIC connection closes when its peer keeps sending but acknowledges nothing")
{
    struct restore
    {
        std::uint64_t window = adjustable_window::window;

        ~restore()
        {
            adjustable_window::window = window;
        }
    } restore_window;

    adjustable_window::window = std::uint64_t{1} << 20;
    // Neither end has an idle timeout, and the server's window stays open, so that it keeps sending without ACKs.
    quic::transport_options patient;
    patient.idle_timeout.reset();
    quic_node::options open_window;
    open_window.make_path = pace::quic::detail::engine_access::factory<adjustable_policies>().path;
    pair test(1, patient, patient, open_window, {});
    REQUIRE(test.handshake());
    test.net.run_for(1s);
    // From now on nothing the client sends arrives, and the server acknowledges none of it.
    test.net.between(client_address, server_address).drop = [](const datagram&) { return true; };
    const auto start = test.net.now();
    REQUIRE(chatter(test, 500, 100ms, 10min, [&] { return !test.client->open; }));
    // Ten probe timeouts in a row, which take longer than the 30 s that the period needs at least.
    const auto elapsed = test.net.now() - start;
    CHECK(elapsed >= 30s);
    CHECK(elapsed < 3min);
    try
    {
        std::rethrow_exception(test.client->failure);
    }
    catch (const std::system_error& e)
    {
        CHECK(e.code() == std::errc::timed_out);
    }
}

TEST_CASE("a QUIC connection whose peer goes quiet with data outstanding waits for it without an idle timeout")
{
    quic::transport_options patient;
    patient.idle_timeout.reset();
    pair test(1, patient, patient);
    REQUIRE(test.handshake());
    // An outage: nothing arrives either way, for longer than the ack bound, while the client has data outstanding.
    test.net.defaults.loss = 1;
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(20'000, 3);
    REQUIRE(write_some(*out, data, 0, true) == data.size());
    test.net.run_for(2min);
    CHECK(test.client->open);
    CHECK(test.server->open);
    // The path comes back and the transfer completes.
    test.net.defaults.loss = 0;
    std::shared_ptr<core::stream_state> in;
    buffer received;
    REQUIRE(test.net.run_until(
        [&]
        {
            in = in ? in : accept_stream(test.server);
            return in && read_all(*in, received);
        },
        10min
    ));
    CHECK(received == data);
}

TEST_CASE("the QUIC core rejects a server that asks for client certificates with no way to verify them")
{
    auto server_tls = keys().server;
    server_tls.client_auth = pace::tls::client_authentication::request;
    quic_network net;
    // As TLS over TCP and public listeners do; a core host such as this simulator node used to accept it, and then
    // each handshake failed on its own while the client timed out.
    CHECK_THROWS_AS(net.add(server_address, role::server, server_tls), std::invalid_argument);
    // With a verification policy the listener asks, and the client, which has no certificate, connects without one.
    server_tls.insecure_skip_verify = true;
    auto server_node = net.add(server_address, role::server, server_tls);
    auto client_node = net.add(client_address, role::client, keys().client);
    auto client = client_node->connect(server_address, "localhost");
    std::shared_ptr<core::connection_state> server;
    REQUIRE(net.run_until(
        [&]
        {
            server = server ? server : server_node->accept();
            return server && client->connected;
        },
        10s
    ));
    CHECK(server->handshake_engine().peer_certificates().empty());
}

TEST_CASE("a QUIC receiver repeats its ACK in the packets it sends anyway until the peer has one")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(1s);
    auto& server = *test.server;
    auto& received = server.spaces[2];
    // The server's ACK for the client's PING is lost: nothing it sends reaches the client for a while.
    auto& back = test.net.between(server_address, client_address);
    back.drop = [](const datagram&) { return true; };
    test.client->enqueue(kind::application, wire::encode(wire::ping_frame{}));
    test.net.run_for(40ms);
    REQUIRE(received.eliciting_through > received.ack_confirmed_through);
    REQUIRE(received.ack_at == core::never);
    // The server's next data carries the ACK again, although none is due.
    back.drop = nullptr;
    test.net.record = true;
    auto reply = open_stream(test.server);
    REQUIRE(reply);
    const auto data = pattern(100, 1);
    REQUIRE(write_some(*reply, data, 0, false) == data.size());
    test.net.settle();
    bool acknowledged = false;
    for (const auto& d : test.net.sent)
    {
        auto& keys = test.client->key(kind::application).rx;
        if (d.from.address != server_address.address || !keys)
        {
            continue;
        }
        const auto plain = keys->open(d.bytes, 1 + 12, server.spaces[2].next);
        REQUIRE(plain);
        wire::reader frames{plain->payload};
        while (!frames.rest.empty())
        {
            const auto frame = wire::read_frame(frames, kind::application);
            acknowledged = acknowledged || std::holds_alternative<wire::ack_frame>(frame);
        }
    }
    CHECK(acknowledged);
}

TEST_CASE("very lossy QUIC paths without an idle timeout keep their connections for ten minutes")
{
    struct path
    {
        double loss;
        microseconds delay;
    };

    for (const auto [loss, delay] : {path{0.4, 50ms}, path{0.6, 20ms}})
    {
        for (std::uint64_t seed = 1; seed <= 4; ++seed)
        {
            INFO("loss " << loss << " seed " << seed);
            quic::transport_options patient;
            patient.idle_timeout.reset();
            pair test(seed, patient, patient);
            REQUIRE(test.handshake());
            test.net.defaults.loss = loss;
            test.net.defaults.delay = delay;
            test.net.defaults.jitter = 30ms;
            // Data flows both ways all along, and a lost ACK once left a probe unanswered for many probe timeouts.
            CHECK_FALSE(chatter(test, 1000, 20ms, 10min, [&] { return !test.client->open || !test.server->open; }));
            CHECK(test.client->open);
            CHECK(test.server->open);
        }
    }
}

TEST_CASE("a QUIC connection closes within minutes when a sparse peer acknowledges nothing")
{
    pair test;
    REQUIRE(test.handshake());
    test.net.run_for(1s);
    // Only the client's small ACK-only packets reach the server, which sends one byte every five seconds and so keeps
    // the 30 s idle timer running. Probe intervals stop doubling at a minute, so rounds keep coming.
    test.net.between(client_address, server_address).drop = [](const datagram& d) { return d.bytes.size() > 80; };
    auto out = open_stream(test.client);
    REQUIRE(out);
    const auto data = pattern(5000, 2);
    REQUIRE(write_some(*out, data, 0, false) == data.size());
    auto sparse = open_stream(test.server);
    REQUIRE(sparse);
    const auto one = pattern(1, 3);
    const auto start = test.net.now();
    std::shared_ptr<core::stream_state> in;
    buffer received;
    while (test.client->open && test.net.now() - start < 30min)
    {
        if (test.server->open)
        {
            write_some(*sparse, one, 0, false);
        }
        test.net.run_until(
            [&]
            {
                in = in ? in : accept_stream(test.client);
                if (in && test.client->open)
                {
                    read_all(*in, received);
                }
                return !test.client->open;
            },
            5s
        );
    }
    const auto elapsed = test.net.now() - start;
    REQUIRE_FALSE(test.client->open);
    CHECK(elapsed < 10min);
    try
    {
        std::rethrow_exception(test.client->failure);
    }
    catch (const std::system_error& e)
    {
        CHECK(e.code() == std::errc::timed_out);
    }
}

TEST_CASE("QUIC keep-alive PINGs keep an idle connection open past the idle timeout")
{
    quic::transport_options idle;
    idle.idle_timeout = 1s;
    // Off, shorter than the idle timeout, and longer: then half the idle timeout applies.
    using period_type = std::optional<std::chrono::milliseconds>;
    for (const auto period : {period_type{}, period_type{300ms}, period_type{10s}})
    {
        CAPTURE(period.value_or(0ms).count());
        auto keeping = idle;
        keeping.keep_alive = period;
        pair test(1, idle, keeping);
        test.net.record = true;
        REQUIRE(test.handshake());
        const auto settled = test.net.sent.size();
        test.net.run_for(20s);
        CHECK(test.client->open == period.has_value());
        CHECK(test.server->open == period.has_value());
        if (period)
        {
            // A PING a keep-alive period after the acknowledgement of the last one; nothing more.
            const auto pings = std::ranges::count_if(
                test.net.sent.begin() + static_cast<std::ptrdiff_t>(settled),
                test.net.sent.end(),
                [](const datagram& d) { return d.from.address == client_address.address; }
            );
            const auto interval = std::min<microseconds>(*period, 500ms);
            CHECK(pings >= static_cast<std::ptrdiff_t>(20s / (interval + 100ms)));
            CHECK(pings <= static_cast<std::ptrdiff_t>(20s / interval) + 2);
        }
    }
}

TEST_CASE("QUIC keep-alive does not hold a connection whose peer has gone past the idle timeout")
{
    quic::transport_options keeping;
    keeping.idle_timeout = 1s;
    keeping.keep_alive = 200ms;
    pair test(1, keeping, keeping);
    REQUIRE(test.handshake());
    test.net.run_for(3s);
    REQUIRE(test.client->open);
    test.net.defaults.loss = 1;
    test.net.run_for(5s);
    CHECK_FALSE(test.client->open);
    CHECK_FALSE(test.server->open);
    for (const auto invalid : {0ms, -1ms})
    {
        quic::transport_options bad;
        bad.keep_alive = invalid;
        CHECK_THROWS_AS(core::configuration(keys().client, role::client, bad), std::invalid_argument);
    }
}

TEST_CASE("QUIC grants stream slots to both peers after losing coalesced MAX_STREAMS")
{
    constexpr auto uni = quic::stream_type::unidirectional;
    constexpr std::uint64_t initial = 16'382;
    quic::transport_options limits;
    limits.initial_max_streams_uni = initial;
    pair test(1, limits, limits);
    REQUIRE(test.handshake());

    const auto peers = {test.client, test.server};
    const buffer message{std::byte{1}};
    for (const auto& peer : peers)
    {
        // Skip unused lower ordinals. A STREAM opens the intervening IDs at its peer.
        peer->opened[true] = initial - 2;
        for (int i = 0; i < 2; ++i)
        {
            const auto out = open_stream(peer, uni);
            REQUIRE(out);
            REQUIRE(write_some(*out, message, 0) == 1);
        }
        CHECK_FALSE(open_stream(peer, uni));
    }
    REQUIRE(test.net.run_until(
        [&]
        {
            return test.client->incoming.size() == 2 && test.server->incoming.size() == 2 && !test.client->in_flight()
                   && !test.server->in_flight();
        },
        2s
    ));
    for (const auto& peer : peers)
    {
        for (int i = 0; i < 2; ++i)
        {
            const auto in = accept_stream(peer);
            REQUIRE(in);
            buffer received;
            REQUIRE(read_all(*in, received));
            REQUIRE(received == message);
        }
        const auto& pending = peer->space(kind::application).pending;
        REQUIRE(pending.size() == 1);
        CHECK(pending.front()->data == wire::encode(wire::max_streams_frame{initial + 2, true}));
        CHECK(peer->remote.max_uni == initial);
    }

    // Both new limits cross the 2-byte to 4-byte encoding boundary. Lose the first copy in each direction.
    auto drop_once = [first = true](const auto&) mutable { return std::exchange(first, false); };
    test.net.between(client_address, server_address).drop = drop_once;
    test.net.between(server_address, client_address).drop = drop_once;
    test.net.settle();
    REQUIRE(test.net.dropped == 2);
    REQUIRE(test.net.run_until(
        [&]
        {
            return test.client->remote.max_uni == initial + 2 && test.server->remote.max_uni == initial + 2
                   && !test.client->in_flight() && !test.server->in_flight();
        },
        2s
    ));
    for (const auto& peer : peers)
    {
        CHECK(peer->local.max_uni == initial + 2);
        CHECK(open_stream(peer, uni));
        CHECK(open_stream(peer, uni));
        CHECK_FALSE(open_stream(peer, uni));
    }
}
