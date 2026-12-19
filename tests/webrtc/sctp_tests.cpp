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

TEST_CASE("SCTP zero-window probes distinguish a responsive slow reader from a silent path")
{
    link_pair pair;
    auto channel = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    auto reader = b.accept();
    const buffer message(65536, std::byte{17});
    for (int i = 0; i < 8; ++i)
    {
        REQUIRE(a.send(*channel, message, false));
    }
    pair.pump();
    REQUIRE(a.stats.buffered_bytes > 0);
    const auto closed = a.stats.buffered_bytes;
    auto interval = 1s;
    for (int i = 0; i < 12; ++i)
    {
        const auto due = a.advance(pair.now);
        CHECK(due == pair.now + interval);
        REQUIRE(due > pair.now);
        REQUIRE(due != sctp_engine::time::max());
        pair.now = due;
        interval = std::min(60s, interval * 2);
        a.advance(pair.now);
        REQUIRE(a.output.size() == 1);
        pair.transfer(a, b);
        REQUIRE(b.output.size() == 1);
        pair.transfer(b, a);
        CHECK(a.stats.buffered_bytes == closed);
    }
    SUBCASE("reading resumes after a long pause")
    {
        REQUIRE(b.receive(*reader) == channel_message(message));
        SUBCASE("fresh credit resumes the outstanding probe without another timeout")
        {
            pair.pump();
        }
        SUBCASE("a lost window update recovers on the next probe")
        {
            REQUIRE_FALSE(b.output.empty());
            b.output.clear();
            pair.now += interval;
            pair.pump();
        }
        CHECK(a.stats.buffered_bytes == 0);
        for (int i = 0; i < 7; ++i)
        {
            REQUIRE(b.receive(*reader) == channel_message(message));
        }
        CHECK_FALSE(b.receive(*reader));
    }
    SUBCASE("a peer that stops acknowledging probes still times out")
    {
        for (int i = 0; i < 8; ++i)
        {
            pair.now += 60s;
            a.advance(pair.now);
            REQUIRE(a.output.size() == 1);
            a.output.clear();
        }
        pair.now += 60s;
        CHECK_THROWS_AS(a.advance(pair.now), std::system_error);
    }
}

TEST_CASE("SCTP closed-window SACKs do not extend a partial message's retry budget")
{
    link_pair pair;
    pair.pump();
    auto& a = pair.left;
    auto& b = pair.right;
    auto channel = a.open("updates", "", {.max_retransmits = 1});
    pair.pump();
    auto reader = b.accept();
    const buffer message(65536, std::byte{17});
    for (int i = 0; i < 8; ++i)
    {
        REQUIRE(a.send(*channel, message, false));
    }
    pair.pump();
    REQUIRE(a.stats.buffered_bytes > 0);
    for (auto interval : {1s, 2s, 4s})
    {
        pair.now += interval;
        pair.pump();
    }
    CHECK(a.stats.retransmissions == 1);
    CHECK(a.stats.abandoned_messages == 1);
    CHECK(a.stats.buffered_bytes == 0);
    CHECK(b.stats.forward_tsns_received == 1);
    for (int i = 0; i < 7; ++i)
    {
        REQUIRE(b.receive(*reader) == channel_message(message));
    }
    CHECK_FALSE(b.receive(*reader));
    CHECK(b.stats.received_bytes == 0);
    REQUIRE(a.send(*channel, pace::as_bytes("fresh"), true));
    pair.pump();
    CHECK(b.receive(*reader) == channel_message(std::string("fresh")));
}

TEST_CASE("SCTP draining a full inbox coalesces receive credit without dropping an in-flight message")
{
    link_pair pair;
    auto channel = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    auto receiver = b.accept();
    const buffer message(1024, std::byte{71});
    for (int i = 0; i < 400; ++i)
    {
        REQUIRE(a.send(*channel, message, false));
    }
    pair.pump();
    REQUIRE(a.stats.buffered_bytes == 0);
    REQUIRE(a.send(*channel, pace::as_bytes("in flight"), true));
    a.advance(pair.now);
    REQUIRE(a.output.size() == 1);
    // The application can consume the whole inbox without yielding to the
    // transport writer. This is local credit, not a burst from the peer.
    for (int i = 0; i < 400; ++i)
    {
        REQUIRE(b.receive(*receiver) == channel_message(message));
    }
    CHECK(b.stats.received_bytes == 0);
    CHECK(b.output.size() == 1);
    pair.transfer(a, b);
    CHECK(b.receive(*receiver) == channel_message(std::string("in flight")));
    pair.pump();
    CHECK(a.stats.buffered_bytes == 0);
    CHECK(a.stats.retransmissions == 0);
}

