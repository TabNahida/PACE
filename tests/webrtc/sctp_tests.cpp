#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "support/pace_test.hpp"
#include "webrtc/sctp.hpp"

#include <algorithm>

namespace
{
using namespace pace::webrtc;
using namespace std::chrono_literals;
using detail::buffer;
using detail::sctp_engine;
using pace::test::require;

data_description description(std::uint16_t port, std::uint64_t limit = 65536)
{
    return {make_credentials(), "0", {}, {}, port, limit};
}

struct link_pair
{
    sctp_engine::time now{};
    data_description a = description(5000), b = description(5001);
    sctp_engine left{true, a, b}, right{false, b, a};

    void transfer(sctp_engine& source, sctp_engine& destination)
    {
        while (!source.output.empty())
        {
            destination.ingest(source.output.front(), now);
            source.output.pop_front();
        }
    }

    void pump()
    {
        for (unsigned round = 0; round < 1024; ++round)
        {
            left.advance(now);
            right.advance(now);
            if (left.output.empty() && right.output.empty())
            {
                return;
            }
            transfer(left, right);
            transfer(right, left);
        }
        FAIL("SCTP did not quiesce");
    }

    detail::stream open()
    {
        pump();
        auto channel = left.open("test", "chat");
        pump();
        REQUIRE(channel->opened);
        REQUIRE_FALSE(right.incoming.empty());
        return channel;
    }
};

void checksum(buffer& packet)
{
    const auto crc = detail::sctp_crc(packet);
    for (unsigned i = 0; i < 4; ++i)
    {
        packet[8 + i] = std::byte(crc >> (i * 8));
    }
}

TEST_CASE("SCTP verifies CRC32c, ports, verification tag and scoped state cookies")
{
    link_pair pair;
    auto& a = pair.left;
    auto& b = pair.right;
    a.advance(pair.now);
    REQUIRE(a.output.size() == 1);
    auto invalid = a.output.front();
    invalid.at(16) ^= std::byte{1};
    b.ingest(invalid, pair.now);
    CHECK(b.output.empty());
    for (unsigned pos : {1, 3, 7})
    {
        invalid = a.output.front();
        invalid[pos] ^= std::byte{1};
        checksum(invalid);
        b.ingest(invalid, pair.now);
        CHECK(b.output.empty());
    }
    pair.transfer(a, b);
    pair.transfer(b, a);
    REQUIRE(a.output.size() == 1);
    auto echo = a.output.front();
    echo.at(16) ^= std::byte{1};
    checksum(echo);
    b.ingest(echo, pair.now);
    CHECK_FALSE(b.established);
    pair.transfer(a, b);
    CHECK(b.established);
    b.output.clear(); // lost COOKIE ACK
    pair.now += 1s;
    a.advance(pair.now);
    pair.transfer(a, b);
    pair.transfer(b, a);
    CHECK(a.established);
}

TEST_CASE("SCTP duplicate and reordered fragments are delivered once and preserve per-stream order")
{
    link_pair pair;
    auto one = pair.open();
    auto two = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    auto remote = b.incoming[0], other = b.incoming[1];
    CHECK(one->id == 0);
    CHECK(two->id == 2);
    CHECK(remote->protocol == "chat");
    buffer file(1500, std::byte{42});
    REQUIRE(a.send(*one, file, false));
    REQUIRE(a.send(*one, pace::as_bytes("next"), true));
    REQUIRE(a.send(*two, pace::as_bytes("independent"), true));
    a.advance(pair.now);
    REQUIRE(a.output.size() == 4);
    const auto first = std::move(a.output.front());
    a.output.pop_front();
    std::ranges::reverse(a.output);
    pair.transfer(a, b);
    CHECK_FALSE(b.receive(*remote));
    CHECK(b.receive(*other) == channel_message(std::string("independent")));
    pair.transfer(b, a);
    CHECK(a.stats.retransmissions == 1);
    pair.transfer(a, b);
    b.ingest(first, pair.now);
    CHECK(b.receive(*remote) == channel_message(file));
    CHECK(b.receive(*remote) == channel_message(std::string("next")));
    CHECK_FALSE(b.receive(*remote));
    pair.pump();
    CHECK(a.stats.buffered_bytes == 0);
    CHECK(b.stats.received_bytes == 0);
}

TEST_CASE("SCTP timeouts recover DATA and SACK loss without duplicate delivery")
{
    link_pair pair;
    auto channel = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    REQUIRE(a.send(*channel, {}, false));
    a.advance(pair.now);
    a.output.clear();
    pair.now += 1s;
    a.advance(pair.now);
    pair.transfer(a, b);
    b.output.clear();
    pair.now += 2s;
    pair.pump();
    CHECK(a.stats.retransmissions == 2);
    CHECK(b.receive(*b.incoming.front()) == channel_message(buffer{}));
    CHECK_FALSE(b.receive(*b.incoming.front()));
    CHECK(a.stats.buffered_bytes == 0);
}

TEST_CASE("SCTP bounded windows stall and resume when a slow consumer drains messages")
{
    link_pair pair;
    auto channel = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    const buffer large(65536, std::byte{123});
    for (int i = 0; i < 8; ++i)
    {
        REQUIRE(a.send(*channel, large, false));
    }
    CHECK_FALSE(a.send(*channel, large, false));
    pair.pump();
    CHECK(a.stats.buffered_bytes > 0);
    for (int i = 0; i < 8; ++i)
    {
        INFO("index=" << i << " queued=" << a.stats.buffered_bytes << " occupied=" << b.stats.received_bytes);
        REQUIRE(b.receive(*b.incoming.front()) == channel_message(large));
        pair.pump();
    }
    CHECK(a.stats.buffered_bytes == 0);
    CHECK(b.stats.received_bytes == 0);
    CHECK(a.send(*channel, large, false));
}

TEST_CASE("DCEP validates parity, reliable ordered mode and UTF-8 before acknowledging")
{
    for (unsigned pos : {21, 29, 40})
    {
        link_pair pair;
        pair.pump();
        auto channel = pair.left.open("hello", "");
        pair.left.advance(pair.now);
        auto& packet = pair.left.output.front();
        REQUIRE(packet.size() > pos);
        packet[pos] = std::byte(pos == 40 ? 0xff : 1);
        checksum(packet);
        pair.transfer(pair.left, pair.right);
        pair.right.advance(pair.now);
        CHECK(pair.right.incoming.empty());
        CHECK(pair.right.stats.open_channels == 0);
        CHECK(std::ranges::any_of(pair.right.output, [](auto& p) { return p[12] == std::byte{130}; }));
        CHECK_FALSE(std::ranges::any_of(pair.right.output, [](auto& p) { return p[12] == std::byte{0}; }));
    }
}

TEST_CASE("DataChannels handle negotiated limits, empty PPIDs and bidirectional stream reset")
{
    link_pair pair;
    auto channel = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    auto remote = b.incoming.front();
    auto incoming = b.open("other", "");
    pair.pump();
    CHECK(incoming->id == 1);
    CHECK_THROWS_AS(a.send(*channel, buffer(65537), false), std::length_error);
    CHECK_THROWS_AS(a.send(*channel, buffer(1, std::byte{0xff}), true), std::invalid_argument);
    CHECK_THROWS_AS(a.open("\xff", ""), std::invalid_argument);
    REQUIRE(a.send(*channel, {}, true));
    REQUIRE(a.send(*channel, {}, false));
    a.reset(*channel);
    pair.pump();
    CHECK(b.receive(*remote) == channel_message(std::string{}));
    CHECK(b.receive(*remote) == channel_message(buffer{}));
    CHECK(channel->incoming_reset);
    CHECK(remote->outgoing_reset);
    CHECK_THROWS_AS(a.send(*channel, {}, false), std::system_error);
    auto again = pair.open();
    CHECK(again->id == channel->id);
    CHECK(a.stats.open_channels == 2);
    CHECK(b.send(*incoming, {}, true));
    pair.pump();
    CHECK(a.receive(*a.incoming.front()) == channel_message(std::string{}));
}

TEST_CASE("SCTP reset survives a lost request without blocking other streams")
{
    link_pair pair;
    auto channel = pair.open();
    auto busy = pair.open();
    const buffer file(65536, std::byte{0xc5});
    REQUIRE(pair.left.send(*busy, file, false));
    pair.left.reset(*channel);
    pair.left.advance(pair.now);
    auto& packets = pair.left.output;
    REQUIRE(std::erase_if(packets, [](auto& p) { return p[12] == std::byte{130}; }) == 1);
    pair.pump();
    CHECK_FALSE(channel->retired);
    CHECK(pair.right.receive(*pair.right.incoming[1]) == channel_message(file));
    pair.now += 1s;
    pair.pump();
    CHECK(channel->retired);
    CHECK(pair.left.stats.open_channels == 1);
    CHECK(pair.open()->id == channel->id);
}

TEST_CASE("DCEP OPEN arriving before the final stream reset response belongs to the next generation")
{
    link_pair pair;
    auto channel = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    b.incoming.clear();
    a.reset(*channel);
    a.advance(pair.now);
    pair.transfer(a, b);
    b.advance(pair.now);
    pair.transfer(b, a);
    a.advance(pair.now);
    REQUIRE(channel->retired);
    auto next = a.open("again", "");
    REQUIRE(next->id == channel->id);
    a.advance(pair.now);
    REQUIRE(a.output.size() == 2);
    std::ranges::reverse(a.output);
    pair.transfer(a, b);
    pair.pump();
    REQUIRE(next->opened);
    REQUIRE(b.incoming.size() == 1);
    CHECK(b.incoming.front()->label == "again");
}

TEST_CASE("DataChannel negotiated size is directional with a bounded unlimited setting")
{
    const auto a = description(7000, 0), b = description(8000, 17111);
    CHECK(sctp_engine(true, a, b).send_limit == 17111);
    CHECK(sctp_engine(false, b, a).send_limit == 256 * 1024);
    CHECK_THROWS_AS((void)sctp_engine(true, a, description(0)), std::invalid_argument);
}

pace::task<void> data_loopback()
{
    auto& io = pace::this_context();
    pace::udp::socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
    auto left = description(5000), right = description(6000);
    auto ka = pace::crypto::credentials::self_signed_p256(), kb = pace::crypto::credentials::self_signed_p256();
    left.fingerprint = certificate_fingerprint(ka->chain().front());
    right.fingerprint = certificate_fingerprint(kb->chain().front());
    left.setup = "active";
    right.setup = "actpass";
    auto first = co_await gather(a, {}, 1s, left.ice);
    auto second = co_await gather(b, {}, 1s, right.ice);
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto opening = group.spawn(open_udp(std::move(a), first, second, ice_role::controlled));
            auto y = co_await open_udp(std::move(b), second, first, ice_role::controlling);
            auto x = co_await std::move(opening);
            co_await pace::with_task_group(
                [&](pace::task_group& readers) -> pace::task<void>
                {
                    auto rx = readers.spawn(x.run());
                    auto ry = readers.spawn(y.run());
                    auto handshake = readers.spawn(open_dtls(x, ka, left, right));
                    auto passive = co_await open_dtls(y, kb, right, left);
                    auto active = co_await std::move(handshake);
                    sctp_association client(active, left, right), server(passive, right, left);
                    co_await pace::with_task_group(
                        [&](pace::task_group& tasks) -> pace::task<void>
                        {
                            auto c = tasks.spawn(client.run());
                            auto s = tasks.spawn(server.run());
                            auto outgoing = co_await client.open("ordered", "chat");
                            auto incoming = co_await server.accept();
                            require(
                                incoming && incoming->label() == "ordered" && incoming->protocol() == "chat",
                                "channel metadata"
                            );
                            try
                            {
                                (void)co_await pace::with_deadline(pace::deadline::after(10ms), outgoing.receive());
                                require(false, "silent channel received a message");
                            }
                            catch (const std::system_error& e)
                            {
                                require(e.code() == std::errc::timed_out, "receive cancellation");
                            }
                            co_await incoming->send_text("after cancel");
                            require(
                                co_await outgoing.receive() == channel_message(std::string("after cancel")),
                                "channel still usable"
                            );
                            // Fill the local queue without yielding to the writer. Cancelling
                            // a blocked send must not queue a partial ninth message.
                            buffer large(65536, std::byte{51});
                            for (int i = 0; i < 8; ++i)
                            {
                                co_await outgoing.send_binary(large);
                            }
                            pace::cancellation_source stop;
                            auto cancel = tasks.spawn(
                                [stop]() -> pace::task<void>
                                {
                                    co_await pace::yield();
                                    stop.request_cancellation();
                                }
                            );
                            try
                            {
                                co_await pace::with_cancellation(stop.token(), outgoing.send_binary(large));
                                require(false, "send unexpectedly completed");
                            }
                            catch (const std::system_error& e)
                            {
                                require(e.code() == std::errc::operation_canceled, "send cancellation");
                            }
                            for (int i = 0; i < 8; ++i)
                            {
                                auto msg = co_await incoming->receive();
                                require(msg && std::get<buffer>(*msg) == large, "reassembled file");
                            }
                            co_await outgoing.close();
                            require(!(co_await incoming->receive()), "end of stream");
                            auto reopened = co_await client.open("next");
                            require(reopened.id() == outgoing.id(), "stream ID reused");
                            require(client.stats().open_channels == 1, "live stream count");
                            client.stop();
                            server.stop();
                            co_await std::move(c);
                            co_await std::move(s);
                        }
                    );
                    x.close();
                    y.close();
                    co_await std::move(rx);
                    co_await std::move(ry);
                }
            );
        }
    );
}

TEST_CASE("DataChannels on authenticated ICE allow cancellation under backpressure and reuse after reset")
{
    pace::run([](pace::io_context&) { return pace::with_deadline(pace::deadline::after(8s), data_loopback()); });
}
} // namespace
