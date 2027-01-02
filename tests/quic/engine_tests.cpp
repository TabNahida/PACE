#include <pace/quic/custom_policies.hpp>
#include <pace/runtime.hpp>
#include "crypto/hex.hpp"
#include "net/udp_batch.hpp"
#if defined(PACE_HAS_HTTP3) && defined(PACE_HAS_HTTP_CLIENT)
#include <pace/http/router.hpp>
#include <pace/http_client/client.hpp>
#endif
#include "quic/core/send_allocator.hpp"
#include "quic/driver.hpp"
#include "quic/transport/engine.hpp"
#include "support/pace_test.hpp"
#include "support/quic_simulator.hpp"
#include "tls/ticket_state.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace pace::udp
{
struct send_test_access
{
    // Hold the same permit as a send suspended in the socket backend.
    static void hold(socket& port)
    {
        REQUIRE_FALSE(port.sending_);
        port.sending_ = true;
    }

    static void release(socket& port)
    {
        port.sending_ = false;
        port.senders_->notify();
    }
};
} // namespace pace::udp

namespace
{
using namespace std::chrono_literals;
namespace quic = pace::quic;
namespace wire = quic::wire;
using buffer = std::vector<std::byte>;
// The flow-control windows of the default transport_options.
constexpr std::size_t stream_window = std::size_t{256} * 1024, connection_window = std::size_t{4} * 1024 * 1024;

// Lets a test exercise the native UDP batch paths with `socket`.
void attach_native(quic::detail::local_port& port, pace::udp::socket& socket)
{
    quic::detail::engine::binding(port).native_udp = &socket;
    port.batched = true;
}

// A frame a test builds field by field: each value as a QUIC varint.
buffer control(std::initializer_list<std::uint64_t> fields)
{
    buffer result;
    for (auto value : fields)
    {
        wire::varint(result, value);
    }
    return result;
}

struct network_log
{
    static inline unsigned retries{}, negotiations{}, dropped{}, delayed{}, grease_bits{};
    static inline bool impair{}, blackhole{}, hold_next{}, corrupt_copy{}, drop_probe{};
    static inline std::size_t drop_size{}, ceiling{}, oversize_drops{};
    static inline bool local_too_big{}, drop_mtu_probe{};
    static inline std::size_t client_bytes{}, server_bytes{};
    enum class ecn_mode
    {
        normal,
        bleach,
        remark,
        congestion,
        drop
    };
    static inline ecn_mode traffic = ecn_mode::normal;
    static inline unsigned marked_sends{};
    static inline std::uint16_t failed_port{};
    static inline bool socket_error{};
    static inline std::uint16_t delay_validation_to{};
    static inline unsigned padded_on_extra{};

    static void clear(bool loss)
    {
        retries = negotiations = dropped = delayed = grease_bits = 0;
        ceiling = oversize_drops = drop_size = 0;
        drop_mtu_probe = local_too_big = false;
        impair = loss;
        blackhole = hold_next = corrupt_copy = drop_probe = false;
        client_bytes = server_bytes = 0;
        traffic = ecn_mode::normal;
        marked_sends = 0;
        failed_port = delay_validation_to = 0;
        padded_on_extra = 0;
        socket_error = false;
    }
};

// Apply a deterministic delivery schedule to real encrypted UDP datagrams; the transport timer
// remains the sole source of retransmissions. Logical transit time advances on each send.
class simulated_socket
{
public:
    simulated_socket(pace::io_context& io, pace::udp::endpoint local, pace::udp::bind_options options = {})
        : client_(local.address == "0.0.0.0" || local.address == "::")
        , socket_(io, std::move(local), options)
    {
    }

    void set_dont_fragment(bool enabled)
    {
        socket_.set_dont_fragment(enabled);
    }

    auto local_endpoint() const
    {
        return socket_.local_endpoint();
    }

    void close()
    {
        socket_.close();
    }

    auto receive_from(std::span<std::byte> data)
    {
        return socket_.receive_from(data);
    }

    auto receive_from(std::span<std::byte> data, pace::udp::packet_info& info)
    {
        return socket_.receive_from(data, info);
    }

    pace::task<std::size_t> send_to(
        std::span<const std::byte> data,
        pace::udp::endpoint to,
        pace::udp::packet_info info = {}
    )
    {
        auto raw = std::span<const std::byte>(reinterpret_cast<const std::byte*>(data.data()), data.size());
        auto h = quic::wire::inspect(raw, 12);
        if (network_log::failed_port && socket_.local_endpoint().port == network_log::failed_port)
        {
            ++network_log::dropped;
            if (network_log::socket_error)
            {
                throw std::system_error(std::make_error_code(std::errc::network_unreachable));
            }
            co_return data.size();
        }
        // The first padded datagram on the new client socket is its challenge. Lose the
        // response to the server's challenge so the two directions validate at different times.
        if (network_log::delay_validation_to == to.port && !client_ && data.size() == 1200
            && ++network_log::padded_on_extra == 2)
        {
            co_return data.size();
        }
        if (client_ && data.size() == 1472 && std::exchange(network_log::drop_mtu_probe, false))
        {
            co_return data.size();
        }
        if (client_ && network_log::ceiling && data.size() > network_log::ceiling)
        {
            ++network_log::oversize_drops;
            if (network_log::local_too_big)
            {
                throw std::system_error(std::make_error_code(std::errc::message_size));
            }
            co_return data.size();
        }
        network_log::retries += h.type == quic::wire::kind::retry;
        network_log::negotiations += h.type == quic::wire::kind::negotiation;
        if (h.type == quic::wire::kind::application && data.size() == 1200
            && std::exchange(network_log::drop_probe, false))
        {
            ++network_log::dropped;
            co_return data.size();
        }
        if (client_ && h.type == quic::wire::kind::application && data.size() == network_log::drop_size)
        {
            network_log::drop_size = 0;
            ++network_log::dropped;
            co_return data.size();
        }
        if (network_log::blackhole)
        {
            if (!client_)
            {
                network_log::server_bytes += data.size();
                co_return data.size();
            }
            network_log::client_bytes += data.size();
        }
        if (client_ && h.type == quic::wire::kind::application && std::exchange(network_log::corrupt_copy, false))
        {
            std::vector<std::byte> damaged(data.begin(), data.end());
            damaged.back() ^= std::byte{1};
            co_await socket_.send_to(damaged, to);
        }
        if (client_ && info.ecn == 2)
        {
            ++network_log::marked_sends;
            using mode = network_log::ecn_mode;
            switch (network_log::traffic)
            {
                case mode::bleach:
                    info.ecn.reset();
                    break;
                case mode::remark:
                    info.ecn = 1;
                    break;
                case mode::congestion:
                    info.ecn = 3;
                    break;
                case mode::drop:
                    co_return data.size();
                case mode::normal:
                    break;
            }
        }
        auto now = 1us * ++tick_;
        std::optional<std::chrono::microseconds> delay = 0us;
        if (network_log::impair && h.type == quic::wire::kind::application)
        {
            network_log::grease_bits += (raw[0] & std::byte{0x40}) == std::byte{0};
            random_ = 1664525U * random_ + 1013904223U;
            if (random_ % 17 == 0)
            {
                delay.reset();
                ++network_log::dropped;
            }
            else if (random_ % 7 == 0)
            {
                delay = 2us;
                ++network_log::delayed;
            }
        }
        if (client_ && h.type == quic::wire::kind::application && std::exchange(network_log::hold_next, false))
        {
            delay = 3us;
        }
        // Keep the IP marking with its own datagram through simulated reordering.
        buffer datagram(raw.begin(), raw.end());
        datagram.push_back(static_cast<std::byte>(info.ecn.value_or(0)));
        network_.send(now, std::move(datagram), delay);
        while (auto pending = network_.receive(now))
        {
            const auto codepoint = std::to_integer<unsigned>(pending->back());
            pending->pop_back();
            if (codepoint)
            {
                co_await socket_
                    .send_to(std::as_bytes(std::span(*pending)), to, pace::udp::packet_info{.ecn = codepoint});
            }
            else
            {
                co_await socket_.send_to(std::as_bytes(std::span(*pending)), to);
            }
        }
        co_return data.size();
    }

private:
    bool client_;
    pace::udp::socket socket_;
    pace::test::simulator network_;
    std::int64_t tick_{};
    std::uint32_t random_ = client_ ? 314159 : 271828;
};

struct policies : quic::default_policies
{
    using packet_io = simulated_socket;
    using congestion_control = quic::cc::select<quic::cc::new_reno, quic::cc::cubic, quic::cc::bbr_v1>;
};

struct fixed_rate
{
    std::uint64_t rate = 2000000, window = 65536, losses{}, ce_events{}, acked{}, samples{};

    void on_ecn_ce(const quic::cc::sample& event)
    {
        CHECK(event.ecn[2] > 0);
        ++ce_events;
    }

    void on_packet_sent(const quic::cc::sample&)
    {
    }

    void on_ack(const quic::cc::sample& event)
    {
        ++acked;
        samples += event.fresh_rtt;
    }

    void on_loss(const quic::cc::sample&)
    {
        ++losses;
    }

    void on_persistent_congestion(const quic::cc::sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return window;
    }

    std::uint64_t pacing_rate() const
    {
        return rate;
    }
};

struct fixed_policies : policies
{
    using congestion_control = fixed_rate;
};

struct settings
{
    pace::tls::config server, client;
    quic::transport_options server_transport, client_transport;

    settings()
    {
        const auto certs = pace::test::certificates();
        server.identity = pace::crypto::credentials::from_pem_files(
            (certs / "localhost.pem").string(),
            (certs / "localhost-key.pem").string()
        );
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    }

    // Writes both ends' traces to QLOGDIR when it is set; tests/quic/check_qlog.py validates them.
    void trace_to_qlogdir()
    {
        server_transport.qlog = quic::trace::qlog{};
        client_transport.qlog = quic::trace::qlog{};
    }
};

struct framing_counts
{
    unsigned encoded{}, decoded{}, rejected{};
    bool drop_next{};
    std::size_t largest_rejected{};
};

struct framed_packets
{
    std::uint8_t tag;
    std::shared_ptr<framing_counts> counts;
    framed_packets() = delete;

    framed_packets(std::uint8_t value, std::shared_ptr<framing_counts> log)
        : tag(value)
        , counts(std::move(log))
    {
    }

    bool encode(buffer& packet)
    {
        if (std::exchange(counts->drop_next, false))
        {
            return false;
        }
        std::ranges::reverse(packet);
        packet.insert(packet.begin(), std::byte{tag});
        ++counts->encoded;
        return true;
    }

    bool decode(buffer& packet)
    {
        if (packet.empty() || packet.front() != std::byte{tag})
        {
            ++counts->rejected;
            counts->largest_rejected = std::max(counts->largest_rejected, packet.size());
            return false;
        }
        packet.erase(packet.begin());
        std::ranges::reverse(packet);
        ++counts->decoded;
        return true;
    }
};

struct framed_policy : quic::default_policies
{
    using packet_transform = framed_packets;
};

TEST_CASE("native QUIC coalesces small frames that are ready together into shared packets")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<quic::default_policies>
                server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<quic::default_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            constexpr int count = 40;
            std::vector<quic::stream> requests;
            for (int i = 0; i < count; ++i)
            {
                auto stream = co_await client.open_stream();
                co_await stream.write_all(pace::as_bytes("GET"));
                stream.finish_write();
                requests.push_back(std::move(stream));
            }
            std::vector<quic::stream> responses;
            for (int i = 0; i < count; ++i)
            {
                responses.push_back(co_await peer.accept_stream());
                CHECK(pace::as_string_view(co_await pace::read_exact(responses.back(), 3)) == "GET");
            }
            const auto before = peer.statistics().packets_sent;
            // Forty 32-byte responses become ready in one turn of the event loop.
            for (auto& stream : responses)
            {
                co_await stream.write_all(pace::as_bytes(std::string(32, 'r')));
                stream.finish_write();
            }
            for (auto& stream : requests)
            {
                CHECK(pace::as_string_view(co_await pace::read_exact(stream, 32)) == std::string(32, 'r'));
            }
            // One packet per response was the old behaviour; a handful of shared packets carry them now.
            CHECK(peer.statistics().packets_sent - before < count / 4);
        }
    );
}

TEST_CASE("native listener rejects unusable TLS settings before the first Initial")
{
    pace::io_context io;
    pace::tls::config server;
    server.alpn = {"pace-test"};
    // Without credentials every handshake would fail inside the receive loop, out of reach of accept().
    CHECK_THROWS_AS(quic::basic_listener<quic::default_policies>(io, {"127.0.0.1", 0}, server), std::invalid_argument);
}

#if defined(__linux__)
TEST_CASE("low-memory QUIC drains a UDP burst across batches without truncating a full IPv4 datagram")
{
    settings config;
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::low_memory);
    auto test = [&]() -> pace::task<void>
    {
        // Send before the listener's receive task runs. The frame transform counts unframed packets only if
        // they arrived intact: the receive loop discards a truncated packet before calling the transform.
        auto counts = std::make_shared<framing_counts>();
        quic::basic_listener<framed_policy>
            server(io, {"127.0.0.1", 0}, config.server, quic::cid::random{}, framed_packets{0x21, counts});
        auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
        const auto target = server.local_endpoint();
        const pace::udp::batch_output small{pace::as_bytes("small"), &target};
        const std::array burst{small, small, small, small, small};
        REQUIRE(pace::udp::batch_access::try_send(sender, burst, false) == burst.size());
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (counts->rejected < burst.size() && std::chrono::steady_clock::now() < until)
        {
            co_await io.sleep_for(1ms);
        }
        REQUIRE(counts->rejected == burst.size());
        // Give the maximum IPv4 UDP payload the whole socket receive queue.
        const buffer large(65507);
        co_await sender.send_to(large, target);
        const auto large_until = std::chrono::steady_clock::now() + 2s;
        while (counts->rejected == burst.size() && std::chrono::steady_clock::now() < large_until)
        {
            co_await io.sleep_for(1ms);
        }
        CHECK(counts->rejected == burst.size() + 1);
        CHECK(counts->largest_rejected == large.size());
        io.stop();
    };
    io.spawn(test());
    io.run();
}

TEST_CASE("native wildcard listener replies from the address each client reached")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            // Linux routes all of 127/8 to loopback. Unless the reply source is pinned, the kernel
            // answers a client of 127.0.0.2 from 127.0.0.1, and the client discards the handshake.
            quic::basic_listener<quic::default_policies>
                server(io, {"0.0.0.0", 0}, config.server, config.server_transport);
            quic::basic_connection<quic::default_policies> client(io, config.client, config.client_transport);
            co_await client.connect({"127.0.0.2", server.local_endpoint().port}, "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            co_await in.write_all(pace::as_bytes("b"));
            CHECK(pace::as_string_view(co_await pace::read_exact(out, 1)) == "b");
        }
    );
}
#endif

TEST_CASE("endpoint-configured transforms frame UDP traffic before and after rebinding")
{
    settings config;
    auto left = std::make_shared<framing_counts>(), right = std::make_shared<framing_counts>();
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<framed_policy>
                server(io, {"127.0.0.1", 0}, config.server, quic::cid::random{}, framed_packets{0x21, right});
            quic::basic_connection<framed_policy> client(io, config.client, framed_packets{0x21, left});
            pace::udp::socket other(io, {"127.0.0.1", 0});
            co_await other.send_to(pace::as_bytes("unframed"), server.local_endpoint());
            left->drop_next = true;
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            co_await client.rebind({"127.0.0.1", 0});
            client.send_datagram(pace::as_bytes("round trip"));
            auto message = co_await peer.receive_datagram();
            peer.send_datagram(message);
            CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("round trip")));
            CHECK(left->encoded > 0);
            CHECK(left->decoded > 0);
            CHECK(right->encoded > 0);
            CHECK(right->decoded > 0);
            CHECK(right->rejected == 1);
            CHECK_FALSE(left->drop_next);
        }
    );
}

TEST_CASE("a client that closes and drops its connection answers the peer from its closing state")
{
    settings config;
    // Without closing state the server would wait for this idle timeout and see no CONNECTION_CLOSE.
    config.server_transport.idle_timeout = 3s;
    auto left = std::make_shared<framing_counts>(), right = std::make_shared<framing_counts>();
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<framed_policy> server(
                io,
                {"127.0.0.1", 0},
                config.server,
                quic::cid::random{},
                framed_packets{0x21, right},
                config.server_transport
            );
            std::optional<quic::basic_connection<framed_policy>> client;
            client.emplace(io, config.client, framed_packets{0x21, left});
            co_await client->connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            // The closing state lasts three probe timeouts. Until the client has the server's HANDSHAKE_DONE, which
            // leaves before this datagram, they do not count the server's max_ack_delay: on loopback they last a few
            // milliseconds, and a loaded machine let them pass before the server's packet came.
            peer.send_datagram(pace::as_bytes("confirmed?"));
            (void)co_await client->receive_datagram();
            // The client's CONNECTION_CLOSE is lost in transit, and the application releases the connection.
            left->drop_next = true;
            client->close(7);
            client.reset();
            // The server's next packet reaches the closing client, which answers with its CONNECTION_CLOSE again. The
            // closing state answers at most once a millisecond at first.
            co_await io.sleep_for(5ms);
            peer.send_datagram(pace::as_bytes("still there?"));
            bool closed = false;
            try
            {
                (void)co_await peer.receive_datagram();
            }
            catch (const std::system_error&)
            {
                closed = true;
            }
            CHECK(closed);
            CHECK(peer.peer_application_error() == 7);
        }
    );
}

TEST_CASE("native DATAGRAM negotiates directional limits and preserves message boundaries under loss")
{
    settings config;
    config.server_transport.max_datagram_frame_size = 700;
    config.client_transport.max_datagram_frame_size = 32;
    // An advertised value wins over both a smaller and a larger assumption.
    config.client_transport.assume_peer_max_datagram_frame_size = 16;
    config.server_transport.assume_peer_max_datagram_frame_size = 1200;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<policies> client(io, config.client, config.client_transport);
            CHECK(quic::detail::driver::max_send_datagram_size(client) == 0);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            REQUIRE(client.max_datagram_size() == 699);
            REQUIRE(peer.max_datagram_size() == 31);
            CHECK(quic::detail::driver::max_send_datagram_size(client) == 699);
            CHECK(quic::detail::driver::max_send_datagram_size(peer) == 31);
            std::vector<std::byte> data(700, std::byte{0xc7});
            CHECK_THROWS_AS(client.send_datagram(data), std::system_error);
            data.pop_back();
            client.send_datagram(data);
            CHECK((co_await peer.receive_datagram()) == data);
            network_log::drop_size = 1 + 12 + 4 + 16 + 1 + data.size();
            client.send_datagram(data);
            for (unsigned i = 0; i < 6; ++i)
            {
                client.send_datagram({});
                CHECK((co_await peer.receive_datagram()).empty());
            }
            peer.send_datagram(pace::as_bytes("ok"));
            auto reply = co_await client.receive_datagram();
            CHECK(std::ranges::equal(reply, pace::as_bytes("ok")));
            REQUIRE(network_log::dropped == 1);
            while (!client.statistics().packets_lost)
            {
                co_await pace::quic::detail::driver::wait_events(client);
            }
            // A reliable retransmission of the lost message would arrive before this marker.
            client.send_datagram(pace::as_bytes("end"));
            auto end = co_await peer.receive_datagram();
            CHECK(std::ranges::equal(end, pace::as_bytes("end")));
            auto stats = client.statistics();
            CHECK(client.datagrams().sent == 9);
            CHECK(client.datagrams().lost == 1);
            CHECK(client.datagrams().received == 1);
            CHECK(peer.datagrams().received == 8);
            CHECK(peer.datagrams().dropped_incoming == 0);
            CHECK(stats.bytes_sent >= data.size() * 2);
            CHECK(stats.packets_received > 0);
            CHECK(stats.min_rtt.count() > 0);
            const auto only = client.statistics(0);
            REQUIRE(only.has_value());
            CHECK(only->packets_sent == stats.packets_sent);
            CHECK(only->packets_received == stats.packets_received);
            CHECK(only->bytes_sent == stats.bytes_sent);
            CHECK(only->bytes_received == stats.bytes_received);
            CHECK(only->packets_lost == stats.packets_lost);
            CHECK(only->smoothed_rtt == stats.smoothed_rtt);
            CHECK(only->bytes_in_flight == stats.bytes_in_flight);
            CHECK_FALSE(client.statistics(1).has_value());
        }
    );
}

TEST_CASE("native DATAGRAM limits each queue and preserves message boundaries through truncation")
{
    settings config;
    config.server_transport.max_queued_datagrams = 2;
    config.client_transport.max_queued_datagrams = 3;
    config.client_transport.max_queued_datagram_bytes = 6;
    bool newest = true;
    SUBCASE("retain oldest by default")
    {
    }
    SUBCASE("prefer recent arrivals")
    {
        newest = false;
        config.server_transport.receive_overflow = quic::datagram_overflow::drop_oldest;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            const auto full = [&](std::string_view message)
            {
                try
                {
                    client.send_datagram(pace::as_bytes(message));
                    FAIL("exceeded send queue");
                }
                catch (const std::system_error& error)
                {
                    CHECK(error.code() == std::errc::no_buffer_space);
                }
            };
            client.send_datagram(pace::as_bytes("ab"));
            client.send_datagram(pace::as_bytes("cd"));
            full("xyz"); // Payload budget.
            client.send_datagram(pace::as_bytes("ef"));
            full(""); // Count budget.
            while (peer.datagrams().received < 3)
            {
                co_await quic::detail::driver::wait_events(peer);
            }
            CHECK(peer.datagrams().dropped_incoming == 1);
            CHECK(client.datagrams().rejected_outgoing == 2);
            CHECK(client.datagrams().sent == 3);
            std::array<std::byte, 1> output{};
            auto result = co_await peer.receive_datagram(output);
            CHECK(result.size == 1);
            CHECK(result.truncated);
            CHECK(output[0] == (newest ? std::byte{'a'} : std::byte{'c'}));
            const auto second = co_await peer.receive_datagram();
            CHECK(std::ranges::equal(second, pace::as_bytes(newest ? "cd" : "ef")));

            client.send_datagram({});
            auto empty = co_await peer.receive_datagram({});
            CHECK(empty.size == 0);
            CHECK_FALSE(empty.truncated);
            client.send_datagram(pace::as_bytes("123456"));
            auto discard = co_await peer.receive_datagram({});
            CHECK(discard.size == 0);
            CHECK(discard.truncated);
            client.send_datagram(pace::as_bytes("K"));
            auto exact = co_await peer.receive_datagram(output);
            CHECK(exact.size == 1);
            CHECK_FALSE(exact.truncated);
            CHECK(output[0] == std::byte{'K'});
            CHECK(client.datagrams().sent == 6);
            CHECK(peer.datagrams().received == 6);
            CHECK(peer.datagrams().dropped_incoming == 1);
        }
    );
}

TEST_CASE("native DATAGRAM reads share an exclusive reader and cancellation releases it")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            std::array<std::byte, 5> data{};
            const auto timed =
                co_await pace::as_result(pace::with_deadline(pace::deadline::after(5ms), peer.receive_datagram(data)));
            REQUIRE_FALSE(timed);
            CHECK(timed.error() == std::errc::timed_out);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto reading = group.spawn(peer.receive_datagram(data));
                    co_await io.yield();
                    try
                    {
                        (void)co_await peer.receive_datagram();
                        FAIL("overlapping datagram readers");
                    }
                    catch (const std::logic_error&)
                    {
                    }
                    client.send_datagram(pace::as_bytes("ready"));
                    const auto receipt = co_await std::move(reading);
                    CHECK(receipt.size == data.size());
                    CHECK_FALSE(receipt.truncated);
                    CHECK(std::ranges::equal(data, pace::as_bytes("ready")));
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("native QUIC validates DATAGRAM queue limits")
{
    pace::io_context io;
    settings config;
    auto& options = config.client_transport;
    SUBCASE("zero packets")
    {
        options.max_queued_datagrams = 0;
    }
    SUBCASE("too many packets")
    {
        options.max_queued_datagrams = 65536;
    }
    SUBCASE("zero bytes")
    {
        options.max_queued_datagram_bytes = 0;
    }
    CHECK_THROWS_AS(quic::connection(io, config.client, options), std::invalid_argument);
}

TEST_CASE("native DATAGRAM can be disabled independently in one direction")
{
    settings config;
    config.server_transport.max_datagram_frame_size = 0;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            CHECK(client.max_datagram_size() == 0);
            CHECK(quic::detail::driver::max_send_datagram_size(client) == 0);
            std::array<std::byte, 2> output{};
            auto disabled = co_await pace::as_result(peer.receive_datagram(output));
            REQUIRE_FALSE(disabled);
            CHECK(disabled.error() == std::errc::operation_not_supported);
            CHECK_THROWS_AS(client.send_datagram({}), std::system_error);
            peer.send_datagram({});
            CHECK((co_await client.receive_datagram()).empty());
        }
    );
}

TEST_CASE("native QUIC can assume a missing peer DATAGRAM limit for sending only")
{
    using quic::detail::driver;
    settings config;
    config.client_transport.max_datagram_frame_size = 0;
    config.server_transport.max_datagram_frame_size = 32;
    SUBCASE("the assumed frame limit includes the type byte")
    {
        config.server_transport.assume_peer_max_datagram_frame_size = 1200;
    }
    SUBCASE("the path MTU and peer UDP limit still apply")
    {
        config.server_transport.assume_peer_max_datagram_frame_size = 65527;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            CHECK_FALSE(driver::datagrams_negotiated(peer));
            CHECK(driver::max_receive_datagram_size(peer) == 31);
            CHECK(client.max_datagram_size() == 31);
            client.send_datagram(pace::as_bytes("request"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("request")));

            constexpr auto overhead = quic::detail::short_header_budget + 1;
            const auto payload = config.server_transport.assume_peer_max_datagram_frame_size - 1;
            CHECK(driver::max_send_datagram_size(peer) == std::min(payload, 65527 - overhead));
            const auto limit = std::min(payload, peer.statistics().path_mtu - overhead);
            REQUIRE(peer.max_datagram_size() == limit);
            // PACE itself does not receive unadvertised DATAGRAMs. Check synchronous enqueue only.
            buffer reply(limit + 1);
            CHECK_THROWS_AS(peer.send_datagram(reply), std::system_error);
            reply.pop_back();
            peer.send_datagram(reply);
        }
    );
}

TEST_CASE("native QUIC rejects an assumed DATAGRAM frame limit above the UDP payload limit")
{
    pace::io_context io;
    settings config;
    config.client_transport.assume_peer_max_datagram_frame_size = 65528;
    CHECK_THROWS_AS(quic::connection(io, config.client, config.client_transport), std::invalid_argument);
}

TEST_CASE("QUIC reports the SNI requested on the wire independently of the certificate name")
{
    auto check = [](std::string name, std::optional<std::string> sni, std::string_view expected)
    {
        settings config;
        config.client.alpn = config.server.alpn = {"test-sni"};
        config.client.server_name = std::move(sni);
        if (!expected.empty())
        {
            auto selected = config.server;
            pace::tls::add_server_name(config.server, "*.example", selected);
            config.server.unknown_sni = config.server.missing_sni = pace::tls::sni_policy::reject;
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
                quic::connection client(io, config.client, config.client_transport);
                co_await client.connect(server.local_endpoint(), name);
                auto peer = co_await server.accept();
                CHECK(client.server_name() == expected);
                CHECK(peer.server_name() == expected);
            }
        );
    };
    check("localhost", "Api.example", "Api.example");
    check("localhost", "", "");
    check("127.0.0.1", std::nullopt, "");
}

TEST_CASE("QUIC reports TLS parameters on both endpoints only after the handshake")
{
    settings config;
    config.client.groups = config.server.groups = {pace::crypto::named_group::x25519};
    config.client.tls13_ciphers = config.server.tls13_ciphers = {pace::crypto::cipher::aes_256_gcm};
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            CHECK_FALSE(client.negotiated());
            CHECK(client.server_name().empty());
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto connected = std::move(client);
            CHECK_FALSE(client.negotiated());
            CHECK(client.server_name().empty());
            for (const auto* endpoint : {&connected, &peer})
            {
                CHECK(endpoint->server_name() == "localhost");
                const auto tls = endpoint->negotiated();
                REQUIRE(tls);
                CHECK(tls->version == pace::tls::protocol_version::tls13);
                CHECK(tls->cipher_suite == 0x1302);
                CHECK(tls->group == pace::crypto::named_group::x25519);
                CHECK(tls->peer_signature.has_value() == (endpoint == &connected));
            }
        }
    );
}

TEST_CASE("native endpoints negotiate versions, rotate CIDs and update keys under reordering")
{
    settings config;
    bool compatible = false, incompatible = false, retry = false;
    SUBCASE("v2 with Retry")
    {
        config.client_transport.versions = {quic::version::v2, quic::version::v1};
        config.server_transport.versions = {quic::version::v2, quic::version::v1};
        retry = true;
    }
    SUBCASE("compatible v1 to v2 after Initial ACK")
    {
        config.client_transport.versions = {quic::version::v2, quic::version::v1};
        config.client_transport.initial_version = quic::version::v1;
        config.server_transport.versions = {quic::version::v2, quic::version::v1};
        compatible = true;
    }
    SUBCASE("incompatible v2 to v1")
    {
        config.client_transport.versions = {quic::version::v2, quic::version::v1};
        config.server_transport.versions = {quic::version::v1};
        incompatible = true;
    }
    config.server_transport.require_retry = retry;
    network_log::clear(true);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<policies> client(io, config.client, config.client_transport);
            CHECK_THROWS_AS(client.update_keys(), std::logic_error);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            CHECK(client.negotiated_version() == (incompatible ? quic::version::v1 : quic::version::v2));
            REQUIRE(peer.negotiated_version() == client.negotiated_version());
            client.congestion().use<quic::cc::bbr_v1>();
            auto exchange = [&](std::string message) -> pace::task<void>
            {
                auto out = co_await client.open_stream();
                co_await out.write_all(pace::as_bytes(message));
                out.finish_write();
                auto in = co_await peer.accept_stream();
                CHECK(pace::as_string_view(co_await pace::read_exact(in, message.size())) == message);
                std::array<std::byte, 1> tail{};
                CHECK((co_await in.read_some(tail)) == 0);
                co_await in.write_all(pace::as_bytes("ok"));
                in.finish_write();
                CHECK(pace::as_string_view(co_await pace::read_exact(out, 2)) == "ok");
                co_await out.drain();
            };
            co_await exchange(std::string(96 * 1024, 'a'));
            network_log::hold_next = true;
            client.rotate_connection_id();
            client.update_keys();
            CHECK_THROWS_AS(client.update_keys(), std::logic_error);
            co_await exchange(std::string(24 * 1024, 'b'));
            client.congestion().use<quic::cc::cubic>();
            client.update_keys();
            co_await exchange("third epoch");
        }
    );
    CHECK(network_log::dropped > 0);
    CHECK(network_log::delayed > 0);
    CHECK(network_log::grease_bits > 0);
    CHECK((network_log::retries > 0) == retry);
    CHECK((network_log::negotiations > 0) == incompatible);
    if (compatible)
    {
        CHECK(network_log::negotiations == 0);
    }
}

TEST_CASE("a native client recognizes a stateless reset after its peer loses connection state")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            {
                auto lost = co_await server.accept();
            }
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("request after server restart"));
            std::array<std::byte, 1> byte{};
            auto response = co_await pace::as_result(out.read_some(byte));
            REQUIRE_FALSE(response);
            CHECK(response.error() == std::errc::connection_aborted);
            CHECK_FALSE(client.is_open());
        }
    );
}

TEST_CASE("CUBIC revalidates a stale bulk window only after the path drains")
{
    quic::cc::cubic cubic;
    quic::cc::sample event;
    event.now = quic::cc::clock::now();
    event.bytes = 1200;
    event.rtt = event.latest_rtt = 4s;
    for (unsigned i = 0; i < 24; ++i)
    {
        event.sent = event.now;
        event.in_flight = cubic.congestion_window();
        cubic.on_packet_sent(event);
        event.now += 1ms;
        event.delivered += event.bytes;
        event.in_flight -= event.bytes;
        cubic.on_ack(event);
    }
    const auto peak = cubic.congestion_window();
    REQUIRE(peak > 24000);
    // A small message after ten seconds is still inside three RTTs.
    event.now += 10s;
    event.bytes = event.in_flight = 100;
    cubic.on_packet_sent(event);
    CHECK(cubic.congestion_window() == peak);
    event.now += 2100ms;
    event.in_flight = 200;
    cubic.on_packet_sent(event);
    CHECK(cubic.congestion_window() == peak);
    event.now += 1ms;
    event.in_flight = event.bytes;
    cubic.on_packet_sent(event);
    CHECK(cubic.congestion_window() == 12000);
    CHECK(cubic.state_name(event.now) == "slow_start");
}

TEST_CASE("CUBIC distinguishes transient delay from a sustained queue and still cuts on loss")
{
    quic::cc::cubic cubic;
    quic::cc::sample event;
    event.now = quic::cc::clock::now();
    event.bytes = 1200;
    auto round = [&](auto delay, bool transient)
    {
        event.delivered_at_send = event.delivered;
        for (unsigned i = 0; i < 12; ++i)
        {
            event.sent = event.now;
            event.now += 1ms;
            event.delivered += event.bytes;
            event.latest_rtt = transient && i >= 8 ? 50ms : delay;
            cubic.on_ack(event);
        }
    };
    round(50ms, false);
    round(68ms, true);
    round(50ms, false);
    CHECK(cubic.state_name(event.sent) == "slow_start");
    round(70ms, false);
    round(75ms, false);
    CHECK(cubic.state_name(event.sent) == "congestion_avoidance");
    const auto before = cubic.congestion_window();
    cubic.on_loss(event);
    CHECK(cubic.congestion_window() < before);
    const auto reduced = cubic.congestion_window();
    cubic.on_loss(event);
    CHECK(cubic.congestion_window() == reduced);
}

TEST_CASE("CUBIC credits a batch of acknowledged packets without counting the same RTT repeatedly")
{
    quic::cc::cubic cubic;
    quic::cc::sample event;
    event.now = quic::cc::clock::now();
    event.bytes = 1200;
    const auto round = [&](auto delay, unsigned samples)
    {
        event.delivered_at_send = event.delivered;
        for (unsigned i = 0; i < 12; ++i)
        {
            event.sent = event.now;
            event.now += 1ms;
            event.delivered += event.bytes;
            event.latest_rtt = delay;
            event.fresh_rtt = i < samples;
            cubic.on_ack(event);
        }
    };
    round(5ms, 12);
    const auto before = cubic.congestion_window();
    round(12ms, 1);
    CHECK(cubic.congestion_window() == before + 12 * event.bytes);
    round(5ms, 12);
    CHECK(cubic.state_name(event.now) == "slow_start");
    round(12ms, 8);
    round(13ms, 8);
    CHECK(cubic.state_name(event.now) == "congestion_avoidance");
}

TEST_CASE("CUBIC keeps credit for two full packets under repeated losses")
{
    quic::cc::cubic cubic;
    quic::cc::sample event;
    event.now = quic::cc::clock::now();
    event.bytes = 1472;
    event.in_flight = 10000;
    event.sent = event.now - 50ms;
    cubic.on_loss(event);
    event.sent = event.now + 1ms;
    event.now = event.sent + 50ms;
    cubic.on_ack(event);
    for (unsigned i = 0; i < 8; ++i)
    {
        const auto before = cubic.congestion_window();
        event.sent = event.now + 1ms;
        event.now = event.sent + 50ms;
        cubic.on_loss(event);
        CHECK(cubic.congestion_window() <= before);
    }
    CHECK(cubic.congestion_window() == 2 * event.bytes);
    cubic.on_persistent_congestion(event);
    CHECK(cubic.congestion_window() == 2400);
}

TEST_CASE("native congestion controllers consume RTT, delivery and congestion feedback")
{
    quic::cc::sample e;
    e.now = quic::cc::clock::now();
    e.sent = e.now - 50ms;
    e.bytes = 1200;
    e.rtt = e.latest_rtt = 50ms;
    e.in_flight = 12000;
    quic::cc::new_reno reno;
    quic::cc::cubic cubic;
    reno.on_ack(e);
    cubic.on_ack(e);
    CHECK(reno.congestion_window() == 13200);
    CHECK(cubic.congestion_window() == 13200);
    reno.on_loss(e);
    cubic.on_loss(e);
    CHECK(reno.congestion_window() == 6600);
    CHECK(cubic.congestion_window() == 9240);
    cubic.on_loss(e);
    CHECK(cubic.congestion_window() == 9240);
    reno.on_persistent_congestion(e);
    cubic.on_persistent_congestion(e);
    CHECK(reno.congestion_window() == 2400);
    CHECK(cubic.congestion_window() == 2400);
    quic::cc::bbr_v1 bbr;
    e.delivery_rate = 240000;
    for (unsigned i = 0; i < 12; ++i)
    {
        e.delivered_at_send = e.delivered;
        e.delivered += e.bytes;
        e.now += 50ms;
        bbr.on_packet_sent(e);
        bbr.on_ack(e);
    }
    CHECK(bbr.pacing_rate() >= 180000);
    CHECK(bbr.pacing_rate() <= 300000);
    CHECK(bbr.congestion_window() >= 12000);
}

TEST_CASE("BBRv1 repeated losses cannot extend packet conservation past the recovery flight")
{
    quic::cc::bbr_v1 bbr;
    quic::cc::sample e;
    e.now = quic::cc::clock::now();
    e.sent = e.now;
    e.bytes = 1200;
    e.in_flight = 9600;
    bbr.on_packet_sent(e);
    bbr.on_loss(e);
    CHECK(bbr.congestion_window() == e.in_flight);
    e.now += 1ms;
    bbr.on_packet_sent(e);
    e.in_flight -= e.bytes;
    bbr.on_loss(e);
    CHECK(bbr.congestion_window() == e.in_flight);
    e.sent = e.now;
    e.now += 60ms;
    e.delivered = e.bytes;
    e.in_flight = 4800;
    bbr.on_ack(e);
    CHECK(bbr.congestion_window() >= 12000);
}

TEST_CASE("BBRv1 ignores thin rounds but detects a sustained low-rate plateau")
{
    using namespace std::chrono_literals;
    quic::cc::bbr_v1 bbr;
    quic::cc::sample e{};
    e.latest_rtt = 160ms;
    const auto round = [&](std::uint64_t size, std::uint64_t flight)
    {
        e.sent = e.now;
        e.now += e.latest_rtt;
        e.bytes = size;
        e.in_flight = flight - size;
        e.delivery_rate = flight * 1000 / 160;
        e.delivered_at_send = e.delivered;
        e.delivered += size;
        bbr.on_ack(e);
    };
    // A previous high rate does not make subsequent tiny flights meaningful.
    round(1200, 6000);
    for (unsigned i = 0; i < 5; ++i)
    {
        round(100, 200);
    }
    CHECK(bbr.state_name(e.now) == "startup");
    CHECK(bbr.pacing_rate() >= 12000 * 1000 / 160);
    for (unsigned i = 0; i < 3; ++i)
    {
        round(1200, 6000);
    }
    CHECK(bbr.state_name(e.now) == "probe_bw");
}

TEST_CASE("BBRv1 ages the bandwidth filter only on rounds with useful delivery samples")
{
    using namespace std::chrono_literals;
    quic::cc::bbr_v1 bbr;
    quic::cc::sample e{};
    e.rtt = e.latest_rtt = 160ms;
    const auto flight = [&](unsigned packets, std::uint64_t bytes, bool limited, bool sparse_first = false)
    {
        e.sent = e.now;
        e.now += e.rtt;
        e.delivered_at_send = e.delivered;
        const auto rate = packets * bytes * 1000 / 160;
        for (unsigned i = 0; i < packets; ++i)
        {
            e.bytes = bytes;
            e.application_limited = limited || (sparse_first && i == 0);
            e.delivery_rate = sparse_first && i == 0 ? 625 : rate;
            e.delivered += bytes;
            e.in_flight = (packets - i - 1) * bytes;
            bbr.on_ack(e);
        }
    };
    for (unsigned packets : {10U, 20U, 40U, 80U, 80U, 80U, 80U})
    {
        flight(packets, 1200, false);
    }
    REQUIRE(bbr.state_name(e.now) == "probe_bw");
    const auto window = bbr.congestion_window();
    REQUIRE(window > 100000);
    for (unsigned i = 0; i < 12; ++i)
    {
        flight(1, 100, true);
    }
    CHECK(bbr.congestion_window() == window);
    CHECK(bbr.pacing_rate() >= 450000);
    flight(4, 1200, false);
    CHECK(bbr.congestion_window() == window);

    // A limited sample can still prove higher bandwidth.
    flight(100, 1200, true);
    CHECK(bbr.congestion_window() > window);

    // The first usable ACK can arrive mid-round. Count the round once,
    // even when many more ACKs follow, and age out a real capacity drop.
    for (unsigned i = 0; i < 9; ++i)
    {
        flight(20, 1200, false, true);
    }
    CHECK(bbr.congestion_window() > window);
    flight(20, 1200, false, true);
    CHECK(bbr.congestion_window() == 51600);
}

TEST_CASE("BBRv1 expires tied peaks and retains a mid-round maximum across wraparound")
{
    using namespace std::chrono_literals;
    quic::cc::bbr_v1 bbr;
    quic::cc::sample e{};
    e.rtt = e.latest_rtt = 100ms;
    e.bytes = 100;
    const auto ack = [&](std::uint64_t rate, bool new_round = true, bool limited = false)
    {
        if (new_round)
        {
            e.delivered_at_send = e.delivered;
            e.sent = e.now;
            e.now += e.rtt;
        }
        e.application_limited = limited;
        e.delivery_rate = rate;
        e.delivered += e.bytes;
        bbr.on_ack(e);
        return bbr.pacing_rate();
    };

    const auto low = ack(200000);
    const auto high = ack(600000);
    CHECK(high > low);
    CHECK(ack(200000) == high);
    CHECK(ack(600000, false, true) == high);
    CHECK(ack(200000, false) == high);
    for (unsigned i = 0; i < 9; ++i)
    {
        CHECK(ack(200000) == high);
    }
    // One tied peak remains. A sparse ACK cannot age it out.
    CHECK(ack(10000, true, true) == high);
    CHECK(ack(200000, false) == low);
    const auto mid = ack(400000, false);
    CHECK(mid > low);
    CHECK(mid < high);
    for (unsigned i = 0; i < 9; ++i)
    {
        CHECK(ack(200000) == mid);
    }
    CHECK(ack(200000) == low);
    CHECK(bbr.state_name(e.now) == "startup");
}

TEST_CASE("BBRv1 keeps a persistent-congestion collapse through probe_rtt")
{
    using namespace std::chrono_literals;
    quic::cc::sample e{};
    e.bytes = 1200;
    e.delivery_rate = 1'000'000;
    e.latest_rtt = 50ms;
    quic::cc::bbr_v1 bbr;
    for (unsigned i = 0; i < 20; ++i)
    {
        e.delivered_at_send = e.delivered;
        e.delivered += e.bytes;
        e.now += 50ms;
        bbr.on_packet_sent(e);
        bbr.on_ack(e);
        e.latest_rtt = 60ms;
    }
    REQUIRE(bbr.congestion_window() > 4800);
    // No RTT sample as low as the minimum for ten seconds: probe_rtt starts and remembers the window.
    e.now += 11s;
    e.delivered_at_send = e.delivered;
    e.delivered += e.bytes;
    bbr.on_ack(e);
    REQUIRE(bbr.state_name(e.now) == "probe_rtt");
    bbr.on_persistent_congestion(e);
    CHECK(bbr.congestion_window() == 4800);
    // Leaving probe_rtt after 200 ms and a round restores the window from before probe_rtt, which is now the
    // collapsed one.
    e.now += 300ms;
    e.delivered_at_send = e.delivered;
    e.delivered += e.bytes;
    bbr.on_ack(e);
    REQUIRE(bbr.state_name(e.now) != "probe_rtt");
    CHECK(bbr.congestion_window() == 4800);
}

TEST_CASE("QUIC transmission state distinguishes both ends of the packet number space from an unsent frame")
{
    using namespace quic::detail;
    transmission frame;
    CHECK_FALSE(frame.transmitted());
    frame.latest_packet = 0;
    CHECK(frame.transmitted());
    CHECK(frame.latest_packet == 0);
    frame.latest_packet = quic::wire::maximum;
    CHECK(frame.transmitted());
    auto probe = frame;
    frame = {};
    CHECK_FALSE(frame.transmitted());
    CHECK(probe.transmitted());
    CHECK(probe.latest_packet == quic::wire::maximum);
}

TEST_CASE("QUIC recovery ring preserves holes across wrap, growth and a sparse flight")
{
    using namespace quic::detail;
    sent_history<sent_packet> sent;
    auto base = quic::wire::maximum - 5000;
    for (std::uint64_t n = base; n < base + 32; ++n)
    {
        sent[n].size = static_cast<std::uint32_t>(n - base);
    }
    sent.erase(sent.find(base + 25));
    for (unsigned i = 0; i < 24; ++i)
    {
        REQUIRE(sent.begin()->second.size == i);
        sent.erase(sent.begin());
        sent.insert_or_assign(base + 32 + i, sent_packet{.size = static_cast<std::uint32_t>(32 + i)});
    }
    CHECK_FALSE(sent.contains(base + 25));
    CHECK(sent.lower_bound(base + 25)->second.size == 26);
    CHECK(sent.rbegin()->first == base + 55);
    sent.erase(sent.find(base + 55));
    CHECK(sent.rbegin()->first == base + 54);
    auto retained = sent.find(base + 54);
    const auto* address = &retained->second;
    sent[base + 90].size = 90;
    sent.insert_or_assign(quic::wire::maximum, sent_packet{.size = 5000});
    auto& replaced = sent.insert_or_assign(base + 54, sent_packet{.size = 54, .delivered = 71});
    CHECK(&replaced == address);
    CHECK(retained->second.delivered == 71);
    CHECK(&sent.at(base + 54) == address);
    REQUIRE((++retained)->second.size == 90);
    REQUIRE(sent.upper_bound(base + 54)->second.size == 90);
    CHECK(sent.size() == 32);
    for (auto it = sent.begin(); it != sent.end();)
    {
        REQUIRE(it->second.size == it->first - base);
        it = sent.erase(it);
    }
    CHECK(sent.empty());
    sent.insert_or_assign(7, sent_packet{.size = 23});
    sent.insert_or_assign(2, sent_packet{.size = 9});
    CHECK(sent.begin()->first == 2);
    CHECK(sent.at(2).size == 9);
    CHECK(sent.at(7).size == 23);
}

TEST_CASE("QUIC recovery constructs a send before publication and preserves existing records on failure")
{
    using namespace quic::detail;
    sent_history<sent_packet> sent;
    const auto fail = []() -> sent_packet { throw std::runtime_error("packet construction failed"); };
    auto& first = sent.emplace_or_assign(7, [] { return sent_packet{.size = 1200, .ack_through = 4}; });
    const auto held = sent.find(7);
    REQUIRE(held != sent.end());
    CHECK_THROWS_AS(sent.emplace_or_assign(8, fail), std::runtime_error);
    CHECK_THROWS_AS(sent.emplace_or_assign(7, fail), std::runtime_error);
    REQUIRE(sent.size() == 1);
    CHECK_FALSE(sent.contains(8));
    CHECK(first.size == 1200);
    CHECK(first.ack_through == 4);

    // A controller callback may enqueue another flight before pacing is recorded.
    const auto on_sent = [&]
    {
        sent.emplace_or_assign(9, [] { return sent_packet{.size = 1300}; });
        sent.emplace_or_assign(8, [] { return sent_packet{.size = 900}; });
        sent.emplace_or_assign(quic::wire::maximum, [] { return sent_packet{.size = 1201}; });
    };
    on_sent();
    first.pacing_charge = 43ns;
    CHECK(&held->second == &first);
    CHECK(sent.at(7).pacing_charge == 43ns);
    REQUIRE(sent.upper_bound(7) != sent.end());
    CHECK(sent.upper_bound(7)->first == 8);
    CHECK(sent.at(8).size == 900);
    CHECK(sent.at(9).size == 1300);
    auto& replacement = sent.emplace_or_assign(7, [] { return sent_packet{.size = 911}; });
    CHECK(&first == &replacement);
    CHECK(held->second.size == 911);
    CHECK(first.ack_through == 0);
    CHECK(first.pacing_charge == 0ns);
    CHECK(sent.size() == 4);
}

TEST_CASE("QUIC reuses only empty recovery indexes and returns the spare on idle")
{
    using history = quic::detail::sent_history<unsigned>;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    history first;
    for (unsigned i = 0; i < 64; ++i)
    {
        first[119 + i] = i;
    }
    for (unsigned i = 0; i < 64; ++i)
    {
        first.erase(first.find(119 + (i * 17) % 64));
    }
    CHECK(history::retained_slots() == 64);

    history next;
    next[184] = 1;
    next[185] = 2;
    CHECK(history::retained_slots() == 64);
    next[191] = 3;
    CHECK(history::retained_slots() == 0);
    CHECK_FALSE(next.contains(187));
    REQUIRE(next.lower_bound(186) != next.end());
    CHECK(next.lower_bound(186)->second == 3);
    first[55] = 7;
    first[57] = 8;
    first.erase(first.begin());
    first.erase(first.begin());
    CHECK(history::retained_slots() == 4);
    (void)worker.poll_timeout(-1);
    CHECK(history::retained_slots() == 0);
    CHECK(next.at(184) == 1);
    CHECK(next.at(191) == 3);
    next[1900] = 9;
    CHECK(next.at(185) == 2);
    next.clear();
    CHECK(history::retained_slots() == 0);
}

void attach_slice(
    quic::detail::outgoing_packet& packet,
    quic::detail::send_slice slice,
    std::shared_ptr<pace::crypto::header_protection> key = {}
)
{
    packet.region = slice.bytes;
    packet.route = quic::detail::route_pin::make(
        pace::udp::endpoint{},
        nullptr,
        std::weak_ptr<quic::detail::connection_state>{},
        std::move(slice.slab),
        std::move(key)
    );
}

TEST_CASE("native QUIC seals a batch from retained plaintext and preserves each header key")
{
    using namespace quic::detail;
    using namespace quic::wire;
    using pace::crypto::cipher;
    using pace::crypto::direction;
    for (auto suite : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
    {
        constexpr std::array<std::size_t, 4> cid_lengths{0, 7, 12, 20};
        const buffer secret(suite == cipher::aes_256_gcm ? 48 : 32, std::byte{0x34});
        const buffer next_secret(secret.size(), std::byte{0x72});
        const buffer body(1427, std::byte{0x67});
        local_port output;
        std::vector<buffer> expected;
        for (unsigned generation = 0; generation < 2; ++generation)
        {
            const auto& key = generation ? next_secret : secret;
            protection seal(v1, suite, direction::encrypt, key, key);
            for (unsigned i = 0; i < 9; ++i)
            {
                // Vary the packet-number offset within one batch, including unaligned headers.
                const buffer cid(cid_lengths[i % cid_lengths.size()], std::byte{0x28});
                const auto number = 0x123456789ULL + i + generation * 9;
                const auto flags = static_cast<std::byte>((generation * 4) | ((i % 2) << 6));
                auto header = prefix(kind::application, v1, cid, {});
                header.front() = (header.front() | std::byte{3}) ^ flags;
                integer(header, 4, number);
                expected.push_back(seal.seal(header, body, number));
                auto& packet = output.packets.emplace_back();
                send_slice slice;
                // A batch may mix slab slices with packets carrying their own storage.
                if (i % 3 == 1)
                {
                    packet.data.resize(expected.back().size());
                }
                else
                {
                    slice = output.acquire_slice(expected.back().size());
                    REQUIRE(slice.slab);
                }
                auto destination = slice.slab ? slice.bytes : std::span(packet.data);
                packet.number_offset = static_cast<std::uint8_t>(1 + cid.size());
                seal.seal_short_payload(destination, cid, flags, number, body);
                attach_slice(packet, std::move(slice), seal.header_key());
            }
        }
        // The protecting epoch was destroyed before the UDP writer ran.
        // Leave part of the first group in the queue as with a short send.
        output.protect_front();
        REQUIRE(output.packets[9].number_offset);
        for (unsigned i = 0; i < 4; ++i)
        {
            CHECK(std::ranges::equal(output.packets.front().payload(), expected[i]));
            output.packets.pop_front();
        }
        output.protect_front(5);
        for (unsigned i = 4; i < expected.size(); ++i)
        {
            CHECK_FALSE(output.packets.front().number_offset);
            CHECK(std::ranges::equal(output.packets.front().payload(), expected[i]));
            output.packets.pop_front();
        }
        CHECK(output.packets.empty());
    }
}

void fill_packets(auto& packets, std::size_t count = quic::detail::local_port::limit)
{
    REQUIRE(packets.size() <= count);
    while (packets.size() < count)
    {
        packets.emplace_back();
    }
}

TEST_CASE("native QUIC scales the send node cache to actual demand between bursts")
{
    struct element
    {
        unsigned value{};
    };

    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    quic::detail::send_allocator<element> allocator;
    auto* pinned = std::construct_at(allocator.allocate(1), 37U);
    const auto burst = [&](unsigned size)
    {
        std::vector<element*> allocations(size);
        for (auto& item : allocations)
        {
            item = allocator.allocate(1);
        }
        for (auto* item : allocations)
        {
            allocator.deallocate(item, 1);
        }
    };
    for (int i = 0; i < 2; ++i)
    {
        burst(700);
        CHECK(allocator.retained() == 512);
        CHECK(worker.poll_timeout(-1) == 0);
        burst(17);
        CHECK(worker.poll_timeout(-1) == 0);
        CHECK(allocator.retained() == 17);
        CHECK(worker.poll_timeout(-1) == -1);
        CHECK(allocator.retained() == 0);
        CHECK(pinned->value == 37);
    }
    std::destroy_at(pinned);
    allocator.deallocate(pinned, 1);
}

TEST_CASE("native QUIC grouped send storage honors its reduced node budget")
{
    using quic::detail::packet_queue;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    packet_queue burst;
    for (unsigned i = 0; i < 640; ++i)
    {
        burst.emplace_back();
    }
    burst.clear();
    CHECK(packet_queue::retained_pages() == 32);
    packet_queue quiet;
    quiet.emplace_back();
    CHECK(packet_queue::retained_pages() == 31);
    quiet.pop_front();
    CHECK(packet_queue::retained_pages() == 32);
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(packet_queue::retained_pages() == 0);
}

TEST_CASE("native QUIC trims spare slabs without disturbing suspended sends")
{
    using namespace quic::detail;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    local_port output;
    auto first = output.acquire_slice(65536);
    REQUIRE(first.slab);
    first.bytes.front() = std::byte{0xd4};
    std::weak_ptr<send_slab> held(first.slab);
    for (int i = 0; i < 2; ++i)
    {
        auto next = output.acquire_slice(65536);
        REQUIRE(next.slab);
        std::weak_ptr<send_slab> spare(next.slab);
        CHECK_FALSE(output.acquire_slice(1).slab);
        next = {};
        CHECK(worker.poll_timeout(-1) == 0);
        CHECK_FALSE(spare.expired());
        CHECK(worker.poll_timeout(-1) == 0);
        CHECK(spare.expired());
        CHECK_FALSE(held.expired());
        CHECK(first.bytes.front() == std::byte{0xd4});
    }
    first = {};
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(held.expired());
}

TEST_CASE("a deep native QUIC queue can borrow contiguous worker storage and release it when idle")
{
    using namespace quic::detail;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    local_port output(32);
    constexpr auto per_block = sizeof(send_slab::data) / ethernet_payload;
    const auto enqueue_block = [&]
    {
        const auto start = output.packets.size();
        for (std::size_t i = 0; i < per_block; ++i)
        {
            auto slice = output.acquire_slice(ethernet_payload);
            REQUIRE(slice.slab);
            REQUIRE(slice.bytes.size() == ethernet_payload);
            if (i)
            {
                const auto& previous = output.packets.back();
                REQUIRE(slice.slab == previous.route->slab);
                REQUIRE(slice.bytes.data() == previous.region.data() + ethernet_payload);
            }
            attach_slice(output.packets.emplace_back(), std::move(slice));
        }
        return output.packets[start].route->slab;
    };

    const auto first = enqueue_block();
    const auto second = enqueue_block();
    CHECK_FALSE(output.acquire_slice(base_mtu - 1).slab);
    CHECK_FALSE(output.acquire_slice(ethernet_payload + 1).slab);
    auto held = enqueue_block();
    REQUIRE(held != first);
    REQUIRE(held != second);
    held->data.front() = std::byte{0x5a};
    std::weak_ptr<send_slab> spare;
    for (int i = 1; i < 8; ++i)
    {
        spare = enqueue_block();
    }
    CHECK_FALSE(output.acquire_slice(ethernet_payload).slab);
    // A deep queue must leave both ordinary slots of a second port available.
    local_port sibling;
    const auto sibling_first = sibling.acquire_slice(65536);
    CHECK(sibling_first.slab);
    CHECK(sibling.acquire_slice(65536).slab);
    output.packets.clear();
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK_FALSE(spare.expired());
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(spare.expired());
    CHECK(held->data.front() == std::byte{0x5a});
    std::weak_ptr<send_slab> pinned(held);
    held.reset();
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK_FALSE(pinned.expired());
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(pinned.expired());
}

TEST_CASE("native QUIC bounds transient storage by queue progress and preserves the low memory limit")
{
    using namespace quic::detail;
    constexpr auto per_block = sizeof(send_slab::data) / ethernet_payload;
    for (const auto limit : {8U, 32U})
    {
        local_port port(limit);
        port.queued = per_block * 2;
        CHECK_FALSE(port.flight_block(ethernet_payload));
        fill_packets(port.packets, port.queued);
        CHECK_FALSE(port.flight_block(base_mtu - 1));
        CHECK_FALSE(port.flight_block(ethernet_payload + 1));
        CHECK(static_cast<bool>(port.flight_block(ethernet_payload)) == (limit == 32));
        port.queued += per_block - 1;
        CHECK_FALSE(port.flight_block(ethernet_payload));
        ++port.queued;
        CHECK(static_cast<bool>(port.flight_block(ethernet_payload)) == (limit == 32));
    }
}

TEST_CASE("native QUIC leaves the burst reserve idle for small queues and low memory ports")
{
    using namespace quic::detail;
    for (const auto limit : {8U, 32U})
    {
        local_port output(limit);
        auto first = output.acquire_slice(65536);
        auto second = output.acquire_slice(65536);
        REQUIRE(first.slab);
        REQUIRE(second.slab);
        CHECK_FALSE(output.acquire_slice(ethernet_payload).slab);
        fill_packets(output.packets, 128);
        CHECK(static_cast<bool>(output.acquire_slice(ethernet_payload).slab) == (limit == 32));
    }
}

TEST_CASE("native QUIC packs a short tail after the last datagram without reopening the previous block")
{
    using namespace quic::detail;
    local_port output;
    auto first = output.acquire_slice(65000);
    REQUIRE(first.slab);
    first.bytes.back() = std::byte{0x17};
    auto next = output.acquire_slice(1400);
    REQUIRE(next.slab);
    REQUIRE(next.slab != first.slab);
    attach_slice(output.packets.emplace_back(), next);
    const auto tail = output.acquire_slice(128);
    REQUIRE(tail.slab == next.slab);
    CHECK(tail.bytes.data() == next.bytes.data() + next.bytes.size());
    CHECK(first.bytes.back() == std::byte{0x17});
    CHECK_FALSE(output.acquire_slice(65536).slab);
    // A full tail can still fall back to the earlier block.
    auto rest = output.acquire_slice(65536 - 1400 - 128);
    REQUIRE(rest.slab == next.slab);
    CHECK(output.acquire_slice(128).slab == first.slab);
}

TEST_CASE("native QUIC bounds per-worker send storage across suspended writes")
{
    using namespace quic::detail;
    local_port output;
    auto first = output.acquire_slice(65536);
    auto second = output.acquire_slice(65536);
    REQUIRE(first.slab);
    REQUIRE(second.slab);
    CHECK_FALSE(output.acquire_slice(1).slab);
    first.bytes.front() = std::byte{0xfd};
    const auto* released = second.slab.get();
    second = {};
    auto next = output.acquire_slice(1400);
    CHECK(next.slab.get() == released);
    CHECK(first.bytes.front() == std::byte{0xfd});
}

TEST_CASE("stalled native QUIC sockets leave send storage for an active writer")
{
    using namespace quic::detail;
    local_port left, right, active;
    auto pin_left = left.acquire_slice(32);
    auto pin_right = right.acquire_slice(32);
    REQUIRE(pin_left.slab);
    REQUIRE(pin_right.slab);
    CHECK(pin_left.slab != pin_right.slab);
    for (int flight = 0; flight < 4; ++flight)
    {
        auto first = active.acquire_slice(65536);
        auto second = active.acquire_slice(65536);
        REQUIRE(first.slab);
        REQUIRE(second.slab);
        local_port overflow;
        CHECK_FALSE(overflow.acquire_slice(1).slab);
    }
}

TEST_CASE("QUIC window controllers pace at the measured submillisecond RTT")
{
    const auto check = [](auto controller)
    {
        quic::cc::sample sample{};
        sample.rtt = 250us;
        controller.on_ack(sample);
        CHECK(controller.pacing_rate() == controller.congestion_window() * 5000);
    };
    check(quic::cc::new_reno{});
    check(quic::cc::cubic{});
}

TEST_CASE("native pacing bounds idle credit and charges each packet")
{
    using namespace quic::detail;
    const stamp now{1s};
    constexpr std::uint64_t rate = 120'000'000;
    auto next = now - 1ms;
    for (int i = 0; i < 10; ++i)
    {
        REQUIRE(next <= now);
        next = pace_packet(next, now, base_mtu, rate).next_send;
    }
    CHECK(next == now + 10us);
    CHECK(pace_packet(next, now + 10us, base_mtu, rate).next_send == now + 20us);
    CHECK(pace_packet(now, now, base_mtu, 20 * rate).next_send == now + 500ns);
    CHECK(pace_packet(now, now, base_mtu, 600'000'000'001).next_send == now + 2ns);
}

TEST_CASE("sub-nanosecond QUIC pacing preserves earned credit and charges every packet")
{
    using namespace quic::detail;
    const stamp now{1s};
    constexpr auto rate = std::numeric_limits<std::uint64_t>::max();
    constexpr auto burst = 64 * ethernet_payload;
    auto next = now - 1ms;
    for (unsigned i = 0; i < 64; ++i)
    {
        REQUIRE(next <= now);
        next = pace_packet(next, now, ethernet_payload, rate, burst).next_send;
    }
    CHECK(next == now + 1ns);
    CHECK(pace_packet(now, now, ethernet_payload, rate, burst).next_send == now + 1ns);
    CHECK(pace_packet(now + 2ns, now, ethernet_payload, rate, burst).next_send == now + 3ns);
    CHECK(pace_packet(now - 1ms, now, burst + 1, rate, burst).next_send == now + 1ns);
}

TEST_CASE("QUIC pacing reuses only equal charges and respects updated credit during a flush")
{
    using namespace quic::detail;
    constexpr stamp now{1s};
    pacing_turn turn{.time = now};
    auto next = now - 1ms;
    const auto check = [&](std::size_t length, std::uint64_t rate, std::size_t burst)
    {
        const auto direct = pace_packet(next, now, length, rate, burst);
        const auto cached = turn.pace(next, length, rate, burst);
        CHECK(cached.next_send == direct.next_send);
        CHECK(cached.charge == direct.charge);
        next = cached.next_send;
    };
    constexpr std::uint64_t rate = 123'456'789;
    for (unsigned i = 0; i < 64; ++i)
    {
        check(ethernet_payload, rate, 16 * ethernet_payload);
    }
    next = now - 1ms;
    check(ethernet_payload, rate, 16 * ethernet_payload);
    check(ethernet_payload, rate, pacing_burst);
    check(ethernet_payload, 2 * rate, pacing_burst);
    check(232, 2 * rate, pacing_burst);
    check(232, std::numeric_limits<std::uint64_t>::max(), pacing_burst);
    check(232, std::numeric_limits<std::uint64_t>::max(), pacing_burst);
}

TEST_CASE("QUIC batching preserves the refundable packet charge across the idle credit rate cap")
{
    using namespace quic::detail;
    const stamp now{1s};
    constexpr auto fastest = std::numeric_limits<std::uint64_t>::max();
    for (const auto size : std::array<std::size_t, 4>{1, base_mtu, ethernet_payload, 65507})
    {
        const std::uint64_t cap = std::max(size, base_mtu) * nanos_per_second;
        const auto bytes = pacing_burst - std::min(size, pacing_burst);
        for (const auto rate : std::array<std::uint64_t, 5>{1, cap - 1, cap, cap + 1, fastest})
        {
            const auto charge = pacing_interval(size, rate);
            const auto credit = std::chrono::nanoseconds(bytes * nanos_per_second / std::min(rate, cap));
            for (const auto next : {now - 1ms, now, now + 2ns})
            {
                const auto timing = pace_packet(next, now, size, rate);
                CHECK(timing.charge == charge);
                CHECK(timing.next_send - timing.charge == std::max(next, now - credit));
            }
        }
    }
}

struct paced_test_policies : quic::default_policies
{
    using packet_io = quic::io::injected;
    using congestion_control = fixed_rate;
};

struct paced_test_writer
{
    explicit paced_test_writer(pace::io_context& io)
        : gate(io)
    {
    }

    pace::detail::reactor_signal gate;
    std::vector<std::size_t> sent;
    bool blocked{}, entered{}, reject{}, cancel{}, reject_all{};
    std::optional<std::errc> fail_with;

    pace::task<std::size_t> send(std::size_t size)
    {
        entered = true;
        while (blocked)
        {
            co_await gate.wait();
        }
        if (std::exchange(cancel, false))
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (reject_all || std::exchange(reject, false))
        {
            throw std::system_error(std::make_error_code(std::errc::message_size));
        }
        if (fail_with)
        {
            throw std::system_error(std::make_error_code(*fail_with));
        }
        sent.push_back(size);
        co_return size;
    }
};

struct paced_test_connection
{
    using kind = quic::wire::kind;
    std::shared_ptr<paced_test_writer> writer;
    std::shared_ptr<quic::detail::engine> owner;
    std::shared_ptr<quic::detail::connection_state> state;

    explicit paced_test_connection(pace::io_context& io, quic::detail::role mode = quic::detail::role::client)
        : paced_test_connection(io, {}, mode)
    {
    }

    paced_test_connection(
        pace::io_context& io,
        std::optional<quic::io::injected> adapter,
        quic::detail::role mode = quic::detail::role::client
    )
        : writer(std::make_shared<paced_test_writer>(io))
    {
        using namespace quic::detail;
        auto config = std::make_shared<configuration>(pace::tls::config{}, mode);
        auto factory = quic::detail::engine_access::factory<paced_test_policies>(
            [] { return quic::cid::random{}; },
            adapter ? std::move(*adapter) : quic::io::injected{
                {"127.0.0.1", 25001},
                [output = writer](auto bytes, auto, auto) { return output->send(bytes.size()); },
                false,
                true
            }
        );
        owner = std::make_shared<engine>(io, pace::udp::endpoint{"127.0.0.1", 25001}, config, std::move(factory));
        state = std::make_shared<connection_io>(owner);
        state->peer = {"127.0.0.1", 25002};
        state->destination.assign(8, std::byte{0x11});
        state->version = state->chosen = quic::wire::v1;
        state->connected = state->address_valid = state->peer_validated = true;
        for (const auto level : {kind::initial, kind::handshake, kind::application})
        {
            state->key(level).tx.emplace(
                quic::wire::protection::initial(
                    state->version,
                    state->destination,
                    false,
                    pace::crypto::direction::encrypt
                )
            );
        }
        state->pmtu.current = 1472;
        controller().rate = 1'429'000'000;
    }

    ~paced_test_connection()
    {
        writer->blocked = false;
        writer->gate.notify();
        owner->close();
    }

    quic::detail::multipath_route& add_path(const quic::detail::port_ref& socket)
    {
        auto& path = state->paths[1];
        path.controller = owner->policies.path();
        path.validation.socket = socket;
        path.validation.validated = true;
        path.validation.peer = state->peer;
        path.peer_ids[0].id = state->destination;
        path.recovery.pmtu.state = quic::detail::mtu_discovery::phase::complete;
        return path;
    }

    fixed_rate& controller()
    {
        return *static_cast<fixed_rate*>(state->path.controller);
    }

    quic::detail::item pending(kind level, std::size_t size, std::uint8_t type = 1)
    {
        auto data = quic::detail::item::make();
        data->data.resize(size);
        data->data.front() = std::byte{type};
        state->space(level).pending.push_back(data);
        return data;
    }

    bool enqueue_raw(std::size_t size)
    {
        return owner->send(state->peer, quic::wire::buffer(size));
    }
};

TEST_CASE("paced QUIC caps the bytes built during a flush and behind a stalled writer")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            test.writer->blocked = true;
            for (unsigned i = 0; i < 18; ++i)
            {
                test.pending(kind::application, 1400);
            }
            c.flush<false>();
            constexpr auto packet_size = 1400 + 29;
            CHECK(c.flight == 8 * packet_size);
            REQUIRE(s.pending.size() == 10);
            while (!test.writer->entered)
            {
                co_await io.yield();
            }
            // The active write has left the deque. A later flush has fresh time credit.
            CHECK(test.owner->port->packets.size() == 7);
            c.next_send = {};
            c.flush<false>();
            CHECK(s.pending.size() == 10);
            CHECK(c.flight == 8 * packet_size);
            CHECK(test.writer->sent.empty());
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (!s.pending.empty() || test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK(test.writer->sent.size() == 18);
        }
    );
}

TEST_CASE("QUIC preserves the packet destination when an ECN callback queues another datagram")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& port = *test.owner->port;
    port.writing = true;
    c.ecn = quic::ecn_state::capable;
    const pace::udp::endpoint peer{"fe80:abcd:1234:5678::2", 443, pace::address_family::ipv6, 17};
    c.peer = peer;
    c.local_source.local_address = "fe80:abcd:1234:5678::1";
    c.local_source.interface_index = 17;
    c.local_source.original_destination = peer;
    const auto policy = port.policy;
    const auto marks = port.marks_ecn;
    port.policy = std::shared_ptr<void>(policy, &test);
    port.marks_ecn = [](void* value)
    {
        auto& sender = *static_cast<paced_test_connection*>(value);
        sender.state->peer = {"127.0.0.1", 25003};
        return sender.enqueue_raw(32);
    };
    test.pending(kind::application, 1400);
    c.flush<false>();
    port.policy = policy;
    port.marks_ecn = marks;
    c.local_source = {};
    REQUIRE(port.packets.size() == 2);
    const auto& nested = port.packets.front();
    CHECK(nested.route->peer.port == 25003);
    CHECK_FALSE(nested.route->source);
    CHECK_FALSE(nested.quic);
    const auto& packet = port.packets.back();
    CHECK(same_endpoint(packet.route->peer, peer));
    CHECK(packet.route->peer.family == pace::address_family::ipv6);
    CHECK(packet.ect0);
    if (!packet.route->source || !packet.route->source->original_destination || !packet.quic)
    {
        FAIL("missing the original source, destination or queued packet metadata after nested admission");
        return;
    }
    CHECK(packet.route->source->local_address == "fe80:abcd:1234:5678::1");
    CHECK(packet.route->source->interface_index == 17);
    CHECK(same_endpoint(*packet.route->source->original_destination, peer));
    CHECK(packet.quic->route_id == c.active_route_id);
    CHECK(packet.quic->generation == c.send_generation);
    CHECK(packet.route->connection.lock() == test.state);
    ++c.active_route_id;
    CHECK_FALSE(test.owner->live(port.packets.back(), port));
}

TEST_CASE("QUIC recovery accounts for injected packets wider than a UDP length field")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& space = c.space(kind::application);
    auto& port = *test.owner->port;
    port.batched = port.writing = true;
    c.queued = true;
    c.delivered = test.controller().window = stream_window;
    const auto before = c.delivered;
    pacing_turn turn{.time = c.now()};
    for (const auto bytes : {70000U, 1200U})
    {
        auto frame = item::make();
        frame->data.assign(bytes, std::byte{1});
        REQUIRE(c.send_packet<false>(kind::application, frame->data, frame, nullptr, {}, packet_probe::none, &turn));
    }
    REQUIRE(port.packets.size() == 2);
    const auto large = port.packets.front().payload().size();
    const auto small = port.packets.back().payload().size();
    REQUIRE(large > 65535);
    REQUIRE(space.sent.size() == 2);
    CHECK(space.sent.begin()->second.size == large);
    CHECK(c.flight == large + small);
    REQUIRE(port.complete_application_prefix(2) == 2);
    CHECK(port.jumbo_slots == 0);
    CHECK(c.queued_bytes == 0);
    c.ack<false>(kind::application, wire::ack_frame{.ranges = {{1, 1}}}, true);
    CHECK(c.flight == large);
    c.ack<false>(kind::application, wire::ack_frame{.ranges = {{0, 0}}}, true);
    CHECK(c.flight == 0);
    CHECK(c.delivered == before + large + small);
    CHECK(space.sent.empty());
}

TEST_CASE("native QUIC shares transient blocks across deep STREAM runs only until the queued packets leave")
{
    using namespace quic::detail;
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::balanced);
    auto exercise = [&io]() -> pace::task<void>
    {
        paced_test_connection test(io);
        auto& c = *test.state;
        auto& port = *test.owner->port;
        auto& packets = port.packets;
        port.batched = port.writing = true;
        c.confirmed = c.queued = true;
        c.pmtu.state = mtu_discovery::phase::complete;
        c.delivered = test.controller().window = stream_window;
        c.remote.max_bidi = 4;
        c.remote.max_data = c.remote.bidi_remote = stream_window;

        // Occupy the two ordinary blocks and the eight pooled burst blocks.
        constexpr auto per_block = sizeof(send_slab::data) / ethernet_payload;
        constexpr auto prefix = 10 * per_block;
        for (std::size_t i = 0; i < prefix; ++i)
        {
            auto slice = port.acquire_slice(ethernet_payload);
            REQUIRE(slice.slab);
            attach_slice(packets.emplace_back(), std::move(slice));
            ++port.queued;
        }
        REQUIRE_FALSE(port.acquire_slice(ethernet_payload).slab);
        const auto body = std::make_shared<const std::string>(32768, 's');
        std::array<stream_state, 4> states;
        for (auto& state : states)
        {
            state.owner = test.state;
            state.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(state.data);
            REQUIRE(write_stream(state, {}, pace::as_bytes(*body), true, &body) == body->size());
        }
        c.flush<false>();
        REQUIRE(packets.size() >= prefix + 4);
        const std::weak_ptr<send_slab> first = packets[prefix].route->slab;
        REQUIRE_FALSE(first.expired());
        CHECK(packets[prefix].region.size() >= base_mtu);
        CHECK(packets[prefix].region.data() + packets[prefix].region.size() == packets[prefix + 1].region.data());
        for (std::size_t i = 0; i < prefix; ++i)
        {
            packets.pop_front();
            ++port.finished;
        }

        port.protect_front();
        auto reader = wire::protection::initial(c.version, c.destination, false, pace::crypto::direction::decrypt);
        for (std::size_t i = 0; i < packets.size(); ++i)
        {
            REQUIRE_FALSE(packets[i].number_offset);
            REQUIRE(reader.open(packets[i].payload(), 1 + c.destination.size(), i));
        }
        REQUIRE(port.complete_application_prefix(2) == 2);
        CHECK_FALSE(first.expired());
        const auto rest = packets.size();
        REQUIRE(port.complete_application_prefix(rest) == rest);
        CHECK(first.expired());
        CHECK(c.queued_bytes == 0);
        io.stop();
        co_return;
    };
    io.spawn(exercise());
    io.run();
}

TEST_CASE("a paced QUIC turn reuses only remaining bytes in its own writer's pinned block")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& port = *test.owner->port;
    port.batched = port.writing = true;
    c.delivered = test.controller().window = stream_window;
    // A transient block is outside the worker cache. Only the turn still
    // refers to it after a writer drained the previous datagrams.
    const auto block = std::make_shared<send_slab>();
    block->writer = &port;
    block->used = 512;
    local_port other;
    bool reuse = true;
    SUBCASE("the owner has room")
    {
    }
    SUBCASE("another writer owns the block")
    {
        block->writer = &other;
        reuse = false;
    }
    SUBCASE("the previous packet filled the block")
    {
        block->used = block->data.size();
        reuse = false;
    }
    const auto used = block->used;
    block->data[used - 1] = std::byte{0x42};
    pacing_turn turn{.time = c.now()};
    turn.route = route_pin::make(c.peer, nullptr, c.weak_from_this(), block);
    auto frame = item::make();
    frame->data.assign(1200, std::byte{1});
    REQUIRE(c.send_packet<false>(kind::application, frame->data, frame, nullptr, {}, packet_probe::none, &turn));
    REQUIRE(port.packets.size() == 1);
    const auto& packet = port.packets.front();
    REQUIRE(packet.route->header_key);
    CHECK((packet.route->slab == block) == reuse);
    CHECK(block->used == used + (reuse ? packet.payload().size() : 0));
    CHECK(block->data[used - 1] == std::byte{0x42});
    if (reuse)
    {
        CHECK(packet.payload().data() == block->data.data() + used);
    }
}

TEST_CASE("a paced QUIC run pins exactly its slab and header context across partial submissions")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& port = *test.owner->port;
    port.batched = port.writing = true;
    c.delivered = test.controller().window = stream_window;
    auto& tx = c.key(kind::application).tx;
    const auto cid = c.destination;
    auto other = cid;
    other.front() ^= std::byte{0x10};
    constexpr auto transition = 7U;
    constexpr auto rollover = sizeof(send_slab::data) / (1400 + 29);
    {
        pacing_turn turn{.time = c.now()};
        for (unsigned i = 0; i < 64; ++i)
        {
            if (i == transition)
            {
                tx.emplace(wire::protection::initial(c.version, other, false, pace::crypto::direction::encrypt));
            }
            auto frame = item::make();
            frame->data.assign(1400, static_cast<std::byte>(i));
            REQUIRE(
                c.send_packet<false>(kind::application, frame->data, frame, nullptr, {}, packet_probe::none, &turn)
            );
        }
    }
    tx.reset();
    auto& queue = port.packets;
    REQUIRE(queue.size() == 64);
    REQUIRE(queue.front().route->slab);
    REQUIRE(queue[rollover].route->slab);
    CHECK(queue.front().route == queue[transition - 1].route);
    CHECK(queue[transition - 1].route->slab == queue[transition].route->slab);
    CHECK(queue[transition - 1].route->header_key != queue[transition].route->header_key);
    CHECK(queue[transition].route == queue[rollover - 1].route);
    CHECK(queue[rollover - 1].route->slab != queue[rollover].route->slab);
    CHECK(queue[rollover - 1].route->header_key == queue[rollover].route->header_key);
    CHECK(queue[rollover].route == queue.back().route);
    REQUIRE(queue.front().route->header_key);
    auto first = std::weak_ptr(queue.front().route->header_key);
    port.protect_front();
    CHECK_FALSE(queue[transition - 1].number_offset);
    CHECK(queue[transition].number_offset);
    REQUIRE(port.complete_application_prefix(transition - 1) == transition - 1);
    CHECK_FALSE(first.expired());
    port.protect_front(1);
    auto old_reader = wire::protection::initial(c.version, cid, false, pace::crypto::direction::decrypt);
    auto new_reader = wire::protection::initial(c.version, other, false, pace::crypto::direction::decrypt);
    for (std::size_t i = 0; i < queue.size(); ++i)
    {
        const auto number = transition - 1 + i;
        auto& reader = i ? new_reader : old_reader;
        REQUIRE_FALSE(queue[i].number_offset);
        auto plain = reader.open(queue[i].payload(), 1 + cid.size(), number);
        REQUIRE((plain && plain->payload == buffer(1400, static_cast<std::byte>(number))));
    }
    REQUIRE(port.complete_application_prefix(queue.size()) == 64 - transition + 1);
    CHECK(first.expired());
    CHECK(queue.empty());
    CHECK(c.queued_bytes == 0);
}

TEST_CASE("QUIC shares immutable routes only until a paced packet changes destination or source")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& port = *test.owner->port;
    port.writing = true;
    c.ecn = quic::ecn_state::capable;
    c.local_source.local_address = "127.0.0.1";
    const auto peer = c.peer;

    struct change
    {
        connection_state& sender;
        int calls{};
    } update{c};

    const auto policy = port.policy;
    const auto marks = port.marks_ecn;
    port.policy = std::shared_ptr<void>(policy, &update);
    port.marks_ecn = [](void* value)
    {
        auto& state = *static_cast<change*>(value);
        if (++state.calls == 2)
        {
            ++state.sender.peer.port;
        }
        if (state.calls == 3)
        {
            state.sender.local_source.interface_index = 7;
        }
        return true;
    };
    for (int i = 0; i < 5; ++i)
    {
        test.pending(kind::application, 1400);
    }
    c.flush<false>();
    port.policy = policy;
    port.marks_ecn = marks;
    REQUIRE(port.packets.size() == 5);
    auto& queue = port.packets;
    CHECK(queue[0].route == queue[1].route);
    CHECK(queue[1].route != queue[2].route);
    CHECK(queue[2].route != queue[3].route);
    CHECK(queue[3].route == queue[4].route);
    CHECK(queue[1].route->peer.port == peer.port);
    CHECK(queue[2].route->peer.port == peer.port + 1);
    const auto& before = queue[2].route->source;
    const auto& after = queue[4].route->source;
    if (!before || !after)
    {
        FAIL("missing the source snapshot");
        return;
    }
    CHECK(before->interface_index == 0);
    CHECK(after->interface_index == 7);
    auto route = queue.front().route;
    CHECK(route.use_count() == 3);
    queue.pop_front();
    CHECK(route.use_count() == 2);
    queue.pop_front();
    CHECK(route.use_count() == 1);
    CHECK(route->peer.port == peer.port);
}

TEST_CASE("native QUIC retains a queued slice and its route after an ordinary datagram leaves")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& output = *test.owner->port;
    output.writing = true;
    REQUIRE(test.enqueue_raw(300));
    auto slice = output.acquire_slice(1200);
    REQUIRE(slice.slab);
    const auto* start = slice.bytes.data();
    slice.bytes.front() = std::byte{0x73};
    pace::udp::packet_info source{.local_address = "2001:db8:abcd:1234::1", .interface_index = 17};
    const pace::udp::endpoint peer{"2001:db8:abcd:1234::2", 443, pace::address_family::ipv6};
    std::optional<queued_packet> metadata{queued_packet{.level = kind::application, .number = 73}};
    REQUIRE(
        test.owner
            ->send(peer, {}, nullptr, true, false, test.state, 5, &source, true, metadata, nullptr, std::move(slice))
    );
    source.local_address.clear();
    metadata.reset();
    REQUIRE(output.packets.size() == 2);
    CHECK_FALSE(output.packets.front().route->source);
    CHECK(output.packets.front().payload().size() == 300);
    output.packets.pop_front();
    const auto& next = output.packets.front();
    if (!next.route->source || !next.quic)
    {
        FAIL("missing route or packet metadata after dequeuing the preceding datagram");
        return;
    }
    CHECK(next.route->source->local_address == "2001:db8:abcd:1234::1");
    CHECK(next.route->source->interface_index == 17);
    CHECK(next.route->peer.address == peer.address);
    CHECK(next.route->connection.lock() == test.state);
    CHECK(next.path_id == 5);
    CHECK(next.quic->number == 73);
    CHECK(next.candidate_path);
    CHECK_FALSE(next.ect0);
    CHECK(next.path_mtu_limited);
    CHECK(next.payload().data() == start);
    REQUIRE(next.payload().size() == 1200);
    CHECK(next.payload().front() == std::byte{0x73});
}

TEST_CASE("QUIC packet pages publish only fully constructed datagrams")
{
    using namespace quic::detail;

    struct rejected
    {
        // Fail during aggregate initialization, after the route is constructed.
        // NOLINTNEXTLINE(misc-explicit-constructor)
        operator buffer() const
        {
            throw std::runtime_error("packet construction failed");
        }
    };

    packet_queue queue;
    std::uint32_t first = 0;
    for (std::uint32_t i = 0; i < 35; ++i)
    {
        if (i == 5)
        {
            queue.consume_front(3, [](outgoing_packet&) noexcept { return true; });
            first = 3;
        }
        auto route = route_pin::make(
            pace::udp::endpoint{},
            nullptr,
            std::weak_ptr<connection_state>{},
            std::make_shared<send_slab>()
        );
        const std::weak_ptr<send_slab> slab = route->slab;
        CHECK_THROWS_AS(queue.emplace_back(std::move(route), rejected{}), std::runtime_error);
        CHECK(slab.expired());
        REQUIRE(queue.size() == i - first);
        queue.emplace_back().path_id = i;
        CHECK(queue.front().path_id == first);
        CHECK(queue.back().path_id == i);
    }
    while (!queue.empty())
    {
        CHECK(queue.front().path_id == first);
        ++first;
        queue.pop_front();
    }
    CHECK(first == 35);
}

TEST_CASE("native QUIC grouped packet slots survive partial drains and release each slab on time")
{
    using namespace quic::detail;
    packet_queue queue;
    fill_packets(queue, 21);
    for (unsigned i = 0; i < 15; ++i)
    {
        queue.pop_front();
    }
    auto* first = &queue.front();
    attach_slice(*first, {std::make_shared<send_slab>(), {}});
    const std::weak_ptr<send_slab> held = first->route->slab;
    for (std::uint32_t id = 6; id < local_port::limit; ++id)
    {
        queue.emplace_back().path_id = id;
    }
    CHECK(&queue.front() == first);
    CHECK_FALSE(held.expired());
    queue.pop_front();
    CHECK(held.expired());
    CHECK(queue.back().path_id == local_port::limit - 1);
    CHECK(std::as_const(queue)[17].path_id == 18);
    for (std::size_t index = 1; !queue.empty(); ++index)
    {
        if (index >= 6)
        {
            REQUIRE(queue.front().path_id == index);
        }
        queue.pop_front();
    }
    CHECK(queue.emplace_back().path_id == 0);
    queue.pop_front();
    queue.emplace_back().path_id = 42;
    CHECK(queue.front().path_id == 42);
    queue.clear();
    CHECK(queue.empty());
}

TEST_CASE("queued QUIC routes keep the last slice alive across copies, moves and replacement")
{
    using namespace quic::detail;
    outgoing_packet packet;
    attach_slice(packet, {std::make_shared<send_slab>(), {}});
    auto& route = packet.route;
    const std::weak_ptr<send_slab> held = route->slab;
    auto copy = route;
    auto moved = std::move(copy);
    CHECK(route == moved);
    CHECK(moved.use_count() == 2);
    route = moved;
    CHECK(moved.use_count() == 2);
    attach_slice(packet, {});
    CHECK(moved.use_count() == 1);
    CHECK_FALSE(held.expired());
    copy = std::move(moved);
    CHECK(copy.use_count() == 1);
    copy = {};
    CHECK(held.expired());
    CHECK(route.use_count() == 1);
}

TEST_CASE("a QUIC port releases complete and partial pages only through the accepted prefix")
{
    using namespace quic::detail;
    packet_queue queue;
    std::array<std::weak_ptr<send_slab>, 27> owners;
    for (std::size_t i = 0; i < owners.size(); ++i)
    {
        auto& packet = queue.emplace_back();
        packet.path_id = static_cast<std::uint32_t>(i);
        attach_slice(packet, {std::make_shared<send_slab>(), {}});
        owners[i] = packet.route->slab;
    }
    queue.pop_front();
    auto* next = &queue[18];
    std::size_t index = 1;
    queue.consume_front(
        24,
        [&](outgoing_packet& packet) noexcept
        {
            if (packet.path_id != index || index == 19)
            {
                return false;
            }
            ++index;
            return true;
        }
    );
    REQUIRE(queue.size() == 8);
    CHECK(&queue.front() == next);
    for (std::size_t i = 0; i < owners.size(); ++i)
    {
        CHECK(owners[i].expired() == (i < 19));
    }
    queue.consume_front(5, [](outgoing_packet&) noexcept { return true; });
    REQUIRE(queue.size() == 3);
    CHECK(queue.front().path_id == 24);
    queue.consume_front(8, [](outgoing_packet&) noexcept { return true; });
    CHECK(queue.empty());
    CHECK(owners.back().expired());
    CHECK(queue.emplace_back().path_id == 0);
}

TEST_CASE("native QUIC batches only borrow a live owner and recheck each packet")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& port = *test.owner->port;
    for (unsigned i = 0; i < 4; ++i)
    {
        test.pending(kind::application, 1400);
    }
    test.state->flush<false>();
    REQUIRE(port.packets.size() == 4);
    std::shared_ptr<connection_state> current;
    REQUIRE(test.owner->live(port.packets[0], port, current));
    REQUIRE(current == test.state);
    CHECK(test.owner->live(port.packets[1], port, current));
    if (auto& metadata = port.packets[2].quic)
    {
        ++metadata->generation;
    }
    else
    {
        FAIL("missing queued QUIC metadata");
    }
    CHECK_FALSE(test.owner->live(port.packets[2], port, current));
    test.state->pmtu.current = 1200;
    CHECK_FALSE(test.owner->live(port.packets[3], port, current));

    auto other = std::make_shared<connection_io>(test.owner);
    auto& next = port.packets[1];
    next.route = route_pin::make(next.route->peer, nullptr, other);
    next.quic.reset();
    next.path_mtu_limited = false;
    REQUIRE(test.owner->live(next, port, current));
    CHECK(current == other);
    other.reset();
    next.quic.emplace();
    CHECK_FALSE(test.owner->live(next, port, current));
    CHECK(next.route->connection.expired());
    CHECK_FALSE(current);
    next.quic.reset();
    CHECK(test.owner->live(next, port, current));
}

TEST_CASE("native QUIC stops borrowing queued packets when a retiring owner's trace closes the endpoint")
{
    using namespace quic::detail;
    bool closing{};
    pace::io_context io;
    paced_test_connection test(io);
    auto& port = *test.owner->port;
    test.owner->config->log_destination = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        {
            return [&](std::string_view)
            {
                if (closing)
                {
                    test.owner->close();
                }
            };
        }
    );
    std::shared_ptr<connection_state> current = std::make_shared<connection_io>(test.owner);
    current->log = qlog_trace::start(*current);
    REQUIRE(current->log);
    auto& next = port.packets.emplace_back();
    next.route = route_pin::make(test.state->peer, nullptr, test.state);
    REQUIRE(test.owner->open);
    closing = true;
    CHECK_FALSE(test.owner->live(next, port, current));
    CHECK_FALSE(test.owner->open);
    CHECK_FALSE(current);
    CHECK(port.packets.empty());
}

TEST_CASE("native QUIC stops preparing the batch if a congestion callback closes the endpoint")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    test.pending(kind::application, 100);
    c.flush<false>();
    auto& port = *test.owner->port;
    REQUIRE(port.packets.size() == 1);
    auto* controller = c.path.controller;
    const auto window = c.path.window;
    c.path.controller = test.owner.get();
    c.path.window = [](void* context)
    {
        static_cast<engine*>(context)->close();
        return std::numeric_limits<std::uint64_t>::max();
    };
    const auto valid = test.owner->live(port.packets.front(), port);
    c.path.controller = controller;
    c.path.window = window;
    CHECK_FALSE(valid);
    CHECK_FALSE(test.owner->open);
    CHECK(port.packets.empty());
}

TEST_CASE("native QUIC completes only the accepted submitted prefix for one connection")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& space = c.application_space(0);
    auto& output = *test.owner->port;
    for (unsigned i = 0; i < 6; ++i)
    {
        test.pending(kind::application, 1400);
    }
    c.flush<false>();
    REQUIRE(output.packets.size() == 6);
    const auto bytes = c.queued_bytes;
    const auto size = output.packets.front().quic->size;
    space.largest_ack = 2;
    c.batch_blocked = true;
    REQUIRE(output.complete_application_prefix(3) == 3);
    CHECK(output.finished == 3);
    CHECK(space.awaiting_send == std::vector<std::uint64_t>{3, 4, 5});
    CHECK(c.queued_bytes == bytes - 3 * size);
    CHECK_FALSE(c.batch_blocked);
    CHECK(space.loss_at != never);
    output.packets[1].quic->purpose = packet_probe::pto;
    CHECK(output.complete_application_prefix(3) == 0);
    CHECK(output.packets.size() == 3);
    CHECK(space.awaiting_send.size() == 3);
}

TEST_CASE("native QUIC retires only matching accepted slots across transmit pages")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& awaiting = c.application_space(0).awaiting_send;
    auto& output = *test.owner->port;
    for (unsigned i = 0; i < 37; ++i)
    {
        auto& slot = output.packets.emplace_back();
        slot.route = route_pin::make(test.state->peer, nullptr, test.state);
        auto& q = slot.quic.emplace();
        q.level = kind::application;
        q.generation = c.send_generation;
        q.paced = true;
        q.datagram = i % 2 == 0;
        q.purpose = i == 27 ? packet_probe::pto : packet_probe::none;
        q.number = i;
        q.size = 1400;
        awaiting.push_back(i);
        c.queued_bytes += q.size;
        ++output.queued;
    }
    output.packets[16].data.resize(40);
    auto* probe = &output.packets[27];
    c.stalled_since = stamp{};
    CHECK(output.complete_application_prefix(34) == 0);
    CHECK(output.packets.size() == 37);
    CHECK(output.cached == 0);
    c.stalled_since = never;
    REQUIRE(output.complete_application_prefix(34) == 27);
    CHECK(output.cached == 1);
    CHECK(c.datagram_counts.sent == 14);
    REQUIRE(output.packets.size() == 10);
    REQUIRE(&output.packets.front() == probe);
    if (auto& metadata = probe->quic)
    {
        CHECK(metadata->number == 27);
        metadata->purpose = packet_probe::none;
    }
    else
    {
        FAIL("missing queued QUIC probe");
    }
    CHECK(awaiting.front() == 27);
    REQUIRE(output.complete_application_prefix(7) == 7);
    CHECK(output.finished == 34);
    CHECK(c.queued_bytes == 3 * 1400);
    CHECK(c.datagram_counts.sent == 17);
    CHECK(awaiting == std::vector<std::uint64_t>{34, 35, 36});
    REQUIRE(output.complete_application_prefix(3) == 3);
    CHECK(output.packets.empty());
    CHECK(awaiting.empty());
    CHECK(c.queued_bytes == 0);
    CHECK(c.datagram_counts.sent == 19);
}

TEST_CASE("a native QUIC STREAM run respects the first ACK opportunity and each packet's window")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& port = *test.owner->port;
            auto& packets = c.space(kind::application);
            port.writing = port.batched = true;
            c.queued = c.confirmed = true;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.srtt = 0us;
            c.delivered = stream_window;
            c.remote.max_bidi = 1;
            c.remote.max_data = c.remote.bidi_remote = stream_window;
            stream_state state;
            state.owner = test.state;
            state.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(state.data);
            const auto body = std::make_shared<const std::string>(20 * 1024, 'z');
            const auto prefix = pace::as_bytes("head");
            REQUIRE(write_stream(state, prefix, pace::as_bytes(*body), true, &body) == prefix.size() + body->size());
            REQUIRE(packets.pending.size() == stream_buffer::ready_limit);
            REQUIRE(packets.pending.front()->shared_payload);
            const auto original_id = c.destination;
            const auto third = packets.pending[2];
            bool wide = false;
            bool feedback = true;
            SUBCASE("an immutable slice starts with a temporary application prefix")
            {
                feedback = false;
            }
            SUBCASE("the longest destination ID still fits a queued full STREAM after rotation")
            {
                feedback = false;
                c.destination.assign(20, std::byte{0x43});
            }
            SUBCASE("an unbatched port writes the same full STREAM without deferring its header")
            {
                feedback = false;
                port.batched = false;
            }
            SUBCASE("a compact ACK follows the immutable frame in its first packet")
            {
            }
            SUBCASE("a wide ACK precedes the second STREAM even when both slots were full")
            {
                wide = true;
            }
            const auto full = c.pending_packet_size(kind::application, packets.pending.front());
            test.controller().window = full + c.send_mtu(0);
            const auto now = c.now();
            if (feedback)
            {
                REQUIRE(packets.remember(7, now, 0));
                packets.ack_at = now;
            }
            if (wide)
            {
                for (std::uint64_t i = 1; i < 10; ++i)
                {
                    REQUIRE(packets.remember(7 + i * 3, now, 0));
                }
            }
            c.flush<false>();
            CHECK(packets.ack_at == never);
            REQUIRE(packets.sent.size() == 2);
            REQUIRE_FALSE(packets.pending.empty());
            CHECK(packets.pending.front() == third);
            CHECK_FALSE(third->transmitted());
            REQUIRE(port.packets.size() == (wide ? 3 : 2));
            const auto ack_index = wide ? 1U : 0U;
            REQUIRE(port.packets[ack_index].quic);
            if (feedback)
            {
                CHECK(port.packets[ack_index].quic->ack_path == 0U);
            }
            else
            {
                CHECK_FALSE(port.packets.front().quic->ack_path.has_value());
            }
            CHECK(port.packets.back().payload().size() == full);
            CHECK(static_cast<bool>(port.packets.back().number_offset) == port.batched);
            CHECK(c.flight == port.packets.front().payload().size() + full);
            CHECK(c.flight <= test.controller().window);
            for (std::size_t i = 0; i < port.packets.size(); ++i)
            {
                if (port.packets[i].number_offset)
                {
                    port.protect_front(i);
                }
            }
            auto receiver = wire::protection::initial(c.version, original_id, false, pace::crypto::direction::decrypt);
            const auto decoded = receiver.open(port.packets.front().payload(), 1 + c.destination.size(), 0);
            REQUIRE(decoded);
            wire::reader frames{decoded->payload};
            const auto first = std::get<wire::stream_frame>(wire::read_frame(frames, kind::application));
            CHECK(first.stream_id == state.data->id);
            CHECK(first.offset == 0);
            CHECK_FALSE(first.fin);
            REQUIRE(first.data.size() > prefix.size());
            CHECK(std::ranges::equal(first.data.first(prefix.size()), prefix));
            CHECK(
                std::ranges::equal(
                    first.data.subspan(prefix.size()),
                    pace::as_bytes(*body).first(first.data.size() - prefix.size())
                )
            );
            if (feedback && !wide)
            {
                const auto ack = std::get<wire::ack_frame>(wire::read_frame(frames, kind::application));
                REQUIRE(ack.ranges.size() == 1);
                CHECK(ack.ranges.front().last == 7);
            }
            CHECK(frames.rest.empty());
            const auto& last = port.packets.back();
            REQUIRE(last.quic);
            CHECK(last.payload().size() <= c.send_mtu(0));
            const auto next = receiver.open(last.payload(), 1 + c.destination.size(), last.quic->number);
            REQUIRE(next);
            wire::reader rest{next->payload};
            const auto second = std::get<wire::stream_frame>(wire::read_frame(rest, kind::application));
            CHECK(second.stream_id == state.data->id);
            CHECK(second.offset == first.data.size());
            CHECK(second.offset + second.data.size() == third->offset);
            CHECK_FALSE(second.fin);
            CHECK(std::ranges::equal(second.data, packets.sent.at(last.quic->number).content->payload_tail()));
            CHECK(rest.rest.empty());
            co_return;
        }
    );
}

TEST_CASE("QUIC marks only the last full shared STREAM packet application limited across window stalls")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& port = *test.owner->port;
            auto& space = c.space(kind::application);
            port.batched = port.writing = true;
            c.confirmed = c.queued = true;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.remote.max_bidi = 1;
            c.remote.max_data = c.remote.bidi_remote = stream_window;
            stream_state out;
            out.owner = test.state;
            out.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(out.data);

            // Leave no short tail. The last packet still takes the full STREAM path.
            const auto room = c.send_mtu(0) - short_header_budget;
            std::size_t size = 0;
            for (unsigned i = 0; i < 5; ++i)
            {
                size += room - wire::stream_frame::header_size(out.data->id, size, room);
            }
            const auto body = std::make_shared<const std::string>(size, 's');
            REQUIRE(write_stream(out, {}, pace::as_bytes(*body), true, &body) == size);
            const auto before = space.pending;
            REQUIRE(before.size() == 5);
            const auto full = c.pending_packet_size(kind::application, before.front());
            test.controller().window = 2 * full;
            c.flush<false>();
            REQUIRE(space.sent.size() == 2);
            CHECK_FALSE(before[2]->transmitted());
            CHECK(out.data->ready_frames == 3);
            CHECK(c.flight == 2 * full);

            test.controller().window = 5 * full;
            c.flush<false>();
            REQUIRE(space.sent.size() == 5);
            for (std::size_t i = 0; i < before.size(); ++i)
            {
                const auto& sent = space.sent.at(i);
                CHECK(sent.content == before[i]);
                CHECK(sent.content->shared_payload);
                CHECK(sent.content->parts.empty());
                CHECK(sent.content->latest_packet == i);
                CHECK(sent.limited == (i + 1 == before.size()));
            }
            REQUIRE(port.complete_application_prefix(5) == 5);
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{2, 4}}}, true);
            REQUIRE(space.pending.size() == 2);
            CHECK(space.pending.front() == before.front());
            CHECK_FALSE(before.front()->scheduled);
            CHECK(c.buffered_send == before[0]->bytes + before[1]->bytes);

            // Loss returned the two shared frames without reopening their ready slots.
            // A smaller path now needs separate transmission records for the fragments.
            c.pmtu.current = base_mtu;
            c.flush<false>();
            const auto repairs = space.sent.size();
            REQUIRE(repairs > 2);
            for (const auto& [number, packet] : space.sent)
            {
                CHECK(packet.size <= base_mtu);
                CHECK(packet.content->latest_packet == number);
            }
            REQUIRE(port.complete_application_prefix(repairs) == repairs);
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{5, 4 + repairs}}}, true);
            CHECK(c.flight == 0);
            CHECK(c.buffered_send == 0);
            CHECK(out.data->acknowledged == size);
            CHECK(out.data->fin_acked);
            co_return;
        }
    );
}

TEST_CASE("QUIC schedules optional ACKs on a ready short tail without reordering STREAMs")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& port = *test.owner->port;
            port.writing = port.batched = true;
            port.segment_payload_limit = 65507;
            c.path = engine_access::factory<quic::default_policies>().path();
            c.queued = c.confirmed = true;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.remote.max_bidi = 1;
            c.remote.max_data = c.remote.bidi_remote = stream_window;
            stream_state state;
            state.owner = test.state;
            state.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(state.data);
            const auto body = std::make_shared<const std::string>(4000, 'a');
            REQUIRE(write_stream(state, {}, pace::as_bytes(*body), true, &body) == body->size());
            auto& space = c.space(kind::application);
            const auto count = space.pending.size();
            REQUIRE(count >= 3);
            REQUIRE(space.pending.back()->fin);
            const auto full = c.pending_packet_size(kind::application, space.pending.front());
            auto index = count - 1;
            const auto now = c.now();
            REQUIRE(space.remember(7, now, 0));
            space.ack_at = now + 25ms;
            SUBCASE("an ACK at its deadline still takes the first packet")
            {
                space.ack_at = now;
                index = 0;
            }
            SUBCASE("a non-segmented socket has no reason to wait")
            {
                port.segment_payload_limit = 0;
                index = 0;
            }
            SUBCASE("a tight congestion window keeps the ACK on the first packet")
            {
                c.flight = c.path.window(c.path.controller) - c.send_mtu(0);
                c.flush<false>();
                REQUIRE(port.packets.size() == 1);
                CHECK(space.sent.at(0).ack_through == 8);
                CHECK(space.pending.size() == count - 1);
                CHECK(space.ack_at == never);
                co_return;
            }
            SUBCASE("the final short packet carries the ACK in the same flush")
            {
            }
            c.flush<false>();
            REQUIRE(port.packets.size() == count);
            REQUIRE(space.pending.empty());
            CHECK(space.ack_at == never);
            std::size_t offset = 0;
            for (std::size_t i = 0; i < count; ++i)
            {
                const auto& packet = space.sent.at(i);
                CHECK(packet.ack_through == (i == index ? 8 : 0));
                CHECK(packet.content->offset == offset);
                offset += packet.content->bytes;
                if (index && i + 1 < count)
                {
                    CHECK(packet.size == full);
                }
            }
            CHECK(offset == body->size());
            co_return;
        }
    );
}

TEST_CASE("a lone QUIC bulk writer hands off one segment group and waits for accepted bytes")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket socket(io, {"127.0.0.1", 0});
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& port = *test.owner->port;
            attach_native(port, socket);
            port.writing = true;
            c.confirmed = c.queued = true;
            c.delivered = test.controller().window = stream_window;
            c.srtt = 0us;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.remote.max_bidi = 2;
            c.remote.max_data = connection_window;
            c.remote.bidi_remote = stream_window;
            bool first_window = false;
            SUBCASE("a window-limited transfer hands off its first group early")
            {
                first_window = true;
                c.remote.bidi_remote = 2 * stream_window;
            }
            const auto body =
                std::make_shared<const std::string>(first_window ? stream_window + 1 : std::size_t{160} * 1024, 'a');
            constexpr std::uint16_t limit = 65507;
            port.segment_payload_limit = limit;
            const auto open = [&](stream_state& out)
            {
                out.owner = test.state;
                out.data = c.new_stream(quic::stream_type::bidirectional);
                REQUIRE(out.data);
            };
            const auto fill = [&](stream_state& out)
            {
                REQUIRE(
                    write_stream(out, {}, pace::as_bytes(*body), true, &body) == std::min(body->size(), stream_window)
                );
            };
            stream_state first;
            stream_state second;
            open(first);
            open(second);
            bool timeout = false;
            bool ordinary = false;
            bool constrained = false;
            SUBCASE("a timeout resumes the same segmented writer")
            {
                timeout = true;
            }
            SUBCASE("a leading control stream shares the first datagram")
            {
                REQUIRE(write_stream(second, pace::as_bytes(*body).first(3), {}, false) == 3);
            }
            SUBCASE("a resumed stream has a copied prefix before immutable data")
            {
                REQUIRE(write_stream(first, pace::as_bytes(*body).first(138), {}, false) == 138);
            }
            SUBCASE("a port without segmentation keeps the ordinary budget")
            {
                port.segment_payload_limit = 0;
                ordinary = true;
            }
            SUBCASE("another bulk stream keeps the ordinary budget")
            {
                fill(second);
                ordinary = true;
            }
            SUBCASE("a smaller congestion window always wins")
            {
                constrained = true;
            }
            fill(first);
            auto& space = c.application_space(0);
            REQUIRE(space.pending.size() >= stream_buffer::ready_limit);
            const auto full = c.pending_packet_size(kind::application, space.pending.back());
            const auto cap = first_window ? limit / 2U : limit;
            const auto expected = constrained ? 12U : (ordinary ? pacing_batch_packets * c.pmtu.current : cap) / full;
            item transferred;
            if (constrained)
            {
                // A full STREAM stays in its original slot until admission.
                // Let a single packet through, then refill from the backlog.
                const auto first = space.pending.front();
                const auto second = space.pending[1];
                REQUIRE(first->scheduled);
                REQUIRE(first->encoded_size() == c.send_mtu(0) - short_header_budget);
                test.controller().window = full - 1;
                c.flush<false>();
                CHECK(port.packets.empty());
                CHECK(space.sent.empty());
                REQUIRE(space.pending.front() == first);
                CHECK(first->queued);
                CHECK_FALSE(first->transmitted());
                CHECK(c.queued_bytes == 0);

                test.controller().window = full;
                c.flush<false>();
                REQUIRE(port.packets.size() == 1);
                REQUIRE(space.sent.at(0).content == first);
                CHECK_FALSE(first->queued);
                CHECK_FALSE(first->scheduled);
                CHECK(first->transmitted());
                REQUIRE(space.pending.size() == stream_buffer::ready_limit);
                REQUIRE(space.pending.front() == second);
                CHECK(second->queued);
                transferred = second;
                test.controller().window = expected * full;
            }
            if (timeout)
            {
                c.timeout<false>();
            }
            else
            {
                c.flush<false>();
            }
            REQUIRE(port.packets.size() == expected);
            CHECK(c.queued_bytes == expected * full);
            CHECK(c.flight == c.queued_bytes);
            if (transferred)
            {
                CHECK(space.sent.at(1).content == transferred);
                CHECK_FALSE(transferred->queued);
            }
            if (first_window)
            {
                REQUIRE(c.batch_blocked);
                CHECK(first.write_capacity() == 0);
                REQUIRE(port.complete_application_prefix(expected) == expected);
                CHECK_FALSE(c.batch_blocked);
                CHECK(c.queued_bytes == 0);
                CHECK(first.write_capacity() == 0);
                c.flush<false>();
                CHECK(port.packets.size() == limit / full);
                CHECK(c.flight == (expected + limit / full) * full);
            }
            if (expected == limit / full)
            {
                REQUIRE(c.batch_blocked);
                REQUIRE(port.complete_application_prefix(16) == 16);
                CHECK_FALSE(c.batch_blocked);
                CHECK(c.queued_bytes == (expected - 16) * full);
                CHECK(c.flight == expected * full);
                c.flush<false>();
                CHECK(port.packets.size() == expected);
                CHECK(c.queued_bytes == expected * full);
                CHECK(c.flight == (expected + 16) * full);
                REQUIRE(space.awaiting_send.size() == expected);
                CHECK(space.awaiting_send.front() == 16);
            }
            co_return;
        }
    );
}

TEST_CASE("QUIC timestamps a STREAM run together while preserving controller updates")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket socket(io, {"127.0.0.1", 0});
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& port = *test.owner->port;
            attach_native(port, socket);
            port.writing = true;
            c.confirmed = c.queued = true;
            c.delivered = stream_window;
            c.srtt = 0us;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.remote.max_bidi = 1;
            c.remote.max_data = connection_window;
            c.remote.bidi_remote = stream_window;
            stream_state out;
            out.owner = test.state;
            out.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(out.data);
            const auto body = std::make_shared<const std::string>(std::size_t{64} * 1024, 'q');
            REQUIRE(write_stream(out, {}, pace::as_bytes(*body), true, &body) == body->size());
            auto& space = c.space(kind::application);
            const auto size = c.pending_packet_size(kind::application, space.pending.front());
            SUBCASE("CUBIC can restart on the first packet after an idle period")
            {
                c.path = engine_access::factory<quic::default_policies>().path();
                const auto window = [&] { return c.path.window(c.path.controller); };
                quic::cc::sample sample;
                sample.now = c.now() - 12s;
                sample.bytes = 1200;
                sample.rtt = sample.latest_rtt = 100us;
                for (unsigned i = 0; i < 24; ++i)
                {
                    sample.sent = sample.now;
                    sample.in_flight = window();
                    c.path.sent(c.path.controller, sample);
                    sample.now += 100us;
                    sample.in_flight -= sample.bytes;
                    sample.delivered += sample.bytes;
                    c.path.ack(c.path.controller, sample);
                }
                REQUIRE(window() > 24000);
                c.flush<false>();
                REQUIRE(window() == 12000);
                REQUIRE(port.packets.size() == window() / size);
                CHECK(c.flight == port.packets.size() * size);
                for (std::size_t i = 0; i < port.packets.size(); ++i)
                {
                    CHECK(space.sent.at(i).pacing_charge == pacing_interval(size, c.path.rate(c.path.controller)));
                }
                co_return;
            }
            SUBCASE("a custom controller can change its window and rate in the middle of a run")
            {
                c.path.sent = [](void* p, const quic::cc::sample& sample)
                {
                    auto& policy = *static_cast<fixed_rate*>(p);
                    if (sample.in_flight == 3 * sample.bytes)
                    {
                        policy.window = sample.in_flight + sample.bytes;
                        policy.rate /= 2;
                    }
                };
                c.flush<false>();
                REQUIRE(port.packets.size() == 4);
                CHECK(c.flight == 4 * size);
                CHECK(space.sent.at(1).pacing_charge == pacing_interval(size, test.controller().rate * 2));
                CHECK(space.sent.at(2).pacing_charge == pacing_interval(size, test.controller().rate));
                co_return;
            }
            SUBCASE("a blocked send resamples time and credit on resumption")
            {
                test.controller().window = size * 5;
                c.flush<false>();
                REQUIRE(port.packets.size() == 5);
                const auto first = space.sent.at(0).time;
                CHECK(space.sent.at(4).time == first);
                CHECK(c.flight == size * 5);
                CHECK(c.queued_bytes == c.flight);
                const auto resumed = c.now();
                test.controller().window = size * 17;
                c.flush<false>();
                REQUIRE(port.packets.size() == 17);
                CHECK(space.sent.at(5).time >= resumed);
                CHECK(space.sent.at(12).time == space.sent.at(5).time);
                CHECK(space.sent.at(13).time >= space.sent.at(12).time);
                CHECK(space.sent.at(16).time == space.sent.at(13).time);
                CHECK(space.last_sent == space.sent.at(16).time);
                CHECK(c.queued_bytes == size * 17);
                CHECK(c.flight == c.queued_bytes);
                for (unsigned i = 0; i < 17; ++i)
                {
                    CHECK(space.sent.at(i).pacing_charge > 0ns);
                }
                REQUIRE(port.complete_application_prefix(17) == 17);
                CHECK(c.queued_bytes == 0);
                c.ack<false>(kind::application, quic::wire::ack_frame{.ranges = {{0, 16}}}, true);
                CHECK(c.flight == 0);
                CHECK(space.sent.empty());
                CHECK(test.controller().acked == 17);
            }
            co_return;
        }
    );
}

TEST_CASE("native QUIC bounds the wait for a backlogged pacing quantum")
{
    using namespace quic::detail;
    pace::io_context io;
    pace::udp::socket socket(io, {"127.0.0.1", 0});
    paced_test_connection test(io);
    auto& c = *test.state;
    attach_native(*test.owner->port, socket);
    c.confirmed = true;
    c.srtt = 200us;
    c.delivered = c.pmtu.current * 100;
    test.controller().window = c.delivered;
    test.controller().rate = 500'000'000;
    c.next_send = clock::now();
    auto& space = c.application_space(0);
    test.pending(kind::application, 1400);
    CHECK(c.batch_deadline(space) == c.next_send);
    for (unsigned i = 0; i < 31; ++i)
    {
        test.pending(kind::application, 1400);
    }
    CHECK(c.batch_deadline(space) > c.next_send);
    CHECK(c.batch_deadline(space) <= c.next_send + 50us);
    c.flight = test.controller().window - c.pmtu.current;
    CHECK(c.batch_deadline(space) == c.next_send);
}

TEST_CASE("QUIC copies both spans of short STREAM writes across length and offset boundaries")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.remote.max_bidi = 1;
    auto stream = c.new_stream(quic::stream_type::bidirectional);
    REQUIRE(stream);
    auto& space = c.space(kind::application);
    std::size_t offset = 0;
    for (const auto size : {63U, 1U, 64U, 127U, 128U, 129U, 0U})
    {
        CAPTURE(size);
        const auto split = size == 1 ? 0U : size == 63 ? size : size / 2;
        buffer input(size, std::byte{0x35});
        std::ranges::fill(std::span(input).subspan(split), std::byte{0xa7});
        const auto original = input;
        const auto data = std::span(input);
        c.send_stream(stream, data.first(split), size == 0, kind::application, data.subspan(split));
        std::ranges::fill(input, std::byte{});
        REQUIRE(space.pending.size() == 1);
        auto sent = space.pop_pending();
        quic::wire::reader reader{sent->data};
        const auto frame = std::get<quic::wire::stream_frame>(quic::wire::read_frame(reader, kind::application));
        CHECK(reader.rest.empty());
        CHECK(frame.stream_id == stream->id);
        CHECK(frame.offset == offset);
        CHECK(frame.fin == (size == 0));
        CHECK(std::ranges::equal(frame.data, original));
        c.settle(sent);
        offset += size;
        CHECK(stream->acknowledged == offset);
        CHECK(stream->unsettled == 0);
    }
    CHECK(stream->fin_acked);
}

TEST_CASE("QUIC reuses only settled STREAM storage with a single owner")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.remote.max_bidi = 1;
    auto stream = c.new_stream(quic::stream_type::bidirectional);
    REQUIRE(stream);
    const buffer body(1000, std::byte{0xae});
    auto& pending = c.space(kind::application).pending;
    c.send_stream(stream, body, false);
    auto first = std::move(pending.back());
    pending.pop_back();
    auto retained = first;
    c.settle(first);
    CHECK_FALSE(retained->data.empty());
    c.send_stream(stream, body, false);
    auto second = std::move(pending.back());
    pending.pop_back();
    const auto* storage = second->data.data();
    c.settle(second);
    REQUIRE(second->data.empty());
    c.send_stream(stream, body, true);
    REQUIRE(pending.back()->data.data() == storage);
    quic::wire::reader reader{pending.back()->data};
    const auto frame = std::get<quic::wire::stream_frame>(quic::wire::read_frame(reader, kind::application));
    CHECK(frame.fin);
    CHECK(frame.offset == 2000);
    CHECK(std::ranges::equal(frame.data, body));
}

TEST_CASE("HTTP/3 transport readiness follows buffered input and a separate FIN")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto output = co_await client.open_stream();
            CHECK_FALSE(driver::inspect_input(output).readable);
            REQUIRE(driver::try_write(output, pace::as_bytes("x")) == 1);
            auto input = co_await peer.accept_stream();
            REQUIRE(driver::inspect_input(input).readable);
            std::array<std::byte, 8> scratch{};
            REQUIRE(co_await input.read_some(scratch) == 1);
            CHECK_FALSE(driver::inspect_input(input).readable);
            output.finish_write();
            CHECK_FALSE(driver::inspect_input(output).write_fin_acked);
            while (!driver::inspect_input(input).readable)
            {
                co_await driver::wait_events(input);
            }
            CHECK(co_await input.read_some(scratch) == 0);
            CHECK_FALSE(driver::inspect_input(input).write_fin_acked);
            while (!driver::send_complete(output))
            {
                co_await driver::wait_events(output);
            }
            const auto status = driver::inspect_input(output);
            CHECK(status.write_fin_acked);
            CHECK_FALSE(status.readable);
        }
    );
}

TEST_CASE("native UDP batches one tick of earned QUIC pacing credit within the window")
{
    using namespace quic::detail;
    pace::io_context io;
    pace::udp::socket socket(io, {"127.0.0.1", 0});
    paced_test_connection test(io);
    auto& c = *test.state;
    attach_native(*test.owner->port, socket);
    auto& controller = test.controller();
    constexpr std::size_t size = 1429;
    controller.rate = 20 * size * 1000;
    controller.window = 50 * size;
    c.delivered = 100 * size;
    auto expected = 20U;
    SUBCASE("rate-limited burst")
    {
    }
    SUBCASE("unmeasured path")
    {
        c.delivered = 0;
        expected = pacing_burst / size;
    }
    SUBCASE("congestion-limited burst")
    {
        controller.window = 13 * size;
        expected = 13;
    }
    SUBCASE("one native batch even after prolonged idle")
    {
        controller.rate *= 100;
        controller.window = 100 * size;
        expected = 64 * c.pmtu.current / size;
    }
    SUBCASE("a large congestion window and a short RTT do not shrink the batch to a single packet")
    {
        controller.rate = 30'000'000'000'000;
        controller.window = 100 * size;
        expected = 64 * c.pmtu.current / size;
    }
    for (unsigned i = 0; i < 100; ++i)
    {
        test.pending(kind::application, 1400);
    }
    c.flush<false>();
    CHECK(c.queued_bytes == expected * size);
    CHECK(c.flight == c.queued_bytes);
    for (const auto& [number, packet] : c.space(kind::application).sent)
    {
        CHECK(packet.pacing_charge == pacing_interval(packet.size, controller.rate));
    }
    controller.rate = 1000;
    c.next_send = {};
    c.flush<false>();
    CHECK(c.queued_bytes == expected * size);
}

TEST_CASE("a full QUIC output queue retains the frame without charging flight or pacing")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            auto content = test.pending(kind::application, 1200);
            fill_packets(test.owner->port->packets);
            const auto deadline = c.next_send;
            c.flush<false>();
            REQUIRE(s.pending.size() == 1);
            CHECK(s.pending.front() == content);
            CHECK(s.sent.empty());
            CHECK(c.flight == 0);
            CHECK(c.next_send == deadline);
            CHECK(c.sent_bytes == 0);
            test.owner->port->packets.clear();
            test.owner->port->available();
            while (test.writer->sent.empty())
            {
                co_await io.yield();
            }
            CHECK(s.pending.empty());
            CHECK(c.flight == 1229);
        }
    );
}

TEST_CASE("QUIC releases flight and requeues reliable data rejected by the writer")
{
    using namespace quic::detail;
    bool interface_reject{};
    SUBCASE("dequeued data exceeds the new path MTU")
    {
        interface_reject = false;
    }
    SUBCASE("the UDP writer reports message_size")
    {
        interface_reject = true;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            const auto content = test.pending(kind::application, 1400);
            c.flush<false>();
            REQUIRE(c.flight == 1429);
            REQUIRE(s.pending.empty());
            test.controller().window = 0;
            if (interface_reject)
            {
                test.writer->reject = true;
            }
            else
            {
                c.pmtu.current = base_mtu;
            }
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK(c.flight == 0);
            CHECK(c.queued_bytes == 0);
            CHECK(c.sent_bytes == 0);
            CHECK(c.traffic.packets_lost == 0);
            CHECK(test.controller().losses == 0);
            CHECK(s.sent.empty());
            REQUIRE(s.pending.size() == 1);
            CHECK(s.pending.front() == content);
            quic::wire::ack_frame feedback{.ranges = {{0, 0}}};
            CHECK_THROWS_AS(c.ack<false>(kind::application, feedback, true), quic::wire::error);
        }
    );
}

TEST_CASE("QUIC counts one loss burst as one sign of a smaller path MTU")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto now = c.now();
    c.queued = true;
    c.pmtu.current = ethernet_payload;
    c.pmtu.state = mtu_discovery::phase::complete;

    const auto burst = [&]
    {
        for (const auto size : {base_mtu, ethernet_payload, base_mtu + 40, ethernet_payload})
        {
            s.sent[s.next++] =
                {.time = now, .size = static_cast<std::uint32_t>(size), .packet_type = kind::application};
            c.flight += size;
        }
        s.next += 3;
        s.largest_ack = s.next - 1;
        c.detect_loss<false>(s, now);
        CHECK(s.sent.empty());
        CHECK(c.flight == 0);
    };

    burst();
    CHECK(c.traffic.packets_lost == 4);
    REQUIRE(c.pmtu.current == ethernet_payload);
    CHECK(c.pmtu.large_losses == 1);
    CHECK(c.pmtu.smallest_loss == base_mtu + 40);
    // An ACK at the smallest lost size disproves the suspected size limit.
    const auto pn = s.next++;
    s.sent[pn] = {.time = now, .size = base_mtu + 40, .packet_type = kind::application};
    c.flight += base_mtu + 40;
    c.ack<false>(kind::application, wire::ack_frame{.ranges = {{pn, pn}}}, true);
    CHECK(c.pmtu.large_losses == 0);
    for (unsigned i = 0; i < mtu_discovery::max_probes; ++i)
    {
        CHECK(c.pmtu.current == ethernet_payload);
        burst();
    }
    CHECK(c.pmtu.current == base_mtu);
    CHECK(c.traffic.packets_lost == 4 * (1 + mtu_discovery::max_probes));
}

TEST_CASE("QUIC only adapts loss detection after a late ACK on the active path")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto now = c.now();
    c.srtt = c.latest = 60ms;
    c.variance = 15ms;
    c.queued = true;
    auto gap = [&](std::uint64_t number, stamp when)
    {
        s.sent[number] = {.time = when, .size = base_mtu, .packet_type = kind::application};
        s.next = number + 4;
        s.largest_ack = number + 3;
        c.flight += base_mtu;
        c.detect_loss<false>(s, when);
    };
    gap(0, now);
    REQUIRE(c.traffic.packets_lost == 1);
    const wire::ack_frame late{.ranges = {{0, 0}}};
    c.ack<false>(kind::application, late, false);
    CHECK(c.reordering.threshold == 3);
    c.ack<false>(kind::application, late, true);
    CHECK(c.flight == 0);
    CHECK(c.delivered == 0);
    REQUIRE(c.reordering.threshold > 3);
    const auto until = c.reordering.until;
    c.ack<false>(kind::application, late, true);
    CHECK(c.reordering.until == until);
    gap(4, now);
    REQUIRE(s.sent.contains(4));
    CHECK(s.loss_at > now + 68ms);
    REQUIRE(s.loss_at <= now + 120ms);
    c.detect_loss<false>(s, s.loss_at);
    CHECK_FALSE(s.sent.contains(4));
    CHECK(c.traffic.packets_lost == 2);
    gap(8, until + 1ms);
    CHECK(c.traffic.packets_lost == 3);
    CHECK(c.flight == 0);
}

TEST_CASE("QUIC bounds the depth and lifetime of late ACK evidence")
{
    using namespace quic::detail;
    reordering_window reorder;
    const auto now = clock::now();
    for (unsigned i = 0; i < 300; ++i)
    {
        reorder.lost(i, now);
    }
    CHECK(reorder.losses.size() == 256);
    reorder.feedback(wire::ack_frame{.ranges = {{0, 43}}}, 1000, now);
    CHECK(reorder.threshold == 3);
    reorder.feedback(wire::ack_frame{.ranges = {{299, 299}, {44, 45}}}, 1000, now);
    CHECK(reorder.threshold == 256);
    CHECK(reorder.losses.size() == 253);
    const auto until = reorder.until;
    reorder.feedback(wire::ack_frame{.ranges = {{46, 298}}}, 1000, now + 3s);
    CHECK(reorder.losses.empty());
    CHECK(reorder.until == until);
}

TEST_CASE("QUIC repairs the earliest gap first across a batch of packet losses")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto now = c.now();
    const auto sent = [] { return item::make(transmission{.queued = false}); };
    const auto first = sent(), second = sent(), third = sent(), done = sent(), datagram = sent();
    done->done = true;
    datagram->unreliable = true;
    const auto bundle = sent();
    bundle->parts = {first, done, second};
    const auto probe = sent();
    probe->parts = {second, third};
    const auto fresh = item::make();
    s.pending.push_back(fresh);
    for (const auto& content : {bundle, datagram, probe})
    {
        s.sent[s.next++] = {.content = content, .time = now, .size = base_mtu, .packet_type = kind::application};
        c.flight += base_mtu;
    }
    s.largest_ack = 5;
    s.next = 6;
    c.detect_loss<false>(s, now);
    CHECK(c.flight == 0);
    CHECK(s.sent.empty());
    REQUIRE(s.pending.size() == 4);
    CHECK(s.pending[0] == first);
    CHECK(s.pending[1] == second);
    CHECK(s.pending[2] == third);
    CHECK(s.pending[3] == fresh);
    CHECK(second->losses == 1);
    CHECK(datagram->losses == 0);
    CHECK(done->losses == 0);
}

TEST_CASE("QUIC packet threshold excludes local packet number gaps")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto now = clock::now();
    auto frame = item::make();
    s.sent[0] = {.content = frame, .time = now, .size = 1200};
    s.next = 4;
    s.skip(1);
    s.skip(2);
    s.largest_ack = 3;
    c.flight = 1200;
    c.detect_loss<false>(s, now);
    CHECK(s.sent.contains(0));
    CHECK(c.flight == 1200);
    CHECK(c.traffic.packets_lost == 0);
}

TEST_CASE("QUIC loss detection leaves queued packets and their numbers out of loss accounting")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto now = clock::now();
    s.sent[0] = {.time = now, .size = base_mtu};
    s.sent[1] = {.time = now - 10s, .size = base_mtu};
    s.awaiting_send = {1, 2};
    s.next = 4;
    s.largest_ack = 3;
    c.flight = 2 * base_mtu;
    c.detect_loss<false>(s, now);
    CHECK(s.sent.size() == 2);
    CHECK(c.traffic.packets_lost == 0);
    CHECK(s.loss_at > now);
}

TEST_CASE("QUIC schedules loss detection when a second binding's ACK precedes handoff")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io), other(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            c.queued = true;
            test.owner->preferred_port = other.owner->port;
            test.writer->blocked = true;
            REQUIRE(test.enqueue_raw(200));
            while (!test.writer->entered)
            {
                co_await io.yield();
            }

            const auto first = test.pending(kind::application, 1);
            c.flush<false>();
            REQUIRE(s.awaiting_send == std::vector<std::uint64_t>{0});
            s.sent.at(0).time -= 1s;
            const path_view route{test.owner->preferred_port, c.peer};
            const auto second = item::make(transmission{.data = control({1})});
            REQUIRE(c.send_packet<false>(kind::application, second->data, second, &route, c.destination));
            while (route.socket->writing)
            {
                co_await io.yield();
            }
            REQUIRE(s.awaiting_send == std::vector<std::uint64_t>{0});
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{1, 1}}}, false);
            REQUIRE(second->done);
            REQUIRE(s.sent.contains(0));
            REQUIRE(s.loss_at == never);

            test.writer->blocked = false;
            test.writer->gate.notify();
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK(s.awaiting_send.empty());
            const auto now = clock::now();
            REQUIRE(s.loss_at <= now);
            c.detect_loss<false>(s, now);
            CHECK(c.traffic.packets_lost == 1);
            REQUIRE(s.pending.size() == 1);
            CHECK(s.pending.front() == first);
        }
    );
}

TEST_CASE("QUIC bounds skipped packet ranges while settling outstanding sends")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    auto sent = item::make();
    auto filtered = item::make();
    const auto now = clock::now();
    s.sent[0] = {.content = sent, .time = now};
    s.sent[1] = {.content = filtered, .time = now, .filtered = true};
    s.awaiting_send = {2};
    s.skip(1);
    // Many disjoint rejects can accumulate while an older packet remains queued.
    s.next = 4 * packet_space::max_skipped_ranges;
    for (std::uint64_t number = 3; number < s.next; number += 2)
    {
        s.skip(number);
    }
    REQUIRE(s.skipped.size() == packet_space::max_skipped_ranges);
    quic::wire::ack_frame ack{.ranges = {{s.next - 1, s.next - 1}, {0, 0}}};
    CHECK_THROWS_AS(c.ack<false>(kind::application, ack, false), quic::wire::error);
    CHECK_FALSE(sent->done);
    ack.ranges = {{0, 2}};
    CHECK_THROWS_AS(c.ack<false>(kind::application, ack, false), quic::wire::error);
    ack.ranges = {{0, 1}};
    CHECK_THROWS_AS(c.ack<false>(kind::application, ack, false), quic::wire::error);
    CHECK_FALSE(filtered->done);
    ack.ranges = {{0, 0}};
    c.ack<false>(kind::application, ack, false);
    CHECK(sent->done);

    ack.ranges = {{3, 3}};
    c.ack<false>(kind::application, ack, false);
    CHECK(s.largest_ack == 0);

    // Unknown older numbers contribute no packet-threshold distance.
    s.largest_ack = s.skipped_floor + 1;
    c.detect_loss<false>(s, now);
    CHECK(s.sent.contains(1));
}

TEST_CASE("QUIC exposes one fresh RTT per ACK and none when the largest packet was already acknowledged")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto sent = clock::now() - 1ms;
    s.next = 10;
    for (std::uint64_t number = 0; number < s.next; ++number)
    {
        s.sent[number] = {.content = item::make(), .time = sent, .size = 100};
        c.flight += 100;
    }
    c.ack<false>(kind::application, wire::ack_frame{.ranges = {{9, 9}, {0, 7}}}, true);
    CHECK(test.controller().acked == 9);
    CHECK(test.controller().samples == 1);
    CHECK(c.flight == 100);
    c.ack<false>(kind::application, wire::ack_frame{.ranges = {{0, 9}}}, true);
    CHECK(test.controller().acked == 10);
    CHECK(test.controller().samples == 1);
    CHECK(c.flight == 0);
}

TEST_CASE("QUIC ignores ECN feedback spanning pruned packet-number gaps")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    c.ecn = quic::ecn_state::capable;
    c.peer_ecn = c.validated_ecn = {1, 0, 0};
    c.sent_ect0 = 1;
    s.next = 2 * packet_space::max_skipped_ranges + 3;
    for (std::uint64_t number = 1; number < s.next; number += 2)
    {
        s.skip(number);
    }
    REQUIRE(s.skipped_floor == 2);
    const auto old_send = item::make();
    const auto new_send = item::make();
    const auto now = clock::now();
    s.sent[0] = {.content = old_send, .time = now};
    s.sent[s.next - 1] = {.content = new_send, .time = now};

    wire::ack_frame ack{.ranges = {{1, 1}}, .ecn = ecn_counts{1, 7, 0}};
    c.ack<false>(kind::application, ack, true);
    CHECK_FALSE(s.largest_ack);
    CHECK(c.peer_ecn == ecn_counts{1, 0, 0});

    ack.ranges = {{s.next - 1, s.next - 1}, {0, 1}};
    c.ack<false>(kind::application, ack, true);
    CHECK(s.largest_ack == s.next - 1);
    CHECK(old_send->done);
    CHECK(new_send->done);
    CHECK(c.ecn == quic::ecn_state::capable);
    CHECK(c.peer_ecn == ecn_counts{1, 0, 0});
    CHECK(c.validated_ecn == ecn_counts{1, 0, 0});

    const auto number = s.next++;
    s.sent[number] = {.time = now, .ect0 = true};
    c.sent_marked();
    ack.ranges = {{number, number}};
    ack.ecn = {1, 0, 1};
    c.ack<false>(kind::application, ack, true);
    CHECK(c.ecn == quic::ecn_state::capable);
    CHECK(c.validated_ecn == ack.ecn);
    CHECK(test.controller().ce_events == 1);
}

TEST_CASE("QUIC only accepts ACKs for packet numbers handed to the writer")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            const auto first = test.pending(kind::application, 1400);
            const auto second = test.pending(kind::application, 1400);
            test.writer->blocked = true;
            c.flush<false>();
            REQUIRE(s.sent.size() == 2);

            quic::wire::ack_frame feedback;
            feedback.ranges = {{0, 0}};
            CHECK_THROWS_AS(c.ack<false>(kind::application, feedback, true), quic::wire::error);
            CHECK_FALSE(first->done);
            while (!test.writer->entered)
            {
                co_await io.yield();
            }
            // Packet 0 reached the policy, but the send has not returned. Packet 1 is still queued.
            feedback.ranges = {{0, 1}};
            CHECK_THROWS_AS(c.ack<false>(kind::application, feedback, true), quic::wire::error);
            CHECK_FALSE(first->done);
            CHECK_FALSE(second->done);
            feedback.ranges = {{0, 0}};
            CHECK_NOTHROW(c.ack<false>(kind::application, feedback, true));
            // The ACK is accepted, but settles packet 0 only once its write reports that it left.
            CHECK_FALSE(first->done);
            CHECK(s.sent.contains(0));

            test.controller().window = 0;
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK(first->done);
            CHECK(c.open);
            REQUIRE(s.sent.empty());
            REQUIRE(s.pending.size() == 1);
            CHECK(s.pending.front() == second);
            feedback.ranges = {{1, 1}};
            CHECK_THROWS_AS(c.ack<false>(kind::application, feedback, true), quic::wire::error);
            CHECK_FALSE(second->done);
        }
    );
}

TEST_CASE("QUIC settles an ACK range once around a write that completes later")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    c.queued = true;
    const auto now = c.now();
    std::array<item, 4> frames;
    for (auto& frame : frames)
    {
        frame = item::make();
        s.sent[s.next++] = {
            .content = frame,
            .time = now,
            .size = base_mtu,
            .packet_type = kind::application,
            .route_id = c.active_route_id
        };
        c.flight += base_mtu;
    }
    s.submitting.push_back(2);
    const wire::ack_frame feedback{.ranges = {{0, 3}}};
    c.ack<false>(kind::application, feedback, true);
    REQUIRE(s.sent.size() == 1);
    CHECK(s.sent.contains(2));
    CHECK(frames[0]->done);
    CHECK(frames[1]->done);
    CHECK_FALSE(frames[2]->done);
    CHECK(frames[3]->done);
    CHECK(c.flight == base_mtu);
    c.ack<false>(kind::application, feedback, true);
    REQUIRE(s.acked_submitting.size() == 1);
    CHECK(s.acked_submitting.front() == 2);
    c.output_finished(
        queued_packet{.level = kind::application, .number = 2, .generation = c.send_generation, .size = base_mtu},
        0,
        output_result::sent
    );
    CHECK(frames[2]->done);
    CHECK(c.flight == 0);
    CHECK(s.sent.empty());
    CHECK(s.acked_submitting.empty());
    CHECK(c.delivered == frames.size() * base_mtu);
}

TEST_CASE("QUIC rejects an ACK for a packet whose asynchronous write then fails")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            const auto first = test.pending(kind::application, 1400);
            test.writer->blocked = true;
            c.flush<false>();
            while (!test.writer->entered)
            {
                co_await io.yield();
            }
            // An ACK names packet 0 while its write is in progress, and the write then fails: the packet never left,
            // so the ACK was invalid, and its STREAM data was never settled.
            quic::wire::ack_frame feedback;
            feedback.ranges = {{0, 0}};
            CHECK_NOTHROW(c.ack<false>(kind::application, feedback, true));
            test.writer->fail_with = std::errc::host_unreachable;
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK_FALSE(first->done);
            CHECK_FALSE(c.open);
            REQUIRE(c.failure);
            try
            {
                std::rethrow_exception(c.failure);
            }
            catch (const quic::wire::error& e)
            {
                CHECK(e.code == 10);
            }
            CHECK(s.acked_submitting.empty());
        }
    );
}

TEST_CASE("QUIC reads the clock for a piggyback ACK only while feedback is outstanding")
{
    using namespace quic::detail;
    packet_space space;
    unsigned samples = 0;
    auto at = stamp{} + 1s;
    const auto now = [&]
    {
        ++samples;
        return at;
    };
    CHECK_FALSE(space.piggyback_time(now, 1ms));
    REQUIRE(space.remember(5, at));
    space.eliciting_through = space.ack_confirmed_through = 6;
    CHECK_FALSE(space.piggyback_time(now, 1ms));
    CHECK(samples == 0);
    // A scheduled ACK need not wait for the repeat interval to expire.
    space.ack_at = at + 25ms;
    space.ack_sent = at;
    CHECK(space.piggyback_time(now, 1ms) == at);
    CHECK(samples == 1);
    space.sent_ack(at);
    REQUIRE(space.remember(6, at));
    space.eliciting_through = 7;
    at += 999us;
    CHECK_FALSE(space.piggyback_time(now, 1ms));
    at += 1us;
    CHECK(space.piggyback_time(now, 1ms) == at);
    CHECK(samples == 3);
    space.ack_confirmed_through = 7;
    at += 2ms;
    CHECK_FALSE(space.piggyback_time(now, 1ms));
    CHECK(samples == 3);
}

TEST_CASE("QUIC skips repeat ACK clock reads during one paced batch but timestamps fresh feedback")
{
    using namespace quic::detail;
    packet_space space;
    auto at = stamp{} + 1s;
    REQUIRE(space.remember(8, at));
    space.eliciting_through = 9;
    space.sent_ack(at);
    pacing_turn turn{.time = at + 999us};
    unsigned samples = 0;
    const auto now = [&]
    {
        ++samples;
        return at;
    };

    // The repeat interval expires while building packets that the writer has yet to see.
    at += 1100us;
    for (int i = 0; i < 64; ++i)
    {
        CHECK_FALSE(space.piggyback_time(now, 1ms, &turn));
    }
    CHECK(samples == 0);
    CHECK(space.piggyback_time(now, 1ms) == at);
    turn.time += 1us;
    CHECK(space.piggyback_time(now, 1ms, &turn) == at);
    CHECK(samples == 2);

    space.sent_ack(at);
    CHECK_FALSE(space.piggyback_time(now, 1ms, &turn));
    CHECK(samples == 2);
    REQUIRE(space.remember(9, at));
    space.eliciting_through = 10;
    space.ack_at = at + 25ms;
    at += 25us;
    CHECK(space.piggyback_time(now, 1ms, &turn) == at);
    CHECK(samples == 3);
}

TEST_CASE("QUIC keeps the ACK delay timestamp only until first submission")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& space = c.application_space(0);
    auto& port = *test.owner->port;
    auto time = c.now();
    REQUIRE(space.remember(0, time));
    ack_delay_slot stamp_slot{.largest_time = time};
    const auto frame = space.ack_frame(time, {}, 1200, &stamp_slot.offset);
    REQUIRE(stamp_slot.offset < frame.size());
    c.confirmed = true;
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(
            c.send_packet<false>(kind::application, frame, {}, nullptr, {}, packet_probe::none, nullptr, 0, stamp_slot)
        );
    }
    REQUIRE(port.packets.size() == 2);
    auto& first = port.packets.front();
    auto& deferred = port.packets.back();
    if (!first.quic || !deferred.quic)
    {
        FAIL("missing queued ACK metadata");
        return;
    }
    CHECK_FALSE(first.quic->needs_stamp);
    CHECK_FALSE(first.route->delay);
    CHECK(deferred.quic->needs_stamp);
    REQUIRE(deferred.route->delay);
    CHECK(first.route != deferred.route);
    REQUIRE(test.owner->live(deferred, port));
    CHECK_FALSE(deferred.quic->needs_stamp);
    const auto sealed = deferred.data;
    REQUIRE(test.owner->live(deferred, port));
    CHECK(deferred.data == sealed);
    ++c.stalls;
    CHECK_FALSE(test.owner->live(first, port));
    CHECK_FALSE(test.owner->live(deferred, port));
}

TEST_CASE("QUIC piggybacks the entire ACK only when the remaining packet space permits it")
{
    using namespace quic::detail;
    const auto at = stamp{} + 1s;
    packet_space space;
    CHECK(space.minimum_ack_size() == 0);
    CHECK(space.piggyback_ack(at, false, 1200).empty());
    const auto check = [&](stamp now)
    {
        for (const bool multiple : {false, true})
        {
            const auto full = space.ack_frame(now, multiple ? std::optional<std::uint32_t>(0) : std::nullopt);
            REQUIRE_FALSE(full.empty());
            CHECK(space.minimum_ack_size() <= full.size());
            if (!multiple && space.received.size() == 1)
            {
                const auto delay = static_cast<std::uint64_t>(std::chrono::duration_cast<micros>(now - at).count()) / 8;
                CHECK(space.minimum_ack_size(delay) == full.size());
            }
            CHECK(space.piggyback_ack(now, multiple, full.size() - 1).empty());
            CHECK(space.piggyback_ack(now, multiple, full.size()) == full);
            CHECK(space.piggyback_ack(now, multiple, 1200) == full);
        }
    };
    REQUIRE(space.remember(0, at));
    check(at);
    // The first range, largest number and delay each cross a varint boundary.
    for (unsigned i = 1; i <= 64; ++i)
    {
        REQUIRE(space.remember(i, at));
    }
    check(at + 504us);
    check(at + 512us);
    space.received_ecn = {63, 64, 16384};
    check(at + 512us);
    // Earlier gaps can require wider varints than the two-byte lower bound.
    constexpr auto wide = std::uint64_t{1} << 30;
    REQUIRE(space.remember(wide, at));
    check(at + 200ms);
    for (std::uint64_t i = 1; i <= 62; ++i)
    {
        REQUIRE(space.remember(wide + 2 * i, at));
    }
    REQUIRE(space.received.size() == 64);
    check(at + 200ms);
}

TEST_CASE("QUIC piggyback ACKs skip confirmed history without hiding a late gap fill")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto at = c.now();
    REQUIRE(s.remember(2, at, 2));
    REQUIRE(s.remember(5, at));
    REQUIRE(s.remember(6, at));
    const auto confirm = [&](std::uint64_t through)
    {
        const auto number = s.next++;
        s.sent[number] = {
            .content = item::make(),
            .time = at,
            .packet_type = kind::application,
            .route_id = c.active_route_id,
            .ack_through = through,
        };
        c.ack<false>(kind::application, wire::ack_frame{.ranges = {{number, number}}}, true);
        REQUIRE(s.ack_confirmed_through == through);
    };

    // Until a complete ACK is known delivered, include both ranges or neither.
    const auto full = s.ack_frame(at);
    CHECK(s.piggyback_ack(at, false, full.size()) == full);
    CHECK(s.piggyback_ack(at, false, full.size() - 1).empty());
    confirm(s.expected());
    REQUIRE(s.remember(7, at));
    const auto time = at + 512us;
    const auto compact = s.piggyback_ack(time, false, 1200);
    REQUIRE(compact.size() < s.ack_frame(time).size());
    CHECK(s.minimum_ack_size(64) == compact.size());
    CHECK(s.piggyback_ack(time, false, compact.size()) == compact);
    CHECK(s.piggyback_ack(time, false, compact.size() - 1).empty());
    CHECK(s.piggyback_ack(time, true, 1200) == s.ack_frame(time, 0));
    wire::reader reader{compact};
    const auto ack = std::get<wire::ack_frame>(wire::read_frame(reader, kind::application));
    REQUIRE(ack.ranges.size() == 1);
    CHECK(ack.ranges.front().first == 5);
    CHECK(ack.ranges.front().last == 7);
    CHECK(ack.delay == 64);
    CHECK(ack.ecn == ecn_counts{1, 0, 0});
    CHECK_FALSE(s.remember(2, time, 3));

    // The peer confirms an ACK sent before 3 arrived. It cannot cover 3,
    // even though 3 was below the largest number in that ACK.
    const auto previous = s.expected();
    REQUIRE(s.remember(3, time, 3));
    confirm(previous);
    CHECK(s.piggyback_ack(time, false, 1200) == s.ack_frame(time));
    REQUIRE(s.remember(8, time));
    CHECK(s.piggyback_ack(time, false, 1200) == s.ack_frame(time));
    confirm(s.expected());
    CHECK(s.piggyback_ack(time, false, 1200).size() < s.ack_frame(time).size());
    CHECK(s.received_ecn == ecn_counts{1, 0, 1});
    REQUIRE(s.remember(12, time));
    CHECK(s.piggyback_ack(time, false, 1200) == s.ack_frame(time));
}

TEST_CASE("QUIC seals a due ACK and bundled reliable frames in one native packet")
{
    using namespace quic::detail;
    pace::io_context io;
    auto native = pace::udp::bind(io, {"127.0.0.1", 0});
    paced_test_connection test(io);
    attach_native(*test.owner->port, native);
    auto& c = *test.state;
    auto& space = c.space(kind::application);
    const auto now = clock::now();
    REQUIRE(space.remember(7, now));
    space.ack_at = now;
    auto& output = *test.owner->port;
    send_slice first;
    send_slice second;
    std::weak_ptr<send_slab> reused;
    SUBCASE("the first block still contains bytes from a previous flight")
    {
        auto old = output.acquire_slice(sizeof(send_slab::data));
        REQUIRE(old.slab);
        std::ranges::fill(old.bytes, std::byte{0xa5});
        reused = old.slab;
    }
    SUBCASE("outstanding writes pin both slabs")
    {
        first = output.acquire_slice(sizeof(send_slab::data));
        second = output.acquire_slice(sizeof(send_slab::data));
        REQUIRE(first.slab);
        REQUIRE(second.slab);
    }
    test.pending(kind::application, 1);
    test.pending(kind::application, 1);
    c.flush<false>();

    REQUIRE(output.packets.size() == 1);
    REQUIRE(output.packets.front().number_offset);
    const auto& slab = output.packets.front().route->slab;
    if (first.slab)
    {
        CHECK_FALSE(slab);
    }
    else
    {
        REQUIRE(slab);
        CHECK(slab == reused.lock());
        CHECK(output.packets.front().region.data() == slab->data.data());
    }
    CHECK(space.ack_at == never);
    output.protect_front();
    auto receiver = quic::wire::protection::initial(c.version, c.destination, false, pace::crypto::direction::decrypt);
    const auto decoded = receiver.open(output.packets.front().payload(), 1 + c.destination.size(), 0);
    REQUIRE(decoded);
    quic::wire::reader frames{decoded->payload};
    CHECK(std::holds_alternative<quic::wire::ping_frame>(quic::wire::read_frame(frames, kind::application)));
    CHECK(std::holds_alternative<quic::wire::ping_frame>(quic::wire::read_frame(frames, kind::application)));
    const auto ack = std::get<quic::wire::ack_frame>(quic::wire::read_frame(frames, kind::application));
    REQUIRE(ack.ranges.size() == 1);
    CHECK(ack.ranges.front().first == 7);
    CHECK(ack.ranges.front().last == 7);
    CHECK(frames.rest.empty());
}

TEST_CASE("QUIC drains a pending ACK when the last STREAM packet has no room for it")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.remote.max_bidi = 1;
    auto stream = c.new_stream(quic::stream_type::bidirectional);
    REQUIRE(stream);
    auto& space = c.space(kind::application);
    const auto now = clock::now();
    // A discontinuous ACK needs more space than a full segment leaves.
    for (unsigned n = 0; n < 64; n += 2)
    {
        REQUIRE(space.remember(n, now));
    }
    const auto deadline = now + 25ms;
    space.ack_at = deadline;
    space.eliciting = 1;
    const auto mtu = c.packetization_mtu(0);
    const auto send = [&](std::size_t n)
    {
        c.send_stream(stream, buffer(n, std::byte{0x2a}), true);
        c.flush<false>();
    };
    auto& packets = test.owner->port->packets;
    SUBCASE("a single full packet needs separate feedback")
    {
        send(mtu - short_header_budget - 8);
        REQUIRE(space.pending.empty());
        REQUIRE(packets.size() == 2);
        CHECK(packets.front().payload().size() <= mtu);
        const auto& data = packets.front().quic;
        const auto& feedback = packets.back().quic;
        CHECK((data && data->paced));
        CHECK((feedback && !feedback->paced));
        CHECK(space.ack_at == never);
        CHECK(space.eliciting == 0);
        c.flush<false>();
        CHECK(packets.size() == 2);
    }
    SUBCASE("piggyback replaces the extra datagram")
    {
        send(16);
        REQUIRE(packets.size() == 1);
        CHECK(space.ack_at == never);
    }
    SUBCASE("a run of full packets leaves the complete ACK for the short tail")
    {
        space.ack_at = now + 1s;
        for (unsigned i = 0; i < 3; ++i)
        {
            c.send_stream(stream, buffer(mtu - short_header_budget - 8, std::byte{0x2a}), false);
        }
        send(16);
        REQUIRE(packets.size() == 4);
        REQUIRE(space.sent.size() == 4);
        for (unsigned i = 0; i < 3; ++i)
        {
            CHECK(space.sent.at(i).ack_through == 0);
        }
        CHECK(space.sent.at(3).ack_through == space.expected());
        CHECK(space.ack_at == never);
        CHECK(space.eliciting == 0);
    }
    SUBCASE("pinned full packets preserve both ACK opportunities and the short tail")
    {
        c.confirmed = true;
        c.pmtu.state = mtu_discovery::phase::complete;
        test.owner->port->batched = test.owner->port->writing = true;
        space.ack_at = now + 1s;
        const auto run = [&]
        {
            const auto body = std::make_shared<const std::string>(mtu, 'a');
            const auto pin = c.pin_body(body);
            REQUIRE(pin);
            const auto budget = mtu - short_header_budget;
            for (unsigned i = 0; i < 3; ++i)
            {
                const auto header = quic::wire::stream_frame::header_size(stream->id, stream->total, budget);
                const auto payload = pace::as_bytes(*body).first(budget - header);
                c.send_stream(stream, {}, false, kind::application, payload, pin);
                REQUIRE(space.pending.back()->encoded_size() == budget);
                REQUIRE(space.pending.back()->shared_payload);
            }
            send(16);
            REQUIRE(packets.size() == 4);
            REQUIRE(space.sent.size() == 4);
            CHECK(space.ack_at == never);
            CHECK(space.eliciting == 0);
        };
        SUBCASE("a sparse ACK stays pending until the first short frame")
        {
            run();
            for (unsigned i = 0; i < 3; ++i)
            {
                CHECK(space.sent.at(i).ack_through == 0);
            }
            CHECK(space.sent.at(3).ack_through == space.expected());
        }
        SUBCASE("filling the gaps lets the first full frame carry the ACK")
        {
            for (unsigned n = 1; n < 64; n += 2)
            {
                REQUIRE(space.remember(n, now));
            }
            run();
            CHECK(space.sent.at(0).ack_through == space.expected());
        }
    }
    SUBCASE("no data leaves the delayed ACK armed")
    {
        c.flush<false>();
        CHECK(packets.empty());
        CHECK(space.ack_at == deadline);
    }
    SUBCASE("the peer has requested a different ACK frequency")
    {
        c.ack_rate.received_sequence = 0;
        send(mtu - short_header_budget - 8);
        REQUIRE(packets.size() == 1);
        CHECK(space.ack_at == deadline);
    }
}

TEST_CASE("QUIC sends due feedback when application data is paced or one output slot remains")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& space = c.space(kind::application);
    const auto now = clock::now();
    REQUIRE(space.remember(4, now));
    space.ack_at = now;
    SUBCASE("data is paced")
    {
        c.next_send = now + 1s;
    }
    SUBCASE("one output slot remains")
    {
        test.owner->port->jumbo_slots = local_port::limit - 1;
    }
    test.pending(kind::application, 1);
    c.flush<false>();
    REQUIRE(test.owner->port->packets.size() == 1);
    CHECK_FALSE(test.owner->port->packets.front().quic->paced);
    CHECK(space.pending.size() == 1);
    CHECK(space.ack_at == never);
}

struct failing_window : fixed_rate
{
    bool armed = false;

    std::uint64_t congestion_window() const
    {
        if (armed)
        {
            throw std::runtime_error("injected window failure");
        }
        return window;
    }
};

struct failing_window_policies : quic::default_policies
{
    using congestion_control = failing_window;
};

TEST_CASE("a queued QUIC packet reports a congestion policy failure at submission")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            test.pending(kind::application, 100);
            c.flush<false>();
            auto& output = *test.owner->port;
            REQUIRE(output.packets.size() == 1);
            // The engine also has an unrelated datagram waiting on this writer.
            REQUIRE(test.enqueue_raw(17));
            c.path.window = [](void*) -> std::uint64_t { throw std::runtime_error("injected window failure"); };
            while (output.writing)
            {
                co_await io.yield();
            }
            CHECK(test.owner->open);
            CHECK_FALSE(c.open);
            REQUIRE(c.failure);
            try
            {
                c.check();
                FAIL("failed connection remained usable");
            }
            catch (const std::system_error& error)
            {
                CHECK(error.code() == std::errc::protocol_error);
            }
            CHECK(test.writer->sent == std::vector<std::size_t>{17});
            CHECK(output.finished == output.queued);
        }
    );
}

TEST_CASE("QUIC stream drain_to waits for a payload watermark and respects cancellation and reset")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using quic::detail::driver;
            settings config;
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto bulk = co_await client.open_stream();
            const buffer data(std::size_t{128} * 1024, std::byte{42});
            co_await bulk.write_all(data);
            co_await bulk.drain_to(data.size());
            REQUIRE(driver::pending_write_bytes(bulk) == data.size());

            pace::cancellation_source stop;
            stop.request_cancellation();
            try
            {
                co_await pace::with_cancellation(stop.token(), bulk.drain_to(1));
                FAIL("cancelled watermark wait succeeded");
            }
            catch (const std::system_error& error)
            {
                CHECK(error.code() == std::errc::operation_canceled);
            }

            // Cancelling the wait must not cancel delivery or reset the stream.
            co_await bulk.drain_to(data.size() / 2);
            CHECK(driver::pending_write_bytes(bulk) <= data.size() / 2);
            bulk.finish_write();
            co_await bulk.drain_to(0);
            CHECK(driver::pending_write_bytes(bulk) == 0);
            auto incoming = co_await peer.accept_stream();
            buffer received(data.size());
            std::size_t offset = 0;
            while (offset < received.size())
            {
                const auto n = co_await incoming.read_some(std::span(received).subspan(offset));
                REQUIRE(n != 0);
                offset += n;
            }
            CHECK(received == data);
            auto abandoned = co_await client.open_stream();
            abandoned.reset();
            try
            {
                co_await abandoned.drain_to(data.size());
                FAIL("reset stream satisfied the watermark");
            }
            catch (const std::system_error& error)
            {
                CHECK(error.code() == std::errc::operation_canceled);
            }
        }
    );
}

TEST_CASE("a QUIC flush failure during drain reaches other stream waiters")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<failing_window_policies> client(io, config.client, config.client_transport);
            co_await client.connect(listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto writer = co_await client.open_stream();
            auto other = co_await client.open_stream();
            auto check_reader = [&]() -> pace::task<void>
            {
                std::array<std::byte, 1> bytes{};
                try
                {
                    (void)co_await other.read_some(bytes);
                    FAIL("read survived the flush failure");
                }
                catch (const std::system_error& error)
                {
                    CHECK(error.code() == std::errc::protocol_error);
                }
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(check_reader());
                    co_await io.yield();
                    REQUIRE(quic::detail::driver::try_write(writer, pace::as_bytes("x")) == 1);
                    client.congestion().armed = true;
                    try
                    {
                        co_await writer.drain();
                        FAIL("drain survived the flush failure");
                    }
                    catch (const std::system_error& error)
                    {
                        CHECK(error.code() == std::errc::protocol_error);
                    }
                    CHECK_FALSE(client.is_open());
                    co_await group.join();
                }
            );
        }
    );
}

#if defined(__linux__)
TEST_CASE("native QUIC keeps a shared socket's scheduled packets together")
{
    using namespace quic::detail;
    if (pace::udp::batch_access::mode() == pace::udp::batch_mode::single)
    {
        return;
    }
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto socket = pace::udp::bind(io, {"127.0.0.1", 0});
            paced_test_connection first(io);
            attach_native(*first.owner->port, socket);
            auto second = std::make_shared<connection_io>(first.owner);
            first.pending(kind::application, 12);
            first.owner->flush(*first.state);
            const auto& output = *first.owner->port;
            REQUIRE(output.packets.size() == 1);
            CHECK(output.writing);
            CHECK(output.finished == 0);
            co_return;
        }
    );
}

TEST_CASE("the native QUIC writer drains shared batches but yields before a long queue is empty")
{
    using namespace quic::detail;
    if (pace::udp::batch_access::mode() != pace::udp::batch_mode::offload)
    {
        return;
    }
    // Keep ordinary turns short and drain a deeper queue without monopolising
    // the reactor. A single connection still gets only one native batch.
    constexpr auto batch = pace::udp::max_gso_segments;

    struct scenario
    {
        bool shared;
        std::size_t queued, turn;
    };

    constexpr std::array cases{
        scenario{false, 16 * batch + 1, batch},
        scenario{true, 8 * batch - 1, 4 * batch},
        scenario{true, 8 * batch, 8 * batch},
        scenario{true, 16 * batch + 1, 16 * batch}
    };
    for (const auto& sample : cases)
    {
        pace::run(
            [sample](pace::io_context& io) -> pace::task<void>
            {
                const auto [shared, queued, turn] = sample;
                auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
                auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
                paced_test_connection test(io);
                const auto second = shared ? std::make_shared<connection_io>(test.owner) : nullptr;
                auto& output = *test.owner->port;
                attach_native(output, sender);
                const auto peer = receiver.local_endpoint();
                for (std::size_t i = 0; i < queued; ++i)
                {
                    REQUIRE(test.owner->send(peer, buffer(32), nullptr, false, false, {}, 0, nullptr, true));
                }
                REQUIRE(output.finished == 0);
                co_await io.yield();
                CHECK(output.finished == turn);
                CHECK(output.writing == (queued != turn));
                CHECK(output.packets.size() == queued - turn);
                while (output.writing)
                {
                    co_await io.yield();
                }
                CHECK(output.finished == queued);
                CHECK(output.packets.empty());
            }
        );
    }
}

TEST_CASE("the native QUIC writer charges an invalidated head against the shared turn")
{
    using namespace quic::detail;
    if (pace::udp::batch_access::mode() != pace::udp::batch_mode::offload)
    {
        return;
    }
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
            auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
            paced_test_connection test(io);
            const auto second = std::make_shared<connection_io>(test.owner);
            auto& output = *test.owner->port;
            attach_native(output, sender);
            const auto peer = receiver.local_endpoint();

            // Shrink the first path after enqueue. The writer rejects the head synchronously.
            REQUIRE(
                test.owner->send(peer, buffer(ethernet_payload), nullptr, false, false, test.state, 0, nullptr, true)
            );
            test.state->pmtu.current = base_mtu;

            // One contiguous slab would otherwise fit four complete GSO groups in this turn.
            constexpr auto turn = 4 * pace::udp::max_gso_segments;
            constexpr std::size_t size = 32;
            const auto flight = output.acquire_slice(turn * size);
            REQUIRE(flight.slab);
            for (std::size_t i = 0; i < turn; ++i)
            {
                send_slice part{flight.slab, flight.bytes.subspan(i * size, size)};
                std::ranges::fill(part.bytes, static_cast<std::byte>(i));
                REQUIRE(
                    test.owner
                        ->send(peer, {}, nullptr, false, false, second, 0, nullptr, true, {}, nullptr, std::move(part))
                );
            }
            REQUIRE(output.finished == 0);
            co_await io.yield();
            CHECK(output.finished == turn);
            CHECK(output.writing);
            REQUIRE(output.packets.size() == 1);
            CHECK(std::ranges::equal(output.packets.front().payload(), flight.bytes.last(size)));
            co_await io.yield();
            CHECK(output.finished == turn + 1);
            CHECK_FALSE(output.writing);
            CHECK(output.packets.empty());
            CHECK(test.writer->sent.empty());
        }
    );
}

TEST_CASE("native QUIC only extends an eligible contiguous prefix and rechecks custom windows")
{
    using namespace quic::detail;
    if (pace::udp::batch_access::mode() != pace::udp::batch_mode::offload)
    {
        return;
    }
    for (const bool custom : {false, true})
    {
        pace::run(
            [custom](pace::io_context& io) -> pace::task<void>
            {
                auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
                auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
                paced_test_connection test(io);
                auto& c = *test.state;
                auto& output = *test.owner->port;
                attach_native(output, sender);
                c.confirmed = c.queued = true;
                c.flight = 1;
                c.pmtu.current = base_mtu;
                if (custom)
                {
                    c.path.window = [](void* p) -> std::uint64_t
                    {
                        // A read itself can shrink a custom window in the middle of a run.
                        return ++static_cast<fixed_rate*>(p)->samples <= 3 ? 65536 : 0;
                    };
                }
                else
                {
                    c.path = engine_access::factory<quic::default_policies>().path();
                }
                CHECK(c.path.builtin_window() == !custom);
                constexpr std::size_t size = 32;
                const auto block = output.acquire_slice(8 * size + base_mtu + 1);
                REQUIRE(block.slab);
                const auto route = route_pin::make(receiver.local_endpoint(), nullptr, test.state, block.slab);
                auto& space = c.application_space(0);
                for (std::size_t i = 0; i < 9; ++i)
                {
                    auto& packet = output.packets.emplace_back();
                    packet.route = route;
                    packet.path_mtu_limited = true;
                    packet.ect0 = i == 6;
                    packet.region = block.bytes.subspan(i * size, i == 8 ? base_mtu + 1 : size);
                    if (i == 7)
                    {
                        packet.region = packet.region.first(size - 1);
                    }
                    std::ranges::fill(packet.region, static_cast<std::byte>(i));
                    auto& q = packet.quic.emplace();
                    q.level = kind::application;
                    q.generation = c.send_generation;
                    q.number = space.next++;
                    q.route_id = c.output_route_id();
                    q.congestion_limited = q.datagram = true;
                    if (!custom && i == 3)
                    {
                        ++q.route_id;
                    }
                    if (!custom && i == 5)
                    {
                        q.ack_path = 0;
                        q.stalls = c.stalls + 1;
                    }
                    space.awaiting_send.push_back(q.number);
                    ++output.queued;
                }
                test.owner->transmit(output);
                while (output.writing)
                {
                    co_await io.yield();
                }
                CHECK(output.finished == 9);
                CHECK(space.awaiting_send.empty());
                CHECK(c.datagram_counts.sent == (custom ? 3 : 6));
                CHECK(c.datagram_counts.rejected_outgoing == (custom ? 6 : 3));
            }
        );
    }
}

TEST_CASE("a native QUIC flush completes a ready datagram before returning to the reactor")
{
    using namespace quic::detail;
    if (pace::udp::batch_access::mode() == pace::udp::batch_mode::single)
    {
        return;
    }
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
            auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
            paced_test_connection test(io);
            auto& c = *test.state;
            c.peer = receiver.local_endpoint();
            attach_native(*test.owner->port, sender);
            test.pending(kind::application, 12);
            test.owner->flush(c);
            const auto& output = *test.owner->port;
            REQUIRE(output.finished == 1);
            CHECK_FALSE(output.writing);
            CHECK(output.packets.empty());
            CHECK(c.space(kind::application).awaiting_send.empty());
            CHECK(c.space(kind::application).sent.contains(0));
            CHECK(c.queued_bytes == 0);
            const auto datagram = co_await receiver.receive(128);
            CHECK(datagram.sender.port == sender.local_endpoint().port);
        }
    );
}
#endif

TEST_CASE("an acknowledged initial window lets a backlogged QUIC path start MTU discovery")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = true;
    c.flush<false>();
    REQUIRE_FALSE(c.pmtu.packet_number);
    REQUIRE(c.pmtu.due > clock::now());
    c.delivered = 10 * base_mtu;
    c.buffered_send = 10 * base_mtu;
    c.flight = test.controller().window;
    c.flush<false>();
    CHECK_FALSE(c.pmtu.packet_number);
    c.flight = 0;
    c.flush<false>();
    REQUIRE(c.pmtu.packet_number);
    CHECK(c.pmtu.current == base_mtu);
    CHECK(test.owner->port->packets.back().quic->purpose == packet_probe::mtu);
}

TEST_CASE("QUIC checks the protected size of a packet carrying a piggybacked ACK")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::application);
    const auto now = clock::now();
    for (std::uint64_t pn = 0; pn < 64; ++pn)
    {
        s.remember(pn * 2, now);
    }
    s.ack_at = now + 10ms;
    c.flight = 1200;
    test.controller().window = 2400;
    test.pending(kind::application, 1120);
    c.flush<false>();
    REQUIRE(test.owner->port->packets.size() == 1);
    CHECK(test.owner->port->packets.front().data.size() == 1149);
    CHECK(c.in_flight() <= 2400);
    CHECK(s.ack_at != never);
}

TEST_CASE("QUIC applies Handshake PTO credit only to the selected probe")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& initial = c.space(kind::initial);
    auto& handshake = c.space(kind::handshake);
    auto first = test.pending(kind::initial, 100, 6);
    auto selected = test.pending(kind::handshake, 100, 6);
    auto unrelated = test.pending(kind::handshake, 100, 6);
    handshake.pending.pop_front();
    selected->queued = false;
    selected->latest_packet = 0;
    handshake.next = 1;
    handshake.last_sent = clock::now() - 2s;
    handshake.sent[0] = {.content = selected, .time = handshake.last_sent, .size = 150};
    c.flight = test.controller().window;
    c.next_send = clock::now() + 1s;
    c.timeout<false>();
    REQUIRE(test.owner->port->packets.size() == 1);
    CHECK(quic::wire::inspect(test.owner->port->packets.front().data, 8).type == kind::handshake);
    REQUIRE(handshake.sent.contains(1));
    CHECK(handshake.sent.at(1).content == selected);
    REQUIRE(initial.pending.size() == 1);
    CHECK(initial.pending.front() == first);
    REQUIRE(handshake.pending.size() == 1);
    CHECK(handshake.pending.front() == unrelated);
}

TEST_CASE("QUIC sends a cross-space Initial PTO probe before the Handshake probe")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    for (auto level : {kind::initial, kind::handshake})
    {
        auto frame = test.pending(level, 100, 6);
        auto& space = c.space(level);
        space.pending.clear();
        frame->queued = false;
        frame->latest_packet = 0;
        space.next = 1;
        space.last_sent = level == kind::initial ? clock::now() - 2s : clock::now();
        space.sent[0] = {.content = frame, .time = space.last_sent, .size = 150};
    }
    c.flight = 300;
    c.timeout<false>();
    const auto& packets = c.primary_port()->packets;
    REQUIRE(packets.size() == 2);
    CHECK(packets[0].quic->level == kind::initial);
    CHECK(packets[1].quic->level == kind::handshake);
}

TEST_CASE("a cancelled QUIC write keeps its original socket through rebind")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io), replacement(io);
            const auto original = test.owner->port;
            auto& c = *test.state;
            test.writer->blocked = true;
            REQUIRE(c.send_on<false>(0, control({1})));
            REQUIRE(test.enqueue_raw(200));
            while (!test.writer->entered)
            {
                co_await io.yield();
            }

            c.candidate = std::make_shared<path_validation>();
            c.candidate->socket = replacement.owner->port;
            c.candidate->peer = c.peer;
            test.owner->alternate = c.candidate->socket;
            c.activate_path();
            test.writer->cancel = true;
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (original->writing || test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK(test.owner->open);
            CHECK(std::ranges::find(replacement.writer->sent, 200) == replacement.writer->sent.end());
            CHECK(test.writer->sent.empty());
            // The old write was submitted, so its cancellation alone cannot rule out delivery.
            quic::wire::ack_frame feedback{.ranges = {{0, 0}}};
            CHECK_NOTHROW(c.ack<false>(kind::application, feedback, false));
            REQUIRE(test.enqueue_raw(300));
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK(std::ranges::find(replacement.writer->sent, 300) != replacement.writer->sent.end());
        }
    );
}

TEST_CASE("QUIC preferred address migration drops queued data and preserves old tuple responses")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server), preferred(io);
            auto& c = *test.state;
            const auto& original = test.owner->port;
            test.owner->preferred_port = preferred.owner->port;
            c.queued = true;
            test.writer->blocked = true;
            REQUIRE(test.enqueue_raw(200));
            while (!test.writer->entered)
            {
                co_await io.yield();
            }
            const auto data = test.pending(kind::application, 900);
            c.flush<false>();
            REQUIRE(c.space(kind::application).sent.contains(0));
            const auto response = control({0x1b, 0, 0, 0, 0, 0, 0, 0, 0});
            REQUIRE(c.send_probe({original, c.peer}, response) == base_mtu);
            c.candidate = std::make_shared<path_validation>();
            c.candidate->socket = test.owner->preferred_port;
            c.candidate->peer = {"127.0.0.2", c.peer.port};
            c.candidate->id = 1;
            c.activate_path();
            CHECK(c.space(kind::application).sent.empty());
            CHECK(c.space(kind::application).pending.front() == data);
            c.flush<false>();
            while (preferred.owner->port->writing)
            {
                co_await io.yield();
            }
            REQUIRE_FALSE(preferred.writer->sent.empty());
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (original->writing)
            {
                co_await io.yield();
            }
            CHECK(test.writer->sent == std::vector<std::size_t>{200, base_mtu});
            CHECK(c.space(kind::application).skipped.contains(0));
        }
    );
}

TEST_CASE("QUIC drops stale candidate writes after activation when another probe is pending")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server), preferred(io);
            auto& c = *test.state;
            auto& s = c.space(kind::application);
            c.queued = true;
            test.owner->preferred_port = preferred.owner->port;
            preferred.writer->blocked = true;
            REQUIRE(preferred.enqueue_raw(200));
            while (!preferred.writer->entered)
            {
                co_await io.yield();
            }

            c.candidate = std::make_shared<path_validation>();
            c.candidate->socket = test.owner->preferred_port;
            c.candidate->peer = {"127.0.0.2", c.peer.port};
            c.candidate->id = ++c.next_route_id;
            c.candidate->migrating = c.candidate->validated = c.candidate->reachable = true;
            c.peer_ids[0].id = c.destination;
            const auto data = test.pending(kind::application, 900);
            c.flush<false>();
            const auto& output = *preferred.owner->port;
            REQUIRE(output.packets.size() == 1);
            REQUIRE(output.packets.front().quic->candidate);
            c.activate_path();
            REQUIRE(s.sent.empty());
            REQUIRE(s.pending.front() == data);

            c.candidate = std::make_shared<path_validation>();
            c.candidate->id = ++c.next_route_id;
            c.candidate->initiated = true;
            preferred.writer->blocked = false;
            preferred.writer->gate.notify();
            while (output.writing)
            {
                co_await io.yield();
            }
            CHECK(preferred.writer->sent == std::vector<std::size_t>{200});
            CHECK(s.skipped.contains(0));
        }
    );
}

TEST_CASE("the QUIC migration fixture unwinds after construction in a coroutine")
{
    const auto run = []
    {
        pace::run(
            [](pace::io_context& io) -> pace::task<void>
            {
                paced_test_connection test(io, quic::detail::role::server);
                throw wire::error(1, "test fixture unwind");
                co_return;
            }
        );
    };
    CHECK_THROWS_AS(run(), wire::error);
}

TEST_CASE("QUIC removes binding waiters on migration and connection shutdown")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, {}, role::server), preferred(io);
    auto& c = *test.state;
    auto& old = *test.owner->port;
    auto& next = *preferred.owner->port;
    test.owner->preferred_port = preferred.owner->port;
    fill_packets(old.packets);
    test.pending(kind::application, 120);
    c.flush<false>();
    REQUIRE(old.waiters.size() == 1);

    c.candidate = std::make_shared<path_validation>();
    c.candidate->socket = test.owner->preferred_port;
    c.candidate->peer = c.peer;
    c.candidate->id = 1;
    c.activate_path();
    CHECK(old.waiters.empty());
    c.flush<false>();
    REQUIRE_FALSE(next.packets.empty());

    fill_packets(next.packets);
    test.pending(kind::application, 120);
    c.next_send = {};
    c.flush<false>();
    REQUIRE(next.waiters.size() == 1);
    old.available();
    CHECK(c.output_blocked);
    c.stop();
    CHECK(next.waiters.empty());
}

TEST_CASE("QUIC retains a selected PTO probe until admission opens")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto level = kind::handshake;
    SUBCASE("full output queue")
    {
        fill_packets(c.primary_port()->packets);
    }
    SUBCASE("full paced batch")
    {
        level = kind::application;
        c.confirmed = true;
        c.pmtu.state = mtu_discovery::phase::complete;
        c.queued_bytes = pacing_burst;
    }
    SUBCASE("local retry delay")
    {
        c.send_retry_at = clock::now() + 1s;
    }
    auto selected = test.pending(level, 100, 6);
    auto unrelated = test.pending(level, 100, 6);
    auto& s = c.space(level);
    s.pending.pop_front();
    selected->queued = false;
    selected->latest_packet = 0;
    s.next = 1;
    s.last_sent = clock::now() - 2s;
    s.sent[0] = {.content = selected, .time = s.last_sent, .size = 150};
    c.flight = test.controller().window;
    c.timeout<false>();
    CHECK(c.backoff == 0);
    REQUIRE(c.pending_pto);
    CHECK(c.pending_pto->probes[0].second == selected);
    CHECK(s.sent.size() == 1);

    c.primary_port()->packets.clear();
    c.primary_port()->available();
    c.queued_bytes = 0;
    c.batch_blocked = false;
    c.send_retry_at = clock::now() - 1ms;
    c.flush<false>();
    CHECK(c.backoff == 1);
    CHECK_FALSE(c.pending_pto);
    REQUIRE(s.sent.contains(1));
    CHECK(s.sent.at(1).content == selected);
    REQUIRE(s.pending.size() == 1);
    CHECK(s.pending.front() == unrelated);
}

TEST_CASE("failed PTO admissions do not retire a multipath QUIC route")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& path = test.add_path(test.owner->port);
    auto& s = path.packets;
    s.next = 1;
    path.recovery.flight = 30;
    s.last_sent = clock::now() - 20s;
    s.sent[0] = {.content = item::make(), .time = s.last_sent, .size = 30};
    for (unsigned admitted = 0; admitted < 3; ++admitted)
    {
        fill_packets(test.owner->port->packets);
        for (unsigned i = 0; i < 4; ++i)
        {
            s.last_sent = clock::now() - 20s;
            c.timeout<false>();
            REQUIRE(c.usable(1));
            CHECK(path.recovery.backoff == admitted);
        }
        test.owner->port->packets.clear();
        test.owner->port->available();
        c.flush<false>();
        CHECK(path.recovery.backoff == admitted + 1);
        CHECK(s.next == admitted + 2);
    }
    s.last_sent = clock::now() - 20s;
    c.timeout<false>();
    CHECK_FALSE(c.usable(1));
}

TEST_CASE("QUIC outstanding frames lose their stream when a backlog is discarded")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = c.queued = true;
    auto& packets = c.space(kind::application);

    auto old = std::make_shared<stream_buffer>();
    for (unsigned i = 0; i <= stream_buffer::ready_limit; ++i)
    {
        c.send_stream(old, pace::as_bytes("x"), false);
    }
    REQUIRE(old->backlog);
    const auto queued = packets.pending.front();
    const auto deferred = old->backlog->front();
    CHECK_FALSE(queued->abandoned());
    CHECK_FALSE(deferred->abandoned());
    const std::weak_ptr<stream_buffer> lifetime = old;
    old.reset();
    REQUIRE(lifetime.expired());
    CHECK(queued->abandoned());
    CHECK(deferred->abandoned());

    // A replacement can have the same ID following a rejected early flight.
    // Copies of the old frames must not attach to it or consume its ready slots.
    const auto replacement = std::make_shared<stream_buffer>();
    c.send_stream(replacement, pace::as_bytes("next"), true);
    auto copy = deferred->stream;
    CHECK(copy.expired());
    CHECK(copy.get() == nullptr);
    const auto buffered = c.buffered_send;
    c.settle(packets.pop_pending());
    CHECK(c.buffered_send == buffered);
    CHECK(replacement->acknowledged == 0);
    CHECK(replacement->ready_frames == 1);
    CHECK_FALSE(packets.pending.back()->abandoned());
}

TEST_CASE("QUIC final acknowledgment can retire the last stream owner")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = c.queued = true;
    c.remote.max_bidi = 1;
    auto stream = c.new_stream(quic::stream_type::bidirectional);
    REQUIRE(stream);
    stream->final_size = 0;
    c.send_stream(stream, pace::as_bytes("one"), true);
    const auto frame = c.space(kind::application).pop_pending();
    c.release(*stream);
    const std::weak_ptr<stream_buffer> lifetime = stream;
    stream.reset();
    REQUIRE_FALSE(lifetime.expired());
    c.settle(frame);
    CHECK(lifetime.expired());
    CHECK(frame->abandoned());
    CHECK(c.buffered_send == 0);
    c.settle(frame);
    CHECK(c.buffered_send == 0);
}

TEST_CASE("QUIC packet bundles count skipped queue slots but only own live reliable frames")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& packets = c.space(kind::application);
    const auto first = test.pending(kind::application, 8);
    test.pending(kind::application, 6)->done = true;
    auto reset = std::make_shared<stream_buffer>();
    reset->send_reset = true;
    const auto abandoned = test.pending(kind::application, 5);
    abandoned->stream = reset->observe();
    abandoned->bytes = 1;
    c.abandon_floor = 1;
    const auto second = test.pending(kind::application, 10);
    const auto third = test.pending(kind::application, 12);
    test.pending(kind::application, 8)->done = true;
    test.pending(kind::application, 3)->unreliable = true;
    test.pending(kind::application, 1);

    const auto [single, one] = c.bundle(packets, 17);
    CHECK(abandoned->done);
    CHECK(single == first);
    CHECK(one == 1);
    std::size_t ready_bytes = 18;
    const auto [pair, four] = c.bundle(packets, 18, &ready_bytes);
    CHECK(ready_bytes == 0);
    CHECK(four == 4);
    REQUIRE(pair->parts.size() == 2);
    CHECK(pair->parts[0] == first);
    CHECK(pair->parts[1] == second);
    CHECK(pair->frame_size() == 18);
    const auto [all, six] = c.bundle(packets, 1200);
    CHECK(six == 6);
    REQUIRE(all->parts.size() == 3);
    CHECK(all->parts[0] == first);
    CHECK(all->parts[1] == second);
    CHECK(all->parts[2] == third);
    CHECK(all->frame_size() == 30);
    CHECK(packets.pending.size() == 8);
}

TEST_CASE("QUIC sends a ready bundle in order only after the complete packet is admitted")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            auto& port = *test.owner->port;
            auto& space = c.space(kind::application);
            port.batched = port.writing = true;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.confirmed = c.queued = true;
            c.remote.max_bidi = 16;
            c.remote.max_data = c.remote.bidi_remote = stream_window;
            const auto body = std::string(29, 'x');
            std::array<std::shared_ptr<stream_buffer>, 16> streams;
            for (auto& stream : streams)
            {
                stream = c.new_stream(quic::stream_type::bidirectional);
                REQUIRE(stream);
                c.send_stream(stream, pace::as_bytes(body), true);
            }
            const auto before = space.pending;
            const auto room = c.send_mtu(0) - short_header_budget;
            std::size_t length = 0;
            const auto [packet, count] = c.bundle(space, room, &length);
            REQUIRE(count == streams.size());
            CHECK(packet->parts.empty());
            CHECK(length == streams.size() * before.front()->encoded_size());
            CHECK(before.front().use_count() == 2);

            // An occupied writer must leave every original ready slot intact.
            port.jumbo_slots = local_port::limit;
            c.flush<false>();
            CHECK(port.packets.empty());
            CHECK(space.sent.empty());
            CHECK(space.pending == before);
            for (const auto& frame : space.pending)
            {
                CHECK(frame->queued);
                CHECK(frame->scheduled);
                CHECK_FALSE(frame->transmitted());
                CHECK(frame->stream.get()->ready_frames == 1);
            }
            port.jumbo_slots = 0;
            c.clear_output_waiter();

            bool limited = false;
            SUBCASE("all frames share a packet and yield their own ACK credit")
            {
            }
            SUBCASE("a window that only fits the first frame preserves the other slots")
            {
                limited = true;
                test.controller().window = c.pending_packet_size(kind::application, before.front());
            }
            c.flush<false>();
            REQUIRE(port.packets.size() == 1);
            REQUIRE(space.sent.size() == 1);
            const auto& sent = space.sent.at(0);
            const auto& content = sent.content;
            CHECK(sent.limited == !limited);
            CHECK_FALSE(content->queued);
            if (limited)
            {
                CHECK(content == before.front());
                REQUIRE(space.pending.size() == before.size() - 1);
                CHECK(space.pending.front() == before[1]);
                CHECK_FALSE(before[1]->transmitted());
                CHECK(streams[1]->ready_frames == 1);
                co_return;
            }

            CHECK(space.pending.empty());
            REQUIRE(content->parts.size() == before.size());
            CHECK(content->frame_size() == length);
            port.protect_front();
            auto key = wire::protection::initial(c.version, c.destination, false, pace::crypto::direction::decrypt);
            const auto decoded = key.open(port.packets.front().payload(), 1 + c.destination.size(), 0);
            REQUIRE(decoded);
            wire::reader input{decoded->payload};
            for (std::size_t i = 0; i < streams.size(); ++i)
            {
                const auto& frame = content->parts[i];
                CHECK(frame == before[i]);
                CHECK_FALSE(frame->queued);
                CHECK_FALSE(frame->scheduled);
                CHECK(frame->latest_packet == 0);
                CHECK(streams[i]->ready_frames == 0);
                const auto parsed = wire::read_frame(input, kind::application);
                const auto* part = std::get_if<wire::stream_frame>(&parsed);
                REQUIRE(part);
                CHECK(part->stream_id == streams[i]->id);
                CHECK(part->fin);
                CHECK(pace::as_string_view(part->data) == body);
            }
            CHECK(input.rest.empty());
            CHECK(c.buffered_send == streams.size() * body.size());
            // A probe might acknowledge one member before the original packet.
            c.settle(content->parts.front());
            CHECK(c.buffered_send == (streams.size() - 1) * body.size());
            c.settle(content);
            CHECK(c.buffered_send == 0);
            for (const auto& stream : streams)
            {
                CHECK(stream->fin_acked);
                CHECK(stream->acknowledged == body.size());
            }
            co_return;
        }
    );
}

TEST_CASE("QUIC aligns a rotated bulk run after the last packet of another stream")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto native = pace::udp::bind(io, {"127.0.0.1", 0});
            paced_test_connection test(io);
            auto& port = *test.owner->port;
            attach_native(port, native);
            port.writing = true;
            auto& c = *test.state;
            c.confirmed = c.queued = true;
            c.delivered = stream_window;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.remote.max_bidi = 2;
            c.remote.max_data = connection_window;
            c.remote.bidi_remote = stream_window;
            stream_state bulk;
            bulk.owner = test.state;
            bulk.data = c.new_stream(quic::stream_type::bidirectional);
            const auto other = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(bulk.data);
            REQUIRE(other);
            auto data = std::make_shared<const std::string>(32000, 'x');
            REQUIRE(write_stream(bulk, {}, pace::as_bytes(*data), true, &data) == data->size());
            const std::string prefix(340, 'p');
            c.send_stream(other, pace::as_bytes(prefix), true);
            constexpr auto slots = stream_buffer::ready_limit;
            auto& space = c.space(kind::application);
            REQUIRE(space.pending.size() == slots + 1);
            const auto full = c.pending_packet_size(kind::application, space.pending.front());
            const auto last = c.pending_packet_size(kind::application, space.pending.back());
            bool limited = false;
            SUBCASE("the shared packet fits the window")
            {
            }
            SUBCASE("the other stream may finish on its own")
            {
                limited = true;
                test.controller().window = slots * full + last;
            }
            c.flush<false>();
            REQUIRE(port.packets.size() >= slots + 1);
            CHECK(c.buffered_send == data->size() + prefix.size());
            if (limited)
            {
                CHECK(port.packets.size() == slots + 1);
                CHECK(c.flight == test.controller().window);
                CHECK(port.packets[slots].payload().size() == last);
                REQUIRE_FALSE(space.pending.empty());
                CHECK(space.pending.front()->stream.get() == bulk.data.get());
                co_return;
            }

            REQUIRE(space.pending.empty());
            REQUIRE(space.sent.size() == port.packets.size());
            REQUIRE(space.sent.at(slots).content->parts.size() == 2);
            port.protect_front();
            auto key = wire::protection::initial(c.version, c.destination, false, pace::crypto::direction::decrypt);
            std::string received;
            std::size_t endings = 0;
            for (std::size_t i = 0; i < port.packets.size(); ++i)
            {
                const auto packet = port.packets[i].payload();
                if (i + 1 < port.packets.size())
                {
                    CHECK(packet.size() == full);
                }
                const auto decoded = key.open(packet, 1 + c.destination.size(), i);
                REQUIRE(decoded);
                wire::reader input{decoded->payload};
                while (!input.rest.empty())
                {
                    const auto frame = wire::read_frame(input, kind::application);
                    const auto* part = std::get_if<wire::stream_frame>(&frame);
                    REQUIRE(part);
                    if (part->stream_id == other->id)
                    {
                        CHECK(i == slots);
                        CHECK(pace::as_string_view(part->data) == prefix);
                        CHECK(part->fin);
                        ++endings;
                    }
                    else
                    {
                        CHECK(part->stream_id == bulk.data->id);
                        CHECK(part->offset == received.size());
                        received.append(pace::as_string_view(part->data));
                        CHECK(part->fin == (received.size() == data->size()));
                    }
                }
            }
            CHECK(endings == 1);
            CHECK(received == *data);
            for (std::size_t i = port.packets.size(); i > 0; --i)
            {
                c.settle(space.sent.at(i - 1).content);
            }
            CHECK(c.buffered_send == 0);
            CHECK(bulk.data->acknowledged == data->size());
            CHECK(bulk.data->fin_acked);
            CHECK(other->fin_acked);
            co_return;
        }
    );
}

TEST_CASE("QUIC sends a full packet before deciding whether the next frames can share the window")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.pmtu.current = ethernet_payload;
    const auto full = test.pending(kind::application, ethernet_payload - short_header_budget);
    const auto first = test.pending(kind::application, 100);
    const auto second = test.pending(kind::application, 200);
    auto& packets = c.space(kind::application);
    bool pair = true;
    SUBCASE("bundle fits")
    {
    }
    SUBCASE("only one frame fits")
    {
        pair = false;
        test.controller().window =
            c.pending_packet_size(kind::application, full) + c.pending_packet_size(kind::application, first);
    }
    c.flush<false>();
    REQUIRE(packets.sent.size() == 2);
    CHECK(packets.sent.at(0).content == full);
    CHECK_FALSE(full->queued);
    CHECK_FALSE(first->queued);
    const auto& sent = packets.sent.at(1).content;
    if (pair)
    {
        REQUIRE(sent->parts.size() == 2);
        CHECK(sent->parts[0] == first);
        CHECK(sent->parts[1] == second);
        CHECK_FALSE(second->queued);
        CHECK(packets.pending.empty());
    }
    else
    {
        CHECK(sent == first);
        REQUIRE(packets.pending.size() == 1);
        CHECK(packets.pending.front() == second);
        CHECK(second->queued);
        CHECK_FALSE(second->transmitted());
    }
}

TEST_CASE("QUIC gathers reliable frames into the protected datagram and retains their individual payloads")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto first = test.pending(kind::application, 20);
    auto second = test.pending(kind::application, 30);
    c.flush<false>();
    auto& packets = c.space(kind::application);
    REQUIRE(packets.sent.size() == 1);
    const auto& bundled = packets.sent.begin()->second.content;
    CHECK(bundled->data.empty());
    REQUIRE(bundled->parts.size() == 2);
    const auto& datagram = test.owner->port->packets.front().data;
    const auto header = quic::wire::inspect(datagram, c.destination.size());
    auto key = quic::wire::protection::initial(c.version, c.destination, false, pace::crypto::direction::decrypt);
    const auto plain = key.open(datagram, header.number_offset, 0);
    REQUIRE(plain);
    auto expected = first->data;
    quic::wire::append(expected, second->data);
    CHECK(plain->payload == expected);
    CHECK(bundled->frame_size() == expected.size());
}

TEST_CASE("QUIC PTO rebuilds a bundle after STOP_SENDING abandons one stream")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = true;
    c.pmtu.state = mtu_discovery::phase::complete;
    auto stopped = std::make_shared<stream_buffer>();
    auto live = std::make_shared<stream_buffer>();
    stopped->id = 0;
    live->id = 4;
    c.streams.insert(stopped);
    c.streams.insert(live);
    auto& s = c.space(kind::application);
    c.send_stream(stopped, pace::as_bytes("a"), false, kind::application);
    c.send_stream(live, pace::as_bytes("b"), false, kind::application);
    REQUIRE(s.pending.size() == 2);
    const auto first = s.pending.front();
    const auto second = s.pending.back();
    c.flush<false>();
    REQUIRE(s.sent.size() == 1);
    REQUIRE(s.sent.at(0).content->parts.size() == 2);
    frame_context context{kind::application};
    c.on_frame<false>(context, quic::wire::stop_sending_frame{.stream_id = 0});
    REQUIRE(stopped->send_reset);
    // The stopped stream's share of the send buffer returns at once; its frame is dropped when it comes up again.
    CHECK(c.buffered_send == 1);
    test.controller().window = c.flight;
    s.last_sent = clock::now() - 2s;
    c.timeout<false>();
    REQUIRE(s.sent.contains(1));
    const auto& probe = s.sent.at(1).content;
    CHECK(probe->data == second->data);
    REQUIRE(probe->parts.size() == 1);
    CHECK(probe->parts.front() == second);
    CHECK(first->done);
}

TEST_CASE("client Initial output is invalidated at the first completed Handshake write")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            pace::udp::socket sink(io, {"127.0.0.1", 0});
            bool suspended = false;
            SUBCASE("an Initial ACK queues behind a suspended Handshake")
            {
                suspended = true;
            }
            SUBCASE("both packets are available to the native writer")
            {
                auto sockets = quic::detail::engine_access::factory<quic::default_policies>();
                test.owner->port = quic::detail::engine::bind(io, sockets, {"127.0.0.1", 0}, 0);
                c.peer = sink.local_endpoint();
            }
            REQUIRE(c.send_packet<false>(kind::handshake, control({1})));
            const auto handshake_size = c.sent_bytes;
            if (suspended)
            {
                test.writer->blocked = true;
                while (!test.writer->entered)
                {
                    co_await io.yield();
                }
            }
            REQUIRE(c.send_packet<false>(kind::initial, control({2, 0, 0, 0, 0})));
            REQUIRE(c.sent_bytes > handshake_size);
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK_FALSE(c.key(kind::initial).tx);
            CHECK(c.traffic.packets_sent == 1);
            CHECK(c.sent_bytes == handshake_size);
            if (suspended)
            {
                CHECK(test.writer->sent.size() == 1);
            }
        }
    );
}

TEST_CASE("a long QUIC Initial token cannot cause an immediate congestion retry")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.token.resize(1050);
    auto frame = test.pending(kind::initial, 1);
    test.controller().window = base_mtu - 1;
    c.flush<false>();
    CHECK(c.space(kind::initial).pending.size() == 1);
    CHECK(c.expiry > clock::now());
    test.controller().window = c.pending_packet_size(kind::initial, frame);
    c.flush<false>();
    REQUIRE(c.primary_port()->packets.size() == 1);
    CHECK(c.primary_port()->packets.front().data.size() == test.controller().window);
    CHECK(c.space(kind::initial).pending.empty());
}

TEST_CASE("QUIC splits retransmitted Initial CRYPTO to make room for a Retry token")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.connected = false;
    c.original = c.destination;
    c.source.assign(8, std::byte{0x22});
    const buffer crypto(segment, std::byte{0x44});
    c.submit({pace::tls::encryption_level::initial, crypto});
    c.flush<false>();
    REQUIRE(c.space(kind::initial).sent.size() == 1);

    const buffer retry_cid(8, std::byte{0x33}), token(1050, std::byte{0x55});
    auto retry = wire::prefix(kind::retry, c.version, c.source, retry_cid);
    wire::append(retry, token);
    wire::append(retry, wire::retry_tag(c.version, c.original, retry));
    const auto route = c.route_for(0);
    c.receive<false>(wire::inspect(retry, 8), retry, route);
    REQUIRE(c.token == token);
    const auto& s = c.space(kind::initial);
    for (unsigned batch = 0; batch < 3 && !s.pending.empty(); ++batch)
    {
        c.next_send = {};
        c.flush<false>();
    }
    REQUIRE(s.pending.empty());
    REQUIRE(s.sent.size() > 1);
    buffer reassembled;
    for (const auto& [number, packet] : s.sent)
    {
        CHECK(packet.size == base_mtu);
        wire::reader reader{packet.content->data};
        const auto frame = std::get<wire::crypto_frame>(wire::read_frame(reader, kind::initial));
        CHECK(frame.offset == reassembled.size());
        wire::append(reassembled, frame.data);
    }
    CHECK(reassembled == crypto);
}

TEST_CASE("QUIC trims older Initial ACK ranges to fit a long Retry token")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& s = c.space(kind::initial);
    c.source.assign(8, std::byte{0x22});
    c.token.assign(1050, std::byte{0x55});
    const auto now = clock::now();
    for (std::uint64_t i = 0; i < 64; ++i)
    {
        REQUIRE(s.remember(66 * i, now, 2));
    }
    s.ack_at = now;
    c.flush<false>();
    const auto& output = *test.owner->port;
    REQUIRE(output.packets.size() == 1);
    const auto& packet = output.packets.front().data;
    REQUIRE(packet.size() == base_mtu);
    const auto header = wire::inspect(packet, 8);
    CHECK(std::ranges::equal(header.token, c.token));
    auto rx = wire::protection::initial(c.version, c.destination, false, pace::crypto::direction::decrypt);
    const auto plain = rx.open(packet, header.number_offset, 0);
    REQUIRE(plain);
    wire::reader reader{plain->payload};
    const auto ack = std::get<wire::ack_frame>(wire::read_frame(reader, kind::initial));
    CHECK(ack.ecn == ecn_counts{64, 0, 0});
    REQUIRE(ack.ranges.size() > 1);
    REQUIRE(ack.ranges.size() < s.received.size());
    for (std::size_t i = 0; i < ack.ranges.size(); ++i)
    {
        CHECK(ack.ranges[i].first == 66 * (63 - i));
        CHECK(ack.ranges[i].last == ack.ranges[i].first);
    }
    CHECK(reader.rest.size() < 3); // Another range would require a two-byte gap and a one-byte length.
    CHECK(s.ack_at == never);
}

TEST_CASE("QUIC bounds retries when the writer definitively rejects a minimum Initial")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.queued = true;
            c.token.resize(1050);
            test.writer->reject_all = true;
            test.pending(kind::initial, 1);
            for (unsigned attempt = 0; attempt < 3; ++attempt)
            {
                c.send_retry_at = clock::now() - 1ms;
                c.flush<false>();
                REQUIRE(c.primary_port()->packets.size() == 1);
                while (c.primary_port()->writing)
                {
                    co_await io.yield();
                }
                if (attempt < 2)
                {
                    CHECK(c.open);
                    CHECK(c.send_retry_at != never);
                }
            }
            CHECK_FALSE(c.open);
            CHECK(c.failure);
        }
    );
}

TEST_CASE("QUIC version negotiation drops PTO data from the replaced handshake attempt")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.connected = false;
    c.start("localhost");
    c.flush<false>();
    c.send_retry_at = clock::now() + 1s;
    c.select_pto(kind::initial, 0, false);
    c.send_pending_pto<false>(0);
    REQUIRE(c.pending_pto);
    const auto old_hello = c.pending_pto->probes.front().second;
    auto stale = std::make_unique<pto_round>(*c.pending_pto);

    auto vn = wire::prefix(kind::negotiation, 0, c.source, c.original);
    wire::integer(vn, 4, wire::v2);
    c.receive<false>(wire::inspect(vn, 8), vn, c.route_for(0));
    REQUIRE(c.version == wire::v2);
    CHECK_FALSE(c.pending_pto);
    c.pending_pto = std::move(stale);
    c.send_retry_at = never;
    c.flush<false>();
    CHECK_FALSE(c.pending_pto);
    CHECK(c.backoff == 0);
    const auto& s = c.space(kind::initial);
    REQUIRE_FALSE(s.sent.empty());
    CHECK(s.sent.begin()->second.content != old_hello);
}

TEST_CASE("QUIC postpones a deadline without running early recovery")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            const auto start = clock::now();
            c.send_retry_at = start + 2ms;
            c.refresh();
            REQUIRE(c.armed_expiry == c.send_retry_at);
            c.send_retry_at = start + 1s;
            c.refresh();
            REQUIRE(c.expiry == c.send_retry_at);
            CHECK(c.armed_expiry == start + 2ms);
            co_await io.sleep_for(5ms);
            CHECK(c.armed_expiry == c.send_retry_at);
            CHECK(c.send_retry_at == start + 1s);
            c.send_retry_at = start + 100ms;
            c.refresh();
            CHECK(c.armed_expiry == c.send_retry_at);
        }
    );
}

TEST_CASE("QUIC refresh arms a retry that became due after flush deferred output")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    test.add_path(test.owner->port);
    test.pending(kind::application, 50);
    c.application_send_at = never;
    c.send_retry_at = clock::now() - 1ms;
    c.refresh();
    CHECK(c.expiry == c.send_retry_at);
    c.timeout<false>();
    CHECK(c.send_retry_at == never);
    CHECK(c.space(kind::application).pending.empty());
    REQUIRE(c.primary_port()->packets.size() == 1);
}

TEST_CASE("a blocked QUIC binding does not hold back another socket on the engine")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io), extra(io);
            auto& c = *test.state;
            const auto& port = extra.owner->port;
            test.owner->path_sockets.emplace(1, port);
            test.add_path(port);
            test.writer->blocked = true;
            REQUIRE(c.send_on<false>(0, control({1})));
            while (!test.writer->entered)
            {
                co_await io.yield();
            }
            SUBCASE("the primary path's paced batch is full")
            {
                c.queued_bytes = pacing_burst;
            }
            SUBCASE("the primary socket's output queue is full")
            {
                fill_packets(test.owner->port->packets);
            }
            test.pending(kind::application, 100);
            c.flush<false>();
            co_await io.yield();
            CHECK(c.space(kind::application).pending.empty());
            CHECK(test.writer->sent.empty());
            CHECK(extra.writer->sent.size() == 1);
            test.owner->port->packets.clear();
            test.owner->port->available();
            test.writer->blocked = false;
            test.writer->gate.notify();
        }
    );
}

TEST_CASE("QUIC rechecks congestion after waiting to submit a UDP datagram")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket shared(io, {"127.0.0.1", 0}), sink(io, {"127.0.0.1", 0});
            paced_test_connection test(io, quic::io::injected::share(shared));
            auto& c = *test.state;
            c.peer = sink.local_endpoint();
            auto frame = test.pending(kind::application, 900);
            pace::udp::send_test_access::hold(shared);
            c.flush<false>();
            co_await io.yield();
            REQUIRE(c.primary_port()->packets.empty()); // The writer is waiting inside UDP.
            REQUIRE(c.primary_port()->writing);
            test.controller().window = 0;
            auto ping = item::make(transmission{.data = control({1}), .queued = false});
            REQUIRE(c.send_packet<false>(kind::application, ping->data, ping, nullptr, {}, packet_probe::pto));
            REQUIRE(c.send_packet<false>(kind::application, control({2, 0, 0, 0, 0})));
            pace::udp::send_test_access::release(shared);
            while (c.primary_port()->writing)
            {
                co_await io.yield();
            }
            CHECK(c.traffic.packets_sent == 2);
            CHECK(c.flight == 30);
            REQUIRE(c.space(kind::application).pending.size() == 1);
            CHECK(c.space(kind::application).pending.front() == frame);
        }
    );
}

TEST_CASE("jumbo QUIC datagrams count against the socket writer's existing byte budget")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& output = *test.owner->port;
    output.writing = true;
    constexpr std::size_t size = 32 * ethernet_payload;
    for (std::size_t i = 0; i < local_port::limit / 32; ++i)
    {
        REQUIRE(test.owner->send(test.state->peer, buffer(size)));
    }
    CHECK(output.packets.size() == local_port::limit / 32);
    CHECK_FALSE(test.owner->send(test.state->peer, buffer(1)));
    test.owner->close();
    CHECK(output.jumbo_slots == 0);
}

TEST_CASE("QUIC reuses completed packet storage within a fixed per-socket budget")
{
    using namespace quic::detail;
    local_port output;
    buffer sent(1472, std::byte{0xf3});
    const auto* address = sent.data();
    output.recycle(sent);
    CHECK(output.cached == 1);
    CHECK(output.take_buffer(2049).empty());
    auto packet = quic::wire::prefix(kind::application, quic::wire::v1, {}, {}, 1000, output.take_buffer(1001));
    CHECK(packet.data() == address);
    CHECK(packet == buffer{std::byte{0x40}});
    CHECK(output.cached == 0);
    const auto maximum = output.sent_buffers.size();
    for (std::size_t i = 0; i < maximum + 1; ++i)
    {
        buffer small(64);
        output.recycle(small);
    }
    CHECK(output.cached == maximum);
    auto first = output.take_buffer(64);
    REQUIRE_FALSE(first.empty());
    buffer jumbo(16384);
    output.recycle(jumbo);
    CHECK(output.cached == maximum - 1);
}

TEST_CASE("QUIC bounds completed packet storage independently on each port of a context")
{
    using namespace quic::detail;
    using profile = pace::resource_profile;
    for (const auto& [selected, expected] : std::array{
             std::pair{profile::throughput, 64U},
             std::pair{profile::low_memory, 8U},
             std::pair{profile::low_cpu, 64U},
             std::pair{profile::balanced, 32U},
         })
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io({}, selected);
        auto owner = std::make_shared<engine>(
            io,
            pace::udp::endpoint{"127.0.0.1", 0},
            std::make_shared<configuration>(pace::tls::config{}, role::client),
            quic::detail::engine_access::factory<quic::default_policies>()
        );
        auto other = owner->open_port({"127.0.0.1", 0});
        for (const auto& port : {owner->port, other})
        {
            for (std::size_t i = 0; i <= port->sent_buffers.size(); ++i)
            {
                buffer sent(2048);
                port->recycle(sent);
            }
            CHECK(port->cached == expected);
            std::size_t retained = 0;
            for (const auto& bytes : port->sent_buffers)
            {
                retained += bytes.capacity();
            }
            CHECK(retained == expected * 2048);
        }
        CHECK(owner->port->take_buffer(1200).capacity() == 2048);
        CHECK(owner->port->cached == expected - 1);
        CHECK(other->cached == expected);
    }
}

TEST_CASE("a jumbo QUIC MTU probe can follow queued data within its congestion window")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = true;
    c.start_mtu(0, false, true);
    c.pmtu.target = 20000;
    test.pending(kind::application, 1000);
    c.pmtu.due = never;
    c.flush<false>();
    REQUIRE(c.queued_bytes > 0);
    c.next_send = {};
    c.pmtu.due = clock::now();
    test.controller().window = c.flight + c.pmtu.target - 1;
    c.probe_mtu<false>(0, clock::now());
    REQUIRE_FALSE(c.pmtu.packet_number);
    ++test.controller().window;
    c.probe_mtu<false>(0, clock::now());
    REQUIRE(c.pmtu.packet_number);
    CHECK_FALSE(c.batch_blocked);
    CHECK(c.primary_port()->packets.back().payload().size() == c.pmtu.target);
}

TEST_CASE("QUIC confirms each jumbo probe before increasing the packet size")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.queued = c.confirmed = true;
            c.remote.max_udp = 1300;
            c.start_mtu(0, false, true);
            CHECK(c.pmtu.ceiling == 1300);
            c.remote.max_udp = 65527;
            c.start_mtu(0, false, true);
            REQUIRE(c.pmtu.ceiling == 1472);
            c.pmtu.ceiling = c.pmtu.upper = 20000; // Model a larger interface and a smaller peer limit.
            for (auto target : {1252U, 1472U, 2944U, 5888U, 11776U, 20000U})
            {
                REQUIRE(c.pmtu.target == target);
                c.next_send = {};
                c.probe_mtu<false>(0, clock::now());
                REQUIRE(c.pmtu.packet_number);
                while (c.primary_port()->writing)
                {
                    co_await io.yield();
                }
                REQUIRE(test.writer->sent.back() == target);
                CHECK(c.in_flight() == target);
                const auto number = *c.pmtu.packet_number;
                quic::wire::ack_frame ack{};
                ack.ranges.push_back({number + 1, number + 1});
                c.ack_mtu(0, ack, clock::now());
                CHECK(c.pmtu.current < target);
                ack.ranges.front() = {number, number};
                c.ack_mtu(0, ack, clock::now());
                CHECK(c.pmtu.current == target);
            }
            CHECK(c.pmtu.state == mtu_discovery::phase::complete);
            test.controller().window = 8192;
            CHECK(c.packetization_mtu(0) == 8192);
            CHECK(c.send_mtu(0) == 20000);
            for (unsigned i = 0; i < mtu_discovery::max_probes; ++i)
            {
                c.lost_large_packet(0, 8192);
            }
            CHECK(c.pmtu.current == base_mtu);
        }
    );
}

TEST_CASE("missing base MTU acknowledgments preserve the path until a definitive size error")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = true;
    c.start_mtu();
    const auto now = c.pmtu.due;
    c.pmtu.packet_number = 0;
    c.pmtu.attempts = mtu_discovery::max_probes;
    c.probe_mtu<false>(0, now);
    REQUIRE(c.open);
    CHECK_FALSE(c.pmtu.packet_number);
    CHECK(c.pmtu.current == base_mtu);
    CHECK(c.pmtu.target == base_mtu);
    CHECK(c.pmtu.attempts == 0);
    CHECK(c.pmtu.due > now);
    CHECK(c.pmtu.due != never);
    c.probe_mtu<false>(0, c.pmtu.due);
    REQUIRE(c.pmtu.packet_number);
    c.reject_mtu(0, clock::now(), true);
    CHECK_FALSE(c.open);
    REQUIRE(c.failure);
    CHECK_THROWS_AS(std::rethrow_exception(c.failure), wire::error);
}

TEST_CASE("QUIC PMTU attempts start at submission and use definitive size evidence")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.queued = true;
            c.confirmed = true;
            c.start_mtu();
            using phase = mtu_discovery::phase;
            REQUIRE(c.pmtu.state == phase::base);

            const auto& output = *c.primary_port();
            for (unsigned attempt = 0; attempt <= mtu_discovery::max_probes; ++attempt)
            {
                test.controller().window = base_mtu;
                c.probe_mtu<false>(0, clock::now());
                REQUIRE(c.pmtu.packet_number);
                CHECK(c.pmtu.attempts == 0);
                CHECK(c.pmtu.due == never);
                test.controller().window = 0;
                while (output.writing)
                {
                    co_await io.yield();
                }
                CHECK_FALSE(c.pmtu.packet_number);
                CHECK(c.pmtu.attempts == 0);
                CHECK(c.open);
            }
            test.controller().window = 10 * base_mtu;
            test.writer->blocked = true;
            c.probe_mtu<false>(0, clock::now());
            while (!test.writer->entered)
            {
                co_await io.yield();
            }
            CHECK(c.pmtu.attempts == 1);
            CHECK(c.pmtu.due != never);
            test.writer->blocked = false;
            test.writer->gate.notify();
            while (output.writing)
            {
                co_await io.yield();
            }
            CHECK(test.writer->sent == std::vector<std::size_t>{base_mtu});

            c.start_mtu(0, true, true);
            REQUIRE(c.pmtu.state == phase::search);
            const auto rejected = c.pmtu.target;
            c.next_send = {};
            test.writer->reject = true;
            c.probe_mtu<false>(0, clock::now());
            REQUIRE(c.pmtu.packet_number);
            while (output.writing)
            {
                co_await io.yield();
            }
            CHECK_FALSE(c.pmtu.packet_number);
            CHECK(c.pmtu.upper == rejected - 1);
            CHECK(c.pmtu.target < rejected);
            CHECK(c.traffic.packets_lost == 0);
            CHECK(c.open);
        }
    );
}

TEST_CASE("native QUIC applies a custom post-authentication pacing rate when packets are lost")
{
    settings config;
    network_log::clear(true);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<fixed_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            client.congestion().rate = 200000;
            auto start = quic::cc::clock::now();
            auto stream = co_await client.open_stream();
            const std::string message(64000, 'x');
            co_await stream.write_all(pace::as_bytes(message));
            auto rx = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(rx, message.size())) == message);
            auto elapsed = quic::cc::clock::now() - start;
            CHECK(elapsed >= 275ms);
            CHECK(elapsed < 3s);
            CHECK(client.congestion().losses > 0);
        }
    );
}

TEST_CASE("a cached NEW_TOKEN validates the next connection from a new client port")
{
    network_log::clear(false);
    settings config;
    config.server_transport.require_retry = true;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            unsigned retries{};
            for (unsigned i = 0; i < 2; ++i)
            {
                quic::basic_connection<policies> client(io, config.client, config.client_transport);
                co_await client.connect(server.local_endpoint(), "localhost");
                auto peer = co_await server.accept();
                auto reply = co_await peer.open_stream();
                co_await reply.write_all(pace::as_bytes("ok"));
                auto stream = co_await client.accept_stream();
                CHECK(pace::as_string_view(co_await pace::read_exact(stream, 2)) == "ok");
                if (i == 0)
                {
                    retries = network_log::retries;
                    REQUIRE(retries > 0);
                }
                else
                {
                    CHECK(network_log::retries == retries);
                }
            }
        }
    );
}

#if defined(PACE_HAS_HTTP3) && defined(PACE_HAS_HTTP_CLIENT)
TEST_CASE("HTTP/3 URL calls and client pools share v2 transport settings and a Retry token cache")
{
    network_log::clear(false);
    settings config;
    config.server.alpn = {"h3"};
    config.client.alpn = {"h3"};
    config.server_transport.require_retry = true;
    constexpr auto v2 = pace::quic::version::v2;
    config.client_transport.versions = {v2};
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto url = "https://127.0.0.1:" + std::to_string(server.local_endpoint().port) + "/";
            unsigned accepted = 0;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            for (;;)
                            {
                                auto peer = co_await server.accept();
                                ++accepted;
                                CHECK(peer.negotiated_version() == v2);
                                (void)group.spawn(
                                    pace::http3::serve_connection(
                                        std::move(peer),
                                        pace::http::make_handler([] { return pace::http::text("ok"); })
                                    )
                                );
                            }
                        }
                    );
                    const auto first = co_await pace::http3::async_get(
                        io,
                        config.client,
                        url,
                        {},
                        {.transport = &config.client_transport}
                    );
                    REQUIRE(first.body == "ok");
                    const auto retries = network_log::retries;
                    REQUIRE(retries > 0);
                    pace::http::client pool(
                        io,
                        {.version = pace::http::protocol::http3,
                         .max_idle_connections = 0,
                         .http3_tls = config.client,
                         .http3_transport = config.client_transport}
                    );
                    for (int i = 0; i < 2; ++i)
                    {
                        const auto response = co_await pool.get(url);
                        CHECK(response.body == "ok");
                    }
                    CHECK(accepted == 3);
                    CHECK(network_log::retries == retries);
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("native QUIC times out idle streams and retains a shared listener")
{
    settings config;
    config.server_transport.idle_timeout = 100ms;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            for (const auto invalid : {-1ms, 0ms})
            {
                auto options = config.server_transport;
                options.idle_timeout = invalid;
                CHECK_THROWS_AS(quic::listener(io, {"127.0.0.1", 0}, config.server, options), std::invalid_argument);
            }
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto pending = co_await pace::as_result(peer.accept_stream());
            REQUIRE_FALSE(pending);
            CHECK(pending.error() == std::errc::connection_aborted);
            CHECK_FALSE(peer.is_open());
            CHECK(server.is_open());
        }
    );
}

TEST_CASE("QUIC credits small reads without a clock lookup until either window needs an update")
{
    using namespace quic::detail;

    struct timed_engine : engine
    {
        using engine::engine;
        mutable unsigned reads{};
        stamp current{1s};

        stamp now() const override
        {
            ++reads;
            return current;
        }
    };

    pace::io_context io;
    auto owner = std::make_shared<timed_engine>(
        io,
        pace::udp::endpoint{"127.0.0.1", 0},
        std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::client),
        quic::detail::engine_access::factory<fixed_policies>()
    );
    connection_state c(owner);
    c.queued = true;
    c.srtt = 10ms;
    auto stream = std::make_shared<stream_buffer>();
    c.streams.insert(stream);
    const auto& pending = c.space(kind::application).pending;
    c.window = {256, 256, 0, owner->current};
    stream->window = {128, 128, 0, owner->current};
    stream->highest = 128;
    owner->reads = 0;
    SUBCASE("peer streams share the packet time while local streams sample their own")
    {
        c.peer = {"127.0.0.1", 25002};
        c.connected = c.address_valid = c.peer_validated = c.confirmed = true;
        c.local.max_bidi = 2;
        c.remote.max_uni = 1;
        quic::wire::plaintext packet{{}, 0};
        for (const auto id : {1U, 5U})
        {
            quic::wire::varint(packet.payload, 0x0b);
            quic::wire::varint(packet.payload, id);
            quic::wire::varint(packet.payload, 1);
            packet.payload.push_back(std::byte{1});
        }
        const auto size = packet.payload.size();
        c.frames<false>(kind::application, std::move(packet), size, {c.primary_port(), c.peer});
        CHECK(owner->reads == 1);
        CHECK(c.streams.at(1)->window.updated == owner->current);
        CHECK(c.streams.at(5)->window.updated == owner->current);
        owner->current += 10ms;
        const auto local = c.new_stream(quic::stream_type::unidirectional);
        REQUIRE(local);
        CHECK(owner->reads == 2);
        CHECK(local->window.updated == owner->current);
        CHECK(c.streams.at(1)->window.updated == owner->current - 10ms);
    }
    SUBCASE("one clock read even when both windows advance")
    {
        for (unsigned i = 0; i < 63; ++i)
        {
            c.consumed(*stream, 1);
        }
        CHECK(stream->window.consumed == 63);
        CHECK(c.window.consumed == 63);
        CHECK(owner->reads == 0);
        CHECK(pending.empty());
        owner->current += 20ms;
        c.consumed(*stream, 1);
        CHECK(owner->reads == 1);
        CHECK(stream->window.limit == 192);
        CHECK(c.window.limit == 256);
        CHECK(pending.size() == 1);
        owner->current += 1ms;
        c.consumed(*stream, 63);
        CHECK(owner->reads == 1);
        c.consumed(*stream, 1);
        CHECK(owner->reads == 2);
        CHECK(stream->window.size == 256);
        CHECK(stream->window.limit == 384);
        CHECK(c.window.size == 256);
        CHECK(c.window.limit == 384);
        CHECK(pending.size() == 3);
    }
    SUBCASE("releasing a final unread suffix replenishes connection credit")
    {
        stream->window = {512, 512, 0, owner->current};
        stream->final_size = stream->highest;
        stream->finish = true;
        stream->fin_acked = true;
        c.consumed(*stream, 127);
        CHECK(owner->reads == 0);
        c.release(*stream);
        CHECK(owner->reads == 1);
        CHECK(stream->window.consumed == 128);
        CHECK(stream->window.limit == 512);
        CHECK(c.window.consumed == 128);
        CHECK(c.window.limit == 640);
        CHECK(pending.size() == 1);
        CHECK(c.streams.empty());
        CHECK(c.stream_closed(stream->id));
    }
}

TEST_CASE("a blocked peer can reclaim consumed receive credit before the next batched update")
{
    quic::detail::receive_window window{1024, 1024};
    CHECK_FALSE(window.release_credit(1024));
    CHECK_FALSE(window.advance(128, 10ms, 4096, quic::cc::clock::now()));
    CHECK_FALSE(window.release_credit(1023));
    REQUIRE(window.release_credit(1024));
    CHECK(window.limit == 1152);
    CHECK_FALSE(window.release_credit(1024));
    CHECK_FALSE(window.release_credit(1152));
    CHECK(window.size == 1024);
}

TEST_CASE("finishing a stream coalesces only with bytes that have never been transmitted")
{
    using namespace quic::detail;
    pace::io_context io;
    auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::client);
    auto owner = std::make_shared<engine>(
        io,
        pace::udp::endpoint{"127.0.0.1", 0},
        config,
        quic::detail::engine_access::factory<fixed_policies>()
    );
    auto c = std::make_shared<connection_io>(owner);
    auto s = std::make_shared<stream_buffer>();
    c->streams.insert(s);
    auto& pending = c->space(kind::application).pending;
    c->send_stream(s, pace::test::bytes_of(42), false);
    SUBCASE("immediate finish")
    {
        c->send_stream(s, {}, true);
        REQUIRE(pending.size() == 1);
        CHECK(pending.front()->fin);
        quic::wire::reader reader{pending.front()->data};
        const auto frame = std::get<quic::wire::stream_frame>(quic::wire::read_frame(reader, kind::application));
        CHECK(frame.fin);
        CHECK(frame.data.size() == 1);
    }
    SUBCASE("packet zero was already transmitted and queued for retransmission")
    {
        pending.front()->latest_packet = 0;
        c->send_stream(s, {}, true);
        REQUIRE(pending.size() == 2);
        CHECK_FALSE(pending.front()->fin);
        CHECK(pending.back()->fin);
        CHECK(pending.back()->offset == 1);
    }
    CHECK(s->finish);
    CHECK(s->total == 1);
}

TEST_CASE("Initial PING and duplicate ClientHello can recover consecutive losses without an unbounded burst")
{
    using namespace quic::detail;
    pace::io_context io;
    auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::server);
    auto owner = std::make_shared<engine>(
        io,
        pace::udp::endpoint{"127.0.0.1", 0},
        config,
        quic::detail::engine_access::factory<fixed_policies>()
    );
    connection_state c(owner);
    c.key(kind::initial).fragments.next = 1;
    auto& initial = c.space(kind::initial);
    auto hello = item::make();
    hello->data = pace::test::bytes_of(6);
    hello->queued = false;
    hello->latest_packet = 0;
    initial.sent[0].content = hello;
    std::uint64_t number = 0;
    auto probe = [&](buffer payload)
    {
        const quic::wire::plaintext packet{std::move(payload), number++};
        c.frames<false>(kind::initial, packet, 1200, {owner->port, c.peer});
    };
    for (unsigned i = 0; i < 3; ++i)
    {
        initial.last_sent = clock::now();
        probe(pace::test::bytes_of(1));
        REQUIRE(initial.pending.empty());
        initial.last_sent -= 1s;
        probe(i == 0 ? pace::test::bytes_of(6, 0, 1, 1) : pace::test::bytes_of(1));
        REQUIRE(initial.pending.size() == 1);
        CHECK(initial.pending.front() == hello);
        initial.pending.clear();
        hello->queued = false;
    }
    initial.last_sent -= 1s;
    probe(pace::test::bytes_of(1));
    CHECK(initial.pending.empty());
}

TEST_CASE("application PTO selects outstanding STREAM data by its latest packet")
{
    using namespace quic::detail;
    packet_space packets;
    auto add = [&](std::uint64_t pn, std::uint8_t frame, std::size_t bytes)
    {
        auto content = item::make();
        content->data = pace::test::bytes_of(frame);
        content->bytes = bytes;
        content->latest_packet = pn;
        content->queued = false;
        packets.sent[pn].content = content;
        return content;
    };
    add(0, 0x1e, 0);
    add(1, 0x07, 0);
    auto first = add(2, 0x0e, 1024);
    auto second = add(3, 0x0f, 0);
    second->fin = true;
    CHECK(packets.outstanding_payload(kind::application) == first);
    first->latest_packet = 4;
    packets.sent[4].content = first;
    CHECK(packets.outstanding_payload(kind::application) == second);
    second->done = true;
    CHECK(packets.outstanding_payload(kind::application) == first);
    first->queued = true;
    CHECK_FALSE(packets.outstanding_payload(kind::application));
}

TEST_CASE("stream ACK accounting exposes only the contiguous byte prefix")
{
    quic::detail::stream_buffer stream;
    stream.acknowledge(4, 2);
    stream.acknowledge(8, 2);
    stream.acknowledge(6, 2);
    CHECK(stream.acknowledged == 0);
    stream.acknowledge(2, 2);
    CHECK(stream.acknowledged == 0);
    stream.acknowledge(0, 2);
    CHECK(stream.acknowledged == 10);
    CHECK(stream.acknowledged_ranges.empty());
}

TEST_CASE("stream ACK accounting bridges a single gap without a tree and releases a drained tree")
{
    quic::detail::stream_buffer stream;
    const auto& ranges = stream.acknowledged_ranges;
    stream.acknowledge(6, 2);
    stream.acknowledge(8, 2);
    stream.acknowledge(4, 2);
    stream.acknowledge(0, 2);
    CHECK(stream.acknowledged == 2);
    CHECK_FALSE(ranges.empty());
    CHECK_FALSE(ranges.multiple);
    stream.acknowledge(2, 2);
    CHECK(stream.acknowledged == 10);
    CHECK(ranges.empty());
    stream.acknowledge(18, 2);
    stream.acknowledge(12, 2);
    CHECK(ranges.multiple);
    stream.acknowledge(10, 2);
    CHECK(stream.acknowledged == 14);
    CHECK_FALSE(ranges.empty());
    stream.acknowledge(14, 4);
    CHECK(stream.acknowledged == 20);
    CHECK(ranges.empty());
    stream.acknowledge(22, 2);
    CHECK_FALSE(ranges.multiple);
    stream.acknowledge(20, 2);
    CHECK(stream.acknowledged == 24);
}

TEST_CASE("stream ACK accounting follows the first gap across every order of short and long frames")
{
    constexpr std::array<std::size_t, 7> offsets{0, 1, 1401, 1408, 2748, 4152, 5583};
    std::array<unsigned, 6> order{0, 1, 2, 3, 4, 5};
    do
    {
        quic::detail::stream_buffer stream;
        std::array<bool, 6> delivered{};
        for (const auto i : order)
        {
            delivered[i] = true;
            stream.acknowledge(offsets[i], offsets[i + 1] - offsets[i]);
            const auto prefix = std::ranges::find(delivered, false) - delivered.begin();
            REQUIRE(stream.acknowledged == offsets[static_cast<std::size_t>(prefix)]);
        }
        REQUIRE(stream.acknowledged_ranges.empty());
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_CASE("persistent congestion spans loss detection passes and stops at acknowledged packets")
{
    using history = quic::detail::loss_history;
    history h;
    auto now = quic::cc::clock::now();
    const auto first = h.sent();
    const auto middle = h.sent();
    const auto last = h.sent();
    CHECK_FALSE(h.resolve(last, now + 4s, history::outcome::lost, 3s));
    CHECK_FALSE(h.resolve(first, now, history::outcome::lost, 3s));
    SUBCASE("intervening ACK divides the interval")
    {
        CHECK_FALSE(h.resolve(middle, now + 2s, history::outcome::acknowledged, 3s));
    }
    SUBCASE("continuous losses in send order exceed the duration")
    {
        CHECK(h.resolve(middle, now + 2s, history::outcome::lost, 3s));
    }
}

TEST_CASE("QUIC loss history retires ordered ACKs and folds a resolved suffix only after the final gap")
{
    using history = quic::detail::loss_history;
    using outcome = history::outcome;
    history h;
    const auto start = quic::cc::clock::now();
    for (int i = 0; i < 1024; ++i)
    {
        const auto order = h.sent();
        CHECK_FALSE(h.resolve(order, start, outcome::acknowledged, 3s));
        REQUIRE(h.empty());
    }
    const auto first = h.sent();
    const auto gap = h.sent();
    const auto lost = h.sent();
    const auto ack = h.sent();
    const auto next = h.sent();
    CHECK_FALSE(h.resolve(first - 1, start, outcome::lost, 3s));
    CHECK_FALSE(h.resolve(next + 1, start + 7s, outcome::lost, 3s));
    CHECK_FALSE(h.resolve(lost, start + 5s, outcome::lost, 3s));
    CHECK_FALSE(h.resolve(ack, start + 6s, outcome::acknowledged, 3s));
    CHECK_FALSE(h.resolve(first, start, outcome::lost, 3s));
    CHECK(h.base == gap);
    CHECK(h.resolve(gap, start + 1s, outcome::rejected, 3s));
    REQUIRE(h.next - h.base == 1);
    CHECK(h.base == next);
    CHECK_FALSE(h.start.has_value());
    CHECK_FALSE(h.resolve(next, start + 7s, outcome::acknowledged, 3s));
    CHECK_FALSE(h.resolve(next + 1, start + 7s, outcome::lost, 3s));
    CHECK(h.empty());
}

TEST_CASE("a ticket issued after compatible version negotiation resumes only at the negotiated version")
{
    pace::tls::config sc, cc;
    sc.tickets = std::make_shared<pace::tls::ticket_keys>();
    sc.max_early_data = cc.max_early_data = 512;
    std::shared_ptr<const pace::tls::session_ticket> ticket;
    cc.on_ticket = [&](auto t)
    {
        if (!ticket)
        {
            ticket = std::move(t);
        }
    };
    pace::tls::config server_config = sc;
    const auto certs = pace::test::certificates();
    server_config.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    quic::transport_options server_transport;
    server_transport.versions = {quic::version::v2, quic::version::v1};
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, server_config, server_transport);
            for (unsigned i = 0; i < 3; ++i)
            {
                cc.resume = ticket;
                pace::tls::config cfg = cc;
                cfg.trust =
                    pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
                quic::transport_options client_transport;
                client_transport.versions = i == 1 ? std::vector{quic::version::v2, quic::version::v1}
                                                   : std::vector{quic::version::v1, quic::version::v2};
                quic::connection client(io, cfg, client_transport);
                auto out = co_await client.connect_early(server.local_endpoint(), "localhost", pace::as_bytes("ping"));
                REQUIRE(client.negotiated_version() == quic::version::v2);
                auto peer = co_await server.accept();
                auto in = co_await peer.accept_stream();
                CHECK(pace::as_string_view(co_await pace::read_exact(in, 4)) == "ping");
                CHECK(in.received_early_data() == (i == 1));
                CHECK(peer.resumed() == (i == 1));
                const auto tls = client.negotiated();
                REQUIRE(tls);
                CHECK(tls->version == pace::tls::protocol_version::tls13);
                CHECK(tls->group.has_value());
                CHECK(tls->peer_signature.has_value() == (i != 1));
                co_await in.write_all(pace::as_bytes("ok"));
                CHECK(pace::as_string_view(co_await pace::read_exact(out, 2)) == "ok");
                REQUIRE(ticket);
            }
        }
    );
}

TEST_CASE("a native server caps its unvalidated certificate flight at three times received bytes")
{
    network_log::clear(false);
    network_log::blackhole = true;
    pace::tls::config sc, cc;
    sc.ocsp_staple.resize(12000, std::byte{1});
    cc.request_ocsp = true;
    cc.groups = {pace::crypto::named_group::x25519, pace::crypto::named_group::p256, pace::crypto::named_group::p384};
    pace::tls::config server_config = sc, client_config = cc;
    const auto certs = pace::test::certificates();
    server_config.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, server_config);
            quic::basic_connection<policies> client(io, client_config, {.handshake_timeout = 300ms});
            auto result = co_await pace::as_result(client.connect(server.local_endpoint(), "localhost"));
            REQUIRE_FALSE(result);
            CHECK(result.error() == std::errc::timed_out);
            REQUIRE(network_log::client_bytes >= 1200);
            CHECK(network_log::server_bytes > 1200);
            CHECK(network_log::server_bytes <= 3 * network_log::client_bytes);
        }
    );
    network_log::clear(false);
}

// qlog is a transport option now; these names keep the tests' policy sets apart.
struct traced : policies
{
};

struct ecn_test_policies : fixed_policies
{
};

// A custom IO policy can read IP ancillary data without being able to set it.
struct ecn_receive_only : pace::udp::socket
{
    using socket::socket;

    auto send_to(std::span<const std::byte> data, pace::udp::endpoint peer)
    {
        return socket::send_to(data, std::move(peer));
    }
};

struct ecn_receive_policies : quic::default_policies
{
    using packet_io = ecn_receive_only;
};

TEST_CASE("native ECN validates UDP markings and falls back without interrupting a stream")
{
    using mode = network_log::ecn_mode;
    settings config;
    network_log::clear(false);
    mode change = mode::bleach;
    std::string address = "127.0.0.1";
    SUBCASE("IPv4 CE then bleaching")
    {
    }
    SUBCASE("IPv6 CE then ECT(1) remarking")
    {
        address = "::1";
        change = mode::remark;
    }
    SUBCASE("all trial packets are dropped")
    {
        network_log::traffic = mode::drop;
    }
    std::string trace;
    config.client_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        { return [&](std::string_view record) { trace.append(record); }; }
    );
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<ecn_receive_policies> server(io, {address, 0}, config.server, config.server_transport);
            quic::basic_connection<ecn_test_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            const auto wait_for = [&](std::string_view text) -> pace::task<void>
            {
                const auto deadline = quic::cc::clock::now() + 5s;
                while (trace.find(text) == std::string::npos && quic::cc::clock::now() < deadline)
                {
                    co_await io.sleep_for(5ms);
                }
                REQUIRE_MESSAGE(trace.find(text) != std::string::npos, "Missing ECN event ", text);
            };
#if defined(_WIN32) && (!defined(IP_ECN) || !defined(IPV6_ECN))
            co_await wait_for("\"new\":\"failed\"");
            co_await out.write_all(pace::as_bytes("d"));
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "d");
            co_return;
#endif
            // PTO probes can deliver a stream byte without an ECN mark. Drive the path until
            // the simulated socket has seen a marked datagram under the current policy.
            const auto send_marked = [&](std::string_view byte) -> pace::task<void>
            {
                const auto before = network_log::marked_sends;
                const auto deadline = quic::cc::clock::now() + 2s;
                do
                {
                    co_await out.write_all(pace::as_bytes(byte));
                    REQUIRE(pace::as_string_view(co_await pace::read_exact(in, byte.size())) == byte);
                } while (network_log::marked_sends == before && quic::cc::clock::now() < deadline);
                REQUIRE(network_log::marked_sends > before);
            };
            if (network_log::marked_sends == 0)
            {
                co_await send_marked("a");
            }
            if (network_log::traffic == mode::drop)
            {
                co_await wait_for("\"new\":\"unknown\"");
                co_await wait_for("\"new\":\"failed\"");
                CHECK(network_log::marked_sends <= 10);
            }
            else
            {
                co_await wait_for("\"new\":\"capable\"");
#if !defined(_WIN32)
                // Windows delivers ECT marks but does not send an application-supplied CE codepoint.
                network_log::traffic = mode::congestion;
                co_await send_marked("b");
                const auto deadline = quic::cc::clock::now() + 2s;
                while (!client.congestion().ce_events && quic::cc::clock::now() < deadline)
                {
                    co_await io.sleep_for(5ms);
                }
                REQUIRE(client.congestion().ce_events > 0);
                CHECK(client.congestion().losses == 0);
#endif
                network_log::traffic = change;
                co_await send_marked("c");
                co_await wait_for(change == mode::remark ? "unexpected_ect1" : "insufficient_ecn_counts");
            }
            const auto marked = network_log::marked_sends;
            REQUIRE(marked > 0);
            co_await out.write_all(pace::as_bytes("d"));
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "d");
            CHECK(network_log::marked_sends == marked);
            const auto before_move = trace.size();
            network_log::traffic = mode::normal;
            co_await client.rebind({address, 0});
            co_await out.write_all(pace::as_bytes("e"));
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "e");
            const auto deadline = quic::cc::clock::now() + 3s;
            while (trace.find("\"new\":\"capable\"", before_move) == std::string::npos
                   && quic::cc::clock::now() < deadline)
            {
                co_await io.sleep_for(5ms);
            }
            CHECK(trace.find("\"new\":\"capable\"", before_move) != std::string::npos);
        }
    );
    network_log::clear(false);
}

TEST_CASE("native ACK_ECN counts authenticated packet numbers once in each number space")
{
    quic::detail::packet_space space;
    const auto now = quic::cc::clock::now();
    CHECK(space.remember(4, now, 1));
    CHECK(space.remember(5, now, 2));
    CHECK_FALSE(space.remember(5, now, 3));
    CHECK(space.remember(3, now, 3));
    CHECK(space.remember(2, now, 2));
    CHECK(space.remember(6, now, 0));
    const auto encoded = space.ack_frame(now);
    quic::wire::reader reader{encoded};
    const auto ack = std::get<quic::wire::ack_frame>(quic::wire::read_frame(reader, quic::wire::kind::application));
    CHECK(ack.ecn == quic::detail::ecn_counts{2, 1, 1});
    quic::detail::packet_space other;
    CHECK(other.remember(5, now, 0));
    CHECK(other.ack_frame(now).front() == std::byte{2});
}

TEST_CASE("native QUIC ACK ranges preserve the newest timestamp across a reordered gap")
{
    quic::detail::packet_space space;
    const auto now = quic::cc::clock::now();
    CHECK(space.remember(10, now, 2));
    CHECK(space.remember(11, now + 1ms, 1));
    CHECK(space.remember(13, now + 2ms, 2));
    REQUIRE(space.received.size() == 2);
    CHECK(space.remember(12, now + 3ms, 3));
    REQUIRE(space.received.size() == 1);
    CHECK(space.received.begin()->first == 10);
    CHECK(space.received.begin()->second == 13);
    CHECK(space.largest_time == now + 2ms);
    CHECK_FALSE(space.remember(12, now + 4ms, 2));
    CHECK(space.remember(14, now + 5ms, 2));
    CHECK(space.expected() == 15);
    CHECK(space.largest_time == now + 5ms);
    CHECK(space.received_ecn == quic::detail::ecn_counts{3, 1, 1});
}

TEST_CASE("native QUIC receive queue holds one chunk inline and preserves fragment order")
{
    using namespace quic::detail;
    stream_buffer stream;
    CHECK_FALSE(stream.later());
    stream.push_ready(pace::test::bytes_of(1, 2));
    CHECK_FALSE(stream.later());
    CHECK(stream.ready == pace::test::bytes_of(1, 2));
    stream.position = 1;
    stream.push_ready(pace::test::bytes_of(3));
    CHECK_FALSE(stream.later());
    CHECK(stream.ready == pace::test::bytes_of(1, 2, 3));
    CHECK(stream.position == 1);
    const buffer large(4096, std::byte{6});
    stream.push_ready(large);
    stream.push_ready(pace::test::bytes_of(4, 5));
    REQUIRE(stream.later());
    stream.pop_ready();
    CHECK(stream.ready == large);
    stream.pop_ready();
    CHECK(stream.ready == pace::test::bytes_of(4, 5));
    stream.pop_ready();
    CHECK(stream.ready.empty());
    stream.push_ready(pace::test::bytes_of(6));
    stream.push_ready(pace::test::bytes_of(7));
    stream.position = 1;
    stream.gaps = std::make_unique<quic::detail::assembler>();
    stream.gaps->insert(9, pace::test::bytes_of(8));
    stream.clear_receive();
    CHECK(stream.ready.empty());
    CHECK_FALSE(stream.later());
    CHECK_FALSE(stream.gaps);
    CHECK(stream.position == 0);
}

TEST_CASE("QUIC copies packet views into bounded unread chunks and adopts reassembled storage")
{
    using namespace quic::detail;
    stream_buffer stream;
    buffer packet(2048, std::byte{1});
    stream.push_ready(bytes{packet});
    stream.position = 100;
    std::ranges::fill(packet, std::byte{2});
    stream.push_ready(bytes{packet});
    CHECK_FALSE(stream.later());
    CHECK(stream.position == 100);
    std::ranges::fill(packet, std::byte{3});
    stream.push_ready(bytes{packet}.first(1));
    stream.push_ready(bytes{packet}.subspan(1));
    std::ranges::fill(packet, std::byte{4});
    stream.push_ready(std::move(packet));
    buffer next(4096, std::byte{5});
    const auto* data = next.data();
    stream.push_ready(std::move(next));
    REQUIRE(stream.later());
    REQUIRE(stream.later()->size() == 2);
    const auto check = [&](std::byte first, std::byte second)
    {
        REQUIRE(stream.ready.size() == 4096);
        CHECK(std::ranges::equal(bytes{stream.ready}.first(2048), buffer(2048, first)));
        CHECK(std::ranges::equal(bytes{stream.ready}.subspan(2048), buffer(2048, second)));
    };
    check(std::byte{1}, std::byte{2});
    stream.position = 0;
    stream.pop_ready();
    check(std::byte{3}, std::byte{4});
    stream.pop_ready();
    CHECK(stream.ready.data() == data);
    check(std::byte{5}, std::byte{5});
    stream.pop_ready();
    CHECK(stream.ready.empty());
}

TEST_CASE("QUIC sizes a new unread chunk from sustained packet input")
{
    using namespace quic::detail;
    stream_buffer stream;
    buffer packet(1370);
    const auto receive = [&](unsigned char n)
    {
        std::ranges::fill(packet, std::byte{n});
        stream.push_ready(bytes{packet});
    };
    for (unsigned char i = 0; i < 5; ++i)
    {
        receive(i);
    }
    REQUIRE(stream.later());
    REQUIRE(stream.later()->size() == 2);
    const auto* pending = stream.later()->back().data();
    receive(5);
    REQUIRE(stream.later()->size() == 2);
    CHECK(stream.later()->back().data() == pending);
    for (unsigned char i = 0; i < 6; i += 2)
    {
        REQUIRE(stream.ready.size() == 2 * packet.size());
        CHECK(stream.ready.front() == std::byte{i});
        CHECK(stream.ready.back() == static_cast<std::byte>(i + 1));
        stream.pop_ready();
    }
    CHECK(stream.ready.empty());
}

TEST_CASE("QUIC reads a complete small stream once and honors a later reliable reset")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server);
            auto& c = *test.state;
            c.local.max_bidi = 4;
            constexpr auto size = sizeof(stream_buffer::small_input::data);
            const buffer body(size, std::byte{0x5a});
            c.receive_stream(0, 0, body, true, {}, false);
            c.receive_stream(0, 0, body, true, {}, false);
            stream_state input;
            input.owner = test.state;
            input.data = c.streams.at(0);
            REQUIRE(input.data->ready.empty());
            CHECK(c.total_received == size);
            std::array<std::byte, size> scratch{};
            stream_chunk view;
            SUBCASE("the complete read uses caller storage")
            {
                REQUIRE(read_stream(input, scratch, false, &view) == size);
                CHECK(view.fin);
                CHECK(view.bytes.data() == scratch.data());
                CHECK(std::ranges::equal(view.bytes, body));
                CHECK(input.data->window.consumed == size);
                CHECK(read_stream(input, scratch) == 0);
            }
            SUBCASE("a partial read at the inline boundary preserves the remaining bytes")
            {
                REQUIRE(read_stream(input, std::span(scratch).first(1)) == 1);
                CHECK(scratch[0] == body.front());
                REQUIRE(read_stream(input, scratch, false, &view) == size - 1);
                CHECK(view.fin);
                CHECK(std::ranges::equal(view.bytes, std::span(body).subspan(1)));
                CHECK(input.data->window.consumed == size);
                CHECK(read_stream(input, scratch) == 0);
            }
            SUBCASE("longer complete streams use the ordinary receive buffer")
            {
                constexpr auto length = size + 1;
                const buffer other(length, std::byte{0x7c});
                c.receive_stream(4, 0, other, true, {}, false);
                CHECK(c.streams.at(4)->ready == other);
            }
            SUBCASE("only the reliable prefix reaches the application")
            {
                c.receive_stream(0, size, {}, false, 17, false, nullptr, 7);
                REQUIRE(read_stream(input, scratch, false, &view) == 7);
                CHECK_FALSE(view.fin);
                CHECK(std::ranges::equal(view.bytes, std::span(body).first(7)));
                CHECK(input.data->peer_reset == 17);
                CHECK(input.data->window.consumed == size);
                CHECK_THROWS_AS(read_stream(input, scratch), std::system_error);
            }
            SUBCASE("a reset drops the unread frame")
            {
                c.receive_stream(0, size, {}, false, 17, false);
                CHECK(input.data->window.consumed == size);
                CHECK_THROWS_AS(read_stream(input, scratch), std::system_error);
            }
            co_return;
        }
    );
}

TEST_CASE("QUIC releases deferred receive credit once for drained and gapped final streams")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server);
            auto& c = *test.state;
            c.local.max_uni = 128;
            const auto data = c.stream_for(6);
            c.incoming.pop_front();
            const buffer body(22, std::byte{0x5a});
            {
                stream_state input;
                input.owner = test.state;
                input.data = data;
                std::array<std::byte, 4096> scratch{};
                stream_chunk view;
                SUBCASE("a duplicate FIN neither redelivers data nor credits its deferred suffix")
                {
                    c.receive_stream(6, 0, body, true, {}, false);
                    REQUIRE(read_stream(input, scratch, true, &view) == body.size());
                    CHECK(view.fin);
                    CHECK(std::ranges::equal(view.bytes, body));
                    c.consumed(*data, 1);
                    c.receive_stream(6, 0, body, true, {}, false);
                    CHECK(read_stream(input, scratch, true, &view) == 0);
                    CHECK(view.fin);
                    CHECK(view.bytes.empty());
                    CHECK(c.window.consumed == 1);
                }
                SUBCASE("the last read drains the queue but release still frees its storage")
                {
                    c.receive_stream(6, 0, buffer(scratch.size()), false, {}, false);
                    c.receive_stream(6, scratch.size(), body, true, {}, false);
                    REQUIRE(read_stream(input, scratch, true, &view) == scratch.size());
                    CHECK_FALSE(view.fin);
                    REQUIRE(read_stream(input, scratch, true, &view) == body.size());
                    CHECK(view.fin);
                    CHECK(std::ranges::equal(view.bytes, body));
                    CHECK(c.window.consumed == 0);
                }
                SUBCASE("an unread gap returns its shared fragment slot")
                {
                    c.receive_stream(6, 7, body, true, {}, false);
                    CHECK(*c.stream_fragments == 1);
                }
            }
            CHECK_FALSE(c.stream_closed(2));
            CHECK(c.stream_closed(6));
            CHECK_FALSE(c.stream_closed(10));
            CHECK(c.released_slots[1] == 1);
            CHECK(data->window.consumed == data->highest);
            CHECK(c.window.consumed == data->highest);
            CHECK(data->ready.empty());
            CHECK_FALSE(data->later());
            CHECK(*c.stream_fragments == 0);
            co_return;
        }
    );
}

TEST_CASE("QUIC keeps a compact trailing STREAM payload and copies nonterminal or oversized storage")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.local.max_bidi = 4;
    const buffer data(80, std::byte{0x5c});
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto id = 1U + 4 * i;
        quic::wire::plaintext packet{{}, i};
        packet.payload.reserve(i == 1 ? 4096 : 100);
        if (i == 3)
        {
            quic::wire::varint(packet.payload, 1);
        }
        quic::wire::varint(packet.payload, 0x0b);
        quic::wire::varint(packet.payload, id);
        quic::wire::varint(packet.payload, data.size());
        quic::wire::append(packet.payload, data);
        if (i == 2)
        {
            quic::wire::varint(packet.payload, 1);
        }
        const auto allocation = packet.payload.data();
        const auto size = packet.payload.size();
        c.frames<false>(kind::application, std::move(packet), size, {c.primary_port(), c.peer});
        const auto& stream = *c.streams.at(id);
        CHECK(stream.final_size == data.size());
        CHECK(stream.received_prefix == data.size());
        CHECK(std::ranges::equal(quic::wire::bytes(stream.ready).subspan(stream.position), data));
        if (i == 0 || i == 3)
        {
            CHECK(stream.ready.data() == allocation);
        }
        else
        {
            CHECK(stream.position == 0);
            CHECK(stream.ready.capacity() <= data.size() + 64);
        }
    }
}

TEST_CASE("native QUIC bounds queued storage for one-byte STREAM fragments")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& connection = *test.state;
    connection.local.max_bidi = 1;
    buffer payload(stream_window);
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<std::byte>(i % 251);
    }

    const auto receive_byte = [&](std::size_t offset)
    {
        connection.receive_stream(
            1,
            offset,
            quic::wire::bytes(payload).subspan(offset, 1),
            offset + 1 == payload.size(),
            std::nullopt,
            false
        );
    };
    receive_byte(1);
    receive_byte(0);
    for (std::size_t i = 2; i < payload.size(); ++i)
    {
        receive_byte(i);
    }

    auto& stream = *connection.streams.at(1);
    CHECK(stream.final_size == payload.size());
    CHECK(stream.delivered == 0);
    CHECK_FALSE(stream.gaps);
    REQUIRE(stream.later());
    const auto chunks = 1 + stream.later()->size();
    std::size_t capacity = 0;
    buffer assembled;
    assembled.reserve(payload.size());
    while (!stream.ready.empty())
    {
        capacity += stream.ready.capacity();
        assembled.insert(assembled.end(), stream.ready.begin(), stream.ready.end());
        stream.pop_ready();
    }
    CHECK(chunks <= stream_window / 4096);
    CHECK(capacity <= stream_window);
    CHECK(assembled == payload);
}

TEST_CASE("gathered QUIC writes preserve both slices and finish only after the last byte")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            for (const auto head_size : {8, 4096})
            {
                auto output = co_await client.open_stream();
                const std::string head(head_size, 'h'), body(4096, 'b');
                auto first = pace::as_bytes(head);
                auto second = pace::as_bytes(body);
                const auto initial = quic::detail::driver::try_write(output, first, second, true);
                // A write takes as much of both slices as stream and connection credit allow, across packets.
                REQUIRE(initial > head.size());
                REQUIRE(initial <= head.size() + body.size());
                auto used = initial;
                while (used < head.size() + body.size())
                {
                    first = pace::as_bytes(head).subspan(std::min(used, head.size()));
                    second = pace::as_bytes(body).subspan(used - std::min(used, head.size()));
                    const auto queued = quic::detail::driver::try_write(output, first, second, true);
                    REQUIRE(queued > 0);
                    used += queued;
                }
                CHECK_THROWS_AS(quic::detail::driver::try_write(output, pace::as_bytes("x")), std::logic_error);
                auto input = co_await peer.accept_stream();
                const auto received = co_await pace::read_exact(input, used);
                CHECK(pace::as_string_view(received) == head + body);
                std::array<std::byte, 1> eof{};
                CHECK(co_await input.read_some(eof) == 0);
            }
            auto empty = co_await client.open_stream();
            CHECK(quic::detail::driver::try_write(empty, {}, {}, true) == 0);
            auto input = co_await peer.accept_stream();
            std::array<std::byte, 1> eof{};
            CHECK(co_await input.read_some(eof) == 0);
        }
    );
}

TEST_CASE("QUIC defers a full ready prefix of large writes without waiting for a second queue")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            constexpr auto count = quic::detail::stream_buffer::ready_limit;
            const std::string part(768, 'q');
            config.client_transport.initial_max_stream_data = 8192;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto first = co_await client.open_stream();
            auto second = co_await client.open_stream();
            auto small = co_await client.open_stream();

            // Every valid path fits two short writes, but no path fits two full 32 KiB writes.
            CHECK(driver::fits_stream_pair(first, 512));
            CHECK_FALSE(driver::fits_stream_pair(first, 32 * 1024));

            // Queue exactly one ready prefix per stream before the writer runs.
            for (unsigned i = 0; i < count; ++i)
            {
                REQUIRE(driver::try_write(first, pace::as_bytes(part)) == part.size());
                REQUIRE(driver::try_write(small, pace::as_bytes("x")) == 1);
            }
            CHECK_FALSE(driver::defer_bulk_write(first));
            for (unsigned i = 0; i < count; ++i)
            {
                REQUIRE(driver::try_write(second, pace::as_bytes(part)) == part.size());
            }
            CHECK(driver::defer_bulk_write(first));
            CHECK(driver::defer_bulk_write(second));
            CHECK_FALSE(driver::defer_bulk_write(small));

            first.finish_write();
            second.finish_write();
            small.finish_write();
            CHECK_FALSE(driver::defer_bulk_write(first));
            for (int i = 0; i < 3; ++i)
            {
                auto input = co_await peer.accept_stream();
                const auto expected =
                    input.id() == small.id() ? std::string(count, 'x') : std::string(count * part.size(), 'q');
                CHECK(pace::as_string_view(co_await pace::read_exact(input, expected.size())) == expected);
                std::array<std::byte, 1> eof{};
                CHECK(co_await input.read_some(eof) == 0);
            }
        }
    );
}

TEST_CASE("QUIC bulk deferral leaves room for other streams once half a window is queued")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            constexpr auto slots = quic::detail::stream_buffer::ready_limit;
            constexpr auto window = 8192U;
            config.client_transport.initial_max_stream_data = window;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto first = co_await client.open_stream();
            auto sibling = co_await client.open_stream();
            const std::string chunk(window / slots, 'a');

            // No suspension until both streams have queued their frames. A lone
            // writer may fill its window, and a short prefix must not be held back.
            for (unsigned i = 1; i < slots / 2; ++i)
            {
                REQUIRE(driver::try_write(first, pace::as_bytes(chunk)) == chunk.size());
            }
            CHECK_FALSE(driver::defer_bulk_write(first));
            const std::string other(3 * window / 4, 'b');
            REQUIRE(driver::try_write(sibling, pace::as_bytes(other)) == other.size());
            CHECK_FALSE(driver::defer_bulk_write(first));
            REQUIRE(driver::try_write(first, pace::as_bytes(chunk)) == chunk.size());
            CHECK(driver::defer_bulk_write(first));

            first.finish_write();
            sibling.finish_write();
            for (int i = 0; i < 2; ++i)
            {
                auto input = co_await peer.accept_stream();
                const auto expected = input.id() == first.id() ? std::string(window / 2, 'a') : other;
                CHECK(pace::as_string_view(co_await pace::read_exact(input, expected.size())) == expected);
                std::array<std::byte, 1> eof{};
                CHECK(co_await input.read_some(eof) == 0);
            }
        }
    );
}

TEST_CASE("QUIC write retries distinguish a stream stall from shared pressure and new credit")
{
    using quic::detail::driver;
    using retry = driver::write_retry;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            constexpr std::size_t window = 1200;
            config.server_transport.initial_max_stream_data = window;
            config.server_transport.initial_max_data = 2 * window;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto first = co_await client.open_stream();
            auto second = co_await client.open_stream();
            const std::string body(window, 'a');
            // Do not yield until both limits are known. The first refusal must
            // still reach the writer to report a newly exhausted limit.
            REQUIRE(driver::try_write(first, pace::as_bytes(body)) == window);
            CHECK(driver::retry_status(first) == retry::ready);
            REQUIRE(driver::try_write(first, pace::as_bytes("x")) == 0);
            CHECK(driver::retry_status(first) == retry::stream_limited);
            CHECK(driver::retry_status(second) == retry::ready);
            REQUIRE(driver::try_write(second, pace::as_bytes(body)) == window);
            CHECK(driver::retry_status(first) == retry::ready);
            REQUIRE(driver::try_write(second, pace::as_bytes("y")) == 0);
            CHECK(driver::retry_status(first) == retry::blocked);
            CHECK(driver::retry_status(second) == retry::blocked);
            second.finish_write();
            for (int i = 0; i < 2; ++i)
            {
                auto input = co_await peer.accept_stream();
                REQUIRE(pace::as_string_view(co_await pace::read_exact(input, window)) == body);
                if (input.id() == first.id())
                {
                    co_await first.write_all(pace::as_bytes("x"));
                    CHECK(driver::retry_status(first) == retry::ready);
                    first.finish_write();
                    CHECK(pace::as_string_view(co_await pace::read_exact(input, 1)) == "x");
                }
                std::array<std::byte, 1> eof{};
                CHECK(co_await input.read_some(eof) == 0);
            }
        }
    );
}

TEST_CASE("QUIC retries report a new shared limit even when each stream still has credit")
{
    using quic::detail::driver;
    using retry = driver::write_retry;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            constexpr std::size_t window = 1200;
            config.server_transport.initial_max_data = config.server_transport.max_data_window = window;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto first = co_await client.open_stream();
            auto second = co_await client.open_stream();
            const std::string body(window, 'b');
            REQUIRE(driver::try_write(first, pace::as_bytes(body)) == window);
            first.finish_write();
            // Release credit in controlled half-window steps. A full read can
            // span packets and return credit before the last bytes arrive.
            constexpr auto step = window / 2;
            auto input = co_await peer.accept_stream();
            REQUIRE(input.id() == first.id());
            for (unsigned i = 0; i != 2; ++i)
            {
                // Each new shared limit must get its first DATA_BLOCKED notification.
                CHECK(driver::retry_status(second) == retry::ready);
                REQUIRE(driver::try_write(second, pace::as_bytes("x")) == 0);
                CHECK(driver::retry_status(second) == retry::blocked);
                REQUIRE(pace::as_string_view(co_await pace::read_exact(input, step)) == body.substr(0, step));
                while (driver::retry_status(second) != retry::ready)
                {
                    co_await driver::wait_events(second);
                }
                if (!i)
                {
                    REQUIRE(driver::try_write(second, pace::as_bytes(body)) == step);
                }
            }
            REQUIRE(driver::try_write(second, pace::as_bytes("y")) == 1);
            second.finish_write();
            auto sibling = co_await peer.accept_stream();
            REQUIRE(sibling.id() == second.id());
            CHECK(pace::as_string_view(co_await pace::read_exact(sibling, step + 1)) == body.substr(0, step) + "y");
        }
    );
}

TEST_CASE("QUIC pending acknowledgements can fill a local send window without a peer stall")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            config.client_transport.initial_max_stream_data = 1200;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(
                io,
                config.client,
                listener.local_endpoint(),
                "localhost",
                config.client_transport
            );
            auto peer = co_await listener.accept();
            auto output = co_await client.open_stream();
            auto backing = std::make_shared<const std::string>(std::string(1200, 'q') + "x");
            const auto body = std::string_view(*backing).substr(0, 1200);
            SUBCASE("an exact write")
            {
                REQUIRE(driver::try_write(output, pace::as_bytes(body)) == body.size());
            }
            SUBCASE("a short immutable write with deferred FIN")
            {
                REQUIRE(driver::try_write(output, {}, pace::as_bytes(*backing), true, &backing) == body.size());
            }
            CHECK(driver::retry_status(output) == driver::write_retry::queue_limited);
            REQUIRE(driver::try_write(output, pace::as_bytes("x")) == 0);
            CHECK(driver::retry_status(output) == driver::write_retry::queue_limited);
            auto input = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(input, body.size())) == body);
            co_await output.drain();
            CHECK(driver::retry_status(output) == driver::write_retry::ready);
            REQUIRE(driver::try_write(output, {}, pace::as_bytes(*backing).last(1), true, &backing) == 1);
            CHECK(pace::as_string_view(co_await pace::read_exact(input, 1)) == "x");
            std::array<std::byte, 1> eof{};
            CHECK(co_await input.read_some(eof) == 0);
        }
    );
}

TEST_CASE("QUIC bulk deferral distinguishes a shared backlog from an exhausted stream window")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto first = co_await client.open_stream();
            auto second = co_await client.open_stream();
            const std::string data(3 * stream_window / 4, 'a');
            const std::string tail(stream_window - data.size(), 'b');
            // Do not yield between writes. All queued frames are still local.
            REQUIRE(driver::try_write(first, pace::as_bytes(data)) == data.size());
            CHECK_FALSE(driver::defer_bulk_write(first));
            const auto available = driver::bulk_write_capacity(first);
            CHECK(available.bytes == tail.size());
            CHECK(available.credit_limited);
            REQUIRE(driver::try_write(second, pace::as_bytes(data)) == data.size());
            CHECK(driver::defer_bulk_write(first));
            CHECK(driver::defer_bulk_write(second));
            const auto shared = driver::bulk_write_capacity(second);
            CHECK(shared.bytes == 0);
            CHECK_FALSE(shared.credit_limited);
            // A direct stream writer retains its full credit. Once exhausted,
            // the protocol driver must see the real flow-control refusal.
            REQUIRE(driver::try_write(first, pace::as_bytes(tail)) == tail.size());
            CHECK_FALSE(driver::defer_bulk_write(first));
            CHECK(driver::bulk_write_capacity(first).bytes == 0);
            CHECK(driver::try_write(first, pace::as_bytes("x")) == 0);
            CHECK(driver::defer_bulk_write(second));
            first.finish_write();
            second.finish_write();
            CHECK_FALSE(driver::defer_bulk_write(second));
            for (int i = 0; i < 2; ++i)
            {
                auto input = co_await peer.accept_stream();
                const auto expected = input.id() == first.id() ? data + tail : data;
                CHECK(pace::as_string_view(co_await pace::read_exact(input, expected.size())) == expected);
                std::array<std::byte, 1> eof{};
                CHECK(co_await input.read_some(eof) == 0);
            }
        }
    );
}

TEST_CASE("QUIC protocol reads borrow scratch for partial input and take the last chunk with FIN")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto output = co_await client.open_stream();
            REQUIRE(driver::try_write(output, pace::as_bytes("abcdef"), {}, true) == 6);
            auto stream = co_await peer.accept_stream();
            std::array<std::byte, 8> scratch{};
            driver::stream_input first, last, eof;
            REQUIRE(driver::try_read_chunk(stream, std::span(scratch).first(2), first));
            CHECK_FALSE(first.fin);
            CHECK(first.storage.empty());
            CHECK(first.bytes.data() == scratch.data());
            CHECK(pace::as_string_view(first.bytes) == "ab");
            driver::credit(stream, first.bytes.size());
            REQUIRE(driver::try_read_chunk(stream, scratch, last));
            CHECK(last.fin);
            REQUIRE(last.storage.size() == 6);
            CHECK(last.bytes.data() == last.storage.data() + 2);
            driver::credit(stream, last.bytes.size());
            REQUIRE(driver::try_read_chunk(stream, scratch, eof));
            CHECK(eof.fin);
            CHECK(eof.bytes.empty());
            CHECK(pace::as_string_view(last.bytes) == "cdef");
        }
    );
}

TEST_CASE("a QUIC driver write queues multiple packets up to the stream credit")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            bool packed_prefix = false;
            settings config;
            config.client_transport.qlog = quic::trace::qlog(
                [&](std::string_view) -> quic::trace::qlog::writer
                {
                    return [&](std::string_view record)
                    {
                        packed_prefix |= record.find("packet_sent") != record.npos
                                         && record.find(R"("offset":0,)") != record.npos
                                         && record.find(R"("offset":16,)") != record.npos
                                         && record.find(R"("offset":32,)") != record.npos;
                    };
                }
            );
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(
                io,
                config.client,
                listener.local_endpoint(),
                "localhost",
                config.client_transport
            );
            auto peer = co_await listener.accept();
            auto output = co_await client.open_stream();
            std::vector<std::byte> payload(stream_window + 1);
            for (std::size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<std::byte>(i % 251);
            }
            REQUIRE(driver::try_write(output, std::span(payload).first(16)) == 16);
            REQUIRE(driver::try_write(output, std::span(payload).subspan(16, 16)) == 16);
            REQUIRE(driver::try_write(output, std::span(payload).subspan(32)) == stream_window - 32);
            CHECK(driver::try_write(output, std::span(payload).last(1)) == 0);
            output.finish_write();
            auto input = co_await peer.accept_stream();
            CHECK(
                std::ranges::equal(
                    co_await pace::read_exact(input, stream_window),
                    std::span(payload).first(stream_window)
                )
            );
            CHECK(co_await input.read_some(payload) == 0);
            CHECK(packed_prefix);
        }
    );
}

TEST_CASE("native QUIC reset returns connection credit while finished stream handles stay alive")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            const std::string payload(stream_window, 'x');
            std::vector<quic::stream> unread;
            for (std::size_t i = 0; i < connection_window / stream_window; ++i)
            {
                auto output = co_await client.open_stream(quic::stream_type::unidirectional);
                co_await output.write_all(pace::as_bytes(payload));
                output.finish_write();
                unread.push_back(co_await peer.accept_stream());
                co_await output.drain();
                while (!quic::detail::driver::send_complete(output))
                {
                    co_await quic::detail::driver::wait_events(output);
                }
            }
            auto next = co_await client.open_stream();
            CHECK(quic::detail::driver::try_write(next, pace::as_bytes("ok")) == 0);
            for (auto& stream : unread)
            {
                stream.reset();
            }
            co_await pace::with_deadline(pace::deadline::after(3s), next.write_all(pace::as_bytes("ok")));
            auto input = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(input, 2)) == "ok");
        }
    );
}

TEST_CASE("native ECN reads the clock only for active trials and rechecks the socket policy")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            struct timed_engine : engine
            {
                using engine::engine;
                mutable unsigned reads{};
                stamp current{1s};

                stamp now() const override
                {
                    ++reads;
                    return current;
                }
            };
            auto owner = std::make_shared<timed_engine>(
                io,
                pace::udp::endpoint{"127.0.0.1", 0},
                std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::client),
                quic::detail::engine_access::factory<fixed_policies>()
            );
            connection_state c(owner);
            local_port port;
            port.marks_ecn = [](void*) { return true; };
            c.set_ecn(0, quic::ecn_state::testing, "new_path");
            owner->reads = 0;
            CHECK(c.mark_ecn(0, port));
            CHECK(owner->reads == 0);
            c.sent_marked();
            REQUIRE(c.ecn_deadline != never);
            owner->current = c.ecn_deadline;
            CHECK_FALSE(c.mark_ecn(0, port));
            CHECK(c.ecn == quic::ecn_state::unknown);
            REQUIRE(c.ecn_deadline > owner->current);
            owner->current = c.ecn_deadline;
            CHECK_FALSE(c.mark_ecn(0, port));
            CHECK(c.ecn == quic::ecn_state::failed);

            c.set_ecn(0, quic::ecn_state::capable, "validated");
            owner->reads = 0;
            CHECK(c.mark_ecn(0, port));
            port.marks_ecn = [](void*) { return false; };
            CHECK_FALSE(c.mark_ecn(0, port));
            CHECK(c.ecn == quic::ecn_state::failed);
            CHECK(owner->reads == 0);
            co_return;
        }
    );
}

TEST_CASE("native ECN allows an application ACK delay before handshake confirmation")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::client);
            auto owner = std::make_shared<engine>(
                io,
                pace::udp::endpoint{"127.0.0.1", 0},
                config,
                quic::detail::engine_access::factory<fixed_policies>()
            );
            connection_state c(owner);
            REQUIRE_FALSE(c.confirmed);
            c.srtt = 1ms;
            c.variance = 0ms;
            c.remote.ack_delay = 25;

            c.set_ecn(0, quic::ecn_state::testing, "new_path");
            const auto sent = quic::cc::clock::now();
            auto& space = c.space(kind::application);
            space.next = 1;
            auto& packet = space.sent[0];
            packet.ect0 = true;
            packet.time = packet.delivery_time = packet.delivery_sent = sent;
            c.sent_marked();
            c.check_ecn_timer(0, sent + 15ms);
            CHECK(c.ecn == quic::ecn_state::testing);
            c.check_ecn_timer(0, sent + 25ms);

            quic::wire::ack_frame feedback{};
            feedback.ranges = {{0, 0}};
            feedback.ecn = ecn_counts{1, 0, 0};
            c.ack<false>(kind::application, feedback, true);
            CHECK(c.ecn == quic::ecn_state::capable);
            co_return;
        }
    );
}

TEST_CASE("native ECN rejects invalid advancing counters and ignores reordered ACKs")
{
    using namespace quic::detail;
    // Exercise the normal ACK handler with deterministic packet numbers and feedback.
    enum class invalid
    {
        excess,
        missing,
        decrease,
        late_missing
    };
    invalid error = invalid::excess;
    SUBCASE("inflated count")
    {
    }
    SUBCASE("missing counters")
    {
        error = invalid::missing;
    }
    SUBCASE("decreasing count")
    {
        error = invalid::decrease;
    }
    SUBCASE("missing counters on a late ACK of a declared loss")
    {
        error = invalid::late_missing;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::client);
            auto owner = std::make_shared<engine>(
                io,
                pace::udp::endpoint{"127.0.0.1", 0},
                config,
                quic::detail::engine_access::factory<fixed_policies>()
            );
            connection_state c(owner);
            c.start_ecn();
            auto& s = c.space(kind::application);
            const auto transmit = [&]()
            {
                const auto pn = s.next++;
                sent_packet p{};
                p.time = p.delivery_time = p.delivery_sent = clock::now();
                p.ect0 = true;
                s.sent.emplace(pn, p);
                c.sent_marked();
            };
            transmit();
            transmit();
            quic::wire::ack_frame f{};
            f.ranges = {{1, 1}};
            f.ecn = ecn_counts{0, 0, 1};
            c.ack<false>(kind::application, f, true);
            REQUIRE(c.ecn == quic::ecn_state::capable);
            auto& controller = *static_cast<fixed_rate*>(c.path.controller);
            REQUIRE(controller.ce_events == 1);
            c.ack<false>(kind::application, f, true);
            CHECK(controller.ce_events == 1);
            f.ranges = {{0, 0}};
            f.ecn = ecn_counts{0, 2, 0};
            c.ack<false>(kind::application, f, true);
            CHECK(c.ecn == quic::ecn_state::capable);
            CHECK(controller.ce_events == 1);
            transmit();
            if (error == invalid::late_missing)
            {
                // A newer, unmarked packet is ACKed with a late marked packet.
                s.largest_ack = 2;
                s.sent.at(2).time -= 1s;
                c.detect_loss<false>(s, clock::now());
                REQUIRE(s.sent.empty());
                ++s.next;
                f.ranges = {{2, 3}};
            }
            else
            {
                f.ranges = {{2, 2}};
            }
            f.ecn = error == invalid::missing || error == invalid::late_missing ? std::nullopt
                    : error == invalid::decrease                                ? std::optional(ecn_counts{2, 0, 0})
                                                                                : std::optional(ecn_counts{0, 0, 4});
            c.ack<false>(kind::application, f, true);
            CHECK(c.ecn == quic::ecn_state::failed);
            CHECK(controller.ce_events == 1);
            co_return;
        }
    );
}

TEST_CASE("native DPLPMTUD narrows its search after local size errors and converges below a tunnel ceiling")
{
    settings config;
    config.server_transport.max_datagram_frame_size = 4096;
    network_log::clear(false);
    network_log::ceiling = 1450;
    network_log::local_too_big = true;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<fixed_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            const auto end = quic::cc::clock::now() + 15s;
            while (client.statistics().path_mtu < 1435 && quic::cc::clock::now() < end)
            {
                co_await io.sleep_for(25ms);
            }
            REQUIRE(client.statistics().path_mtu >= 1435);
            CHECK(client.statistics().path_mtu <= network_log::ceiling);
            CHECK(network_log::oversize_drops > 0);
            CHECK(client.congestion().losses == 0);
            auto data = std::vector<std::byte>(client.max_datagram_size(), std::byte{0x72});
            REQUIRE(data.size() > 1200);
            client.send_datagram(data);
            CHECK(co_await peer.receive_datagram() == data);
            data.emplace_back();
            CHECK_THROWS_AS(client.send_datagram(data), std::system_error);
        }
    );
    network_log::clear(false);
}

TEST_CASE("native DPLPMTUD recovers an open stream from an MTU black hole")
{
    settings config;
    network_log::clear(false);
    std::string trace;
    config.client_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        { return [&](std::string_view event) { trace.append(event); }; }
    );
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            const auto end = quic::cc::clock::now() + 3s;
            while (client.statistics().path_mtu < 1472 && quic::cc::clock::now() < end)
            {
                co_await io.sleep_for(10ms);
            }
            REQUIRE(client.statistics().path_mtu == 1472);
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            network_log::ceiling = 1200;
            std::string payload(16384, 'b');
            co_await out.write_all(pace::as_bytes(payload));
            out.finish_write();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, payload.size())) == payload);
            std::array<std::byte, 1> eof{};
            CHECK(co_await in.read_some(eof) == 0);
            CHECK(client.statistics().path_mtu == 1200);
            CHECK(network_log::oversize_drops >= 3);
            CHECK(trace.find("\"old\":1472,\"new\":1200") != std::string::npos);
        }
    );
    network_log::clear(false);
}

TEST_CASE("native qlog records a lossy connection and two key generations")
{
    settings config;
    config.server_transport.require_retry = true;
    network_log::clear(false);
    network_log::drop_mtu_probe = true;
    std::map<std::string, std::shared_ptr<std::ostringstream>> memory;
    using quic::trace::qlog;
    auto capture = qlog::streams(
        [&](std::string_view name)
        {
            auto stream = std::make_shared<std::ostringstream>();
            memory.emplace(name, stream);
            return stream;
        }
    );
    // The schema test reuses these exact records through the default QLOGDIR writer.
    qlog destination(
        [&](std::string_view name) -> qlog::writer
        {
            auto save = capture.open(name);
            auto file = std::getenv("PACE_TEST_QLOGDIR") ? qlog{}.open(name) : qlog::writer{};
            return [save, file](std::string_view record)
            {
                save(record);
                if (file)
                {
                    file(record);
                }
            };
        }
    );
    config.server_transport.qlog = destination;
    config.client_transport.qlog = destination;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<traced> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto stream = co_await client.open_stream();
            constexpr std::string_view payload = "qlog-test-private-stream-bytes";
            co_await stream.write_all(pace::as_bytes(payload));
            auto incoming = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(incoming, payload.size())) == payload);
            network_log::corrupt_copy = true;
            std::vector<std::byte> lost(257);
            network_log::drop_size = 1 + 12 + 4 + 16 + 1 + lost.size();
            client.send_datagram(lost);
            for (unsigned i = 0; i < 8; ++i)
            {
                client.send_datagram({});
                CHECK((co_await peer.receive_datagram()).empty());
            }
            while (!client.statistics().packets_lost)
            {
                co_await pace::quic::detail::driver::wait_events(client);
            }
            for (unsigned i = 0; i < 2; ++i)
            {
                while (!client.can_update_keys())
                {
                    co_await pace::quic::detail::driver::wait_events(client);
                }
                client.update_keys();
                client.send_datagram({});
                CHECK((co_await peer.receive_datagram()).empty());
            }
            const auto first_deadline = quic::cc::clock::now() + 4s;
            while (client.statistics().path_mtu < 1472 && quic::cc::clock::now() < first_deadline)
            {
                co_await io.sleep_for(10ms);
            }
            REQUIRE(client.statistics().path_mtu == 1472);
            const auto old_port = client.local_endpoint().port;
            co_await client.rebind({"127.0.0.1", 0});
            CHECK(client.local_endpoint().port != old_port);
            co_await stream.write_all(pace::as_bytes("moved"));
            CHECK(pace::as_string_view(co_await pace::read_exact(incoming, 5)) == "moved");
            peer.send_datagram(pace::as_bytes("ok"));
            CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("ok")));
            CHECK(peer.remote_endpoint().port == client.local_endpoint().port);
            const auto end = quic::cc::clock::now() + 3s;
            while ((client.statistics().path_mtu < 1472 || peer.statistics().path_mtu < 1472)
                   && quic::cc::clock::now() < end)
            {
                co_await io.sleep_for(10ms);
            }
            CHECK(client.statistics().path_mtu == 1472);
            CHECK(peer.statistics().path_mtu == 1472);
            client.close(37);
            auto closed = co_await pace::as_result(peer.receive_datagram());
            REQUIRE_FALSE(closed);
        }
    );
    REQUIRE(memory.size() == 2);
    for (const auto& [name, stream] : memory)
    {
        const auto records = stream->str();
        CHECK(name.ends_with(".sqlog"));
        CHECK(records.starts_with("\x1e{"));
        CHECK(records.ends_with("}\n"));
        for (auto event :
             {"connection_started",
              "tuple_assigned",
              "migration_state_updated",
              "ecn_state_updated",
              "parameters_set",
              "key_updated",
              "packet_sent",
              "packet_received",
              "recovery_metrics_updated",
              "congestion_state_updated",
              "connection_closed"})
        {
            CHECK(records.find(std::string("quic:") + event) != std::string::npos);
        }
        if (name.find("-server-") != std::string::npos)
        {
            bool acknowledged_client_hello = false;
            std::istringstream trace(records);
            for (std::string line; std::getline(trace, line);)
            {
                if (line.find("quic:packet_sent") != std::string::npos
                    && line.find("\"packet_type\":\"initial\"") != std::string::npos
                    && line.find("\"frame_type\":\"crypto\"") != std::string::npos
                    && line.find("\"frame_type\":\"ack\"") != std::string::npos)
                {
                    acknowledged_client_hello = true;
                    break;
                }
            }
            CHECK(acknowledged_client_hello);
        }
        CHECK(records.find("\"key_phase\":2") != std::string::npos);
        CHECK(records.find("qlog-test-private-stream-bytes") == std::string::npos);
        CHECK(
            records.find(name.find("-client-") != std::string::npos ? "quic:packet_lost" : "decryption_failure")
            != std::string::npos
        );
    }
}

struct standby_policies : traced
{
    using scheduler = quic::sched::primary_backup;
};

struct backup_on_open : quic::path::standard
{
    bool initially_backup(std::uint32_t id, const pace::udp::endpoint&, const pace::udp::endpoint&) const
    {
        return id != 0;
    }

    bool abandon_after_pto(std::uint32_t, unsigned consecutive) const
    {
        return consecutive >= 1;
    }
};

struct backup_on_open_policies : standby_policies
{
    using path_control = backup_on_open;
};

TEST_CASE("path policy advertises an additional path as backup and retires a silent primary")
{
    settings config;
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<backup_on_open_policies>
                server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<backup_on_open_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            const auto id = co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint());
            while (!client.statistics(id)->peer_backup)
            {
                co_await pace::quic::detail::driver::wait_events(client);
            }
            CHECK(client.statistics(id)->local_backup);
            CHECK_FALSE(client.statistics(0)->peer_backup);
            network_log::failed_port = client.local_endpoint().port;
            auto stream = co_await client.open_stream();
            co_await stream.write_all(pace::as_bytes("data"));
            auto incoming = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(incoming, 4)) == "data");
            CHECK_FALSE(client.statistics(0));
            CHECK(client.statistics(id).has_value());
        }
    );
    network_log::clear(false);
}

TEST_CASE("native multipath isolates MTU discovery and ECN feedback across paths")
{
    settings config;
    config.trace_to_qlogdir();
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    config.server_transport.max_datagram_frame_size = 4096;
    network_log::clear(false);
    // The client's wildcard-bound primary traverses a smaller tunnel that clears ECN.
    // The second socket binds explicitly to loopback and preserves both packet size and ECN.
    network_log::ceiling = 1450;
    network_log::traffic = network_log::ecn_mode::bleach;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<standby_policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<standby_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            CHECK_FALSE(client.statistics(1).has_value());
            CHECK_FALSE(client.statistics(UINT32_MAX).has_value());
            REQUIRE(co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint()) == 1);
            const auto end = quic::cc::clock::now() + 15s;
            while (client.max_datagram_size() < 1430 && quic::cc::clock::now() < end)
            {
                co_await io.sleep_for(10ms);
            }
            REQUIRE(client.max_datagram_size() == 1430);
            const std::vector<std::byte> large(1430, std::byte{0x52});
            client.send_datagram(large);
            REQUIRE(co_await peer.receive_datagram() == large);
            CHECK(client.statistics().path_mtu == 1472);
            auto out = co_await client.open_stream();
            const std::string payload(16000, 's');
            co_await out.write_all(pace::as_bytes(payload));
            out.finish_write();
            auto in = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, payload.size())) == payload);
            std::array<std::byte, 1> tail;
            CHECK(co_await in.read_some(tail) == 0);
            while (client.statistics().path_mtu < 1435 && quic::cc::clock::now() < end)
            {
                co_await io.sleep_for(25ms);
            }
            REQUIRE(client.statistics().path_mtu >= 1435);
            CHECK(client.statistics().path_mtu <= network_log::ceiling);
            client.send_datagram(large);
            REQUIRE(co_await peer.receive_datagram() == large);
            CHECK(client.statistics().path_mtu == 1472);
            peer.send_datagram(pace::as_bytes("ok"));
            CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("ok")));
            const auto primary = client.statistics(0);
            const auto secondary = client.statistics(1);
            REQUIRE(primary.has_value());
            REQUIRE(secondary.has_value());
            CHECK(primary->path_id == 0);
            CHECK(secondary->path_id == 1);
            CHECK(primary->path_mtu <= network_log::ceiling);
            CHECK(secondary->path_mtu == 1472);
            CHECK(primary->ecn == quic::ecn_state::failed);
            CHECK(secondary->ecn == quic::ecn_state::capable);

            const auto total = client.statistics();
            CHECK(total.packets_sent == primary->packets_sent + secondary->packets_sent);
            CHECK(total.packets_received == primary->packets_received + secondary->packets_received);
            CHECK(total.bytes_sent == primary->bytes_sent + secondary->bytes_sent);
            CHECK(total.bytes_received == primary->bytes_received + secondary->bytes_received);
            CHECK(total.packets_lost == primary->packets_lost + secondary->packets_lost);
            CHECK(primary->packets_lost >= 3); // DPLPMTUD exhausted the large probe on path 0.
            const auto remote_before = peer.statistics(1).value();
            // Suppress the server's ACK so the encrypted DATAGRAM stays in flight on path 1.
            network_log::failed_port = server.local_endpoint().port;
            client.send_datagram(large);
            REQUIRE(co_await peer.receive_datagram() == large);
            const auto local_after = client.statistics(1).value();
            const auto remote_after = peer.statistics(1).value();
            CHECK(local_after.packets_sent == secondary->packets_sent + 1);
            CHECK(remote_after.packets_received == remote_before.packets_received + 1);
            const auto wire_bytes = local_after.bytes_sent - secondary->bytes_sent;
            CHECK(wire_bytes > large.size()); // Includes the protected header, frame type and authentication tag.
            CHECK(remote_after.bytes_received - remote_before.bytes_received == wire_bytes);
            CHECK(client.statistics(1)->bytes_in_flight >= large.size());
            CHECK(client.statistics(1)->bytes_in_flight == client.statistics().bytes_in_flight);
            network_log::failed_port = 0;
            CHECK(client.validated_paths() == std::vector<std::uint32_t>{0, 1});
        }
    );
    network_log::clear(false);
}

TEST_CASE("QUIC dequeue drops queued data above the current MTU and sends probes")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto config = std::make_shared<configuration>(pace::tls::config{}, role::client);
            auto owner = std::make_shared<engine>(
                io,
                pace::udp::endpoint{"127.0.0.1", 0},
                config,
                quic::detail::engine_access::factory<quic::default_policies>()
            );
            auto connection = std::make_shared<connection_io>(owner);
            pace::udp::socket receiver(io, {"127.0.0.1", 0});
            const auto peer = receiver.local_endpoint();
            const auto enqueue = [&](std::size_t size, std::uint8_t marker, bool mtu_limited)
            {
                return owner->send(
                    peer,
                    buffer(size, std::byte{marker}),
                    nullptr,
                    false,
                    false,
                    connection,
                    0,
                    nullptr,
                    mtu_limited
                );
            };
            connection->pmtu.current = 1450;
            REQUIRE(enqueue(1450, 'a', true));
            REQUIRE(enqueue(1450, 'b', true));
            connection->pmtu.current = 1200;
            REQUIRE(enqueue(1450, 'p', false));
            REQUIRE(enqueue(1200, 'd', true));
            const auto probe = co_await pace::with_deadline(pace::deadline::after(2s), receiver.receive());
            CHECK(probe.data == buffer(1450, std::byte{'p'}));
            const auto data = co_await pace::with_deadline(pace::deadline::after(2s), receiver.receive());
            CHECK(data.data == buffer(1200, std::byte{'d'}));
            owner->close();
        }
    );
}

TEST_CASE("cross-path feedback resolves only the named path's probe and ECN trial")
{
    using namespace quic::detail;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::client);
            auto owner = std::make_shared<engine>(
                io,
                pace::udp::endpoint{"127.0.0.1", 0},
                config,
                quic::detail::engine_access::factory<fixed_policies>()
            );
            connection_state c(owner);
            auto& extra = c.paths[1];
            extra.controller = owner->policies.path();
            extra.validation.socket = owner->port;
            for (std::uint32_t id : {0U, 1U})
            {
                auto& r = c.recovery_for(id);
                r.pmtu.packet_number = 1;
                r.pmtu.target = r.pmtu.ceiling = r.pmtu.upper = 1400 + id;
                auto& space = c.application_space(id);
                space.next = 2;
                auto& marked = space.sent[0];
                marked.ect0 = true;
                marked.time = marked.delivery_time = marked.delivery_sent = clock::now();
                c.start_ecn(id);
                c.sent_marked(id);
            }
            quic::wire::ack_frame feedback{};
            feedback.ranges = {{0, 1}};
            feedback.ecn = ecn_counts{0, 0, 1};
            // The feedback for path 1 arrives on path 0. Both spaces used the same two packet numbers.
            c.ack<false>(kind::application, feedback, false, 1);
            auto& r = extra.recovery;
            CHECK(r.pmtu.current == 1401);
            CHECK_FALSE(r.pmtu.packet_number.has_value());
            CHECK(r.ecn == quic::ecn_state::capable);
            CHECK(static_cast<fixed_rate*>(extra.controller.controller)->ce_events == 1);
            CHECK(c.pmtu.current == 1200);
            CHECK(c.pmtu.packet_number == 1);
            CHECK(c.ecn == quic::ecn_state::testing);
            CHECK(static_cast<fixed_rate*>(c.path.controller)->ce_events == 0);
            // Packet 2 was sent on path 1. A cross-path ACK of packet 5 declares it lost once.
            auto& space = c.application_space(1);
            space.sent[2].time = clock::now();
            space.next = 6;
            feedback.ranges = {{5, 5}};
            c.ack<false>(kind::application, feedback, false, 1);
            c.ack<false>(kind::application, feedback, false, 1);
            CHECK(c.statistics_for(1).packets_lost == 1);
            CHECK(c.statistics_for(0).packets_lost == 0);
            co_return;
        }
    );
}

TEST_CASE("native multipath scheduler ranks writable paths and preserves backup priority")
{
    using namespace quic::sched;
    std::array<path_candidate, 3> paths{{{0, 30ms, {}, false}, {1, 2ms, {}, false}, {2, 1ms, {}, true}}};
    CHECK(min_rtt{}(paths) == 1);
    CHECK(primary_backup{}(paths) == 0);
    paths[1].ready_at = quic::cc::clock::time_point::max();
    CHECK(min_rtt{}(paths) == 0);
    paths[0].backup = true;
    CHECK(primary_backup{}(paths) == 1);
    paths[1].backup = true;
    CHECK(min_rtt{}(paths) == 2);
}

TEST_CASE("native primary backup delivers in-flight streams after the primary goes silent")
{
    bool socket_error = false;
    SUBCASE("three probe timeouts")
    {
    }
    SUBCASE("local send error")
    {
        socket_error = true;
    }
    settings config;
    config.trace_to_qlogdir();
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<standby_policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<standby_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            REQUIRE(co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint()) == 1);
            while (peer.validated_paths().size() != 2)
            {
                co_await pace::quic::detail::driver::wait_events(peer);
            }
            network_log::failed_port = client.local_endpoint().port;
            network_log::socket_error = socket_error;
            if (!socket_error)
            {
                client.send_datagram(pace::as_bytes("lost"));
            }
            std::string payload(64000, 'x');
            for (std::size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<char>(i % 251);
            }
            co_await out.write_all(pace::as_bytes(payload));
            co_await out.shutdown_write();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, payload.size())) == payload);
            std::array<std::byte, 1> tail;
            CHECK(co_await in.read_some(tail) == 0);
            CHECK(client.validated_paths() == std::vector<std::uint32_t>{1});
            CHECK_FALSE(client.statistics(0).has_value());
            REQUIRE(client.statistics(1).has_value());
            const auto survivor = client.statistics(1).value();
            const auto total = client.statistics();
            CHECK(total.packets_sent > survivor.packets_sent);
            CHECK(total.bytes_sent > survivor.bytes_sent);
            CHECK(total.packets_received > survivor.packets_received);
            CHECK(total.bytes_received > survivor.bytes_received);
            // A definitive socket error can retire the primary before any packet is lost in transit.
            if (!socket_error)
            {
                CHECK(total.packets_lost > survivor.packets_lost);
            }
            CHECK(client.statistics(1)->congestion_window == client.statistics().congestion_window);
            while (peer.validated_paths().size() != 1)
            {
                co_await pace::quic::detail::driver::wait_events(peer);
            }
            CHECK(peer.validated_paths() == std::vector<std::uint32_t>{1});
            client.send_datagram(pace::as_bytes("after"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("after")));
            co_await in.write_all(pace::as_bytes("ok"));
            CHECK(pace::as_string_view(co_await pace::read_exact(out, 2)) == "ok");
            CHECK(client.local_endpoint().port != network_log::failed_port);
            CHECK(network_log::dropped > 0);
            client.close();
            auto closed = co_await pace::as_result(peer.receive_datagram());
            REQUIRE_FALSE(closed);
            CHECK(closed.error() == std::errc::connection_aborted);
        }
    );
    network_log::clear(false);
}

TEST_CASE("losing the last QUIC path keeps the existing backup validation deadline")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    auto& backup = test.add_path(test.owner->port);
    backup.validation.validated = false;
    backup.validation.deadline = clock::now() + 1s;
    c.retire_data_path(0, "peer_abandoned");
    REQUIRE(c.open);
    REQUIRE_FALSE(c.usable(0));
    REQUIRE_FALSE(c.usable(1));
    test.pending(kind::application, 50);
    c.flush<false>();
    CHECK(test.owner->port->packets.empty());
    CHECK(c.expiry == backup.validation.deadline);
    backup.validation.deadline = clock::now();
    c.timeout<false>();
    CHECK_FALSE(c.open);
}

TEST_CASE("a QUIC stream survives primary link loss while the server validates the backup")
{
    std::string payload = "after";
    SUBCASE("short write")
    {
    }
    SUBCASE("a full flight before the server retries its challenge")
    {
        payload.assign(64000, 'x');
    }
    settings config;
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<standby_policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<standby_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto stream = co_await client.open_stream();
            co_await stream.write_all(pace::as_bytes("first"));
            auto incoming = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(incoming, 5)) == "first");
            network_log::delay_validation_to = server.local_endpoint().port;
            REQUIRE(co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint()) == 1);
            REQUIRE(peer.validated_paths() == std::vector<std::uint32_t>{0});
            network_log::failed_port = client.local_endpoint().port;
            network_log::socket_error = true;
            co_await stream.write_all(pace::as_bytes(payload));
            REQUIRE(pace::as_string_view(co_await pace::read_exact(incoming, payload.size())) == payload);
            while (std::ranges::binary_search(peer.validated_paths(), 0U))
            {
                co_await quic::detail::driver::wait_events(peer);
            }
            if (payload.size() == 5)
            {
                CHECK(peer.validated_paths().empty());
            }
            co_await incoming.write_all(pace::as_bytes("reply"));
            REQUIRE(pace::as_string_view(co_await pace::read_exact(stream, 5)) == "reply");
            CHECK(peer.validated_paths() == std::vector<std::uint32_t>{1});
            CHECK(client.validated_paths() == std::vector<std::uint32_t>{1});
            co_await incoming.drain();
        }
    );
    network_log::clear(false);
}

TEST_CASE("native min RTT schedules application data on the peer's available path")
{
    settings config;
    config.trace_to_qlogdir();
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<traced> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            REQUIRE(co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint()) == 1);
            while (peer.validated_paths().size() != 2)
            {
                co_await pace::quic::detail::driver::wait_events(peer);
            }
            peer.set_path_backup(0);
            peer.send_datagram(pace::as_bytes("ready"));
            CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("ready")));
            network_log::failed_port = client.local_endpoint().port;
            client.send_datagram(pace::as_bytes("secondary"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("secondary")));
            CHECK(client.validated_paths().size() == 2);
            network_log::failed_port = 0;
            peer.set_path_backup(0, false);
        }
    );
}

TEST_CASE("native multipath establishes distinct and shared tuples and abandons a silent path")
{
    settings config;
    config.trace_to_qlogdir();
    config.client_transport.initial_max_path_id = 4;
    config.server_transport.initial_max_path_id = 3;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<traced> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            auto remote = server.local_endpoint();
            co_await client.connect(remote, "localhost");
            auto peer = co_await server.accept();
            REQUIRE(client.multipath_negotiated());
            REQUIRE(peer.multipath_negotiated());
            auto primary = client.local_endpoint();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            auto refused = co_await pace::as_result(peer.add_path(remote, primary));
            REQUIRE_FALSE(refused);
            CHECK(refused.error() == std::errc::operation_not_supported);
            network_log::drop_probe = true;
            CHECK(co_await client.add_path({"127.0.0.1", 0}, remote) == 1);
            pace::udp::socket silent(io, {"127.0.0.1", 0});
            auto failed = co_await pace::as_result(
                pace::with_deadline(
                    pace::deadline::after(100ms),
                    client.add_path({"127.0.0.1", 0}, silent.local_endpoint())
                )
            );
            REQUIRE_FALSE(failed);
            CHECK(failed.error() == std::errc::timed_out);
            CHECK(client.can_update_keys());
            client.update_keys();
            CHECK(co_await client.add_path(primary, remote) == 3);
            CHECK(client.local_endpoint().port == primary.port);
            co_await out.write_all(pace::as_bytes("b"));
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "b");
            co_await in.write_all(pace::as_bytes("c"));
            CHECK(pace::as_string_view(co_await pace::read_exact(out, 1)) == "c");
            const std::vector<std::uint32_t> expected{0, 1, 3};
            CHECK(client.validated_paths() == expected);
            CHECK(peer.validated_paths() == expected);
            CHECK_FALSE(client.statistics(2).has_value());
            for (auto id : expected)
            {
                const auto stats = peer.statistics(id);
                REQUIRE(stats.has_value());
                CHECK(stats->path_id == id);
            }
            auto full = co_await pace::as_result(client.add_path(primary, remote));
            REQUIRE_FALSE(full);
            CHECK(full.error() == std::errc::no_space_on_device);
            CHECK(network_log::dropped == 1);
        }
    );
}

TEST_CASE("native multipath binds validation credit and challenge responses to each path")
{
    using namespace quic::detail;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            const pace::udp::endpoint local{"127.0.0.1", 0};
            pace::udp::socket client(io, local), other(io, local);
            const auto remote = client.local_endpoint();
            auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::server);
            auto owner = std::make_shared<engine>(
                io,
                local,
                config,
                quic::detail::engine_access::factory<quic::default_policies>()
            );
            auto c = std::make_shared<connection_io>(owner);
            c->peer = remote;
            c->address_valid = c->connected = c->confirmed = c->parameters_set = true;
            c->local.initial_max_path_id = c->remote.initial_max_path_id = 2;
            c->local_path_limit = c->peer_path_limit = 2;
            c->version = quic::wire::v1;
            c->destination = owner->cid();
            c->provision_paths();
            buffer secret(32, std::byte{42});
            using pace::crypto::cipher;
            using pace::crypto::direction;
            quic::wire::protection encrypt(c->version, cipher::aes_128_gcm, direction::encrypt, secret, secret);
            c->key(kind::application).rx.emplace(c->version, cipher::aes_128_gcm, direction::decrypt, secret, secret);
            c->key(kind::application).tx.emplace(c->version, cipher::aes_128_gcm, direction::encrypt, secret, secret);
            for (auto& [id, path] : c->paths)
            {
                path.peer_ids[0].id = owner->cid();
            }
            auto receive =
                [&](std::uint32_t id, std::uint64_t number, buffer payload, const pace::udp::endpoint& sender)
            {
                auto header = quic::wire::prefix(kind::application, c->version, c->paths.at(id).local_ids.at(0).id, {});
                header.front() |= std::byte{3};
                quic::wire::integer(header, 4, number);
                auto packet = encrypt.seal(std::move(header), payload, number, id);
                owner->receive<false>(owner->port, sender, packet, 0);
                return packet.size();
            };
            const auto challenge = pace::test::bytes_of(0x1a, 1, 2, 3, 4, 5, 6, 7, 8);
            const auto size = receive(1, 0, challenge, remote);
            auto& v = c->paths.at(1).validation;
            REQUIRE(v.probes.size() == 1);
            CHECK_FALSE(v.probes[0].padded);
            CHECK(v.received == size);
            CHECK(v.sent <= 3 * size);
            CHECK(v.sent > 0);
            receive(1, 0, challenge, remote);
            CHECK(v.received == size);
            auto response = pace::test::bytes_of(0x1b);
            quic::wire::append(response, v.probes[0].token);
            receive(2, 0, response, remote);
            receive(1, 1, response, other.local_endpoint());
            CHECK_FALSE(v.reachable);
            receive(1, 1, response, remote);
            REQUIRE(v.reachable);
            CHECK_FALSE(v.validated);
            REQUIRE(v.probes.size() == 1);
            REQUIRE(v.probes[0].padded);
            response.resize(1);
            quic::wire::append(response, v.probes[0].token);
            receive(1, 2, response, remote);
            CHECK(v.validated);
            CHECK_FALSE(c->paths.at(2).validation.validated);
            const auto counters = c->statistics_for(1);
            CHECK(counters.packets_received == 4); // Authenticated duplicate included, rejected tuple excluded.
            CHECK(counters.bytes_received == 4 * size);
            CHECK(c->paths.at(2).recovery.traffic.packets_received == 1);
            CHECK(c->traffic.packets_received == 0);
            c->stop();
            co_return;
        }
    );
}

TEST_CASE("native multipath distinguishes zero limits from one-sided offers")
{
    for (unsigned mode = 0; mode < 3; ++mode)
    {
        settings config;
        if (mode != 1)
        {
            config.server_transport.initial_max_path_id = 0;
        }
        if (mode != 2)
        {
            config.client_transport.initial_max_path_id = 1;
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
                quic::connection client(io, config.client, config.client_transport);
                co_await client.connect(server.local_endpoint(), "localhost");
                auto peer = co_await server.accept();
                CHECK(client.multipath_negotiated() == (mode == 0));
                CHECK(peer.multipath_negotiated() == (mode == 0));
                auto result =
                    co_await pace::as_result(client.add_path(client.local_endpoint(), server.local_endpoint()));
                REQUIRE_FALSE(result);
                CHECK(
                    result.error() == (mode == 0 ? std::errc::no_space_on_device : std::errc::operation_not_supported)
                );
                client.send_datagram(pace::as_bytes("ok"));
                CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("ok")));
                if (mode == 0)
                {
                    peer.increase_max_path_id(1);
                    peer.send_datagram(pace::as_bytes("limit"));
                    CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("limit")));
                    CHECK(co_await client.add_path(client.local_endpoint(), server.local_endpoint()) == 1);
                }
            }
        );
    }
}

TEST_CASE("native QUIC retries port changes on an open stream and rolls back a silent path")
{
    settings config;
    std::string trace;
    config.client_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        { return [&](std::string_view line) { trace.append(line); }; }
    );
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            pace::udp::socket silent(io, {"127.0.0.1", 0});
            const auto original = client.local_endpoint();
            auto failure = co_await pace::as_result(
                pace::with_deadline(
                    pace::deadline::after(200ms),
                    client.migrate({"127.0.0.1", 0}, silent.local_endpoint())
                )
            );
            REQUIRE_FALSE(failure);
            CHECK(failure.error() == std::errc::timed_out);
            CHECK(client.local_endpoint().port == original.port);
            CHECK(client.remote_endpoint().port == server.local_endpoint().port);
            co_await out.write_all(pace::as_bytes("b"));
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "b");
            network_log::drop_probe = true;
            for (unsigned i = 0; i < 4; ++i)
            {
                const auto old = client.local_endpoint().port;
                co_await client.rebind({"127.0.0.1", 0});
                CHECK(client.local_endpoint().port != old);
                co_await out.write_all(pace::as_bytes("x"));
                CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "x");
                co_await in.write_all(pace::as_bytes("y"));
                CHECK(pace::as_string_view(co_await pace::read_exact(out, 1)) == "y");
                CHECK(peer.remote_endpoint().port == client.local_endpoint().port);
            }
        }
    );
    CHECK(network_log::dropped == 1);
    CHECK(trace.find("probing_abandoned") != std::string::npos);
}

// The inside endpoint stays fixed for the client; the new outside mapping never
// forwards replies addressed to the old port. Both directions use real UDP sockets.
struct nat_gateway
{
    pace::io_context& loop;
    std::chrono::milliseconds return_delay{};
    pace::udp::socket inside, outside;
    pace::udp::endpoint server, client;
    bool rebound{};
    std::size_t first_request{}, first_reply{}, new_requests{}, new_replies{};

    nat_gateway(pace::io_context& io, pace::udp::endpoint destination)
        : loop(io)
        , inside(io, {"127.0.0.1", 0})
        , outside(io, {"127.0.0.1", 0})
        , server(std::move(destination))
    {
    }

    static pace::task<void> forward(std::shared_ptr<nat_gateway> nat, bool external)
    {
        auto& socket = external ? nat->outside : nat->inside;
        // A loopback MTU probe may occupy a full UDP payload. Truncation
        // would leave discovery retrying long after the handshake.
        std::array<std::byte, 65536> packet{};
        try
        {
            for (;;)
            {
                auto read = co_await socket.receive_from(packet);
                auto data = std::span(packet).first(read.size);
                if (read.sender.port == nat->server.port)
                {
                    if (nat->return_delay.count())
                    {
                        co_await nat->loop.sleep_for(nat->return_delay);
                    }
                    if (external != nat->rebound)
                    {
                        continue;
                    }
                    if (external && !nat->new_replies++)
                    {
                        nat->first_reply = read.size;
                    }
                    co_await nat->inside.send_to(data, nat->client);
                }
                else if (!external)
                {
                    nat->client = read.sender;
                    if (nat->rebound && !nat->new_requests++)
                    {
                        nat->first_request = read.size;
                    }
                    auto& mapping = nat->rebound ? nat->outside : nat->inside;
                    co_await mapping.send_to(data, nat->server);
                }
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
};

TEST_CASE("native min RTT sends a datagram on the faster validated UDP route")
{
    settings config;
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    bool fast_datagram = false, fast_mtu_confirmed = false;
    config.client_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        {
            return [&](std::string_view record)
            {
                if (record.find("quic:mtu_updated") != record.npos && record.find("\"path_id\":1") != record.npos
                    && record.find("\"done\":true") != record.npos)
                {
                    fast_mtu_confirmed = true;
                }
                if (record.find("quic:packet_sent") != record.npos
                    && record.find("\"frame_type\":\"datagram\"") != record.npos)
                {
                    fast_datagram = record.find("\"path_id\":1") != record.npos;
                }
            };
        }
    );
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<standby_policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto relay = std::make_shared<nat_gateway>(io, server.local_endpoint());
            relay->return_delay = 10ms;
            io.spawn(nat_gateway::forward(relay, false));
            quic::basic_connection<ecn_test_policies> client(io, config.client, config.client_transport);
            co_await client.connect(relay->inside.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            REQUIRE(co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint()) == 1);
            while (peer.validated_paths().size() != 2)
            {
                co_await pace::quic::detail::driver::wait_events(peer);
            }
            // Compare writable paths. The new path's MTU probes consume pacing credit.
            const auto deadline = quic::cc::clock::now() + 3s;
            while (!fast_mtu_confirmed && quic::cc::clock::now() < deadline)
            {
                co_await io.sleep_for(1ms);
            }
            REQUIRE(fast_mtu_confirmed);
            // The delayed return path takes longer than one packet at the client's fixed pacing rate.
            peer.send_datagram(pace::as_bytes("ready"));
            REQUIRE(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("ready")));
            client.send_datagram(pace::as_bytes("fast"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("fast")));
            REQUIRE(fast_datagram);
            client.congestion(1).rate = 3000000;
            client.congestion(1).window = 48000;
            CHECK_THROWS_AS((void)client.congestion(7), std::invalid_argument);
            const auto primary = client.statistics(0);
            const auto secondary = client.statistics(1);
            REQUIRE(primary.has_value());
            REQUIRE(secondary.has_value());
            CHECK(secondary->smoothed_rtt < primary->smoothed_rtt);
            CHECK(secondary->min_rtt > 0us);
            CHECK(secondary->latest_rtt >= secondary->min_rtt);
            CHECK(primary->pacing_rate == 2000000);
            CHECK(secondary->pacing_rate == 3000000);
            CHECK(primary->congestion_window == 65536);
            CHECK(secondary->congestion_window == 48000);
            CHECK(client.validated_paths().size() == 2);
            relay->inside.close();
        }
    );
}

TEST_CASE("native QUIC validates a small NAT rebinding packet with active migration disabled")
{
    // Keep MTU probes from initiating the new mapping. Real UDP still
    // carries every packet, and the listener uses the native path.
    struct small_packet_client : quic::default_policies
    {
        struct packet_io : pace::udp::socket
        {
            using socket::socket;

        private:
            using socket::set_dont_fragment;
        };
    };

    settings config;
    config.server_transport.active_migration = false;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto nat = std::make_shared<nat_gateway>(io, server.local_endpoint());
            io.spawn(nat_gateway::forward(nat, false));
            io.spawn(nat_gateway::forward(nat, true));
            quic::basic_connection<small_packet_client> client(io, config.client, config.client_transport);
            co_await client.connect(nat->inside.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("old"));
            auto in = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 3)) == "old");
            // Wait for confirmation and acknowledgement of the initial
            // stream data before switching the mapping.
            const auto deadline = quic::cc::clock::now() + 3s;
            while ((!client.can_update_keys() || client.statistics().bytes_in_flight)
                   && quic::cc::clock::now() < deadline)
            {
                co_await io.sleep_for(1ms);
            }
            REQUIRE(client.can_update_keys());
            REQUIRE(client.statistics().bytes_in_flight == 0);
            const auto original_local = client.local_endpoint();
            nat->rebound = true;
            co_await out.write_all(pace::as_bytes("new"));
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 3)) == "new");
            while (peer.remote_endpoint().port != nat->outside.local_endpoint().port)
            {
                co_await pace::quic::detail::driver::wait_events(peer);
            }
            co_await in.write_all(pace::as_bytes("ok"));
            CHECK(pace::as_string_view(co_await pace::read_exact(out, 2)) == "ok");
            CHECK(client.local_endpoint().port == original_local.port);
            CHECK(client.remote_endpoint().port == nat->inside.local_endpoint().port);
            REQUIRE(nat->new_replies >= 2);
            CHECK(nat->first_request < 100);
            CHECK(nat->first_reply <= 3 * nat->first_request);
            nat->inside.close();
            nat->outside.close();
        }
    );
}

struct shared_udp_policies : framed_policy
{
    using packet_io = quic::io::injected;
};

template <class Endpoint>
pace::task<void> dispatch_udp(Endpoint& endpoint, pace::udp::socket& socket)
{
    std::array<std::byte, 65536> bytes;
    for (;;)
    {
        auto datagram = co_await socket.receive_from(bytes);
        auto payload = std::span(bytes).first(datagram.size);
        if (std::ranges::equal(payload, pace::as_bytes("plain echo")))
        {
            co_await socket.send_to(payload, datagram.sender);
        }
        else
        {
            endpoint.inject(payload, std::move(datagram.sender));
        }
    }
}

TEST_CASE("shared UDP serializes a suspended application send with QUIC output")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket shared(io, {"127.0.0.1", 0}), sink(io, {"127.0.0.1", 0});
            paced_test_connection test(io, quic::io::injected::share(shared));
            auto& c = *test.state;
            c.peer = sink.local_endpoint();
            pace::udp::send_test_access::hold(shared);
            REQUIRE(c.send_packet<false>(kind::application, control({1})));
            bool application_finished = false;
            auto application_send = [&]() -> pace::task<void>
            {
                co_await shared.send_to(pace::as_bytes("application"), c.peer);
                application_finished = true;
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(application_send());
                    co_await io.yield();
                    CHECK_FALSE(application_finished);
                    CHECK(c.primary_port()->writing);
                    pace::udp::send_test_access::release(shared);
                    std::array<std::byte, 128> data;
                    std::array<std::size_t, 2> sizes;
                    for (auto& size : sizes)
                    {
                        const auto packet = co_await sink.receive_from(data);
                        CHECK(packet.sender.port == shared.local_endpoint().port);
                        size = packet.size;
                    }
                    std::ranges::sort(sizes);
                    CHECK(sizes == std::array<std::size_t, 2>{11, 30});
                }
            );
            CHECK(application_finished);
            CHECK(test.owner->open);
        }
    );
}

TEST_CASE("native QUIC shares application-owned UDP ports with a plaintext echo service")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket server_port(io, {"127.0.0.1", 0}), client_port(io, {"127.0.0.1", 0});
            auto server_frames = std::make_shared<framing_counts>();
            auto client_frames = std::make_shared<framing_counts>();
            quic::basic_listener<shared_udp_policies>
                server(io, config.server, quic::io::injected::share(server_port), framed_packets{0x32, server_frames});
            quic::basic_connection<shared_udp_policies>
                client(io, config.client, quic::io::injected::share(client_port), framed_packets{0x32, client_frames});
            auto address = server.local_endpoint();
            CHECK(address.port == server_port.local_endpoint().port);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(dispatch_udp(server, server_port));
                    (void)group.spawn(dispatch_udp(client, client_port));
                    co_await client.connect(address, "localhost");
                    auto peer = co_await server.accept();
                    CHECK(client.local_endpoint().port == client_port.local_endpoint().port);
                    // The application owns the one socket: no switch, not even of the remote port alone.
                    const auto own = client.local_endpoint();
                    auto attempt = client.switch_route(own, address, 1s);
                    auto switched = co_await pace::as_result(std::move(attempt));
                    REQUIRE_FALSE(switched);
                    CHECK(switched.error() == std::errc::operation_not_supported);
                    std::vector<std::uint16_t> ports{address.port};
                    auto hops = client.switch_ports(ports, 1ms, 1ms);
                    auto hopped = co_await pace::as_result(std::move(hops));
                    REQUIRE_FALSE(hopped);
                    CHECK(hopped.error() == std::errc::operation_not_supported);
                    client.send_datagram(pace::as_bytes("QUIC"));
                    CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("QUIC")));
                    pace::udp::socket plain(io, {"127.0.0.1", 0});
                    co_await plain.send_to(pace::as_bytes("plain echo"), address);
                    std::array<std::byte, 64> reply;
                    auto read = co_await plain.receive_from(reply);
                    CHECK(read.sender.port == address.port);
                    CHECK(std::ranges::equal(std::span(reply).first(read.size), pace::as_bytes("plain echo")));
                    peer.send_datagram(pace::as_bytes("reply"));
                    CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("reply")));
                    group.cancel();
                }
            );
            server.close();
            CHECK(server_port.local_endpoint().port == address.port);
            CHECK(server_frames->decoded > 0);
            CHECK(client_frames->decoded > 0);
        }
    );
}

TEST_CASE("native QUIC rotates remote ports on a timer during bidirectional stream traffic")
{
    using traced_udp = quic::default_policies;

    settings config;
    std::vector<std::uint16_t> observed;
    const quic::basic_connection<traced_udp>* hopping_client = nullptr;
    config.client_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        {
            return [&](std::string_view record)
            {
                // An echo can span multiple migrations. Record each activation as it happens.
                if (hopping_client && record.find("\"new\":\"migration_complete\"") != record.npos)
                {
                    observed.push_back(hopping_client->remote_endpoint().port);
                }
            };
        }
    );
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto direct = server.local_endpoint();
            auto relay = std::make_shared<nat_gateway>(io, direct);
            io.spawn(nat_gateway::forward(relay, false));
            quic::basic_connection<traced_udp> client(io, config.client, config.client_transport);
            co_await client.connect(direct, "localhost");
            auto peer = co_await server.accept();
            auto stream = co_await client.open_stream();
            co_await stream.write_all(pace::as_bytes("a"));
            auto echo = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(echo, 1)) == "a");
            const auto alternate = relay->inside.local_endpoint().port;
            const auto local = client.local_endpoint().port;
            std::vector<std::uint16_t> hops{alternate, direct.port, alternate, direct.port};
            const auto start = std::chrono::steady_clock::now();
            hopping_client = &client;
            bool finished = false;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            co_await client.hop_ports(hops, 20ms);
                            finished = true;
                        }
                    );
                    do
                    {
                        co_await stream.write_all(pace::as_bytes("x"));
                        CHECK(pace::as_string_view(co_await pace::read_exact(echo, 1)) == "x");
                        co_await echo.write_all(pace::as_bytes("y"));
                        CHECK(pace::as_string_view(co_await pace::read_exact(stream, 1)) == "y");
                    } while (!finished);
                }
            );
            hopping_client = nullptr;
            CHECK(std::chrono::steady_clock::now() - start >= 80ms);
            CHECK(client.local_endpoint().port == local);
            CHECK(observed == hops);
            relay->inside.close();
        }
    );
}

TEST_CASE("server sends application data from its original address until preferred path validation")
{
    using namespace quic::detail;
    pace::io_context io;
    auto config = std::make_shared<configuration>(pace::tls::config{}, quic::detail::role::server);
    auto owner = std::make_shared<engine>(
        io,
        pace::udp::endpoint{"127.0.0.1", 0},
        config,
        quic::detail::engine_access::factory<quic::default_policies>()
    );
    owner->preferred_port = owner->open_port({"127.0.0.1", 0});
    connection_state connection(owner);
    connection.candidate = std::make_shared<path_validation>();
    auto& candidate = *connection.candidate;
    candidate.migrating = true;
    candidate.socket = owner->preferred_port;
    CHECK_FALSE(connection.responding_to_migration());
    candidate.validated = true;
    CHECK(connection.responding_to_migration());
    candidate.validated = false;
    candidate.socket = owner->port;
    CHECK(connection.responding_to_migration());
    candidate.socket = owner->preferred_port;
    connection.using_preferred_port = true;
    CHECK(connection.responding_to_migration());
}

TEST_CASE("native QUIC keeps migration credit for CONNECTION_CLOSE when packet preparation throws")
{
    using namespace quic::detail;
    using pace::crypto::direction;
    pace::io_context io;
    auto config = std::make_shared<configuration>(pace::tls::config{}, role::server);
    auto owner = std::make_shared<engine>(
        io,
        pace::udp::endpoint{"127.0.0.1", 0},
        config,
        quic::detail::engine_access::factory<quic::default_policies>()
    );
    owner->port->writing = true; // Keep queued packets available for inspection.
    connection_state connection(owner);
    connection.address_valid = true;
    connection.candidate = std::make_shared<path_validation>();
    auto& candidate = *connection.candidate;
    candidate.socket = owner->port;
    candidate.peer = {"127.0.0.1", 12345};
    candidate.migrating = true;
    candidate.received = 100;
    auto& cid = connection.peer_ids[candidate.cid].id;
    auto& tx = connection.key(kind::application).tx;
    const std::array<std::byte, 8> valid_cid{};

    SUBCASE("packet construction fails")
    {
        cid.resize(256);
        tx.emplace(quic::wire::protection::initial(quic::wire::v1, valid_cid, true, direction::encrypt));
        CHECK_THROWS_AS(connection.send_on<false>(0, control({1})), std::invalid_argument);
    }

    SUBCASE("packet sealing fails")
    {
        candidate.received = 11; // Three times this leaves exactly enough credit for CONNECTION_CLOSE.
        cid.assign(valid_cid.begin(), valid_cid.end());
        tx.emplace(quic::wire::protection::initial(quic::wire::v1, valid_cid, true, direction::decrypt));
        CHECK_THROWS_AS(connection.send_on<false>(0, control({1})), std::logic_error);
    }

    CHECK(candidate.sent == 0);
    CHECK(owner->port->packets.empty());

    cid.assign(valid_cid.begin(), valid_cid.end());
    tx.emplace(quic::wire::protection::initial(quic::wire::v1, valid_cid, true, direction::encrypt));
    connection.closing = true;
    REQUIRE(connection.send_on<false>(0, control({0x1c, 1, 0, 0})));
    REQUIRE(owner->port->packets.size() == 1);
    const auto& packet = owner->port->packets.front();
    CHECK(packet.candidate_path);
    CHECK(same_endpoint(packet.route->peer, candidate.peer));
    CHECK(candidate.sent == packet.data.size());
    CHECK(connection.close_packet == packet.data);
}

TEST_CASE("native QUIC validates the advertised server port without moving other connections")
{
    settings config;
    config.server_transport.active_migration = false;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto advertised = server.set_preferred_address({"127.0.0.1", 0});
            auto original = server.local_endpoint();
            REQUIRE(advertised.port != original.port);
            quic::connection a(io, config.client, config.client_transport),
                b(io, config.client, config.client_transport);
            co_await a.connect(original, "localhost");
            auto first = co_await server.accept();
            co_await b.connect(original, "localhost");
            auto second = co_await server.accept();
            auto addresses = a.preferred_addresses();
            REQUIRE(addresses.size() == 1);
            CHECK(addresses.front().port == advertised.port);
            // Without active migration even the preferred address is validated first: migrate(), not switch_route().
            const auto own = a.local_endpoint();
            auto unvalidated = a.switch_route(own, addresses.front(), 1s);
            auto refused = co_await pace::as_result(std::move(unvalidated));
            REQUIRE_FALSE(refused);
            CHECK(refused.error() == std::errc::operation_not_supported);
            co_await a.migrate(a.local_endpoint(), addresses.front());
            a.send_datagram(pace::as_bytes("moved"));
            CHECK(std::ranges::equal(co_await first.receive_datagram(), pace::as_bytes("moved")));
            first.send_datagram(pace::as_bytes("reply"));
            CHECK(std::ranges::equal(co_await a.receive_datagram(), pace::as_bytes("reply")));
            b.send_datagram(pace::as_bytes("original"));
            CHECK(std::ranges::equal(co_await second.receive_datagram(), pace::as_bytes("original")));
            second.send_datagram(pace::as_bytes("ok"));
            CHECK(std::ranges::equal(co_await b.receive_datagram(), pace::as_bytes("ok")));
            CHECK(second.local_endpoint().port == original.port);
        }
    );
}

TEST_CASE("native QUIC explicitly migrates to an alternative peer port on the same local socket")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto relay = std::make_shared<nat_gateway>(io, server.local_endpoint());
            io.spawn(nat_gateway::forward(relay, false));
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            const auto local = client.local_endpoint();
            co_await client.migrate(local, relay->inside.local_endpoint());
            CHECK(client.local_endpoint().port == local.port);
            CHECK(client.remote_endpoint().port == relay->inside.local_endpoint().port);
            client.send_datagram(pace::as_bytes("hop"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("hop")));
            peer.send_datagram(pace::as_bytes("ok"));
            CHECK(std::ranges::equal(co_await client.receive_datagram(), pace::as_bytes("ok")));
            relay->inside.close();
        }
    );
}

// A port range in front of one server socket that follows its client without validating it, as a quic-go server with
// DisablePathManager behind a DNAT'ed range does: the server sees one address throughout, and its datagrams go to the
// client address that last sent, from the outside port it sent to. With `hold`, the server's datagrams wait, each for
// the route it was meant for, until release().
struct follow_gateway
{
    pace::udp::socket inside;
    std::deque<pace::udp::socket> outside;
    pace::udp::endpoint server, client;
    std::size_t via{};
    bool hold{};

    struct held_datagram
    {
        buffer bytes;
        std::size_t via{};
        pace::udp::endpoint to;
    };

    std::vector<held_datagram> held;
    // The forwarding loops and release() share the gateway's sockets, each of which takes one send at a time (with
    // io_uring every send is pending until it completes): every send holds this mutex.
    pace::async_mutex sending;

    follow_gateway(pace::io_context& io, pace::udp::endpoint destination, std::size_t ports)
        : inside(io, {"127.0.0.1", 0})
        , server(std::move(destination))
        , sending(io)
    {
        for (std::size_t i = 0; i < ports; ++i)
        {
            outside.emplace_back(io, pace::udp::endpoint{"127.0.0.1", 0});
        }
    }

    pace::udp::endpoint port(std::size_t index) const
    {
        return outside[index].local_endpoint();
    }

    static void start(pace::io_context& io, const std::shared_ptr<follow_gateway>& gateway)
    {
        io.spawn(from_server(gateway));
        for (std::size_t i = 0; i < gateway->outside.size(); ++i)
        {
            io.spawn(from_client(gateway, i));
        }
    }

    static pace::task<void> from_client(std::shared_ptr<follow_gateway> gateway, std::size_t index)
    {
        std::array<std::byte, 2048> packet{};
        try
        {
            for (;;)
            {
                auto read = co_await gateway->outside[index].receive_from(packet);
                gateway->client = read.sender;
                gateway->via = index;
                auto turn = co_await gateway->sending.scoped_lock();
                co_await gateway->inside.send_to(std::span(packet).first(read.size), gateway->server);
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

    static pace::task<void> from_server(std::shared_ptr<follow_gateway> gateway)
    {
        std::array<std::byte, 2048> packet{};
        try
        {
            for (;;)
            {
                auto read = co_await gateway->inside.receive_from(packet);
                auto data = std::span(packet).first(read.size);
                if (gateway->hold)
                {
                    gateway->held.push_back({{data.begin(), data.end()}, gateway->via, gateway->client});
                    continue;
                }
                auto turn = co_await gateway->sending.scoped_lock();
                co_await gateway->outside[gateway->via].send_to(data, gateway->client);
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

    // Sends the held datagrams on the routes they were meant for, and stops holding.
    pace::task<void> release()
    {
        hold = false;
        auto pending = std::move(held);
        held.clear();
        for (const auto& d : pending)
        {
            auto turn = co_await sending.scoped_lock();
            co_await outside[d.via].send_to(d.bytes, d.to);
        }
    }

    void close()
    {
        inside.close();
        for (auto& socket : outside)
        {
            socket.close();
        }
    }
};

// One message each way on `out` and `in`; whether both arrived intact.
pace::task<bool> ping(quic::stream& out, quic::stream& in, std::string_view there, std::string_view back)
{
    co_await out.write_all(pace::as_bytes(there));
    const auto forward = co_await pace::read_exact(in, there.size());
    co_await in.write_all(pace::as_bytes(back));
    const auto backward = co_await pace::read_exact(out, back.size());
    const bool forward_intact = pace::as_string_view(forward) == there;
    const bool backward_intact = pace::as_string_view(backward) == back;
    const bool intact = forward_intact && backward_intact;
    co_return intact;
}

// A DATAGRAM from `from` that reaches `to`; datagrams are unreliable, so a few attempts.
pace::task<bool> datagram_arrives(quic::connection_base& from, quic::connection_base& to, std::string_view text)
{
    for (unsigned attempt = 0; attempt < 5; ++attempt)
    {
        from.send_datagram(pace::as_bytes(text));
        auto receive = pace::with_deadline(pace::deadline::after(1s), to.receive_datagram());
        auto received = co_await pace::as_result(std::move(receive));
        if (received && std::ranges::equal(received.value(), pace::as_bytes(text)))
        {
            co_return true;
        }
    }
    co_return false;
}

// Streams and DATAGRAMs both ways.
pace::task<bool> traffic_flows(
    quic::connection_base& client,
    quic::connection_base& peer,
    quic::stream& out,
    quic::stream& in
)
{
    const bool streamed = co_await ping(out, in, "s", "t");
    const bool sent = co_await datagram_arrives(client, peer, "up");
    const bool answered = co_await datagram_arrives(peer, client, "down");
    co_return streamed && sent && answered;
}

// Switches `client` to gateway port `port` while the server's answer is held in flight to the route it leaves: from a
// new socket, or with `same_socket` from the current one. The answer still arrives, as the left route lingers.
// Returns the local address the client left.
pace::task<pace::udp::endpoint> switch_with_answer_in_flight(
    pace::io_context& io,
    follow_gateway& gateway,
    quic::connection& client,
    quic::connection& peer,
    std::size_t port,
    bool same_socket
)
{
    gateway.hold = true;
    peer.send_datagram(pace::as_bytes("late"));
    while (gateway.held.empty())
    {
        co_await io.sleep_for(1ms);
    }
    const auto previous = client.local_endpoint();
    const pace::udp::endpoint fresh{"127.0.0.1", 0};
    const auto local = same_socket ? previous : fresh;
    const auto next = gateway.port(port);
    co_await client.switch_route(local, next, 1s);
    CHECK((client.local_endpoint().port == previous.port) == same_socket);
    CHECK(client.remote_endpoint().port == next.port);
    co_await gateway.release();
    auto receive = pace::with_deadline(pace::deadline::after(5s), client.receive_datagram());
    const auto late = co_await std::move(receive);
    CHECK(std::ranges::equal(late, pace::as_bytes("late")));
    co_return previous;
}

pace::task<void> run_switch_ports(
    quic::connection& client,
    std::vector<std::uint16_t> ports,
    std::chrono::milliseconds interval,
    std::chrono::milliseconds linger,
    bool& finished
)
{
    co_await client.switch_ports(std::move(ports), interval, linger);
    finished = true;
}

// Runs switch_ports() while a stream carries messages both ways; the local ports the client used, in order.
pace::task<std::vector<std::uint16_t>> hop_while_streaming(
    quic::connection& client,
    quic::stream& out,
    quic::stream& in,
    std::vector<std::uint16_t> ports,
    std::chrono::milliseconds linger
)
{
    std::vector<std::uint16_t> locals{client.local_endpoint().port};
    bool finished = false;
    bool intact = true;
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(run_switch_ports(client, ports, 20ms, linger, finished));
            while (!finished)
            {
                const bool echoed = co_await ping(out, in, "x", "y");
                intact = intact && echoed;
                const auto local = client.local_endpoint().port;
                if (local != locals.back())
                {
                    locals.push_back(local);
                }
            }
        }
    );
    CHECK(intact);
    co_return locals;
}

TEST_CASE("native QUIC switches routes without validation through a range that follows the client")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto gateway = std::make_shared<follow_gateway>(io, server.local_endpoint(), 3);
            follow_gateway::start(io, gateway);
            quic::connection client(io, config.client, config.client_transport);
            const auto entry = gateway->port(0);
            co_await client.connect(entry, "localhost");
            auto peer = co_await server.accept();
            const auto seen = peer.remote_endpoint();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            const auto first = co_await pace::read_exact(in, 1);
            CHECK(pace::as_string_view(first) == "a");

            // A new socket, then only a new gateway port: an answer in flight to the route left still arrives.
            const auto previous = co_await switch_with_answer_in_flight(io, *gateway, client, peer, 1, false);
            const bool moved = co_await traffic_flows(client, peer, out, in);
            CHECK(moved);
            const auto kept = co_await switch_with_answer_in_flight(io, *gateway, client, peer, 2, true);
            CHECK(kept.port != previous.port);
            const bool switched = co_await traffic_flows(client, peer, out, in);
            CHECK(switched);
            // The server never saw a move, so it validated nothing.
            CHECK(peer.remote_endpoint().port == seen.port);

            // Once the linger has passed, the socket left first is closed and its port free again.
            co_await io.sleep_for(1500ms);
            pace::udp::socket reuse(io, previous);
            CHECK(reuse.local_endpoint().port == previous.port);
            reuse.close();

            // Hopping across the range without validation, from a new socket each time, keeps streams flowing.
            std::vector<std::uint16_t>
                hops{gateway->port(0).port, gateway->port(1).port, gateway->port(2).port, gateway->port(0).port};
            const auto locals = co_await hop_while_streaming(client, out, in, hops, 100ms);
            CHECK(locals.size() >= 2);
            CHECK(std::set<std::uint16_t>(locals.begin(), locals.end()).size() == locals.size());
            CHECK(client.remote_endpoint().port == hops.back());
            CHECK(client.local_endpoint().port == locals.back());
            const bool hopped = co_await traffic_flows(client, peer, out, in);
            CHECK(hopped);
            CHECK(peer.remote_endpoint().port == seen.port);
            gateway->close();
        }
    );
}

TEST_CASE("native QUIC hops listener ports without client validation and the server validates the client")
{
    settings config;
    std::size_t completed = 0;
    config.server_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        {
            return [&](std::string_view record)
            { completed += record.find(R"("new":"migration_complete")") != std::string_view::npos; };
        }
    );
    std::size_t probes = 0;
    config.client_transport.qlog = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        {
            return [&](std::string_view record)
            { probes += record.find(R"("new":"probing_started")") != std::string_view::npos; };
        }
    );
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto first = server.local_endpoint();
            const auto second = server.add_port({"127.0.0.1", 0});
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(first, "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            const auto opened = co_await pace::read_exact(in, 1);
            CHECK(pace::as_string_view(opened) == "a");
            std::vector<std::uint16_t> hops{second.port, first.port, second.port};
            const auto locals = co_await hop_while_streaming(client, out, in, hops, 50ms);
            CHECK(locals.size() >= 2);
            // The server validates each new client address and answers from the port the client moved to.
            for (unsigned i = 0; i < 100 && peer.remote_endpoint().port != client.local_endpoint().port; ++i)
            {
                const bool echoed = co_await ping(out, in, "s", "t");
                CHECK(echoed);
                co_await io.sleep_for(10ms);
            }
            CHECK(peer.remote_endpoint().port == client.local_endpoint().port);
            CHECK(peer.local_endpoint().port == second.port);
            CHECK(client.remote_endpoint().port == second.port);
            const bool flowing = co_await traffic_flows(client, peer, out, in);
            CHECK(flowing);
        }
    );
    CHECK(completed >= 1);
    CHECK(probes == 0);
}

TEST_CASE("native QUIC switches routes without validation to another local address")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            // Linux routes all of 127/8 to loopback; elsewhere 127.0.0.2 is usually not configured.
            bool bindable = true;
            try
            {
                pace::udp::socket probe(io, {"127.0.0.2", 0});
            }
            catch (const std::system_error&)
            {
                bindable = false;
            }
            if (!bindable)
            {
                MESSAGE("skipped: 127.0.0.2 is not bindable");
                co_return;
            }
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto target = server.local_endpoint();
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(target, "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            const auto opened = co_await pace::read_exact(in, 1);
            CHECK(pace::as_string_view(opened) == "a");
            // A new local address is ordinary RFC 9000 migration: the server validates it and follows.
            const pace::udp::endpoint moved{"127.0.0.2", 0};
            co_await client.switch_route(moved, target, 1s);
            CHECK(client.local_endpoint().address == "127.0.0.2");
            CHECK(client.remote_endpoint().port == target.port);
            for (unsigned i = 0; i < 100 && peer.remote_endpoint().address != "127.0.0.2"; ++i)
            {
                const bool echoed = co_await ping(out, in, "s", "t");
                CHECK(echoed);
                co_await io.sleep_for(10ms);
            }
            CHECK(peer.remote_endpoint().address == "127.0.0.2");
            CHECK(peer.remote_endpoint().port == client.local_endpoint().port);
            const bool flowing = co_await traffic_flows(client, peer, out, in);
            CHECK(flowing);
        }
    );
}

TEST_CASE("native QUIC switches without validation to a preferred port the server then validates the client on")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto advertised = server.set_preferred_address({"127.0.0.1", 0});
            const auto original = server.local_endpoint();
            REQUIRE(advertised.port != original.port);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(original, "localhost");
            auto peer = co_await server.accept();
            const auto addresses = client.preferred_addresses();
            REQUIRE(addresses.size() == 1);
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            const auto opened = co_await pace::read_exact(in, 1);
            CHECK(pace::as_string_view(opened) == "a");
            // The preferred address shares the server's IP address: to switch_route() it is just another port. The
            // server keeps answering on the original route, which lingers, until it has validated the client there.
            const pace::udp::endpoint fresh{"127.0.0.1", 0};
            const auto& preferred = addresses.front();
            co_await client.switch_route(fresh, preferred, 1s);
            CHECK(client.remote_endpoint().port == advertised.port);
            for (unsigned i = 0; i < 100 && peer.local_endpoint().port != advertised.port; ++i)
            {
                const bool echoed = co_await ping(out, in, "s", "t");
                CHECK(echoed);
                co_await io.sleep_for(10ms);
            }
            CHECK(peer.local_endpoint().port == advertised.port);
            CHECK(peer.remote_endpoint().port == client.local_endpoint().port);
            const bool flowing = co_await traffic_flows(client, peer, out, in);
            CHECK(flowing);
        }
    );
}

// What `operation` throws: "invalid" (std::invalid_argument), "logic" (another std::logic_error), the
// std::system_error's code, or "" when it completes.
pace::task<std::string> failure_of(pace::task<void> operation)
{
    try
    {
        co_await std::move(operation);
    }
    catch (const std::invalid_argument&)
    {
        co_return "invalid";
    }
    catch (const std::logic_error&)
    {
        co_return "logic";
    }
    catch (const std::system_error& error)
    {
        co_return error.code().message();
    }
    co_return "";
}

TEST_CASE("native QUIC refuses route switches on servers, before the handshake and with invalid arguments")
{
    settings config;
    const auto unsupported = std::make_error_code(std::errc::operation_not_supported).message();
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto target = server.local_endpoint();
            quic::connection client(io, config.client, config.client_transport);
            const pace::udp::endpoint local{"127.0.0.1", 0};
            auto early = client.switch_route(local, target, 1s);
            const auto before_handshake = co_await failure_of(std::move(early));
            CHECK(before_handshake == "logic");
            co_await client.connect(target, "localhost");
            auto peer = co_await server.accept();
            const auto client_address = client.local_endpoint();
            auto on_server = peer.switch_route(local, client_address, 1s);
            const auto server_switch = co_await failure_of(std::move(on_server));
            CHECK(server_switch == "logic");
            const std::vector<std::uint16_t> one{target.port};
            auto server_hop = peer.switch_ports(one, 1ms, 1ms);
            const auto server_hops = co_await failure_of(std::move(server_hop));
            CHECK(server_hops == unsupported);
            const pace::udp::endpoint zero{"127.0.0.1", 0};
            auto to_zero = client.switch_route(local, zero, 1s);
            const auto bad_port = co_await failure_of(std::move(to_zero));
            CHECK(bad_port == "invalid");
            auto negative = client.switch_route(local, target, -1ms);
            const auto negative_linger = co_await failure_of(std::move(negative));
            CHECK(negative_linger == "invalid");
            auto negative_hop = client.switch_ports(one, 1ms, -1ms);
            const auto bad_hop = co_await failure_of(std::move(negative_hop));
            CHECK(bad_hop == "invalid");
            const std::vector<std::uint16_t> none;
            auto empty_hop = client.switch_ports(none, 1ms, 1ms);
            const auto empty = co_await failure_of(std::move(empty_hop));
            CHECK(empty == "invalid");
            // Only the server port may change: another server address, another family or the IPv4-mapped form of
            // the server's IPv4 address is refused, and the connection stays on its route.
            const auto route_local = client.local_endpoint();
            const auto route_remote = client.remote_endpoint();
            const pace::udp::endpoint other_host{"127.0.0.2", target.port};
            auto to_other_host = client.switch_route(local, other_host, 1s);
            const auto other_address = co_await failure_of(std::move(to_other_host));
            CHECK(other_address == "invalid");
            const pace::udp::endpoint v6_local{"::1", 0};
            const pace::udp::endpoint v6_remote{"::1", target.port};
            auto to_v6 = client.switch_route(v6_local, v6_remote, 1s);
            const auto other_family = co_await failure_of(std::move(to_v6));
            CHECK(other_family == "invalid");
            const pace::udp::endpoint any_v6{"::", 0};
            const pace::udp::endpoint mapped{"::ffff:127.0.0.1", target.port};
            auto to_mapped = client.switch_route(any_v6, mapped, 1s);
            const auto mapped_form = co_await failure_of(std::move(to_mapped));
            CHECK(mapped_form == "invalid");
            auto mixed = client.switch_route(local, mapped, 1s);
            const auto mixed_families = co_await failure_of(std::move(mixed));
            CHECK(mixed_families == "invalid");
            CHECK(client.local_endpoint().address == route_local.address);
            CHECK(client.local_endpoint().port == route_local.port);
            CHECK(client.remote_endpoint().address == route_remote.address);
            CHECK(client.remote_endpoint().port == route_remote.port);
            // The same route: nothing moves.
            const auto before = client.local_endpoint();
            co_await client.switch_route(before, target, 1s);
            CHECK(client.local_endpoint().port == before.port);
            client.send_datagram(pace::as_bytes("still here"));
            const auto here = co_await peer.receive_datagram();
            CHECK(std::ranges::equal(here, pace::as_bytes("still here")));
        }
    );
}

TEST_CASE("native QUIC respects disable_active_migration and keeps the connection usable")
{
    settings config;
    config.server_transport.active_migration = false;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            const auto before = client.local_endpoint();
            auto refused = co_await pace::as_result(client.rebind({"127.0.0.1", 0}));
            REQUIRE_FALSE(refused);
            CHECK(refused.error() == std::errc::operation_not_supported);
            const pace::udp::endpoint fresh{"127.0.0.1", 0};
            const auto target = server.local_endpoint();
            auto attempt = client.switch_route(fresh, target, 1s);
            auto switched = co_await pace::as_result(std::move(attempt));
            REQUIRE_FALSE(switched);
            CHECK(switched.error() == std::errc::operation_not_supported);
            std::vector<std::uint16_t> same{server.local_endpoint().port};
            auto hops = client.switch_ports(same, 1ms, 1ms);
            auto hopped = co_await pace::as_result(std::move(hops));
            REQUIRE_FALSE(hopped);
            CHECK(hopped.error() == std::errc::operation_not_supported);
            CHECK(client.local_endpoint().port == before.port);
            client.send_datagram(pace::as_bytes("still connected"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("still connected")));
        }
    );
}

TEST_CASE("qlog groups a version negotiation restart with its matching server trace")
{
    settings config;
    network_log::clear(false);
    config.client_transport.versions = {quic::version::v2, quic::version::v1};
    config.server_transport.versions = {quic::version::v1};
    std::map<std::string, std::string> traces;
    quic::trace::qlog sink(
        [&](std::string_view filename) -> quic::trace::qlog::writer
        {
            auto& trace = traces[std::string(filename)];
            return [&trace](std::string_view record) { trace.append(record); };
        }
    );
    config.client_transport.qlog = sink;
    config.server_transport.qlog = sink;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<traced> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            CHECK(peer.negotiated_version() == quic::version::v1);
        }
    );
    REQUIRE(traces.size() == 3);
    std::string completed_client, completed_server, first_attempt;
    for (const auto& [name, records] : traces)
    {
        const auto group = name.substr(0, name.find('-'));
        if (name.find("-server-") != std::string::npos)
        {
            completed_server = group;
        }
        else if (records.find("version_mismatch") != std::string::npos)
        {
            first_attempt = group;
        }
        else
        {
            completed_client = group;
        }
    }
    REQUIRE_FALSE(first_attempt.empty());
    REQUIRE_FALSE(completed_server.empty());
    CHECK(completed_client == completed_server);
    CHECK(first_attempt != completed_client);
}

TEST_CASE("qlog traces every policy set and a failing sink leaves transport usable")
{
    settings config;
    std::size_t opens{}, writes{};
    quic::trace::qlog sink(
        [&](std::string_view) -> quic::trace::qlog::writer
        {
            ++opens;
            return [&](std::string_view)
            {
                ++writes;
                throw std::runtime_error("test sink closed");
            };
        }
    );
    config.server_transport.qlog = sink;
    config.client_transport.qlog = sink;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<traced> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            client.send_datagram({});
            CHECK((co_await peer.receive_datagram()).empty());
        }
    );
    // Both endpoints trace, default policies included; each sink fails on its first record.
    CHECK(opens == 2);
    CHECK(writes == 2);
}

// ---- Server admission ----
struct injected_server_policies : quic::default_policies
{
    using packet_io = quic::io::injected;
};

struct recorded_datagram
{
    pace::udp::endpoint peer;
    buffer data;
};

pace::task<std::size_t> record_datagram(
    std::shared_ptr<std::vector<recorded_datagram>> log,
    buffer data,
    pace::udp::endpoint peer
)
{
    const auto size = data.size();
    log->push_back({std::move(peer), std::move(data)});
    co_return size;
}

// A client Initial of exactly 1200 bytes holding only PING and PADDING: valid, yet it never starts a handshake.
buffer silent_initial(
    std::span<const std::byte> dcid,
    std::span<const std::byte> token = {},
    std::size_t size = 1200,
    std::uint64_t number = 0
)
{
    const buffer scid(8, std::byte{0x5a});
    auto header = quic::wire::prefix(quic::wire::kind::initial, quic::wire::v1, dcid, scid);
    header.front() |= std::byte{3};
    quic::wire::vector(header, token);
    const auto payload_size = size - (header.size() + 2 + 4) - 16;
    quic::wire::varint(header, 4 + payload_size + 16);
    quic::wire::integer(header, 4, number);
    buffer payload(payload_size);
    payload[0] = std::byte{1};
    auto sealer = quic::wire::protection::initial(quic::wire::v1, dcid, false, pace::crypto::direction::encrypt);
    auto packet = sealer.seal(header, payload, number);
    REQUIRE(packet.size() == size);
    return packet;
}

buffer random_cid()
{
    buffer id(8);
    pace::crypto::random_bytes(id);
    return id;
}

// A server engine on an injected port: datagrams go in through inject() and every reply is recorded.
struct admission_test
{
    std::shared_ptr<std::vector<recorded_datagram>> sent = std::make_shared<std::vector<recorded_datagram>>();
    std::shared_ptr<quic::detail::engine> owner;

    static inline const pace::udp::endpoint local{"127.0.0.1", 4433};

    quic::io::injected port() const
    {
        return {
            local,
            [log = sent](auto bytes, auto peer, auto)
            { return record_datagram(log, buffer(bytes.begin(), bytes.end()), std::move(peer)); }
        };
    }

    explicit admission_test(pace::io_context& io, const quic::transport_options& options = {})
        : admission_test(io, options, {})
    {
    }

    // `custom` replaces the default policies, for a test that supplies its own connection ID issuer.
    admission_test(
        pace::io_context& io,
        const quic::transport_options& options,
        std::optional<quic::detail::policy_factory> custom
    )
    {
        using namespace quic::detail;
        settings config;
        auto factory =
            custom ? std::move(*custom)
                   : engine_access::factory<injected_server_policies>([] { return quic::cid::random{}; }, port());
        owner = std::make_shared<engine>(
            io,
            local,
            std::make_shared<configuration>(config.server, role::server, options),
            std::move(factory)
        );
        owner->start();
    }

    ~admission_test()
    {
        owner->close();
    }

    admission_test(const admission_test&) = delete;
    admission_test& operator=(const admission_test&) = delete;

    void initial(
        const pace::udp::endpoint& peer,
        std::span<const std::byte> dcid,
        std::span<const std::byte> token = {}
    )
    {
        owner->inject(silent_initial(dcid, token), peer, {});
    }

    // Answers the Retry the last datagram to `peer` holds with a fresh Initial carrying its token.
    void follow_retry(const pace::udp::endpoint& peer)
    {
        const auto h = quic::wire::inspect(last_to(peer).data, 0);
        REQUIRE(h.type == quic::wire::kind::retry);
        const buffer dcid(h.source.begin(), h.source.end());
        const buffer token(h.token.begin(), h.token.end());
        initial(peer, dcid, token);
    }

    const recorded_datagram& last_to(const pace::udp::endpoint& peer) const
    {
        const auto it = std::ranges::find_if(
            std::views::reverse(*sent),
            [&](const auto& d) { return d.peer.address == peer.address && d.peer.port == peer.port; }
        );
        REQUIRE(it != std::views::reverse(*sent).end());
        return *it;
    }

    std::size_t count(quic::wire::kind type) const
    {
        return static_cast<std::size_t>(
            std::ranges::count_if(*sent, [&](const auto& d) { return quic::wire::inspect(d.data, 0).type == type; })
        );
    }
};

TEST_CASE("native server answers Initials past its unvalidated handshake share with Retry")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            // 256 silent Initials once filled the accept queue and locked out every new client for good.
            for (std::uint16_t i = 0; i < 256; ++i)
            {
                server.initial({"192.0.2.1", static_cast<std::uint16_t>(1000 + i)}, random_cid());
            }
            co_await io.sleep_for(20ms);
            CHECK(server.owner->handshakes.size() == engine::unvalidated_limit);
            CHECK(server.owner->pending.empty());
            CHECK(server.count(kind::retry) == 256 - engine::unvalidated_limit);
            // A client that proves its address with the Retry token still gets a handshake.
            const pace::udp::endpoint client{"198.51.100.7", 443};
            server.initial(client, random_cid());
            co_await io.sleep_for(5ms);
            server.follow_retry(client);
            REQUIRE(server.owner->handshakes.size() == engine::unvalidated_limit + 1);
            CHECK(server.owner->handshakes.back()->address_valid);
        }
    );
}

TEST_CASE("native server shares a full handshake table between validated address groups")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            // One host completes Retry for every slot and never finishes a handshake.
            for (std::uint16_t i = 0; i < engine::handshake_limit; ++i)
            {
                const pace::udp::endpoint peer{"192.0.2.1", static_cast<std::uint16_t>(1000 + i)};
                server.initial(peer, random_cid());
                if (i >= engine::unvalidated_limit)
                {
                    co_await io.sleep_for(1ms);
                    server.follow_retry(peer);
                }
            }
            REQUIRE(server.owner->handshakes.size() == engine::handshake_limit);
            const auto oldest = server.owner->handshakes.front();
            // A validated client of another group takes the oldest slot of the group holding the most.
            const pace::udp::endpoint other{"2001:db8:1:2::7", 443};
            server.initial(other, random_cid());
            co_await io.sleep_for(5ms);
            server.follow_retry(other);
            CHECK(server.owner->handshakes.size() == engine::handshake_limit);
            CHECK_FALSE(oldest->open);
            CHECK(server.owner->handshakes.back()->peer.address == "2001:db8:1:2::7");
            // Another validated client of the group that fills the table is refused with CONNECTION_REFUSED.
            const pace::udp::endpoint same{"192.0.2.1", 999};
            server.initial(same, random_cid());
            co_await io.sleep_for(5ms);
            const auto retry = quic::wire::inspect(server.last_to(same).data, 0);
            REQUIRE(retry.type == kind::retry);
            const buffer original(retry.source.begin(), retry.source.end());
            server.follow_retry(same);
            co_await io.sleep_for(5ms);
            CHECK(server.owner->handshakes.size() == engine::handshake_limit);
            CHECK(server.owner->handshakes.back()->peer.address == "2001:db8:1:2::7");
            const auto refusal = server.last_to(same);
            const auto h = quic::wire::inspect(refusal.data, 0);
            REQUIRE(h.type == kind::initial);
            auto keys =
                quic::wire::protection::initial(quic::wire::v1, original, true, pace::crypto::direction::decrypt);
            const auto plain = keys.open(std::span(refusal.data).first(h.size), h.number_offset, 0);
            REQUIRE(plain);
            CHECK(plain->payload == control({0x1c, 2, 0, 0}));
        }
    );
}

TEST_CASE("native server abandons a silent handshake when its timeout expires")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io, {.handshake_timeout = 50ms});
            server.initial({"192.0.2.1", 1000}, random_cid());
            REQUIRE(server.owner->handshakes.size() == 1);
            const auto silent = server.owner->handshakes.front();
            CHECK(silent->open);
            // The timeout runs from the first Initial, not from accept().
            co_await io.sleep_for(200ms);
            CHECK_FALSE(silent->open);
            CHECK(server.owner->pending.empty());
        }
    );
}

pace::task<void> send_silent_initials(pace::udp::socket& from, const pace::udp::endpoint& to, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
    {
        co_await from.send_to(silent_initial(random_cid()), to);
    }
}

TEST_CASE("native listener admits a client after 256 silent Initials")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            pace::udp::socket attacker(io, {"127.0.0.1", 0});
            co_await send_silent_initials(attacker, server.local_endpoint(), 256);
            co_await io.sleep_for(100ms);
            quic::connection client(io, config.client, {.handshake_timeout = 2s});
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await pace::with_deadline(pace::deadline::after(2s), [&] { return server.accept(); });
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
        }
    );
}

TEST_CASE("native accept returns a completed handshake while a silent one is still pending")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            // The silent connection keeps the default 10-second handshake timeout.
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            pace::udp::socket attacker(io, {"127.0.0.1", 0});
            co_await send_silent_initials(attacker, server.local_endpoint(), 1);
            co_await io.sleep_for(50ms);
            quic::connection client(io, config.client, {.handshake_timeout = 2s});
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await pace::with_deadline(pace::deadline::after(2s), [&] { return server.accept(); });
            CHECK(peer.is_open());
        }
    );
}

// ---- Peer-driven queues ----
// Delivers 1-RTT packets from the peer of a paced_test_connection, protected with keys both sides derive.
struct short_header_peer
{
    paced_test_connection& test;
    std::optional<quic::wire::protection> sealer;
    std::uint64_t number{};

    explicit short_header_peer(paced_test_connection& connection)
        : test(connection)
    {
        using namespace quic::detail;
        auto& c = *test.state;
        c.source = test.owner->cid();
        c.local_ids[0] = c.source;
        test.owner->routes[c.source] = c.weak_from_this();
        c.key(kind::application)
            .rx.emplace(
                quic::wire::protection::initial(c.version, c.destination, true, pace::crypto::direction::decrypt)
            );
        sealer.emplace(
            quic::wire::protection::initial(c.version, c.destination, true, pace::crypto::direction::encrypt)
        );
    }

    void deliver(const buffer& payload)
    {
        using namespace quic::detail;
        auto& c = *test.state;
        auto header = quic::wire::prefix(kind::application, c.version, c.source, {});
        header.front() |= std::byte{3};
        quic::wire::integer(header, 4, number);
        auto packet = sealer->seal(header, payload, number++);
        const auto h = quic::wire::inspect(packet, test.owner->cid_length);
        try
        {
            if (c.log)
            {
                c.receive<true>(h, packet, c.route_for(0));
            }
            else
            {
                c.receive<false>(h, packet, c.route_for(0));
            }
        }
        catch (...)
        {
            c.fail(std::current_exception());
        }
    }
};

std::uint64_t error_code(const std::exception_ptr& failure)
{
    try
    {
        std::rethrow_exception(failure);
    }
    catch (const quic::wire::error& e)
    {
        return e.code;
    }
    catch (...)
    {
        return ~std::uint64_t{};
    }
}

TEST_CASE("QUIC promptly acknowledges a complete response once per blocked bidirectional stream limit")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    short_header_peer peer(test);
    c.confirmed = c.queued = true;
    c.key(kind::initial).tx.reset();
    c.key(kind::handshake).tx.reset();
    c.pmtu.state = mtu_discovery::phase::complete;
    c.pmtu.due = never;
    c.remote.max_bidi = 1;
    c.remote.bidi_remote = c.remote.max_data = stream_window;
    auto& space = c.space(kind::application);
    const auto open = [&](bool finish = true)
    {
        auto stream = c.new_stream(quic::stream_type::bidirectional);
        REQUIRE(stream);
        c.send_stream(stream, pace::as_bytes("question"), finish);
    };
    const auto block = [&]
    {
        REQUIRE_FALSE(c.new_stream(quic::stream_type::bidirectional));
        const auto count = space.pending.size();
        REQUIRE_FALSE(c.new_stream(quic::stream_type::bidirectional));
        CHECK(space.pending.size() == count);
    };
    const auto flush = [&]
    {
        c.next_send = {};
        c.flush<false>();
        REQUIRE(space.pending.empty());
    };
    const auto reply = wire::encode(wire::stream_frame{0, 0, pace::as_bytes("ok"), true});
    const auto credit = control({0x12, 2});
    const auto delayed = [&]
    {
        REQUIRE(c.open);
        CHECK(space.ack_at == space.largest_time + c.ack_rate.max_delay);
    };
    const auto stalled = [&]
    {
        open();
        block();
        flush();
    };
    SUBCASE("zero credit still reports each limit once")
    {
        c.remote.max_bidi = 0;
        block();
        REQUIRE(space.pending.size() == 1);
        flush();
        block();
        CHECK(space.pending.empty());
    }
    SUBCASE("a blocked unidirectional opener cannot hurry responses")
    {
        open();
        c.remote.max_uni = 0;
        REQUIRE_FALSE(c.new_stream(quic::stream_type::unidirectional));
        flush();
        peer.deliver(reply);
        delayed();
    }
    SUBCASE("no blocked opener keeps the negotiated delay")
    {
        open();
        flush();
        peer.deliver(reply);
        delayed();
    }
    SUBCASE("a pending control frame can carry feedback")
    {
        stalled();
        test.pending(kind::application, 1);
        peer.deliver(reply);
        delayed();
    }
    SUBCASE("a response cannot release credit while its request is unfinished")
    {
        open(false);
        block();
        flush();
        peer.deliver(reply);
        delayed();
    }
    SUBCASE("earlier replies in a busy stream batch keep the normal ACK budget")
    {
        c.remote.max_bidi = 2;
        open();
        stalled();
        peer.deliver(reply);
        delayed();
        CHECK(c.awaiting_bidi_credit);
        peer.deliver(wire::encode(wire::stream_frame{4, 0, pace::as_bytes("ok"), true}));
        CHECK(space.ack_at == space.largest_time);
        CHECK_FALSE(c.awaiting_bidi_credit);
    }
    SUBCASE("the same blocked limit does not hurry retransmitted FINs")
    {
        stalled();
        peer.deliver(reply);
        REQUIRE(space.ack_at == space.largest_time);
        flush();
        CHECK(space.ack_at == never);
        block();
        CHECK(space.pending.empty());
        peer.deliver(reply);
        delayed();
    }
    SUBCASE("another blocked limit permits fresh feedback")
    {
        stalled();
        peer.deliver(reply);
        REQUIRE(space.ack_at == space.largest_time);
        flush();
        peer.deliver(credit);
        open();
        block();
        flush();
        peer.deliver(wire::encode(wire::stream_frame{4, 0, pace::as_bytes("ok"), true}));
        CHECK(space.ack_at == space.largest_time);
    }
    SUBCASE("the peer already returned credit after FIN in the same packet")
    {
        stalled();
        auto payload = reply;
        wire::append(payload, credit);
        peer.deliver(payload);
        CHECK(c.remote.max_bidi == 2);
        delayed();
    }
    SUBCASE("the peer already returned credit before FIN in the same packet")
    {
        stalled();
        auto payload = credit;
        wire::append(payload, reply);
        peer.deliver(payload);
        delayed();
    }
    SUBCASE("negotiated ACK frequency including sequence zero takes priority")
    {
        stalled();
        c.ack_rate.received_sequence = 0;
        c.ack_rate.threshold = 4;
        peer.deliver(reply);
        delayed();
    }
    SUBCASE("the response still has a gap")
    {
        stalled();
        peer.deliver(wire::encode(wire::stream_frame{0, 5, pace::as_bytes("tail"), true}));
        delayed();
    }
    SUBCASE("the peer opened its own stream")
    {
        stalled();
        c.local.max_bidi = 1;
        peer.deliver(wire::encode(wire::stream_frame{1, 0, pace::as_bytes("peer"), true}));
        delayed();
    }
    CHECK(c.open);
}

TEST_CASE("QUIC answers fresh delivery probes at a drained send queue without starting ACK loops")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    short_header_peer peer(test);
    c.confirmed = true;
    c.key(kind::initial).tx.reset();
    c.key(kind::handshake).tx.reset();
    c.pmtu.state = mtu_discovery::phase::complete;
    c.pmtu.due = never;
    auto& s = c.space(kind::application);
    const auto sent = c.now();
    s.sent[s.next++] =
        {.time = sent, .size = base_mtu, .packet_type = kind::application, .route_id = c.active_route_id};
    c.flight += base_mtu;
    const auto probe = control({2, 0, 0, 0, 0, 1, 0});
    SUBCASE("a late PING with new feedback gets one prompt ACK")
    {
        peer.deliver(probe);
        REQUIRE(c.open);
        CHECK(c.delivered == base_mtu);
        CHECK(s.ack_at == s.largest_time);
        c.flush<false>();
        CHECK(s.ack_at == never);
        CHECK(s.eliciting == 0);
        REQUIRE(test.owner->port->packets.size() == 1);
        CHECK(s.sent.empty());
        c.flush<false>();
        CHECK(test.owner->port->packets.size() == 1);
    }
    SUBCASE("PING before ACK has the same effect")
    {
        peer.deliver(control({1, 2, 0, 0, 0, 0}));
        CHECK(s.ack_at == s.largest_time);
    }
    SUBCASE("an ACK alone cannot elicit an ACK and repeated feedback cannot hurry a PING")
    {
        peer.deliver(control({2, 0, 0, 0, 0}));
        CHECK(s.ack_at == never);
        CHECK(s.eliciting == 0);
        peer.deliver(probe);
        CHECK(s.eliciting == 1);
        CHECK(s.ack_at == s.largest_time + c.ack_rate.max_delay);
    }
    SUBCASE("peer frequency takes precedence including sequence zero")
    {
        c.ack_rate.received_sequence = 0;
        c.ack_rate.threshold = 4;
        peer.deliver(probe);
        CHECK(s.eliciting == 1);
        CHECK(s.ack_at == s.largest_time + c.ack_rate.max_delay);
    }
    SUBCASE("queued frames retain the normal piggyback opportunity")
    {
        test.pending(kind::application, 16);
        peer.deliver(probe);
        CHECK(s.ack_at == s.largest_time + c.ack_rate.max_delay);
    }
    SUBCASE("a flow control update alongside the probe retains the usual delay")
    {
        peer.deliver(control({2, 0, 0, 0, 0, 1, 0x10, 1}));
        CHECK(s.eliciting == 1);
        CHECK(s.ack_at == s.largest_time + c.ack_rate.max_delay);
    }
    CHECK(c.open);
    CHECK(c.flight == 0);
}

TEST_CASE("idle established QUIC arms a delayed ACK and schedules immediate feedback on its second packet")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    short_header_peer peer(test);
    c.confirmed = true;
    c.key(kind::initial).tx.reset();
    c.key(kind::handshake).tx.reset();
    c.pmtu.state = mtu_discovery::phase::complete;
    c.pmtu.due = never;
    c.local.ack_delay = 25;
    peer.deliver(control({1}));
    REQUIRE(c.open);
    CHECK_FALSE(c.queued);
    CHECK(c.expiry == c.space(kind::application).ack_at);
    CHECK(c.armed_expiry == c.expiry);
    peer.deliver(control({1}));
    REQUIRE(c.open);
    CHECK(c.queued);
    CHECK(c.space(kind::application).ack_at <= clock::now());
}

TEST_CASE("QUIC queues each incoming stream once in arrival order")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.confirmed = c.queued = true;
    c.local.max_bidi = 4;
    // STOP_SENDING can create the stream before its first data.
    frame_context context{kind::application};
    c.on_frame<false>(context, quic::wire::stop_sending_frame{.stream_id = 0, .error = 7});
    CHECK(c.incoming.empty());
    c.receive_stream(4, 1, pace::as_bytes("b"), true, std::nullopt, true);
    c.receive_stream(0, 0, pace::as_bytes("x"), true, std::nullopt, false);
    c.receive_stream(4, 0, pace::as_bytes("a"), false, std::nullopt, false);
    c.receive_stream(8, 0, {}, false, 11, false);
    REQUIRE(c.incoming.size() == 3);
    CHECK(c.incoming[0] == c.streams.at(4));
    CHECK(c.incoming[1] == c.streams.at(0));
    CHECK(c.incoming[2] == c.streams.at(8));
    CHECK(c.streams.at(4)->early);
    CHECK(c.streams.at(0)->peer_stop == 7);
    CHECK(c.streams.at(8)->peer_reset == 11);
    c.incoming.clear();
    c.receive_stream(4, 1, pace::as_bytes("b"), true, std::nullopt, false);
    CHECK(c.incoming.empty());
    CHECK(pace::as_string_view(c.streams.at(4)->ready) == "ab");
}

TEST_CASE("QUIC preserves reset codes and the smallest reliable prefix through delayed delivery")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server);
            auto& c = *test.state;
            c.confirmed = c.queued = true;
            c.local.max_bidi = 2;
            for (const auto code : {std::uint64_t{0}, quic::wire::maximum})
            {
                const auto id = code ? 4U : 0U;
                c.receive_stream(id, 4, {}, false, code, false, nullptr, 4);
                c.receive_stream(id, 4, {}, false, code, false, nullptr, 2);
                c.receive_stream(id, 4, {}, false, code, false, nullptr, 3);
                c.receive_stream(id, 0, pace::as_bytes("abcd"), true, std::nullopt, false);
                stream_state stream;
                stream.owner = test.state;
                stream.data = c.streams.at(id);
                CHECK_FALSE(stream.data->peer_reset);
                std::array<std::byte, 4> bytes{};
                REQUIRE(read_stream(stream, bytes) == 2);
                CHECK(pace::as_string_view(std::span(bytes).first(2)) == "ab");
                CHECK(stream.data->peer_reset == code);
                CHECK_FALSE(stream.data->reset_at);
                CHECK_THROWS_AS(c.receive_stream(id, 4, {}, false, 1, false), quic::wire::error);

                c.send_stream(stream.data, pace::as_bytes("xy"), false);
                c.reset_sending(*stream.data, code, 2);
                c.reset_sending(*stream.data, 1, 1);
                CHECK(stream.data->reset_code == code);
                CHECK(stream.data->reliable_size == 1);
                c.reset_sending(*stream.data, 1, 0);
                const auto expected = quic::wire::encode(quic::wire::reset_stream_frame{id, code, 2});
                CHECK(c.space(kind::application).pending.back()->data == expected);
            }
            co_return;
        }
    );
}

TEST_CASE("QUIC signals a blocked stream once per distinct limit including zero and the wire maximum")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.confirmed = c.queued = true;
            c.remote.max_bidi = 1;
            c.remote.max_data = quic::wire::maximum;
            stream_state stream;
            stream.owner = test.state;
            stream.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(stream.data);
            const auto& pending = c.space(kind::application).pending;
            for (const auto limit : {std::uint64_t{0}, std::uint64_t{1}, quic::wire::maximum})
            {
                const auto count = pending.size();
                stream.data->acknowledged = stream.data->total = stream.data->send_limit = limit;
                REQUIRE(write_stream(stream, pace::as_bytes("x")) == 0);
                REQUIRE(write_stream(stream, pace::as_bytes("y")) == 0);
                REQUIRE(pending.size() == count + 1);
                const auto expected = quic::wire::encode(quic::wire::stream_data_blocked_frame{0, limit});
                CHECK(pending.back()->data == expected);
            }
            co_return;
        }
    );
}

TEST_CASE("QUIC keeps live stream objects across interleaved opens and retirements")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_bidi = test.owner->config->initial_bidi_streams = 64;
    auto retained = c.stream_for(4);
    auto last = c.stream_for(252);
    for (std::uint64_t id = 248; id > 4; id -= 4)
    {
        const auto current = c.stream_for(id);
        CHECK(c.stream_for(id) == current);
        CHECK(c.stream_for(4) == retained);
        current->final_size = 0;
        current->finish = current->fin_acked = true;
        c.release(*current);
        CHECK(c.stream_closed(id));
        CHECK_FALSE(c.streams.contains(id));
    }
    const auto early = c.stream_for(0);
    CHECK(c.stream_for(252) == last);
    CHECK_FALSE(c.stream_closed(4));
    CHECK(c.streams.size() == 3);
    CHECK(early->id == 0);
}

TEST_CASE("QUIC replenishes stream slots in batches before the peer runs out")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_bidi = test.owner->config->initial_bidi_streams = 8;
    c.local.max_uni = test.owner->config->initial_uni_streams = 1;
    const auto retire = [&](std::uint64_t id)
    {
        auto stream = c.stream_for(id);
        stream->final_size = 0;
        stream->finish = stream->fin_acked = true;
        c.release(*stream);
    };

    retire(0);
    retire(4);
    CHECK(c.local.max_bidi == 8);
    auto& pending = c.space(kind::application).pending;
    REQUIRE(pending.empty());

    SUBCASE("a high stream ID consumes intervening slots")
    {
        CHECK_THROWS_AS(c.stream_for(32), quic::wire::error);
        c.stream_for(24);
        CHECK(c.local.max_bidi == 10);
        REQUIRE(pending.size() == 1);
        CHECK(pending.back()->data == control({0x12, 10}));
        c.stream_for(8);
        CHECK(pending.size() == 1);
    }
    SUBCASE("a matching blocked report releases every retired slot once")
    {
        short_header_peer peer(test);
        peer.deliver(control({0x16, 7}));
        CHECK(c.local.max_bidi == 8);
        peer.deliver(control({0x16, 8}));
        CHECK(c.local.max_bidi == 10);
        REQUIRE(pending.size() == 1);
        CHECK(pending.back()->data == control({0x12, 10}));
        peer.deliver(control({0x16, 8}));
        CHECK(pending.size() == 1);
    }
    SUBCASE("a busy sender batches grants but preserves a reserve")
    {
        c.buffered_send = test.owner->config->stream_window;
        c.stream_for(12);
        CHECK(c.local.max_bidi == 8);
        CHECK(c.released_slots[0] == 2);
        CHECK_THROWS_AS(c.stream_for(32), quic::wire::error);
        REQUIRE(pending.empty());
        SUBCASE("the peer reaches the lower reserve")
        {
            c.stream_for(20);
        }
        SUBCASE("a blocked report overrides the lower reserve")
        {
            short_header_peer peer(test);
            peer.deliver(control({0x16, 8}));
        }
        SUBCASE("the sender drains below a stream window")
        {
            --c.buffered_send;
            c.stream_for(16);
        }
        CHECK(c.local.max_bidi == 10);
        CHECK(c.released_slots[0] == 0);
        REQUIRE(pending.size() == 1);
        CHECK(pending.back()->data == control({0x12, 10}));
    }
    SUBCASE("control streams keep their reserve under bidirectional load")
    {
        c.local.max_uni = test.owner->config->initial_uni_streams = 8;
        c.buffered_send = test.owner->config->stream_window;
        retire(2);
        c.stream_for(14);
        CHECK(c.local.max_uni == 9);
        REQUIRE(pending.size() == 1);
        CHECK(pending.back()->data == control({0x13, 9}));
    }
    SUBCASE("one unidirectional slot recycles immediately")
    {
        retire(2);
        CHECK(c.local.max_uni == 2);
        CHECK(c.local.max_bidi == 8);
        REQUIRE(pending.size() == 1);
        CHECK(pending.back()->data == control({0x13, 2}));
    }
}

TEST_CASE("QUIC coalesces only consecutive unsent MAX_STREAMS of the same kind")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    auto& pending = c.space(kind::application).pending;
    c.local.max_bidi = test.owner->config->initial_bidi_streams = 62;
    c.local.max_uni = test.owner->config->initial_uni_streams = 1;
    const auto retire = [&](std::uint64_t id)
    {
        auto stream = c.stream_for(id);
        stream->final_size = 0;
        stream->finish = stream->fin_acked = true;
        c.release(*stream);
    };
    // Opening ordinal 61 consumes the whole bidirectional allowance.
    c.stream_for(61 * 4);
    retire(0);
    REQUIRE(pending.size() == 1);
    CHECK(pending.front()->data == control({0x12, 63}));

    SUBCASE("one frame grants every slot across the 63 to 64 encoding boundary")
    {
        retire(4);
        retire(8);
        CHECK(c.local.max_bidi == 65);
        REQUIRE(pending.size() == 1);
        CHECK(pending.front()->data == control({0x12, 65}));
    }
    SUBCASE("a retransmission must still describe the previous limit")
    {
        pending.front()->latest_packet = 0;
        retire(4);
        REQUIRE(pending.size() == 2);
        CHECK(pending.front()->data == control({0x12, 63}));
        CHECK(pending.back()->data == control({0x12, 64}));
    }
    SUBCASE("a retained reference fixes the contents of its frame")
    {
        auto first = pending.front();
        retire(4);
        REQUIRE(pending.size() == 2);
        CHECK(first->data == control({0x12, 63}));
        CHECK(pending.back()->data == control({0x12, 64}));
    }
    SUBCASE("opposite directions stay in order")
    {
        retire(2);
        retire(4);
        REQUIRE(pending.size() == 3);
        CHECK(pending[0]->data == control({0x12, 63}));
        CHECK(pending[1]->data == control({0x13, 2}));
        CHECK(pending[2]->data == control({0x12, 64}));
    }
}

TEST_CASE("native endpoint rejects retirement of a CID it has not sent")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    c.issue_id(); // Sequence 1, still queued.
    // Each retirement issued the next CID, so one packet could retire a chain of them without bound.
    buffer payload;
    for (std::uint64_t sequence = 1; sequence < 100; ++sequence)
    {
        quic::wire::append(payload, control({0x19, sequence}));
    }
    peer.deliver(payload);
    CHECK_FALSE(c.open);
    CHECK(error_code(c.failure) == 10);
}

TEST_CASE("native endpoint replaces a retired CID once and only after sending it")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    c.issue_id();
    for (unsigned round = 0; round < 50; ++round)
    {
        c.flush<false>();
        // Retire every CID that has been sent, and never acknowledge anything.
        buffer payload;
        for (const auto& [sequence, announcement] : c.id_announcements)
        {
            REQUIRE(announcement->transmitted());
            quic::wire::append(payload, control({0x19, sequence}));
        }
        peer.deliver(payload);
        REQUIRE(c.open);
        // One replacement per retirement, queued until it is sent.
        CHECK(c.id_announcements.size() == 1);
        CHECK(c.id_announcements.begin()->first == round + 2);
        CHECK(c.local_ids.size() == 2);
        CHECK(c.spaces[2].pending.size() <= 2);
    }
    // Every announcement but the latest was retired and will never be sent again.
    CHECK(
        std::ranges::count_if(
            c.spaces[2].sent,
            [](const auto& packet) { return packet.second.content && !packet.second.content->done; }
        )
        <= 1
    );
}

TEST_CASE("native multipath endpoint rejects retirement of a path CID it has not sent")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    (void)c.paths[1];
    c.issue_path_id(1);
    const quic::wire::path_retire_connection_id_frame retire{.path_id = 1, .retire = {0}};
    try
    {
        c.path_retire_connection_id(retire);
        FAIL("retired an unsent path CID");
    }
    catch (const quic::wire::error& e)
    {
        CHECK(e.code == 10);
    }
    c.flush<false>();
    c.path_retire_connection_id(retire);
    CHECK(c.paths.at(1).local_ids.size() == 1);
    CHECK(c.paths.at(1).local_ids.begin()->first == 1);
}

buffer new_connection_id(std::uint64_t sequence, std::uint64_t retire_prior_to, std::byte fill)
{
    auto frame = control({0x18, sequence, retire_prior_to});
    quic::wire::integer(frame, 1, 8);
    quic::wire::append(frame, buffer(8, fill));
    quic::wire::append(frame, buffer(16, fill));
    return frame;
}

std::size_t queued_retirements(const quic::detail::connection_state& c, std::uint64_t sequence)
{
    const auto frame = control({0x19, sequence});
    return static_cast<std::size_t>(std::ranges::count_if(
        c.spaces[2].pending,
        [&](const auto& content) { return !content->done && content->data == frame; }
    ));
}

TEST_CASE("native endpoint retires a stale peer CID once however often it arrives")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    c.peer_ids[0] = {c.destination, buffer(16, std::byte{0x77}), {}};
    peer.deliver(new_connection_id(10, 10, std::byte{0x21}));
    REQUIRE(c.open);
    // Each stale NEW_CONNECTION_ID frame queued another RETIRE_CONNECTION_ID(1), without bound.
    for (unsigned packet = 0; packet < 100; ++packet)
    {
        buffer payload;
        while (payload.size() < 1150)
        {
            quic::wire::append(payload, new_connection_id(1, 0, std::byte{0x33}));
        }
        peer.deliver(payload);
        REQUIRE(c.open);
    }
    CHECK(queued_retirements(c, 1) == 1);
    CHECK(queued_retirements(c, 0) == 1);
}

TEST_CASE("native endpoint closes when a peer leaves too many CID retirements unacknowledged")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    c.peer_ids[0] = {c.destination, buffer(16, std::byte{0x77}), {}};
    peer.deliver(new_connection_id(1000, 1000, std::byte{0x21}));
    // Sequence 0 is now retired; every distinct stale sequence number needs a retirement of its own.
    buffer payload;
    for (std::uint64_t sequence = 1; sequence < connection_state::max_unacknowledged_retirements; ++sequence)
    {
        quic::wire::append(payload, new_connection_id(sequence, 0, std::byte{0x33}));
    }
    peer.deliver(payload);
    REQUIRE(c.open);
    CHECK(c.peer_retirements.size() == connection_state::max_unacknowledged_retirements);
    // Acknowledged retirements no longer count.
    c.settle(c.peer_retirements.begin()->second);
    peer.deliver(new_connection_id(500, 0, std::byte{0x33}));
    REQUIRE(c.open);
    peer.deliver(new_connection_id(501, 0, std::byte{0x33}));
    CHECK_FALSE(c.open);
    CHECK(error_code(c.failure) == 9);
}

TEST_CASE("native multipath endpoint retires a stale path CID once")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    auto& p = c.paths[1];
    p.peer_ids[5] = {buffer(8, std::byte{0x44}), buffer(16, std::byte{0x44}), {}};
    p.retire_before = 5;
    const buffer cid(8, std::byte{0x33}), token(16, std::byte{0x33});
    const quic::wire::path_new_connection_id_frame stale{
        .path_id = 1,
        .id = {.sequence = 1, .connection_id = cid, .reset_token = token}
    };
    for (unsigned i = 0; i < 100; ++i)
    {
        c.path_new_connection_id(stale);
    }
    const auto retire = quic::wire::encode(quic::wire::path_retire_connection_id_frame{1, {1}});
    CHECK(
        std::ranges::count_if(c.spaces[2].pending, [&](const auto& content) { return content->data == retire; }) == 1
    );
}

buffer path_challenges(unsigned count)
{
    buffer payload;
    for (unsigned i = 0; i < count; ++i)
    {
        quic::wire::append(payload, quic::wire::buffer_of(0x1a));
        quic::wire::append(payload, buffer(8, static_cast<std::byte>(i)));
    }
    return payload;
}

TEST_CASE("native endpoint answers one PATH_CHALLENGE per packet on the active path")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    const auto packets = c.traffic.packets_sent;
    const auto flight = c.flight;
    // Each of 130 challenges in one packet drew its own padded 1200-byte datagram.
    peer.deliver(path_challenges(130));
    REQUIRE(c.open);
    CHECK(c.traffic.packets_sent - packets == 1);
    CHECK(c.sent_bytes >= base_mtu);
    // The response to the last challenge is charged to congestion control.
    CHECK(c.flight - flight >= base_mtu);
    const auto& [number, sent] = *c.spaces[2].sent.rbegin();
    REQUIRE(sent.content);
    CHECK(sent.content->unreliable);
}

TEST_CASE("native endpoint holds PATH_RESPONSE on a validated path without congestion window")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    test.controller().window = base_mtu - 1;
    const auto packets = c.traffic.packets_sent;
    for (unsigned i = 0; i < 10; ++i)
    {
        peer.deliver(path_challenges(1));
        REQUIRE(c.open);
    }
    CHECK(c.traffic.packets_sent == packets);
    test.controller().window = 65536;
    peer.deliver(path_challenges(1));
    CHECK(c.traffic.packets_sent - packets == 1);
}

TEST_CASE("native endpoint bounds out-of-order STREAM fragments across all streams")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_bidi = 64;
    c.local.max_uni = 64;
    // One-byte frames at odd offsets on every peer stream once kept a million fragments, 84 MB of heap, from about
    // 7 MB of frames: only the highest offsets count against flow control.
    const std::byte one{0x42};
    std::size_t fragments = 0;
    std::optional<std::uint64_t> error;
    for (std::uint64_t ordinal = 0; ordinal < 64 && !error; ++ordinal)
    {
        for (const std::uint64_t type : {0U, 2U})
        {
            const auto id = 4 * ordinal + type;
            for (std::uint64_t offset = 1; offset < 2 * 8192 && !error; offset += 2)
            {
                try
                {
                    c.receive_stream(id, offset, quic::wire::bytes(&one, 1), false, std::nullopt, false);
                    ++fragments;
                }
                catch (const quic::wire::error& e)
                {
                    error = e.code;
                }
            }
        }
    }
    REQUIRE(error);
    CHECK(*error == 1);
    CHECK(fragments == 8192);
}

TEST_CASE("native endpoint coalesces STREAM data that continues a waiting fragment")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_bidi = 2;
    const buffer chunk(1000, std::byte{0x61});
    // The first packet is lost; the 200 behind it arrive in order and wait in one fragment.
    for (std::uint64_t i = 1; i <= 200; ++i)
    {
        c.receive_stream(0, i * chunk.size(), chunk, false, std::nullopt, false);
    }
    const auto& stream = *c.streams.at(0);
    REQUIRE(stream.gaps);
    CHECK(stream.gaps->parts.size() == 1);
    CHECK(*c.stream_fragments == 1);
    c.receive_stream(0, 0, chunk, false, std::nullopt, false);
    CHECK_FALSE(stream.gaps);
    CHECK(*c.stream_fragments == 0);
    CHECK(stream.received_prefix == 201 * chunk.size());
    // A reset stream returns its fragments to the connection's count.
    c.receive_stream(4, 10, chunk, false, std::nullopt, false);
    CHECK(*c.stream_fragments == 1);
    c.streams.at(4)->clear_receive();
    CHECK(*c.stream_fragments == 0);
}

TEST_CASE("native endpoint bounds CRYPTO reassembly per encryption level")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    const std::byte one{0x16};
    quic::wire::crypto_frame f{};
    f.data = quic::wire::bytes(&one, 1);
    const auto rejected = [&](kind level, std::uint64_t offset)
    {
        f.offset = offset;
        try
        {
            c.receive_crypto(level, f);
        }
        catch (const quic::wire::error& e)
        {
            return e.code == 0xd;
        }
        return false;
    };
    // A ClientHello may not exceed 128 KiB, as for TLS over TCP. Nor may what a client sends at Handshake, unless the
    // server asked for a certificate (the core tests check that).
    CHECK(rejected(kind::initial, 128 * 1024));
    CHECK_FALSE(rejected(kind::initial, 128 * 1024 - 1));
    CHECK_FALSE(rejected(kind::handshake, 128 * 1024 - 1));
    CHECK(rejected(kind::handshake, 128 * 1024));
    CHECK(rejected(kind::application, 128 * 1024));
    // A message whose header announces more than the level accepts fails at once.
    const std::array<std::byte, 4> large_hello{std::byte{1}, std::byte{2}, std::byte{0}, std::byte{0}};
    f.offset = 0;
    f.data = large_hello;
    CHECK_THROWS_AS(c.receive_crypto(kind::initial, f), quic::wire::error);
    // Each level holds a bounded number of out-of-order fragments.
    f.data = quic::wire::bytes(&one, 1);
    for (std::uint64_t i = 0; i < epoch::max_fragments; ++i)
    {
        REQUIRE_FALSE(rejected(kind::application, 2 * i + 2));
    }
    CHECK(rejected(kind::application, 2 * epoch::max_fragments + 2));
}

// A client Initial padded to 1200 bytes, holding `payload` and PADDING.
buffer padded_initial(
    std::span<const std::byte> dcid,
    std::span<const std::byte> scid,
    std::uint64_t number,
    buffer payload
)
{
    auto header = quic::wire::prefix(quic::wire::kind::initial, quic::wire::v1, dcid, scid);
    header.front() |= std::byte{3};
    quic::wire::varint(header, 0);
    const auto room = 1200 - (header.size() + 2 + 4) - 16;
    REQUIRE(payload.size() <= room);
    payload.resize(room);
    quic::wire::varint(header, 4 + payload.size() + 16);
    quic::wire::integer(header, 4, number);
    auto sealer = quic::wire::protection::initial(quic::wire::v1, dcid, false, pace::crypto::direction::encrypt);
    return sealer.seal(header, payload, number);
}

buffer crypto_frame(std::uint64_t offset, std::span<const std::byte> data)
{
    auto frame = control({6, offset});
    quic::wire::vector(frame, data);
    return frame;
}

pace::task<void> attempt_connect(quic::connection& client, pace::udp::endpoint server)
{
    try
    {
        co_await client.connect(server, "localhost");
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the caller closes the client
    {
    }
}

struct captured_hello
{
    buffer hello, dcid, scid;
};

// The first ClientHello a client sends to `sink`, reassembled from its Initial datagrams.
pace::task<captured_hello> capture_client_hello(pace::udp::socket& sink)
{
    captured_hello result;
    std::map<std::uint64_t, buffer> stream;
    std::array<std::byte, 2048> raw;
    while (result.hello.empty())
    {
        const auto received = co_await sink.receive_from(raw);
        const auto datagram = std::span(raw).first(received.size);
        const auto h = quic::wire::inspect(datagram, 0);
        REQUIRE(h.type == quic::wire::kind::initial);
        result.dcid.assign(h.destination.begin(), h.destination.end());
        result.scid.assign(h.source.begin(), h.source.end());
        auto keys =
            quic::wire::protection::initial(quic::wire::v1, result.dcid, false, pace::crypto::direction::decrypt);
        const auto plain = keys.open(datagram.first(h.size), h.number_offset, 0);
        REQUIRE(plain);
        quic::wire::reader reader{plain->payload};
        while (!reader.rest.empty())
        {
            const auto frame = quic::wire::read_frame(reader, quic::wire::kind::initial);
            if (const auto* crypto = std::get_if<quic::wire::crypto_frame>(&frame))
            {
                stream[crypto->offset].assign(crypto->data.begin(), crypto->data.end());
            }
        }
        buffer joined;
        for (const auto& [offset, data] : stream)
        {
            if (offset != joined.size())
            {
                break;
            }
            quic::wire::append(joined, data);
        }
        if (joined.size() >= 4)
        {
            const auto size = 4 + (std::size_t{quic::wire::as_uint(joined[1])} << 16)
                              + (std::size_t{quic::wire::as_uint(joined[2])} << 8) + quic::wire::as_uint(joined[3]);
            if (joined.size() >= size)
            {
                joined.resize(size);
                result.hello = std::move(joined);
            }
        }
    }
    co_return result;
}

TEST_CASE("native server rejects CRYPTO data left at Initial after the ClientHello")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket sink(io, {"127.0.0.1", 0});
            quic::connection client(io, config.client, {.handshake_timeout = 2s});
            captured_hello captured;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(attempt_connect(client, sink.local_endpoint()));
                    captured = co_await capture_client_hello(sink);
                    client.close();
                }
            );
            // Send it to a server with the first bytes of another message behind it, in the frame that completes
            // the ClientHello or in a frame of its own.
            const auto& [hello, dcid, scid] = captured;
            const auto hello_bytes = std::span<const std::byte>(hello);
            const std::array<std::byte, 2> partial{std::byte{0x14}, std::byte{0}};
            for (const bool same_frame : {true, false})
            {
                CAPTURE(same_frame);
                admission_test server(io);
                const pace::udp::endpoint peer{"192.0.2.1", 1000};
                std::uint64_t number = 0;
                std::size_t offset = 0;
                for (; hello.size() - offset > 1000; offset += 1000)
                {
                    server.owner->inject(
                        padded_initial(dcid, scid, number++, crypto_frame(offset, hello_bytes.subspan(offset, 1000))),
                        peer,
                        {}
                    );
                }
                REQUIRE(server.owner->handshakes.size() == 1);
                const auto c = server.owner->handshakes.front();
                REQUIRE(c->open);
                buffer last(hello_bytes.begin() + static_cast<std::ptrdiff_t>(offset), hello_bytes.end());
                buffer rest;
                if (same_frame)
                {
                    quic::wire::append(last, partial);
                    rest = crypto_frame(offset, last);
                }
                else
                {
                    rest = crypto_frame(offset, last);
                    quic::wire::append(rest, crypto_frame(hello.size(), partial));
                }
                server.owner->inject(padded_initial(dcid, scid, number, std::move(rest)), peer, {});
                CHECK(c->key(quic::wire::kind::handshake).tx);
                CHECK_FALSE(c->open);
                CHECK(error_code(c->failure) == 10);
            }
        }
    );
}

TEST_CASE("QUIC acquires a fragment counter only when a stream needs reassembly")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_bidi = 2;
    c.receive_stream(0, 0, pace::as_bytes("ab"), true, std::nullopt, false);
    c.receive_stream(0, 0, pace::as_bytes("ab"), true, std::nullopt, false);
    c.receive_stream(0, 2, {}, true, std::nullopt, false);
    CHECK_FALSE(c.streams.at(0)->gaps);
    c.receive_stream(4, 0, pace::as_bytes("ab"), false, std::nullopt, false);
    const auto& stream = *c.streams.at(4);
    CHECK_FALSE(stream.gaps);
    c.receive_stream(4, 4, pace::as_bytes("ef"), true, std::nullopt, false);
    REQUIRE(stream.gaps);
    CHECK(stream.gaps->shared == c.stream_fragments);
    CHECK(*c.stream_fragments == 1);
    c.receive_stream(4, 2, pace::as_bytes("cd"), false, std::nullopt, false);
    CHECK(*c.stream_fragments == 0);
    CHECK_FALSE(stream.gaps);
    CHECK(stream.received_prefix == 6);
    CHECK(pace::as_string_view(stream.ready) == "abcdef");
}

TEST_CASE("QUIC contiguous STREAM delivery respects the shared fragment limit and duplicate offsets")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_uni = 4;
    auto stream = c.stream_for(2);
    // Fill the actual connection-wide budget with disjoint single bytes.
    constexpr auto limit = connection_state::max_stream_fragments;
    for (std::uint64_t i = 0; i < limit; ++i)
    {
        c.receive_stream(6, 2 * i + 1, pace::as_bytes("b"), false, std::nullopt, false);
    }
    REQUIRE(*c.stream_fragments == limit);
    CHECK_FALSE(stream->gaps);
    const auto receive = [&](std::string_view data)
    { c.receive_stream(2, 0, pace::as_bytes(data), false, std::nullopt, false); };
    CHECK_THROWS_AS(receive("ab"), quic::wire::error);
    CHECK(stream->received_prefix == 0);
    CHECK(*c.stream_fragments == limit);
    c.receive_stream(6, 2 * limit, {}, false, 42, false);
    CHECK_FALSE(c.streams.at(6)->gaps);
    CHECK(*c.stream_fragments == 0);
    receive("ab");
    receive("abcd");
    CHECK(pace::as_string_view(stream->ready) == "abcd");
    CHECK_FALSE(stream->gaps);
    CHECK(stream->received_prefix == 4);
    CHECK(*c.stream_fragments == 0);
}

TEST_CASE("QUIC trims retransmitted prefixes and releases the last waiting range")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_bidi = 1;
    const auto receive = [&](std::uint64_t offset, std::string_view data, bool fin = false)
    { c.receive_stream(0, offset, pace::as_bytes(data), fin, std::nullopt, false); };
    receive(0, "ab");
    const auto& stream = *c.streams.at(0);
    receive(1, "bc");
    CHECK_FALSE(stream.gaps);
    CHECK(stream.received_prefix == 3);
    receive(5, "fg");
    receive(9, "jk");
    receive(13, {}, true);
    REQUIRE(*c.stream_fragments == 2);
    // A retransmission ends exactly where the next waiting range begins.
    receive(2, "cde");
    CHECK(stream.received_prefix == 7);
    CHECK(*c.stream_fragments == 1);
    CHECK(pace::as_string_view(stream.ready) == "abcdefg");
    // Cross the remaining range, then reopen a gap after its tree was freed.
    receive(6, "ghijk");
    CHECK_FALSE(stream.gaps);
    CHECK(*c.stream_fragments == 0);
    receive(12, "m", true);
    CHECK(*c.stream_fragments == 1);
    receive(11, "l");
    receive(0, "abcdefghijklm", true);
    CHECK_FALSE(stream.gaps);
    CHECK(*c.stream_fragments == 0);
    CHECK(stream.received_prefix == 13);
    CHECK(pace::as_string_view(stream.ready) == "abcdefghijklm");
}

TEST_CASE("QUIC workers reuse a drained stream window without pinning live streams")
{
    using namespace quic::detail;
    for (const auto profile : {pace::resource_profile::balanced, pace::resource_profile::low_memory})
    {
        pace::io_context io(pace::io_backend::automatic, profile);
        auto exercise = [&]() -> pace::task<void>
        {
            pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
            paced_test_connection test(io);
            auto& streams = test.state->streams;
            auto retained = std::make_shared<stream_buffer>();
            retained->id = 2;
            streams.insert(retained);
            const auto open = [&](std::uint64_t first, std::uint64_t count)
            {
                for (std::uint64_t i = 0; i < count; ++i)
                {
                    auto stream = std::make_shared<stream_buffer>();
                    stream->id = first + 4 * i;
                    streams.insert(stream);
                }
            };
            const auto retire = [&](std::uint64_t first)
            {
                std::weak_ptr<stream_buffer> old = streams.at(first);
                for (std::uint64_t i = 0; i < 64; ++i)
                {
                    auto stream = streams.at(first + 4 * i);
                    stream->finish = stream->fin_acked = true;
                    stream->final_size = 0;
                    test.state->release(*stream);
                }
                CHECK(old.expired());
                REQUIRE(streams.size() == 1);
                CHECK(streams.at(2) == retained);
                CHECK(streams.indexed_slots() == 8);
            };

            open(0, 64);
            CHECK(streams.indexed_slots() == 128);
            retire(0);
            open(256, 8);
            CHECK(streams.indexed_slots() == (profile == pace::resource_profile::low_memory ? 16 : 128));
            open(288, 56);
            retire(256);
            (void)worker.poll_timeout(-1);
            open(512, 8);
            CHECK(streams.indexed_slots() == 16);
            CHECK(streams.at(2) == retained);
            io.stop();
            co_return;
        };
        io.spawn(exercise());
        io.run();
    }
}

TEST_CASE("QUIC stream IDs survive direct-slot collisions, contraction and 0-RTT-style reuse")
{
    using namespace quic::detail;
    stream_index<stream_buffer> streams;
    std::vector<std::shared_ptr<stream_buffer>> live;
    const auto add = [&](std::uint64_t id)
    {
        auto stream = std::make_shared<stream_buffer>();
        stream->id = id;
        streams.insert(stream);
        live.push_back(stream);
    };
    add(0);
    add(32); // Same slot in the initial window.
    for (std::uint64_t id = 64; id < 384; ++id)
    {
        add(id);
    }
    add(quic::wire::maximum);
    CHECK(streams.size() == live.size());
    // The accepted 0-RTT walk must visit each stream exactly once.
    streams.for_each([](stream_buffer& stream) { ++stream.send_limit; });
    for (const auto& stream : live)
    {
        CHECK(stream->send_limit == 1);
        CHECK(streams.at(stream->id) == stream);
    }
    for (std::size_t i = live.size(); i > 2; --i)
    {
        const auto id = live[i - 1]->id;
        streams.erase(id);
        streams.erase(id);
        CHECK_FALSE(streams.contains(id));
    }
    REQUIRE(streams.size() == 2);
    CHECK(streams.at(0) == live[0]);
    CHECK(streams.at(32) == live[1]);
    streams.erase(0);
    add(0); // A rejected 0-RTT attempt may reopen the first stream.
    CHECK(streams.at(0) == live.back());
    CHECK(streams.at(32) == live[1]);
    streams.clear();
    CHECK(streams.empty());
    CHECK_THROWS_AS(streams.at(32), std::out_of_range);
}

TEST_CASE("QUIC stream removal publishes the new membership before releasing either kind of slot")
{
    using namespace quic::detail;

    for (const auto id : {0U, 32U})
    {
        std::array<stream_buffer, 2> buffers;
        std::size_t remaining = 0;
        stream_index<stream_buffer> streams;
        for (const auto next : {0U, 32U})
        {
            auto& entry = buffers[next / 32U];
            entry.id = next;
            // The stack owns the storage. Observe the index at the point
            // where its last shared reference to this entry disappears.
            streams.insert(
                std::shared_ptr<stream_buffer>(
                    &entry,
                    [&](const stream_buffer* stream)
                    {
                        if (stream->id == id)
                        {
                            remaining = streams.size();
                            streams.erase(32U - id);
                        }
                    }
                )
            );
        }
        streams.erase(id);
        CHECK(remaining == 1);
        CHECK(streams.empty());
    }
}

TEST_CASE("QUIC stale retirement cannot release a replacement or return credit twice")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local.max_uni = 128;
    auto old = c.stream_for(2, true);
    old->final_size = 0;
    c.streams.erase(2);
    auto current = c.stream_for(2, true);
    current->final_size = 0;
    auto other = c.stream_for(34, true);
    CHECK(c.stream_for(2, true) == current);
    c.release(*old);
    CHECK(c.streams.at(2) == current);
    CHECK(c.released_slots[1] == 0);
    c.release(*current);
    c.consumed(*current, 0);
    CHECK(c.released_slots[1] == 1);
    CHECK_FALSE(c.streams.contains(2));
    CHECK(c.streams.at(34) == other);
}

TEST_CASE("native stream ID gaps a peer leaves stay within its stream limit")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    constexpr std::uint64_t initial = 64;
    c.local.max_uni = initial;
    // A peer that opens only odd ordinals leaves a gap below each one. The gaps count as opened streams (RFC 9000,
    // Section 3.2), and only closed streams return credit, so they can never outnumber the initial limit.
    std::uint64_t completed = 0;
    std::optional<std::uint64_t> error;
    for (std::uint64_t ordinal = 1; !error; ordinal += 2)
    {
        try
        {
            c.receive_stream(4 * ordinal + 2, 0, {}, true, std::nullopt, false);
        }
        catch (const quic::wire::error& e)
        {
            error = e.code;
            break;
        }
        c.release(*c.streams.at(4 * ordinal + 2));
        ++completed;
    }
    // Ordinal 2k - 1 needs a limit of 2k, while k - 1 closed streams raised it to initial + k - 1.
    CHECK(error == 4);
    CHECK(completed == initial - 1);
    CHECK(c.closed_streams[2].size() == completed);
    CHECK(c.local.max_uni == initial + completed);
}

TEST_CASE("native qlog neither assigns tuples to nor fully records unauthenticated packets")
{
    using namespace quic::detail;
    // The trace outlives the connection, which writes its last record when destroyed.
    std::vector<std::string> records;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    short_header_peer peer(test);
    auto& c = *test.state;
    test.owner->config->log_destination = quic::trace::qlog(
        [&](std::string_view) -> quic::trace::qlog::writer
        { return [&](std::string_view record) { records.emplace_back(record); }; }
    );
    c.log = qlog_trace::start(c);
    REQUIRE(c.log);
    // Next-phase keys that the test has at hand instead of a TLS handshake.
    c.next_rx.emplace(
        quic::wire::protection::initial(c.version, buffer(8, std::byte{0x99}), true, pace::crypto::direction::decrypt)
    );
    const auto events = [&](std::string_view name)
    { return std::ranges::count_if(records, [&](const auto& r) { return r.find(name) != std::string::npos; }); };
    const auto tuples = events("tuple_assigned");
    // Anyone who knows the CID can send undecryptable packets from as many addresses as it likes.
    auto junk = quic::wire::prefix(kind::application, c.version, c.source, {});
    junk.resize(junk.size() + 60, std::byte{0x5a});
    const auto h = quic::wire::inspect(junk, test.owner->cid_length);
    for (std::uint16_t port = 1; port <= 1000; ++port)
    {
        const pace::udp::endpoint spoofed{"192.0.2.9", port};
        c.receive<true>(h, junk, {c.primary_port(), spoofed});
        REQUIRE(c.open);
    }
    CHECK(events("tuple_assigned") == tuples);
    CHECK(events("packet_dropped") == 64);
    // Authenticated packets top the budget up again, one each.
    peer.deliver(control({1}));
    c.receive<true>(h, junk, {c.primary_port(), c.peer});
    c.receive<true>(h, junk, {c.primary_port(), c.peer});
    CHECK(events("packet_dropped") == 65);
}

TEST_CASE("native server discards later client Initials in datagrams under 1200 bytes")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            const pace::udp::endpoint peer{"192.0.2.1", 1000};
            const auto dcid = random_cid();
            server.owner->inject(silent_initial(dcid), peer, {});
            REQUIRE(server.owner->handshakes.size() == 1);
            const auto& initial = server.owner->handshakes.front()->spaces[0];
            REQUIRE(initial.received.size() == 1);
            server.owner->inject(silent_initial(dcid, {}, 600, 1), peer, {});
            CHECK(initial.expected() == 1);
            server.owner->inject(silent_initial(dcid, {}, 1200, 2), peer, {});
            CHECK(initial.expected() == 3);
            co_return;
        }
    );
}

TEST_CASE("native frame decoder reports retire_prior_to above the sequence number as FRAME_ENCODING_ERROR")
{
    for (const auto type : {std::uint64_t{0x18}, std::uint64_t{quic::wire::path_new_cid}})
    {
        CAPTURE(type);
        auto frame = type == 0x18 ? control({type, 3, 4}) : control({type, 1, 3, 4});
        quic::wire::integer(frame, 1, 8);
        quic::wire::append(frame, buffer(24, std::byte{0x21}));
        quic::wire::reader reader{frame};
        try
        {
            (void)quic::wire::read_frame(reader, quic::wire::kind::application);
            FAIL("accepted retire_prior_to above the sequence number");
        }
        catch (const quic::wire::error& e)
        {
            CHECK(e.code == 7);
        }
    }
}

TEST_CASE("native endpoint updates keys before the AEAD limit and closes with AEAD_LIMIT_REACHED at it")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = true;
    // Halfway to the limit, without an acknowledgement in this phase, sending simply goes on.
    c.tx_generation_count = std::uint64_t{1} << 21;
    CHECK(c.send_packet<false>(kind::application, control({1})));
    // Once one arrives, the key update starts: this harness has no TLS secrets, so reaching for them throws.
    c.phase_acked = true;
    CHECK_THROWS_WITH_AS(
        (void)c.send_packet<false>(kind::application, control({1})),
        "QUIC TLS handshake has not started",
        std::logic_error
    );
    // At the limit, a peer that never acknowledged the phase gets AEAD_LIMIT_REACHED, not an internal error.
    c.phase_acked = false;
    c.tx_generation_count = std::uint64_t{1} << 22;
    try
    {
        (void)c.send_packet<false>(kind::application, control({1}));
        FAIL("sent past the AEAD limit");
    }
    catch (const quic::wire::error& e)
    {
        CHECK(e.code == 0xf);
    }
    c.tls.emplace(pace::tls::handshake13::client({}, "localhost"));
    const auto packets = c.traffic.packets_sent;
    c.fail(std::make_exception_ptr(quic::wire::error(0xf, "QUIC AEAD confidentiality limit reached")));
    CHECK_FALSE(c.open);
    CHECK(error_code(c.failure) == 0xf);
    // The CONNECTION_CLOSE itself still went out.
    CHECK(c.traffic.packets_sent == packets + 1);
}

// Delivers one 1-RTT packet from `from` to the test connection, as a peer on multipath path `path_id` would.
void deliver_on_path(
    paced_test_connection& test,
    std::uint32_t path_id,
    const pace::udp::endpoint& from,
    std::uint64_t number,
    buffer payload
)
{
    using namespace quic::detail;
    auto& c = *test.state;
    const path_view route{test.owner->port, from, 0, path_id, nullptr};
    c.frames<false>(kind::application, {std::move(payload), number, 0}, 1200, route);
}

TEST_CASE("QUIC holds feedback while the selected path is abandoned and its successor still validates")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = c.parameters_set = true;
    c.local.initial_max_path_id = c.remote.initial_max_path_id = 2;
    c.local_path_limit = c.peer_path_limit = 2;
    test.add_path(test.owner->port);
    const pace::udp::endpoint third_peer{"127.0.0.1", 25003};
    auto& third = c.paths[2];
    third.controller = test.owner->policies.path();
    third.validation.socket = test.owner->port;
    third.validation.peer = third_peer;
    third.validation.deadline = clock::now() + 1s;
    third.peer_ids[0].id.assign(8, std::byte{0x22});
    // The peer abandons path 0 and carries on over path 1.
    c.retire_data_path(0, "peer_abandoned");
    REQUIRE(c.open);
    REQUIRE(c.selected_path == 1);
    auto& output = *test.owner->port;
    output.packets.clear();
    // While path 2 validates, it abandons path 1 in an ack-eliciting packet on path 2. No path can carry the
    // PATH_ACK: sending it on the selected path once read the CID of a path that had released all of them.
    auto abandon = control({quic::wire::path_abandon, 1, 0});
    quic::wire::append(abandon, control({1}));
    deliver_on_path(test, 2, third_peer, 0, std::move(abandon));
    REQUIRE(c.open);
    CHECK(c.paths.at(1).abandoned);
    CHECK(c.paths.at(1).peer_ids.empty());
    CHECK_FALSE(c.send_on<false>(1, control({1})));
    CHECK(c.paths.at(2).packets.ack_at == never);
    CHECK(output.packets.empty());
    // Once path 2 can send, the next ack-eliciting packet draws its feedback there.
    third.validation.validated = true;
    third.validation.deadline = never;
    deliver_on_path(test, 2, third_peer, 1, control({1}));
    REQUIRE(c.open);
    REQUIRE(output.packets.size() == 1);
    CHECK(output.packets.front().path_id == 2);
    CHECK(c.paths.at(2).packets.ack_at == never);
}

TEST_CASE("QUIC moves off an abandoned selected path when another path is usable")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = c.parameters_set = true;
    c.local.initial_max_path_id = c.remote.initial_max_path_id = 2;
    c.local_path_limit = c.peer_path_limit = 2;
    test.add_path(test.owner->port);
    c.retire_data_path(0, "peer_abandoned");
    REQUIRE(c.selected_path == 1);
    // Path 1 goes while path 2 only validates: nothing usable is left to select.
    auto& third = c.paths[2];
    third.controller = test.owner->policies.path();
    third.validation.socket = test.owner->port;
    third.validation.peer = c.peer;
    third.validation.deadline = clock::now() + 1s;
    third.peer_ids[0].id.assign(8, std::byte{0x22});
    third.recovery.pmtu.state = mtu_discovery::phase::complete;
    c.retire_data_path(1, "peer_abandoned");
    REQUIRE(c.open);
    CHECK(c.selected_path == 1);
    // Path 2 validates and path 1's ID is reused for nothing: a later retirement finds the stale selection.
    third.validation.validated = true;
    third.validation.deadline = never;
    c.zero_abandoned = false;
    c.retire_data_path(0, "peer_abandoned");
    REQUIRE(c.open);
    CHECK(c.selected_path == 2);
}

TEST_CASE("an established QUIC client rides out local send errors as packet loss")
{
    settings config;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("a"));
            auto in = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 1)) == "a");
            // ENETUNREACH on every send, as while an interface is down: this once closed the client at once.
            network_log::failed_port = client.local_endpoint().port;
            network_log::socket_error = true;
            co_await out.write_all(pace::as_bytes("after"));
            co_await io.sleep_for(40ms);
            CHECK(client.is_open());
            CHECK(network_log::dropped > 1);
            network_log::failed_port = 0;
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 5)) == "after");
            CHECK(client.is_open());
        }
    );
    network_log::clear(false);
}

TEST_CASE("a QUIC connect that cannot reach the network reports the socket's error")
{
    settings config;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<policies> client(io, config.client, config.client_transport);
            network_log::failed_port = client.local_endpoint().port;
            network_log::socket_error = true;
            const auto started = quic::cc::clock::now();
            const auto result = co_await pace::as_result(client.connect(server.local_endpoint(), "localhost"));
            REQUIRE_FALSE(result);
            // Not operation_canceled, which callers take for their own cancellation.
            CHECK(result.error() == std::errc::network_unreachable);
            CHECK(quic::cc::clock::now() - started < 2s);
            CHECK_FALSE(client.is_open());
        }
    );
    network_log::clear(false);
}

TEST_CASE("a QUIC client reports the error of a socket it can no longer send on")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.authenticated_packet = true;
            c.source = test.owner->cid();
            c.local_ids[0] = c.source;
            test.owner->routes[c.source] = c.weak_from_this();
            test.writer->fail_with = std::errc::bad_file_descriptor;
            REQUIRE(c.send_on<false>(0, control({1})));
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            CHECK_FALSE(test.owner->open);
            CHECK_FALSE(c.open);
            try
            {
                c.check(false);
                FAIL("a failed connection passed its check");
            }
            catch (const std::system_error& e)
            {
                CHECK(e.code() == std::errc::bad_file_descriptor);
            }
        }
    );
}

TEST_CASE("QUIC backs off after consecutive writer rejections and gives up a path below 1200 bytes")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.authenticated_packet = true;
            const auto round = [&]() -> pace::task<void>
            {
                c.send_retry_at = never;
                c.flush<false>();
                while (test.owner->port->writing)
                {
                    co_await io.yield();
                }
            };
            // ENOBUFS: the frame is requeued and each round waits twice as long, 1 ms to 128 ms.
            test.writer->fail_with = std::errc::no_buffer_space;
            const auto content = test.pending(kind::application, 50);
            for (unsigned i = 0; i < 10; ++i)
            {
                co_await round();
                REQUIRE(c.open);
                REQUIRE(test.owner->open);
                REQUIRE(c.space(kind::application).pending.front() == content);
                CHECK(c.send_rejections == i + 1);
                CHECK(c.send_retry_at - clock::now() <= 1ms * (1U << std::min(i, 7U)));
            }
            // By now the wait is 128 ms: well above the single millisecond every retry used to take.
            CHECK(c.send_retry_at - clock::now() > 64ms);
            // A rejection long after the last retry starts a new series.
            c.last_send_rejection = clock::now() - 2s;
            CHECK(c.rejection_backoff(clock::now(), false) == 1ms);
            // EMSGSIZE for a datagram of at most 1200 bytes: no QUIC path. It ends in NO_VIABLE_PATH rather
            // than a retry every millisecond for as long as the peer keeps the connection from idling out.
            test.writer->fail_with.reset();
            test.writer->reject_all = true;
            c.send_rejections = c.size_rejections = 0;
            for (unsigned i = 0; i + 1 < connection_state::max_size_rejections; ++i)
            {
                co_await round();
                REQUIRE(c.open);
            }
            co_await round();
            CHECK_FALSE(c.open);
            CHECK(error_code(c.failure) == 0x10);
        }
    );
}

TEST_CASE("a QUIC socket writer survives a packet I/O policy that throws something other than a system error")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto sent = std::make_shared<std::vector<std::size_t>>();
            auto failures = std::make_shared<unsigned>(1);
            paced_test_connection test(
                io,
                quic::io::injected{
                    {"127.0.0.1", 25001},
                    [sent, failures](auto bytes, auto, auto) -> pace::task<std::size_t>
                    {
                        if (*failures)
                        {
                            --*failures;
                            throw std::runtime_error("packet I/O policy failure");
                        }
                        sent->push_back(bytes.size());
                        co_return bytes.size();
                    },
                    false,
                    true
                }
            );
            auto& c = *test.state;
            auto& output = *test.owner->port;
            const auto content = test.pending(kind::application, 50);
            c.flush<false>();
            REQUIRE(output.writing);
            for (unsigned turn = 0; turn < 1000 && output.writing; ++turn)
            {
                co_await io.yield();
            }
            // The writer used to end with the exception and leave `writing` set: nothing left this socket again.
            REQUIRE_FALSE(output.writing);
            CHECK(test.owner->open);
            CHECK(c.open);
            CHECK(sent->empty());
            // Recovery treats the datagram as lost and sends its frame again.
            REQUIRE(c.space(kind::application).pending.size() == 1);
            CHECK(c.space(kind::application).pending.front() == content);
            c.send_retry_at = never;
            c.flush<false>();
            for (unsigned turn = 0; turn < 1000 && output.writing; ++turn)
            {
                co_await io.yield();
            }
            CHECK(sent->size() == 1);
        }
    );
}

struct switchable_cid
{
    std::shared_ptr<bool> failing = std::make_shared<bool>();

    std::vector<std::byte> operator()() const
    {
        if (*failing)
        {
            throw std::runtime_error("connection ID policy failure");
        }
        return random_cid();
    }
};

struct switchable_cid_policies : injected_server_policies
{
    using connection_id = switchable_cid;
};

TEST_CASE("native listener drops the datagram when its connection ID policy throws in a stateless reply")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            const switchable_cid issuer;
            auto sent = std::make_shared<std::vector<recorded_datagram>>();
            admission_test server(
                io,
                {.require_retry = true},
                engine_access::factory<switchable_cid_policies>(
                    [issuer] { return issuer; },
                    quic::io::injected{
                        admission_test::local,
                        [sent](auto bytes, auto peer, auto)
                        { return record_datagram(sent, buffer(bytes.begin(), bytes.end()), std::move(peer)); }
                    }
                )
            );
            server.sent = sent;
            const pace::udp::endpoint client{"192.0.2.1", 1000};
            // The Retry needs a new CID. The exception once left through the receive loop and took the listener, or
            // through inject() into the application's own receive loop.
            *issuer.failing = true;
            CHECK_NOTHROW(server.initial(client, random_cid()));
            co_await io.sleep_for(2ms);
            CHECK(server.owner->open);
            CHECK(sent->empty());
            *issuer.failing = false;
            server.initial(client, random_cid());
            co_await io.sleep_for(2ms);
            CHECK(server.count(kind::retry) == 1);
            // The same for the Initial that would start a handshake.
            *issuer.failing = true;
            const auto handshakes = server.owner->handshakes.size();
            CHECK_NOTHROW(server.follow_retry(client));
            CHECK(server.owner->open);
            CHECK(server.owner->handshakes.size() == handshakes);
        }
    );
}

// A NEW_TOKEN token as engine::new_token seals it, issued `age` ago.
buffer aged_new_token(quic::detail::engine& owner, const pace::udp::endpoint& peer, std::chrono::seconds age)
{
    using namespace quic::detail;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(clock::now().time_since_epoch());
    REQUIRE(now > age);
    auto contents = buffer_of(1);
    quic::wire::append(contents, pace::crypto::detail::copy(pace::crypto::detail::text(peer.address)));
    contents.push_back(std::byte{0});
    quic::wire::integer(contents, 4, peer.scope_id);
    quic::wire::integer(contents, 2, 0);
    quic::wire::integer(contents, 4, quic::wire::v1);
    quic::wire::integer(contents, 8, static_cast<std::uint64_t>((now - age).count()));
    return pace::tls::detail::ticket_keys_access::seal(owner.new_tokens, contents);
}

TEST_CASE("a NEW_TOKEN validates one handshake for hours after it was issued")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            auto& owner = *server.owner;
            const pace::udp::endpoint client{"192.0.2.1", 1000};
            const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(clock::now().time_since_epoch());
            // A token the engine issues is the one the test builds.
            server.initial(client, random_cid(), owner.new_token(client, quic::wire::v1));
            REQUIRE(owner.handshakes.size() == 1);
            CHECK(owner.handshakes.back()->address_valid);
            if (uptime <= engine::new_token_lifetime + 1min)
            {
                MESSAGE("the steady clock is too young to age a token");
                co_return;
            }
            // Thirty seconds was the lifetime of Retry and NEW_TOKEN tokens alike: a token for a later connection
            // was useless by the time it was wanted.
            const auto token = aged_new_token(owner, client, 10min);
            server.initial({"192.0.2.1", 2000}, random_cid(), token);
            REQUIRE(owner.handshakes.size() == 2);
            CHECK(owner.handshakes.back()->address_valid);
            // Replayed, it validates nothing: the handshake stays under the 3x anti-amplification limit.
            server.initial({"192.0.2.1", 3000}, random_cid(), token);
            REQUIRE(owner.handshakes.size() == 3);
            CHECK_FALSE(owner.handshakes.back()->address_valid);
            // Nor does one from another address, or one past its lifetime.
            server.initial({"192.0.2.9", 1000}, random_cid(), aged_new_token(owner, client, 10min));
            REQUIRE(owner.handshakes.size() == 4);
            CHECK_FALSE(owner.handshakes.back()->address_valid);
            const auto expired = aged_new_token(owner, client, engine::new_token_lifetime + 1min);
            server.initial({"192.0.2.1", 4000}, random_cid(), expired);
            REQUIRE(owner.handshakes.size() == 5);
            CHECK_FALSE(owner.handshakes.back()->address_valid);
            // A NEW_TOKEN is not a Retry token, whatever its key: sealed with the Retry ring it is ignored.
            auto contents = buffer_of(1);
            quic::wire::integer(contents, 8, 0);
            const auto misplaced = pace::tls::detail::ticket_keys_access::seal(owner.tokens, contents);
            server.initial({"192.0.2.1", 5000}, random_cid(), misplaced);
            REQUIRE(owner.handshakes.size() == 6);
            CHECK_FALSE(owner.handshakes.back()->address_valid);
        }
    );
}

TEST_CASE("native server keeps no closing state for handshakes that fail before address validation")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            auto& owner = *server.owner;
            // Not a ClientHello: TLS fails each handshake at once, which frees its slot for the next spoofed
            // Initial. Each one used to leave closing state behind for three probe timeouts, without limit.
            const std::array garbage{
                std::byte{2},
                std::byte{0},
                std::byte{0},
                std::byte{4},
                std::byte{1},
                std::byte{2},
                std::byte{3},
                std::byte{4}
            };
            const buffer scid(8, std::byte{0x5a});
            for (std::uint16_t i = 0; i < 1000; ++i)
            {
                owner.inject(
                    padded_initial(random_cid(), scid, 0, crypto_frame(0, garbage)),
                    {"192.0.2.1", static_cast<std::uint16_t>(1000 + i)},
                    {}
                );
                if (i == 0)
                {
                    REQUIRE(owner.handshakes.size() == 1);
                    REQUIRE_FALSE(owner.handshakes.front()->open);
                }
            }
            CHECK(owner.terminal.empty());
            CHECK(owner.terminal_routes == 0);
            CHECK(owner.handshakes.size() <= engine::unvalidated_limit + 1);
            co_await io.sleep_for(5ms);
            // At most one CONNECTION_CLOSE answered each, within the anti-amplification limit.
            CHECK(server.sent->size() <= 1000);
            // A client that proved its address does get closing state when its handshake fails.
            admission_test careful(io, {.require_retry = true});
            const pace::udp::endpoint client{"198.51.100.7", 443};
            careful.initial(client, random_cid());
            co_await io.sleep_for(2ms);
            careful.follow_retry(client);
            REQUIRE(careful.owner->handshakes.size() == 1);
            REQUIRE(careful.owner->handshakes.back()->address_valid);
            careful.owner->handshakes.back()->close(10, false);
            CHECK(careful.owner->terminal_routes == 1);
            CHECK_FALSE(careful.owner->terminal.empty());
        }
    );
}

TEST_CASE("QUIC bounds the closing state an engine keeps")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    auto& owner = *test.owner;
    for (std::size_t i = 0; i < engine::terminal_limit + 100; ++i)
    {
        c.local_ids[0] = random_cid();
        owner.retain_terminal(c, buffer(40));
    }
    CHECK(owner.terminal_routes == engine::terminal_limit);
    CHECK(owner.terminal.size() <= 2 * engine::terminal_limit);
    owner.close();
    CHECK(owner.terminal_routes == 0);
}

TEST_CASE("native endpoint answers a stopped connection's peer with a stateless reset")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            auto& owner = *server.owner;
            const pace::udp::endpoint client{"192.0.2.1", 1000};
            server.initial(client, random_cid());
            REQUIRE(owner.handshakes.size() == 1);
            // Held like an application's handle while the connection idles out: no closing state, yet its routes
            // stay, and the peer's packets used to vanish until its own timeout.
            const auto c = owner.handshakes.front();
            c->stop();
            co_await io.sleep_for(2ms);
            server.sent->clear();
            buffer packet(60);
            pace::crypto::random_bytes(packet);
            packet[0] = std::byte{0x41};
            std::ranges::copy(c->source, packet.begin() + 1);
            owner.inject(packet, client, {});
            co_await io.sleep_for(2ms);
            REQUIRE(server.sent->size() == 1);
            const auto& reset = server.sent->front().data;
            CHECK(reset.size() < packet.size());
            const auto token = owner.reset_token(c->source);
            CHECK(std::ranges::equal(std::span(reset).last(16), token));
        }
    );
}

TEST_CASE("QUIC rotates an immutable STREAM behind a fresh MAX_STREAMS without moving credit or FIN")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server);
            auto& c = *test.state;
            auto& space = c.space(kind::application);
            auto& port = *test.owner->port;
            port.batched = port.writing = true;
            c.confirmed = c.queued = true;
            c.pmtu.state = mtu_discovery::phase::complete;
            c.delivered = test.controller().window = stream_window;
            c.remote.max_bidi = 1;
            c.remote.max_data = c.remote.bidi_local = c.remote.bidi_remote = stream_window;
            stream_state state;
            state.owner = test.state;
            state.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(state.data);
            const auto body = std::make_shared<const std::string>(20000, 'a');
            REQUIRE(write_stream(state, {}, pace::as_bytes(*body), true, &body) == body->size());
            REQUIRE(state.data->backlog);
            const auto room = c.largest_send_mtu() - short_header_budget;
            constexpr auto slots = stream_buffer::ready_limit;
            REQUIRE(space.pending.size() == slots);
            const auto offset = state.data->backlog->front()->offset;
            REQUIRE(state.data->backlog->front()->encoded_size() == room);
            bool uni = false;
            bool retransmit = false;
            SUBCASE("bidirectional credit")
            {
            }
            SUBCASE("unidirectional credit")
            {
                uni = true;
            }
            SUBCASE("a grant previously sent in packet zero keeps its own turn")
            {
                retransmit = true;
            }
            const auto grant = c.enqueue(kind::application, control({uni ? 0x13U : 0x12U, 128}));
            if (retransmit)
            {
                grant->latest_packet = 0;
                space.pop_pending(room);
                CHECK(space.pending[slots - 1] == grant);
                CHECK(space.pending.back()->offset == offset);
                CHECK(space.pending.back()->encoded_size() == room);
                co_return;
            }
            c.flush<false>();
            REQUIRE(space.pending.empty());
            const auto found = space.sent.find(slots);
            REQUIRE(found != space.sent.end());
            const auto& parts = found->second.content->parts;
            REQUIRE(parts.size() == 2);
            CHECK(parts.front() == grant);
            CHECK(parts.back()->offset == offset);
            CHECK(grant->encoded_size() + parts.back()->encoded_size() == room);
            std::size_t next = 0;
            const auto check = [&](const auto& part)
            {
                if (part != grant)
                {
                    CHECK(part->offset == next);
                    CHECK(part->shared_payload.get() == pace::as_bytes(*body).data() + next);
                    next += part->bytes;
                    CHECK(part->fin == (next == body->size()));
                }
            };
            for (const auto& [number, packet] : space.sent)
            {
                CHECK(packet.size <= c.pmtu.current);
                if (number == slots)
                {
                    check(parts.back());
                }
                else
                {
                    check(packet.content);
                }
            }
            CHECK(next == body->size());
            const auto count = space.sent.size();
            REQUIRE(port.complete_application_prefix(count) == count);
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{0, slots - 2}, {slots, slots}}}, true);
            CHECK(grant->done);
            CHECK(space.sent.find(slots - 1) != space.sent.end());
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{0, count - 1}}}, true);
            CHECK(c.flight == 0);
            CHECK(c.buffered_send == 0);
            CHECK(state.data->fin_acked);
            co_return;
        }
    );
}

TEST_CASE("QUIC completes a newly rotated immutable STREAM tail without crossing another writer")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io);
            auto& c = *test.state;
            c.confirmed = c.queued = true;
            c.remote.max_bidi = 2;
            c.remote.max_data = connection_window;
            c.remote.bidi_remote = c.remote.bidi_local = stream_window;
            stream_state state;
            state.owner = test.state;
            state.data = c.new_stream(quic::stream_type::bidirectional);
            REQUIRE(state.data);
            auto& stream = *state.data;
            auto& space = c.space(kind::application);
            constexpr auto slice = std::size_t{16} * 1024;
            auto body = std::make_shared<const std::string>(2 * slice, 's');
            const auto write = [&](std::size_t offset, bool fin)
            { return write_stream(state, {}, pace::as_bytes(*body).subspan(offset, slice), fin, &body); };
            REQUIRE(write(0, false) == slice);
            REQUIRE(stream.backlog);
            while (stream.backlog)
            {
                auto frame = space.pending.front();
                space.pop_pending();
                c.settle(frame);
            }
            REQUIRE(space.pending.size() == stream_buffer::ready_limit);
            const auto* tail = space.pending.back().get();
            REQUIRE(tail->shared_payload);
            const auto bytes_before = tail->bytes;
            const auto packet = c.largest_send_mtu() - short_header_budget;
            REQUIRE(tail->encoded_size() < packet);
            SUBCASE("only the original lease and unsent slot grow")
            {
                REQUIRE(write(slice, true) == slice);
                CHECK(space.pending.back().get() == tail);
                CHECK(tail->encoded_size() == packet);
                CHECK(tail->bytes > bytes_before);
                CHECK_FALSE(tail->fin);
                REQUIRE(stream.backlog);
                CHECK(stream.backlog->front()->offset == tail->offset + tail->bytes);
            }
            SUBCASE("the next stream keeps its place")
            {
                const auto other = c.new_stream(quic::stream_type::bidirectional);
                REQUIRE(other);
                c.send_stream(other, pace::as_bytes("next"), true);
                REQUIRE(write(slice, true) == slice);
                CHECK(tail->bytes == bytes_before);
                CHECK(space.pending.back()->stream.get() == other.get());
            }
            SUBCASE("a retained copy for packet zero cannot change")
            {
                space.pending.back()->latest_packet = 0;
                REQUIRE(write(slice, true) == slice);
                CHECK(tail->bytes == bytes_before);
            }
            SUBCASE("a replacement body cannot extend the old lease")
            {
                body = std::make_shared<const std::string>(2 * slice, 't');
                REQUIRE(write(slice, true) == slice);
                CHECK(tail->bytes == bytes_before);
            }
            CHECK(stream.total == 2 * slice);
            CHECK(stream.ready_frames == stream_buffer::ready_limit);
            while (!space.pending.empty())
            {
                auto frame = space.pending.front();
                space.pop_pending();
                c.settle(frame);
            }
            CHECK(stream.acknowledged == stream.total);
            CHECK(stream.fin_acked);
            CHECK(stream.unsettled == 0);
            CHECK(c.buffered_send == 0);
            co_return;
        }
    );
}

TEST_CASE("resetting or dropping a QUIC stream discards its queued data")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.confirmed = true;
    c.remote.max_bidi = 2;
    c.remote.max_data = connection_window;
    c.remote.bidi_remote = c.remote.bidi_local = stream_window;
    const buffer body(20000, std::byte{0xae});
    const auto stream_frames = [&]
    {
        return std::ranges::count_if(
            c.space(kind::application).pending,
            [](const auto& content) { return !content->done && content->carries_stream_data(); }
        );
    };
    {
        auto state = std::make_shared<stream_state>();
        state->owner = test.state;
        state->data = c.new_stream(quic::stream_type::bidirectional);
        REQUIRE(state->data);
        bytes rest(body);
        while (!rest.empty())
        {
            const auto part = rest.first(std::min<std::size_t>(rest.size(), 1000));
            c.send_stream(state->data, part, false);
            rest = rest.subspan(part.size());
        }
        REQUIRE(c.buffered_send == body.size());
        REQUIRE(stream_frames() == stream_buffer::ready_limit);
        REQUIRE(state->data->backlog);
        REQUIRE(state->data->backlog->size() + stream_buffer::ready_limit == 20);
        // The handle goes without finish_write(): RESET_STREAM, and RFC 9000 section 3.3 allows no STREAM frame
        // after it. All twenty used to follow, and to be retransmitted when lost.
    }
    // The stream's share of the send buffer returns at once.
    CHECK(c.buffered_send == 0);
    const auto reset = control({4, 0, 0, body.size()});
    CHECK(
        std::ranges::count_if(
            c.space(kind::application).pending,
            [&](const auto& content) { return !content->done && content->data == reset; }
        )
        == 1
    );
    // Its frames are dropped as they reach the head of the queue: only the RESET_STREAM leaves.
    c.flush<false>();
    CHECK(stream_frames() == 0);
    const auto& sent = c.space(kind::application).sent;
    REQUIRE_FALSE(sent.empty());
    CHECK(std::ranges::none_of(sent, [](const auto& e) { return e.second.content->carries_stream_data(); }));
}

TEST_CASE("QUIC stop_sending cancels a pending read and leaves the reply direction open")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("hi"));
            auto in = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 2)) == "hi");
            std::array<std::byte, 1> byte{};
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto reading = group.spawn(pace::as_result(in.read_some(byte)));
                    co_await io.yield();
                    CHECK_THROWS_AS(driver::try_read(in, byte), std::logic_error);
                    in.stop_sending(17);
                    in.stop_sending(42);
                    const auto pending = co_await std::move(reading);
                    REQUIRE_FALSE(pending);
                    CHECK(pending.error() == std::errc::operation_canceled);
                    co_await group.join();
                }
            );
            const auto later = co_await pace::as_result(in.read_some(byte));
            REQUIRE_FALSE(later);
            CHECK(later.error() == std::errc::operation_canceled);
            while (!in.peer_reset())
            {
                co_await driver::wait_events(in);
            }
            CHECK(out.peer_stop() == 17U);
            CHECK(in.peer_reset() == 17U);
            CHECK_FALSE(in.peer_stop());
            in.stop_sending(99);
            const auto write = co_await pace::as_result(out.write_all(pace::as_bytes("late")));
            REQUIRE_FALSE(write);
            CHECK(write.error() == std::errc::operation_canceled);
            co_await in.write_all(pace::as_bytes("ok"));
            in.finish_write();
            CHECK(pace::as_string_view(co_await pace::read_exact(out, 2)) == "ok");
            CHECK(co_await out.read_some(byte) == 0);
        }
    );
}

TEST_CASE("QUIC stop_sending discards a unidirectional upload and returns its connection credit")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            config.server_transport.initial_max_data = stream_window;
            config.server_transport.max_data_window = stream_window;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto upload = co_await client.open_stream(quic::stream_type::unidirectional);
            CHECK_THROWS_AS(upload.stop_sending(), std::logic_error);
            const std::string payload(stream_window, 'x');
            co_await upload.write_all(pace::as_bytes(payload));
            auto unread = co_await peer.accept_stream();
            co_await upload.drain();
            auto next = co_await client.open_stream();
            REQUIRE(driver::try_write(next, pace::as_bytes("ok")) == 0);
            unread.stop_sending();
            std::array<std::byte, 1> byte{};
            const auto read = co_await pace::as_result(unread.read_some(byte));
            REQUIRE_FALSE(read);
            CHECK(read.error() == std::errc::operation_canceled);
            co_await pace::with_deadline(pace::deadline::after(3s), next.write_all(pace::as_bytes("ok")));
            auto input = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(input, 2)) == "ok");
            while (!upload.peer_stop())
            {
                co_await driver::wait_events(upload);
            }
            CHECK(upload.peer_stop() == 0U);
        }
    );
}

TEST_CASE("QUIC stop_sending does nothing after a peer FIN or reset")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto out = co_await client.open_stream(quic::stream_type::unidirectional);
            co_await out.write_all(pace::as_bytes("done"));
            out.finish_write();
            auto in = co_await peer.accept_stream();
            while (!driver::send_complete(out))
            {
                co_await driver::wait_events(out);
            }
            in.stop_sending(11);
            CHECK(pace::as_string_view(co_await pace::read_exact(in, 4)) == "done");
            std::array<std::byte, 1> byte{};
            CHECK(co_await in.read_some(byte) == 0);
            CHECK_FALSE(out.peer_stop());

            auto reset = co_await client.open_stream();
            co_await reset.write_all(pace::as_bytes("prefix"));
            reset.reset_at(19, 0);
            auto aborted = co_await peer.accept_stream();
            while (!aborted.peer_reset())
            {
                co_await driver::wait_events(aborted);
            }
            aborted.stop_sending(12);
            CHECK(aborted.peer_reset() == 19U);
            const auto read = co_await pace::as_result(aborted.read_some(byte));
            REQUIRE_FALSE(read);
            CHECK(read.error() == std::errc::operation_canceled);
        }
    );
}

TEST_CASE("QUIC stream reset stops queued data, reaches the peer once and reports its code")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto out = co_await client.open_stream();
            co_await out.write_all(pace::as_bytes("hi"));
            auto in = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(in, 2)) == "hi");
            co_await out.drain();
            CHECK_FALSE(in.peer_reset());
            CHECK_FALSE(out.peer_stop());
            // 200 KiB queued and none of it sent yet: after reset() none of it leaves.
            const auto before = client.statistics().bytes_sent;
            const std::string payload(200 * 1024, 'x');
            co_await out.write_all(pace::as_bytes(payload));
            out.reset(7);
            std::array<std::byte, 16> scratch{};
            const auto read = co_await pace::as_result(in.read_some(scratch));
            REQUIRE_FALSE(read);
            CHECK(in.peer_reset() == 7U);
            co_await io.sleep_for(20ms);
            CHECK(client.statistics().bytes_sent - before < 16 * 1024);
            // reset() also stops the receive direction: the peer learns that code through STOP_SENDING.
            while (!in.peer_stop())
            {
                co_await driver::wait_events(in);
            }
            CHECK(in.peer_stop() == 7U);

            // A stream whose data and FIN were acknowledged is not reset afterwards.
            auto done = co_await client.open_stream(quic::stream_type::unidirectional);
            co_await done.write_all(pace::as_bytes("all"));
            done.finish_write();
            auto received = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(received, 3)) == "all");
            CHECK(co_await received.read_some(scratch) == 0);
            while (!driver::send_complete(done))
            {
                co_await driver::wait_events(done);
            }
            done.reset(9);
            // A later stream's data arrives behind any RESET_STREAM that reset() might have queued.
            auto marker = co_await client.open_stream(quic::stream_type::unidirectional);
            co_await marker.write_all(pace::as_bytes("m"));
            auto marked = co_await peer.accept_stream();
            REQUIRE(pace::as_string_view(co_await pace::read_exact(marked, 1)) == "m");
            CHECK_FALSE(received.peer_reset());
        }
    );
}

TEST_CASE("QUIC reports the error code of the peer's CONNECTION_CLOSE")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            CHECK_FALSE(peer.peer_application_error());
            CHECK_FALSE(peer.peer_transport_error());
            client.close(42);
            const auto closed = co_await pace::as_result(peer.accept_stream());
            REQUIRE_FALSE(closed);
            CHECK(peer.peer_application_error() == 42U);
            CHECK_FALSE(peer.peer_transport_error());
            CHECK_FALSE(client.peer_application_error());
        }
    );
}

TEST_CASE("QUIC reports a transport error the peer closed with")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    short_header_peer peer(test);
    auto& c = *test.state;
    peer.deliver(control({0x1c, 0x0a, 0, 0}));
    CHECK_FALSE(c.open);
    CHECK(c.peer_transport_error == 0x0aU);
    CHECK_FALSE(c.peer_application_error);
}

TEST_CASE("congestion(path_id) refuses a path that is still validating")
{
    settings config;
    config.client_transport.initial_max_path_id = 1;
    config.server_transport.initial_max_path_id = 1;
    network_log::clear(false);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_listener<standby_policies> server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            quic::basic_connection<standby_policies> client(io, config.client, config.client_transport);
            co_await client.connect(server.local_endpoint(), "localhost");
            auto peer = co_await server.accept();
            network_log::delay_validation_to = server.local_endpoint().port;
            REQUIRE(co_await client.add_path({"127.0.0.1", 0}, server.local_endpoint()) == 1);
            // The server has seen path 1 but not validated it: it has no controller yet, and the reference
            // returned for it was null.
            REQUIRE(peer.validated_paths() == std::vector<std::uint32_t>{0});
            CHECK_THROWS_AS((void)peer.congestion(1), std::invalid_argument);
            CHECK_NOTHROW((void)peer.congestion(0));
            CHECK_NOTHROW((void)client.congestion(1));
            CHECK_THROWS_AS((void)client.congestion(7), std::invalid_argument);
        }
    );
    network_log::clear(false);
}

TEST_CASE("a peer with a zero-length connection ID gets spare CIDs and can migrate with one")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    auto& owner = *test.owner;
    c.confirmed = true;
    c.pmtu.state = mtu_discovery::phase::complete;
    // The client chose an empty source CID, so the server addresses it with none.
    c.destination.clear();
    c.peer_ids[0] = {};
    c.remote.cid_limit = 8;
    c.source = owner.cid();
    c.local_ids[0] = c.source;
    owner.routes[c.source] = c.weak_from_this();
    // Issuance once stopped at one spare CID, and at none for a peer without a CID of its own, which then had
    // no fresh CID to move to (RFC 9000, Section 9.5).
    c.issue_spare_ids();
    REQUIRE(c.local_ids.size() == 4);
    CHECK(c.id_announcements.size() == 3);
    for (const auto& [sequence, id] : c.local_ids)
    {
        CHECK(owner.routes.contains(id));
    }
    // A peer that allows fewer gets fewer.
    c.flush<false>();
    test.owner->port->packets.clear();

    const buffer secret(8, std::byte{0x11});
    c.key(kind::application)
        .rx.emplace(quic::wire::protection::initial(c.version, secret, true, pace::crypto::direction::decrypt));
    auto sealer = quic::wire::protection::initial(c.version, secret, true, pace::crypto::direction::encrypt);
    std::uint64_t number = 0;
    const auto send = [&](const pace::udp::endpoint& from, const buffer& dcid, buffer payload)
    {
        auto header = quic::wire::prefix(kind::application, c.version, dcid, {});
        header.front() |= std::byte{3};
        quic::wire::integer(header, 4, number);
        payload.resize(1200 - header.size() - 16);
        const auto packet = sealer.seal(header, payload, number++);
        owner.receive<false>(owner.port, from, packet, 0);
    };
    send(c.peer, c.source, control({1}));
    REQUIRE(c.open);
    REQUIRE_FALSE(c.candidate);
    // The client moves to a new port and, as it must, to a CID it has not used on the old path.
    const pace::udp::endpoint moved{"127.0.0.1", 25099};
    send(moved, c.local_ids.at(1), control({1}));
    REQUIRE(c.open);
    REQUIRE(c.candidate);
    REQUIRE_FALSE(c.candidate->probes.empty());
    auto response = buffer_of(0x1b);
    quic::wire::append(response, c.candidate->probes.back().token);
    send(moved, c.local_ids.at(1), std::move(response));
    REQUIRE(c.open);
    CHECK_FALSE(c.candidate);
    CHECK(c.peer.port == moved.port);
}

TEST_CASE("QUIC issues no more connection IDs than the peer's active_connection_id_limit")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io);
    auto& c = *test.state;
    c.source = test.owner->cid();
    c.local_ids[0] = c.source;
    c.remote.cid_limit = 2;
    c.issue_spare_ids();
    CHECK(c.local_ids.size() == 2);
    c.remote.cid_limit = 3;
    c.issue_spare_ids();
    CHECK(c.local_ids.size() == 3);
}

// A deterministic driver for connection_state::frames: sequences of valid frames that a peer holding the keys
// could send, in orders no real stack produces, over three path IDs. The connection may close with a protocol
// error; it must not read released state or leave an unusable path selected beside a usable one.
TEST_CASE("QUIC survives arbitrary authenticated multipath frame sequences")
{
    using namespace quic::detail;
    std::uint32_t random = 20261208;
    const auto next = [&](std::uint32_t bound)
    {
        random = 1664525U * random + 1013904223U;
        return (random >> 8) % bound;
    };
    unsigned closed{};
    for (unsigned seed = 0; seed < 300; ++seed)
    {
        pace::io_context io;
        paced_test_connection test(io, seed % 2 ? role::server : role::client);
        auto& c = *test.state;
        c.confirmed = c.parameters_set = true;
        c.pmtu.state = mtu_discovery::phase::complete;
        c.local.initial_max_path_id = c.remote.initial_max_path_id = 2;
        c.local_path_limit = c.peer_path_limit = 2;
        c.local.cid_limit = 4;
        c.remote.cid_limit = 4;
        c.local.max_bidi = c.remote.max_bidi = 8;
        c.local.max_data = c.remote.max_data = connection_window;
        c.local.bidi_local = c.local.bidi_remote = c.remote.bidi_local = c.remote.bidi_remote = stream_window;
        c.source = test.owner->cid();
        c.local_ids[0] = c.source;
        c.peer_ids[0] = {c.destination, buffer(16, std::byte{0x70}), {}};
        test.owner->routes[c.source] = c.weak_from_this();
        std::array<std::uint64_t, 3> numbers{};
        std::array<std::uint64_t, 3> sequences{1, 0, 0}; // Path 0 holds the handshake CID as sequence 0.
        const std::array<pace::udp::endpoint, 3> peers{
            c.peer,
            pace::udp::endpoint{"127.0.0.1", 25003},
            pace::udp::endpoint{"127.0.0.1", 25004}
        };
        const auto frame = [&]() -> buffer
        {
            const auto path = next(3);
            switch (next(14))
            {
                case 0:
                    return control({quic::wire::path_abandon, path, 0});
                case 1:
                case 2:
                case 3:
                {
                    const auto sequence = next(4) || !sequences[path] ? sequences[path]++ : sequences[path] - 1;
                    auto out = control({quic::wire::path_new_cid, path, sequence, next(8) ? 0 : sequence});
                    quic::wire::integer(out, 1, 8);
                    buffer id(8, static_cast<std::byte>(0x80 + 16 * path + sequence % 16));
                    id[0] = static_cast<std::byte>(seed);
                    quic::wire::append(out, id);
                    buffer token(16, static_cast<std::byte>(0x40 + 16 * path + sequence % 16));
                    quic::wire::append(out, token);
                    return out;
                }
                case 4:
                    return control(
                        {next(2) ? quic::wire::path_status_backup : quic::wire::path_status_available, path, next(8)}
                    );
                case 5:
                    return control({quic::wire::max_path_id, 2});
                case 6:
                {
                    // Only a CID this endpoint has sent may be retired.
                    const auto it = c.paths.find(path);
                    if (it != c.paths.end() && !it->second.local_ids.empty()
                        && it->second.local_ids.begin()->second.announcement->transmitted())
                    {
                        return control({quic::wire::path_retire_cid, path, it->second.local_ids.begin()->first});
                    }
                    return control({1});
                }
                case 7:
                    return control({quic::wire::path_cids_blocked, path, path ? c.paths[path].next_id : c.next_id});
                case 8:
                {
                    auto out = buffer_of(0x1a);
                    quic::wire::append(out, buffer(8, static_cast<std::byte>(next(256))));
                    return out;
                }
                case 9:
                {
                    // Answer a challenge this endpoint sent on some path, when it has one outstanding.
                    auto out = buffer_of(0x1b);
                    const auto it = c.paths.find(1 + next(2));
                    if (it != c.paths.end() && !it->second.validation.probes.empty())
                    {
                        quic::wire::append(out, it->second.validation.probes.back().token);
                    }
                    else
                    {
                        quic::wire::append(out, buffer(8, std::byte{0}));
                    }
                    return out;
                }
                case 10:
                    return control({0x0a, 4 * next(4) + (c.server() ? 0U : 1U), 1, 0x21});
                case 11:
                {
                    const auto stream = 4 * next(4) + (c.server() ? 0U : 1U);
                    return next(2) ? control({5, stream, next(4)}) : control({4, stream, next(4), 1});
                }
                case 12:
                    return control({quic::wire::paths_blocked, 2});
                default:
                    return control({1});
            }
        };
        for (unsigned packet = 0; packet < 60 && c.open; ++packet)
        {
            const auto path = next(3);
            buffer payload;
            for (auto count = 1 + next(4); count; --count)
            {
                quic::wire::append(payload, frame());
            }
            const path_view route{test.owner->port, peers[next(8) ? path : next(3)], 0, path, nullptr};
            try
            {
                if (path && !c.paths.contains(path))
                {
                    continue; // The engine routes by CID: a path without one receives nothing.
                }
                if (c.allow(route, kind::application))
                {
                    c.frames<false>(kind::application, {std::move(payload), numbers[path]++, 0}, 1200, route);
                }
                if (c.open && next(4) == 0)
                {
                    c.send_retry_at = never;
                    c.flush<false>();
                }
                if (c.open && next(16) == 0)
                {
                    c.timeout<false>();
                }
            }
            catch (...)
            {
                c.fail(std::current_exception());
            }
            test.owner->port->packets.clear();
            if (c.open)
            {
                const bool any =
                    c.usable(0)
                    || std::ranges::any_of(c.paths, [&](const auto& entry) { return c.usable(entry.first); });
                INFO("seed " << seed << " packet " << packet);
                REQUIRE((!any || c.usable(c.selected_path)));
            }
        }
        closed += !c.open;
    }
    // Most sequences break a rule sooner or later; some must survive for the driver to mean anything.
    CHECK(closed < 300);
    MESSAGE("sequences that closed their connection: " << closed);
}

// A connection with multipath negotiated and a validated path 1 on a socket of its own, whose writer `other` owns.
quic::detail::multipath_route& second_socket_path(paced_test_connection& test, paced_test_connection& other)
{
    auto& c = *test.state;
    c.confirmed = c.parameters_set = c.authenticated_packet = true;
    c.local.initial_max_path_id = c.remote.initial_max_path_id = 1;
    c.local_path_limit = c.peer_path_limit = 1;
    test.owner->path_sockets.emplace(1, other.owner->port);
    return test.add_path(other.owner->port);
}

TEST_CASE("a multipath QUIC path survives a shortage of send buffers and is retired by a routing error")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io), other(io);
            auto& c = *test.state;
            second_socket_path(test, other);
            const auto attempt = [&]() -> pace::task<void>
            {
                c.send_retry_at = never;
                REQUIRE(c.send_on<false>(1, control({1})));
                while (other.owner->port->writing)
                {
                    co_await io.yield();
                }
            };
            // ENOBUFS used to retire the path like any other error.
            other.writer->fail_with = std::errc::no_buffer_space;
            co_await attempt();
            REQUIRE(c.open);
            CHECK(c.usable(1));
            CHECK_FALSE(c.paths.at(1).abandoned);
            CHECK(c.paths.at(1).recovery.send_rejections == 1);
            // The other path is not held back by more than the connection's 1 ms retry.
            CHECK(c.send_rejections == 0);
            CHECK(c.send_retry_at - clock::now() <= 1ms);
            other.writer->fail_with = std::errc::network_unreachable;
            co_await attempt();
            REQUIRE(c.open);
            CHECK_FALSE(c.usable(1));
            CHECK(c.usable(0));
        }
    );
}

TEST_CASE("QUIC retires one path that cannot carry 1200 bytes and keeps the connection on the others")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io), other(io);
            auto& c = *test.state;
            auto& extra = second_socket_path(test, other);
            other.writer->reject_all = true;
            for (unsigned round = 0; round < connection_state::max_size_rejections; ++round)
            {
                REQUIRE(c.usable(1));
                CHECK(extra.recovery.size_rejections == round);
                // Stand in for the wait until this path's own retry time.
                extra.recovery.rejection_retry = {};
                c.send_retry_at = never;
                REQUIRE(c.send_on<false>(1, control({1})));
                while (other.owner->port->writing)
                {
                    co_await io.yield();
                }
                REQUIRE(c.open);
                // The backoff belongs to the failing path: path 0 keeps the 1 ms retry and its own clean record.
                CHECK(c.send_retry_at - clock::now() <= 1ms);
                CHECK(c.send_rejections == 0);
            }
            // The whole connection used to back off with it and then close with NO_VIABLE_PATH.
            CHECK(c.open);
            CHECK_FALSE(c.usable(1));
            CHECK(c.paths.at(1).abandoned);
            CHECK(c.usable(0));
            CHECK(c.selected_path == 0);
        }
    );
}

TEST_CASE("a forged Initial does not spend a client's NEW_TOKEN")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            auto& owner = *server.owner;
            const pace::udp::endpoint client{"192.0.2.1", 1000};
            const auto token = owner.new_token(client, quic::wire::v1);
            // An observer replays the token in an Initial that does not authenticate.
            auto forged = silent_initial(random_cid(), token);
            forged.back() ^= std::byte{1};
            owner.inject(forged, client, {});
            CHECK(owner.handshakes.empty());
            // The client's own Initial still finds the token unused.
            server.initial(client, random_cid(), token);
            REQUIRE(owner.handshakes.size() == 1);
            CHECK(owner.handshakes.back()->address_valid);
            co_return;
        }
    );
}

TEST_CASE("a QUIC client refused for a full backlog keeps its NEW_TOKEN")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            admission_test server(io);
            auto& owner = *server.owner;
            server.initial({"198.51.100.7", 443}, random_cid());
            REQUIRE(owner.handshakes.size() == 1);
            const auto waiting = owner.handshakes.front();
            const pace::udp::endpoint client{"192.0.2.1", 1000};
            const auto token = owner.new_token(client, quic::wire::v1);
            // Completed connections the application has not accepted fill the backlog: a validated client is refused.
            owner.pending.assign(engine::backlog_limit, waiting);
            server.initial(client, random_cid(), token);
            co_await io.sleep_for(2ms);
            CHECK(owner.handshakes.size() == 1);
            CHECK(quic::wire::inspect(server.last_to(client).data, 0).type == quic::wire::kind::initial);
            CHECK(server.count(quic::wire::kind::retry) == 0);
            // The token started no handshake, so it is not spent: the next attempt is validated with it.
            owner.pending.clear();
            server.initial({"192.0.2.1", 1001}, random_cid(), token);
            REQUIRE(owner.handshakes.size() == 2);
            CHECK(owner.handshakes.back()->address_valid);
            // Spent now, a replay counts as unvalidated: with the backlog full again it draws a Retry, not a refusal.
            owner.pending.assign(engine::backlog_limit, waiting);
            const pace::udp::endpoint replay{"192.0.2.1", 1002};
            server.initial(replay, random_cid(), token);
            co_await io.sleep_for(2ms);
            CHECK(owner.handshakes.size() == 2);
            CHECK(quic::wire::inspect(server.last_to(replay).data, 0).type == quic::wire::kind::retry);
            owner.pending.clear();
            co_return;
        }
    );
}

TEST_CASE("QUIC leaves no closing routes behind when retaining them fails")
{
    using namespace quic::detail;
    pace::io_context io;
    paced_test_connection test(io, role::server);
    auto& c = *test.state;
    c.local_ids[0] = random_cid();
    // Path 1 does not exist: reading its route throws before anything is entered.
    c.zero_abandoned = true;
    c.selected_path = 1;
    CHECK_THROWS(test.owner->retain_terminal(c, buffer(40)));
    CHECK(test.owner->terminal_routes == 0);
    CHECK(test.owner->terminal.empty());
    c.drain();
    CHECK_FALSE(c.open);
    CHECK(test.owner->terminal_routes == 0);
}
} // namespace

TEST_CASE("QUIC stream reset_at delivers the reliable bytes, then the peer reads the reset")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            CHECK(client.reset_stream_at_supported());
            CHECK(peer.reset_stream_at_supported());
            auto out = co_await client.open_stream();
            // Within the peer's stream window: the peer reads only after the reset.
            std::string payload(200 * 1024, 'x');
            for (std::size_t i = 0; i < payload.size(); ++i)
            {
                payload[i] = static_cast<char>('a' + i % 26);
            }
            co_await out.write_all(pace::as_bytes(payload));
            CHECK_THROWS_AS(out.reset_at(3, payload.size() + 1), std::invalid_argument);
            out.reset_at(3, 100'000);
            CHECK_THROWS_AS(co_await out.write_all(pace::as_bytes("late")), std::system_error);
            auto in = co_await peer.accept_stream();
            std::string received;
            std::array<std::byte, 4096> scratch{};
            for (;;)
            {
                auto read = co_await pace::as_result(in.read_some(scratch));
                if (!read)
                {
                    CHECK(read.error() == std::errc::operation_canceled);
                    break;
                }
                REQUIRE(read.value() != 0);
                received.append(reinterpret_cast<const char*>(scratch.data()), read.value());
            }
            CHECK(in.peer_reset() == 3U);
            REQUIRE(received.size() == 100'000);
            CHECK(received == payload.substr(0, 100'000));
            // The receiving direction of the reset stream still works.
            co_await in.write_all(pace::as_bytes("ok"));
            in.finish_write();
            CHECK(pace::as_string_view(co_await pace::read_exact(out, 2)) == "ok");
            // A reliable size of 0 is a RESET_STREAM, which needs no support from the peer.
            auto plain = co_await client.open_stream(quic::stream_type::unidirectional);
            co_await plain.write_all(pace::as_bytes("abc"));
            plain.reset_at(5, 0);
            auto other = co_await peer.accept_stream();
            CHECK_FALSE(co_await pace::as_result(other.read_some(scratch)));
            CHECK(other.peer_reset() == 5U);
        }
    );
}

TEST_CASE("A RESET_STREAM_AT whose Reliable Size is the final size reads as a reset, not as FIN")
{
    using quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            settings config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            auto client = co_await quic::connect(config.client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            // Both readers: chunks as HTTP/3 reads them, and read_some.
            for (const bool chunks : {true, false})
            {
                CAPTURE(chunks);
                auto out = co_await client.open_stream();
                co_await out.write_all(pace::as_bytes("abcdef"));
                // Everything written stays reliable: the final size equals the Reliable Size.
                out.reset_at(3, 6);
                auto in = co_await peer.accept_stream();
                // The reset arrives before anything is read.
                co_await io.sleep_for(50ms);
                in.stop_sending(12); // The reset already fixed the final size. Preserve its reliable prefix.
                std::string received;
                std::array<std::byte, 64> scratch{};
                bool fin = false;
                for (;;)
                {
                    if (chunks)
                    {
                        driver::stream_input chunk;
                        bool read = false;
                        try
                        {
                            read = driver::try_read_chunk(in, scratch, chunk);
                        }
                        catch (const std::system_error& error)
                        {
                            CHECK(error.code() == std::errc::operation_canceled);
                            break;
                        }
                        REQUIRE(read);
                        received += pace::as_string_view(chunk.bytes);
                        fin = fin || chunk.fin;
                        driver::credit(in, chunk.bytes.size());
                        continue;
                    }
                    auto read = co_await pace::as_result(in.read_some(scratch));
                    if (!read)
                    {
                        CHECK(read.error() == std::errc::operation_canceled);
                        break;
                    }
                    fin = fin || read.value() == 0;
                    REQUIRE(read.value() != 0);
                    received += pace::as_string_view(std::span(scratch).first(read.value()));
                }
                CHECK_FALSE(fin);
                CHECK(received == "abcdef");
                CHECK(in.peer_reset() == 3U);
            }
        }
    );
}

TEST_CASE("a QUIC listener runs new handshakes on every port added with add_port")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto first = server.local_endpoint();
            const auto second = server.add_port({"127.0.0.1", 0});
            const auto third = server.add_port({"127.0.0.1", 0});
            REQUIRE(second.port != first.port);
            REQUIRE(third.port != second.port);
            CHECK(server.local_endpoint().port == first.port);
            const std::array<pace::udp::endpoint, 4> targets{first, second, third, second};
            for (const auto& target : targets)
            {
                CAPTURE(target.port);
                quic::connection client(io, config.client, config.client_transport);
                co_await client.connect(target, "localhost");
                auto peer = co_await server.accept();
                // The server answers from the port the client's packets arrive on.
                CHECK(peer.local_endpoint().port == target.port);
                CHECK(client.remote_endpoint().port == target.port);
                auto stream = co_await client.open_stream();
                co_await stream.write_all(pace::as_bytes("ping"));
                auto echo = co_await peer.accept_stream();
                CHECK(pace::as_string_view(co_await pace::read_exact(echo, 4)) == "ping");
                co_await echo.write_all(pace::as_bytes("pong"));
                CHECK(pace::as_string_view(co_await pace::read_exact(stream, 4)) == "pong");
                client.close();
            }
            server.close();
        }
    );
}

TEST_CASE("a QUIC client hops between the ports a listener added and the server follows")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto first = server.local_endpoint();
            const auto second = server.add_port({"127.0.0.1", 0});
            const auto third = server.add_port({"127.0.0.1", 0});
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(first, "localhost");
            auto peer = co_await server.accept();
            auto stream = co_await client.open_stream();
            co_await stream.write_all(pace::as_bytes("a"));
            auto echo = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(echo, 1)) == "a");
            for (const auto port : {second.port, third.port, first.port})
            {
                CAPTURE(port);
                const std::vector<std::uint16_t> hop{port};
                co_await client.hop_ports(hop, 1ms);
                CHECK(client.remote_endpoint().port == port);
                co_await stream.write_all(pace::as_bytes("x"));
                CHECK(pace::as_string_view(co_await pace::read_exact(echo, 1)) == "x");
                co_await echo.write_all(pace::as_bytes("y"));
                CHECK(pace::as_string_view(co_await pace::read_exact(stream, 1)) == "y");
                CHECK(peer.local_endpoint().port == port);
            }
        }
    );
}

TEST_CASE("add_port is refused on an injected listener")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket socket(io, {"127.0.0.1", 0});
            quic::basic_listener<injected_server_policies> server(io, config.server, quic::io::injected::share(socket));
            CHECK_THROWS_AS((void)server.add_port({"127.0.0.1", 0}), std::logic_error);
            co_return;
        }
    );
}

namespace
{
// Connects `client` without a peer name; the error, or none.
pace::task<std::optional<std::string>> connect_without_name(quic::connection& client, pace::udp::endpoint target)
{
    const std::string no_name;
    try
    {
        co_await client.connect(std::move(target), no_name);
    }
    catch (const std::exception& error)
    {
        co_return std::string(error.what()) + (dynamic_cast<const std::invalid_argument*>(&error) ? " (invalid)" : "");
    }
    co_return std::nullopt;
}
} // namespace

TEST_CASE("a pinned QUIC client connects without a peer name when the TLS configuration allows it")
{
    settings config;
    const auto chain = config.server.identity->chain();
    const auto digest = pace::crypto::spki_sha256(chain.front());
    std::array<std::byte, 32> pin{};
    std::ranges::copy(digest, pin.begin());
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto target = server.local_endpoint();
            auto pinned = config.client;
            pinned.spki_pin = pin;
            {
                // Without allow_empty_peer_name the name is required, as under CA verification.
                quic::connection client(io, pinned, config.client_transport);
                const auto refused = co_await connect_without_name(client, target);
                CHECK((refused && refused->ends_with("(invalid)")));
            }
            pinned.allow_empty_peer_name = true;
            {
                quic::connection client(io, pinned, config.client_transport);
                const auto failed = co_await connect_without_name(client, target);
                CHECK_FALSE(failed);
                auto peer = co_await server.accept();
                CHECK(client.is_open());
                CHECK(peer.is_open());
                client.close();
            }
            {
                // The pin still applies.
                auto wrong = pinned;
                wrong.spki_pin->front() ^= std::byte{1};
                quic::connection client(io, wrong, config.client_transport);
                const auto rejected = co_await connect_without_name(client, target);
                CHECK((rejected && !rejected->ends_with("(invalid)")));
            }
            {
                // insecure_skip_verify accepts an empty name too, as TLS does.
                auto unverified = config.client;
                unverified.insecure_skip_verify = true;
                quic::connection client(io, unverified, config.client_transport);
                const auto failed = co_await connect_without_name(client, target);
                CHECK_FALSE(failed);
                auto peer = co_await server.accept();
                client.close();
            }
            server.close();
        }
    );
}

TEST_CASE("a parked QUIC stream stays open for its peer and discards what arrives on it")
{
    settings config;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::listener server(io, {"127.0.0.1", 0}, config.server, config.server_transport);
            const auto target = server.local_endpoint();
            quic::connection client(io, config.client, config.client_transport);
            co_await client.connect(target, "localhost");
            auto peer = co_await server.accept();
            auto stream = co_await client.open_stream();
            co_await stream.write_all(pace::as_bytes("a"));
            auto other = co_await peer.accept_stream();
            CHECK(pace::as_string_view(co_await pace::read_exact(other, 1)) == "a");
            // As HTTP/3's critical streams after a handoff: released without RESET_STREAM or STOP_SENDING.
            quic::detail::driver::park(stream);
            CHECK(stream.id() == 0);
            const std::string block(64 * 1024, 'b');
            for (int i = 0; i < 16; ++i)
            {
                co_await other.write_all(pace::as_bytes(block));
            }
            co_await io.sleep_for(100ms);
            CHECK_FALSE(other.peer_stop());
            CHECK_FALSE(other.peer_reset());
            CHECK(peer.is_open());
            CHECK(client.is_open());
            client.close();
        }
    );
}

TEST_CASE("MAX_STREAMS growth rechecks the congestion budget and isolates ACKs")
{
    using namespace quic::detail;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            paced_test_connection test(io, role::server);
            auto& c = *test.state;
            auto& space = c.space(kind::application);
            constexpr std::uint64_t initial = 16'382;
            c.local.max_uni = test.owner->config->initial_uni_streams = initial;
            c.stream_for((initial - 1) * 4 + 2);
            const auto retire = [&](std::uint64_t id)
            {
                auto stream = c.stream_for(id);
                stream->final_size = 0;
                c.release(*stream);
            };

            test.controller().window = 0;
            retire(2);
            c.flush<false>();
            REQUIRE(space.pending.size() == 1);
            const auto smaller = c.pending_packet_size(kind::application, space.pending.front());
            retire(6);
            REQUIRE(space.pending.size() == 1);
            const auto larger = c.pending_packet_size(kind::application, space.pending.front());
            REQUIRE(larger == smaller + 2);
            test.controller().window = smaller;
            c.flush<false>();
            CHECK(c.flight == 0);
            CHECK(space.sent.empty());
            CHECK(test.owner->port->packets.empty());

            test.controller().window = larger;
            c.flush<false>();
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            REQUIRE(space.sent.size() == 1);
            REQUIRE(test.writer->sent.size() == 1);
            CHECK(test.writer->sent.front() == larger);
            CHECK(c.flight == larger);
            const auto first = space.sent.begin()->second.content;
            const auto number = space.sent.begin()->first;
            REQUIRE(first->data == control({0x13, initial + 2}));
            retire(10);
            retire(14);
            REQUIRE(space.pending.size() == 1);
            const auto next = space.pending.front();
            REQUIRE(next->data == control({0x13, initial + 4}));
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{number, number}}}, true);
            CHECK(first->done);
            CHECK_FALSE(next->done);
            CHECK(c.flight == 0);
            c.next_send = {};
            c.flush<false>();
            while (test.owner->port->writing)
            {
                co_await io.yield();
            }
            REQUIRE(space.sent.size() == 1);
            const auto later = space.sent.begin()->first;
            REQUIRE(later > number);
            c.ack<false>(kind::application, wire::ack_frame{.ranges = {{later, later}}}, true);
            CHECK(next->done);
            CHECK(c.flight == 0);
            CHECK(space.pending.empty());
            CHECK(space.sent.empty());
            CHECK(test.writer->sent.size() == 2);
        }
    );
}