TEST_CASE("DCEP validates parity, channel type and UTF-8 before acknowledging")
{
    for (unsigned pos : {21, 29, 40})
    {
        link_pair pair;
        pair.pump();
        auto channel = pair.left.open("hello", "");
        pair.left.advance(pair.now);
        auto& packet = pair.left.output.front();
        REQUIRE(packet.size() > pos);
        packet[pos] = std::byte(pos == 40 ? 0xff : (pos == 29 ? 3 : 1));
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

TEST_CASE("DCEP negotiates all delivery modes while OPEN and ACK stay reliable and ordered")
{
    for (bool ordered : {true, false})
    {
        for (unsigned mode : {0u, 1u, 2u})
        {
            link_pair pair;
            auto& a = pair.left;
            auto& b = pair.right;
            pair.pump();
            REQUIRE(a.stats.partial_reliability);
            REQUIRE(b.stats.partial_reliability);
            data_channel_options policy{.ordered = ordered};
            if (mode == 1)
            {
                policy.max_retransmits = 0;
            }
            if (mode == 2)
            {
                policy.max_packet_lifetime = 500ms;
            }
            auto stream = a.open("test", "echo", policy);
            a.advance(pair.now);
            REQUIRE(a.output.size() == 1);
            CHECK(a.output.front().at(13) == std::byte{3});
            CHECK(a.output.front().at(29) == std::byte((ordered ? 0 : 128) | mode));
            a.output.clear();
            pair.now += 1s;
            a.advance(pair.now);
            pair.transfer(a, b);
            b.advance(pair.now);
            REQUIRE(b.incoming.size() == 1);
            auto peer = b.incoming.front();
            CHECK(peer->options == policy);
            CHECK(b.output.back().at(13) == std::byte{3});
            // DATA may overtake ACK on an unordered channel.
            REQUIRE(b.send(*peer, pace::as_bytes("ready"), true, pair.now));
            b.advance(pair.now);
            CHECK(b.output.back().at(13) == std::byte(ordered ? 3 : 7));
            std::ranges::reverse(b.output);
            pair.transfer(b, a);
            pair.pump();
            CHECK(a.receive(*stream) == channel_message(std::string("ready")));
            CHECK(a.stats.abandoned_messages == 0);
            CHECK(a.stats.retransmissions == 1);
            REQUIRE(a.send(*stream, {}, false, pair.now));
            pair.pump();
            CHECK(b.receive(*peer) == channel_message(buffer{}));
        }
    }
}

TEST_CASE("only an unordered stream awaiting DCEP ACK accepts Chromium's unordered acknowledgement")
{
    for (bool ordered : {true, false})
    {
        link_pair pair;
        pair.pump();
        auto channel = pair.left.open("client", "", {.ordered = ordered});
        pair.left.advance(pair.now);
        pair.transfer(pair.left, pair.right);
        pair.right.advance(pair.now);
        auto& ack = pair.right.output.back();
        REQUIRE(ack.at(12) == std::byte{0});
        ack[13] |= std::byte{4};
        checksum(ack);
        pair.transfer(pair.right, pair.left);
        CHECK(channel->opened == !ordered);
        CHECK(channel->closing == ordered);
    }
    link_pair pair;
    pair.pump();
    auto channel = pair.left.open("server", "", {.ordered = false});
    pair.left.advance(pair.now);
    auto& request = pair.left.output.front();
    request[13] |= std::byte{4};
    checksum(request);
    pair.transfer(pair.left, pair.right);
    pair.pump();
    CHECK(channel->closing);
    CHECK(pair.right.incoming.empty());
}

TEST_CASE("DCEP refuses conflicting and unnegotiated partial delivery settings")
{
    link_pair pair;
    pair.pump();
    auto& a = pair.left;
    CHECK_THROWS_AS(a.open("", "", {.max_retransmits = 1, .max_packet_lifetime = 10ms}), std::invalid_argument);
    CHECK_THROWS_AS(a.open("", "", {.max_packet_lifetime = -1ms}), std::invalid_argument);
    CHECK_THROWS_AS(a.open("", "", {.max_packet_lifetime = 4294967296ms}), std::invalid_argument);
    CHECK(a.stats.buffered_bytes == 0);
    link_pair legacy;
    legacy.left.advance(legacy.now);
    auto init = legacy.left.output.front();
    REQUIRE(init.at(32) == std::byte{0xc0});
    init.erase(init.begin() + 32, init.begin() + 36);
    init[15] = std::byte(std::to_integer<unsigned>(init[15]) - 4);
    checksum(init);
    legacy.right.ingest(init, legacy.now);
    legacy.left.output.clear();
    legacy.pump();
    CHECK_FALSE(legacy.right.stats.partial_reliability);
    CHECK_THROWS_AS(legacy.right.open("", "", {.max_retransmits = 0}), std::system_error);
    auto reliable = legacy.right.open("control", "", {.ordered = false});
    legacy.pump();
    CHECK(reliable->opened);
}

TEST_CASE("unordered DATA reassembles adjacent messages by TSN and does not wait for an earlier loss")
{
    link_pair pair;
    pair.pump();
    auto& a = pair.left;
    auto& b = pair.right;
    auto channel = a.open("unord", "", {.ordered = false});
    pair.pump();
    const auto peer = b.incoming.front();
    buffer file(1600, std::byte{1}), second(1500, std::byte{2});
    REQUIRE(a.send(*channel, file, false));
    REQUIRE(a.send(*channel, second, false));
    REQUIRE(a.send(*channel, pace::as_bytes("third"), true));
    a.advance(pair.now);
    REQUIRE(a.output.size() == 5);
    // Ignore SSN even when different values appear in fragments.
    for (std::size_t i = 0; i < a.output.size(); ++i)
    {
        a.output[i][23] = std::byte(i + 30);
        checksum(a.output[i]);
    }
    const auto lost = a.output.front();
    a.output.pop_front();
    std::ranges::reverse(a.output);
    pair.transfer(a, b);
    CHECK(b.receive(*peer) == channel_message(std::string("third")));
    CHECK(b.receive(*peer) == channel_message(second));
    CHECK_FALSE(b.receive(*peer));
    b.ingest(lost, pair.now);
    b.ingest(lost, pair.now);
    CHECK(b.receive(*peer) == channel_message(file));
    CHECK_FALSE(b.receive(*peer));
    pair.pump();
    CHECK(b.stats.received_bytes == 0);
}

TEST_CASE("PR-SCTP skips a lost ordered message, retries a lost FORWARD TSN and ignores late DATA")
{
    link_pair pair;
    pair.pump();
    auto& a = pair.left;
    auto& b = pair.right;
    auto channel = a.open("updates", "", {.max_retransmits = 0});
    pair.pump();
    auto peer = b.incoming.front();
    REQUIRE(a.send(*channel, pace::as_bytes("skip"), true));
    REQUIRE(a.send(*channel, pace::as_bytes("deliver"), true));
    a.advance(pair.now);
    const auto late = a.output.front();
    a.output.pop_front();
    pair.transfer(a, b);
    pair.transfer(b, a);
    CHECK_FALSE(b.receive(*peer));
    pair.now += 1s;
    a.advance(pair.now);
    REQUIRE(a.output.size() == 1);
    const auto forward = a.output.front();
    CHECK(forward.at(12) == std::byte{192});
    CHECK(forward.size() == 24);
    a.output.clear();
    pair.now += 1s;
    a.advance(pair.now);
    pair.transfer(a, b);
    b.output.clear(); // lost SACK for the skip
    CHECK(b.receive(*peer) == channel_message(std::string("deliver")));
    pair.now += 2s;
    pair.pump();
    b.ingest(late, pair.now);
    b.ingest(forward, pair.now);
    pair.pump();
    CHECK_FALSE(b.receive(*peer));
    CHECK(a.stats.abandoned_messages == 1);
    CHECK(a.stats.retransmissions == 0);
    CHECK(a.stats.forward_tsns_sent == 3);
    CHECK(b.stats.forward_tsns_received == 1);
    CHECK(a.stats.buffered_bytes == 0);
    CHECK(b.stats.received_bytes == 0);
    a.reset(*channel);
    pair.pump();
    CHECK(channel->retired);
    CHECK(pair.open()->id == channel->id);
}

TEST_CASE("PR-SCTP abandons all fragments on fast loss or expiry, including the unsent tail")
{
    for (bool ordered : {true, false})
    {
        for (bool timed : {true, false})
        {
            link_pair pair;
            auto& a = pair.left;
            auto& b = pair.right;
            pair.pump();
            data_channel_options policy{.ordered = ordered};
            if (timed)
            {
                policy.max_packet_lifetime = 40ms;
            }
            else
            {
                policy.max_retransmits = 0;
            }
            auto channel = a.open("bulk", "", policy);
            pair.pump();
            auto peer = b.incoming.front();
            REQUIRE(a.send(*channel, buffer(65536, std::byte{7}), false, pair.now));
            const auto due = a.advance(pair.now);
            REQUIRE(a.output.size() >= 4);
            a.output.pop_front();
            if (timed)
            {
                CHECK(due == pair.now + 40ms);
                a.output.resize(1);
            }
            pair.transfer(a, b);
            pair.transfer(b, a);
            CHECK(b.stats.received_bytes > 0);
            if (timed)
            {
                pair.now += 40ms;
            }
            a.advance(pair.now);
            REQUIRE(a.output.size() == 1);
            CHECK(a.output.front()[12] == std::byte{192});
            CHECK(a.output.front().size() == (ordered ? 24 : 20));
            pair.transfer(a, b);
            pair.pump();
            CHECK_FALSE(b.receive(*peer));
            CHECK(a.stats.abandoned_messages == 1);
            CHECK(a.stats.buffered_bytes == 0);
            CHECK(b.stats.received_bytes == 0);
            REQUIRE(a.send(*channel, pace::as_bytes("new"), true, pair.now));
            pair.pump();
            CHECK(b.receive(*peer) == channel_message(std::string("new")));
        }
    }
}

TEST_CASE("PR-SCTP lifetime is measured on queue admission and cannot skip a reliable predecessor")
{
    link_pair pair;
    auto reliable = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    auto updates = a.open("timed", "", {.max_packet_lifetime = 2ms});
    pair.pump();
    REQUIRE(a.send(*reliable, pace::as_bytes("wait"), true));
    REQUIRE(a.send(*updates, pace::as_bytes("expire"), true, pair.now));
    pair.now += 3ms;
    a.advance(pair.now);
    REQUIRE(a.output.size() == 1);
    CHECK(a.output.front()[12] == std::byte{0});
    CHECK(a.stats.buffered_bytes == 4);
    pair.transfer(a, b);
    pair.pump();
    CHECK(b.receive(*b.incoming[0]) == channel_message(std::string("wait")));
    CHECK_FALSE(b.receive(*b.incoming[1]));
    CHECK(a.stats.abandoned_messages == 1);
    CHECK(a.stats.forward_tsns_sent == 1);
    CHECK(a.stats.buffered_bytes == 0);
}

TEST_CASE("PR-SCTP counts a nonzero retry budget per fragment")
{
    link_pair pair;
    auto& a = pair.left;
    pair.pump();
    auto channel = a.open("test", "", {.max_retransmits = 1});
    pair.pump();
    REQUIRE(a.send(*channel, pace::as_bytes("message"), true));
    a.advance(pair.now);
    a.output.clear();
    pair.now += 1s;
    a.advance(pair.now);
    REQUIRE(a.output.size() == 1);
    CHECK(a.output.front().at(12) == std::byte{0});
    a.output.clear();
    pair.now += 2s;
    pair.pump();
    CHECK(a.stats.abandoned_messages == 1);
    CHECK(a.stats.retransmissions == 1);
    CHECK(a.stats.forward_tsns_sent == 1);
}

TEST_CASE("SCTP keeps unaccepted inboxes in the shared receive window across stream reuse")
{
    link_pair pair;
    auto& a = pair.left;
    auto& b = pair.right;
    const buffer block(65536, std::byte{7});
    for (unsigned i = 1; i <= 7; ++i)
    {
        auto sender = pair.open();
        CHECK(sender->id == 0);
        REQUIRE(a.send(*sender, block, false));
        a.reset(*sender);
        pair.pump();
        CHECK(sender->retired);
        CHECK(b.stats.received_bytes == i * block.size());
    }
    auto sender = pair.open();
    REQUIRE(a.send(*sender, block, false));
    pair.pump();
    CHECK(a.stats.buffered_bytes > 0);
    CHECK(b.stats.received_bytes <= 512 * 1024);
    auto old = b.accept();
    REQUIRE(old->retired);
    pair.pump();
    CHECK(a.stats.buffered_bytes == 0);
    CHECK(b.stats.received_bytes == 7 * block.size());
    CHECK(b.receive(*old) == channel_message(block));
    CHECK(b.stats.received_bytes == 7 * block.size());
    while (!b.incoming.empty())
    {
        auto next = b.accept();
        CHECK(b.receive(*next) == channel_message(block));
    }
    CHECK(b.stats.received_bytes == 0);
}

TEST_CASE("PR-SCTP jumps over sparse SSNs and drains buffered ordered messages across wrap")
{
    link_pair pair;
    pair.pump();
    auto& a = pair.left;
    auto& b = pair.right;
    auto channel = a.open("updates", "", {.max_retransmits = 0});
    pair.pump();
    auto peer = b.accept();
    REQUIRE(a.send(*channel, pace::as_bytes("buffered"), true));
    a.advance(pair.now);
    auto data = a.output.front();
    a.output.clear();
    pair.now += 1s;
    a.advance(pair.now);
    auto forward = a.output.front();
    REQUIRE(forward.at(12) == std::byte{192});
    std::uint32_t tsn = 0;
    for (unsigned i = 16; i < 20; ++i)
    {
        tsn = (tsn << 8) | std::to_integer<unsigned>(data[i]);
    }
    auto inject = [&](buffer packet, std::uint32_t offset, std::uint16_t ssn)
    {
        for (unsigned i = 0; i < 4; ++i)
        {
            packet[19 - i] = std::byte((tsn + offset) >> (8 * i));
        }
        packet[22] = std::byte(ssn >> 8);
        packet[23] = std::byte(ssn);
        checksum(packet);
        b.ingest(packet, pair.now);
    };
    inject(forward, 32767, 32768);
    inject(forward, 65533, 65534);
    inject(data, 65535, 0);
    CHECK_FALSE(b.receive(*peer));
    inject(forward, 65536, 1);
    CHECK(b.receive(*peer) == channel_message(std::string("buffered")));
    inject(data, 65537, 2);
    CHECK(b.receive(*peer) == channel_message(std::string("buffered")));
    CHECK(b.stats.received_bytes == 0);
}

TEST_CASE("SCTP stop frees queued writes, pending accepts and incomplete reassembly")
{
    link_pair pair;
    auto sender = pair.open();
    auto& a = pair.left;
    auto& b = pair.right;
    auto app = b.accept();
    (void)pair.open();
    std::weak_ptr<detail::channel_state> pending = b.incoming.front();
    REQUIRE(a.send(*sender, pace::as_bytes("ready"), true));
    REQUIRE(a.send(*sender, buffer(65536), false));
    a.advance(pair.now);
    pair.transfer(a, b);
    REQUIRE(b.stats.received_bytes > 5);
    REQUIRE(b.send(*app, buffer(65536), false));
    b.stop();
    b.stop();
    CHECK(pending.expired());
    CHECK(b.stats.buffered_bytes == 0);
    CHECK(b.stats.received_bytes == 0);
    CHECK(b.stats.open_channels == 0);
    CHECK(b.output.empty());
    CHECK(b.receive(*app) == channel_message(std::string("ready")));
    CHECK_FALSE(b.receive(*app));
    CHECK_THROWS_AS(b.send(*app, {}, false), std::system_error);
}

TEST_CASE("SCTP caps a stalled receiver's outstanding queue and fails a silent path")
{
    link_pair pair;
    auto sender = pair.open();
    auto& engine = pair.left;
    for (int i = 0; i < 1024; ++i)
    {
        REQUIRE(engine.send(*sender, {}, false));
    }
    CHECK_FALSE(engine.send(*sender, {}, false));
    CHECK_FALSE(engine.send(*sender, buffer(65536), false));
    CHECK(engine.stats.buffered_bytes == 1024);
    unsigned retries = 0;
    try
    {
        for (;;)
        {
            const auto due = engine.advance(pair.now);
            engine.output.clear();
            REQUIRE(due > pair.now);
            REQUIRE(due != sctp_engine::time::max());
            pair.now = due;
            REQUIRE(++retries <= 10);
        }
    }
    catch (const std::system_error& e)
    {
        CHECK(e.code() == std::errc::timed_out);
    }
    CHECK(engine.stats.retransmissions == 8);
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
                            co_await reopened.send_binary(large);
                            client.stop();
                            server.stop();
                            require(
                                client.stats().buffered_bytes == 0 && client.stats().open_channels == 0,
                                "stopped association released queues"
                            );
                            require(!(co_await reopened.receive()), "stopped stream finished");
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
    pace::run(
        [](pace::io_context&) -> pace::task<void>
        {
            for (int i = 0; i < 3; ++i)
            {
                co_await pace::with_deadline(pace::deadline::after(8s), data_loopback());
            }
        }
    );
}
} // namespace
