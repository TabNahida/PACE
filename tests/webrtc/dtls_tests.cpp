#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/webrtc.hpp>
#include "support/pace_test.hpp"
#include "webrtc/transport.hpp"

#include <algorithm>

namespace
{
using namespace pace::webrtc;
using namespace std::chrono_literals;
using detail::dtls_engine;
using pace::test::require;
using pace::tls::wire::buffer;
using pace::tls::wire::buffer_of;

struct endpoint
{
    std::shared_ptr<const pace::crypto::credentials> key = pace::crypto::credentials::self_signed_p256();
    data_description sdp;

    explicit endpoint(std::string role)
        : sdp{make_credentials(), "data", certificate_fingerprint(key->chain().front()), std::move(role), 5000}
    {
    }

    dtls_engine open(const endpoint& peer) const
    {
        return dtls_engine(key, sdp, peer.sdp);
    }
};

void transfer(dtls_engine& sender, dtls_engine& receiver)
{
    for (auto& packet : sender.drain())
    {
        receiver.ingest(packet);
    }
}

struct peers
{
    endpoint active{"active"}, passive{"actpass"};
    dtls_engine client = active.open(passive), server = passive.open(active);

    void connect()
    {
        transfer(client, server);
        transfer(server, client);
        transfer(client, server);
        transfer(server, client);
        REQUIRE(client.ready());
        REQUIRE(server.ready());
    }
};

TEST_CASE("DTLS requires one offer, matching media and a bound local certificate")
{
    endpoint a("actpass"), b("actpass");
    CHECK_THROWS_AS(a.open(b), std::invalid_argument);
    b.sdp.setup = "passive";
    CHECK(a.open(b).active());
    CHECK_FALSE(b.open(a).active());
    b.sdp.mid = "other";
    CHECK_THROWS_AS(a.open(b), std::invalid_argument);
    b.sdp.mid = a.sdp.mid;
    b.sdp.fingerprint = a.sdp.fingerprint;
    CHECK_THROWS_AS(b.open(a), std::invalid_argument);
}

TEST_CASE("DTLS rejects a wrong remote fingerprint in either role before delivering data")
{
    for (bool active : {true, false})
    {
        endpoint a("active"), b("actpass");
        auto wrong = (active ? b : a).sdp;
        wrong.fingerprint = (active ? a : b).sdp.fingerprint;
        dtls_engine client(a.key, a.sdp, active ? wrong : b.sdp);
        dtls_engine server(b.key, b.sdp, active ? a.sdp : wrong);
        transfer(client, server);
        if (active)
        {
            CHECK_THROWS_AS(transfer(server, client), std::system_error);
        }
        else
        {
            transfer(server, client);
            CHECK_THROWS_AS(transfer(client, server), std::system_error);
        }
        for (auto* side : {&client, &server})
        {
            CHECK_FALSE(side->ready());
            CHECK_FALSE(side->read());
            CHECK_THROWS_AS(side->write({}), std::logic_error);
        }
    }
}

TEST_CASE("DTLS verifies both key ownership signatures and authenticates Finished")
{
    for (auto kind : {12, 15, 20})
    {
        peers p;
        transfer(p.client, p.server);
        const bool server_key = kind == 12;
        if (!server_key)
        {
            transfer(p.server, p.client);
        }
        auto& receiver = server_key ? p.client : p.server;
        auto packets = (server_key ? p.server : p.client).drain();
        auto it = std::ranges::find_if(
            packets,
            [&](const buffer& packet)
            {
                return packet[0] == std::byte{22}
                       && (kind == 20 ? packet[4] == std::byte{1}
                                      : packet[4] == std::byte{0} && packet[13] == std::byte(kind));
            }
        );
        REQUIRE(it != packets.end());
        for (auto i = packets.begin(); i != it; ++i)
        {
            receiver.ingest(*i);
        }
        auto altered = *it;
        altered.back() ^= std::byte{1};
        if (kind != 20)
        {
            CHECK_THROWS_AS(receiver.ingest(altered), std::system_error);
            CHECK_FALSE(receiver.ready());
        }
        else
        {
            receiver.ingest(altered);
            CHECK_FALSE(receiver.ready());
            receiver.ingest(*it);
            CHECK(receiver.ready());
        }
    }
}

TEST_CASE("DTLS reassembles a fragmented certificate before authenticating the handshake transcript")
{
    peers p;
    transfer(p.client, p.server);
    auto flight = p.server.drain();
    REQUIRE(flight.size() == 5);
    const auto& cert = flight[1];
    REQUIRE(cert.size() > 100);
    auto split = [&](std::size_t offset, std::size_t length)
    {
        using namespace pace::tls::wire;
        auto packet = copy(bytes(cert).first(11));
        integer(packet, 2, length + 12);
        append(packet, bytes(cert).subspan(13, 6));
        integer(packet, 3, offset);
        vector(packet, 3, bytes(cert).subspan(25 + offset, length));
        return packet;
    };
    p.client.ingest(split(48, cert.size() - 25 - 48));
    p.client.ingest(flight.front());
    p.client.ingest(split(0, 60));
    for (std::size_t i = 2; i < flight.size(); ++i)
    {
        p.client.ingest(flight[i]);
    }
    transfer(p.client, p.server);
    transfer(p.server, p.client);
    CHECK(p.client.ready());
    CHECK(p.server.ready());
}

TEST_CASE("DTLS requires EMS and rejects a plaintext Finished")
{
    peers p;
    auto hello = p.client.drain().front();
    const auto ems = buffer_of(0, 23, 0, 0);
    auto pos = std::ranges::search(std::span(hello).last(17), ems);
    REQUIRE(!pos.empty());
    *pos.begin() = std::byte{42};
    CHECK_THROWS_AS(p.server.ingest(hello), std::system_error);
    peers q;
    transfer(q.client, q.server);
    transfer(q.server, q.client);
    auto packets = q.client.drain();
    REQUIRE(packets.size() == 5);
    for (std::size_t i = 0; i < 4; ++i)
    {
        q.server.ingest(packets[i]);
    }
    auto invalid = buffer_of(22, 0xfe, 0xfd, 0, 0, 0, 0, 0, 0, 0, 7, 0, 24, 20, 0, 0, 12, 0, 4, 0, 0, 0, 0, 0, 12);
    invalid.resize(37);
    CHECK_THROWS_AS(q.server.ingest(invalid), std::system_error);
    CHECK_FALSE(q.server.ready());
}

TEST_CASE("DTLS groups complete handshake records into bounded datagrams and recovers a lost final flight")
{
    peers p;
    const auto flight = [](dtls_engine& engine)
    {
        auto packets = engine.drain_datagrams();
        REQUIRE(packets.size() == 1);
        CHECK(packets.front().size() <= 1200);
        return std::move(packets.front());
    };
    p.server.ingest(flight(p.client));
    p.client.ingest(flight(p.server));
    p.server.ingest(flight(p.client));
    REQUIRE(p.server.ready());
    auto lost = flight(p.server);
    REQUIRE(lost.size() > 14);
    CHECK(lost[0] == std::byte{20});
    CHECK(lost[14] == std::byte{22});
    p.client.retransmit();
    p.server.ingest(flight(p.client));
    auto retry = flight(p.server);
    CHECK(retry != lost);
    p.client.ingest(retry);
    REQUIRE(p.client.ready());
    // Several complete server flights can be queued before the next flush.
    for (int i = 0; i < 24; ++i)
    {
        p.server.retransmit();
    }
    auto packets = p.server.drain_datagrams();
    REQUIRE(packets.size() > 1);
    std::size_t total = 0;
    for (const auto& packet : packets)
    {
        CHECK(packet.size() <= 1200);
        CHECK(packet.size() % lost.size() == 0);
        total += packet.size();
    }
    CHECK(total == 24 * lost.size());
    CHECK(p.server.drain_datagrams().empty());
}

TEST_CASE("DTLS reorders handshake records and retries the lost final flight with fresh nonces")
{
    peers p;
    transfer(p.client, p.server);
    auto reverse = [](dtls_engine& sender, dtls_engine& receiver)
    {
        auto packets = sender.drain();
        std::ranges::reverse(packets);
        for (auto& packet : packets)
        {
            receiver.ingest(packet);
            receiver.ingest(packet);
        }
    };
    reverse(p.server, p.client);
    reverse(p.client, p.server);
    REQUIRE(p.server.ready());
    REQUIRE_FALSE(p.client.ready());
    auto lost = p.server.drain();
    REQUIRE(lost.size() == 2);
    p.client.retransmit();
    transfer(p.client, p.server);
    auto retry = p.server.drain();
    REQUIRE(retry.size() == 2);
    CHECK(retry[1] != lost[1]);
    p.client.ingest(retry[1]);
    CHECK_FALSE(p.client.ready());
    p.client.ingest(retry[0]);
    CHECK(p.client.ready());
    CHECK(p.client.certificates() == p.passive.key->chain());
    CHECK(p.server.certificates() == p.active.key->chain());
}

TEST_CASE("DTLS records reject tampering, stale numbers, replays and unauthenticated closure")
{
    peers p;
    p.connect();
    auto text = buffer_of(0, 1, 2, 3, 0xff);
    auto packet = p.client.write(text);
    auto newer = p.client.write({});
    auto corrupt = newer;
    corrupt[5] ^= std::byte{1};
    p.server.ingest(corrupt);
    corrupt = newer;
    corrupt.back() ^= std::byte{1};
    p.server.ingest(corrupt);
    CHECK_FALSE(p.server.read());
    p.server.ingest(newer);
    CHECK(p.server.read() == buffer{});
    p.server.ingest(packet);
    CHECK(p.server.read() == text);
    p.server.ingest(packet);
    CHECK_FALSE(p.server.read());
    auto late = p.client.write(text);
    for (int i = 0; i < 64; ++i)
    {
        packet = p.client.write(text);
    }
    p.server.ingest(packet);
    CHECK(p.server.read() == text);
    p.server.ingest(late);
    CHECK_FALSE(p.server.read());
    CHECK_THROWS_AS(p.server.write(buffer(dtls_session::max_payload + 1)), std::length_error);
    buffer full(dtls_session::max_payload, std::byte{123});
    auto encrypted = p.server.write(full);
    CHECK(encrypted.size() == 1200);
    p.client.ingest(encrypted);
    CHECK(p.client.read() == full);
    auto close = p.client.shutdown();
    corrupt = close;
    corrupt[4] = std::byte{};
    p.server.ingest(corrupt);
    CHECK_FALSE(p.server.closed());
    p.server.ingest(close);
    CHECK(p.server.closed());
    CHECK_THROWS_AS(p.server.write(text), std::logic_error);
}

pace::task<void> expect_rejection(udp_session& session, const endpoint& local, data_description remote, bool mismatch)
{
    if (mismatch)
    {
        remote.fingerprint = local.sdp.fingerprint;
    }
    try
    {
        (void)co_await open_dtls(session, local.key, local.sdp, remote, 2s);
        require(false, "unexpected DTLS success");
    }
    catch (const pace::tls::wire::protocol_error& error)
    {
        if (mismatch)
        {
            require(error.description == pace::tls::wire::alert_description::bad_certificate, "fingerprint error");
        }
        else
        {
            require(std::string_view(error.what()).find("peer alert") != std::string_view::npos, "missing peer alert");
        }
    }
}

void loopback(bool reject_client = false, bool reject_server = false)
{
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            endpoint left("actpass"), right("passive");
            const auto local = co_await gather(a, {}, 1s, left.sdp.ice);
            const auto remote = co_await gather(b, {}, 1s, right.sdp.ice);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto open = group.spawn(open_udp(std::move(a), local, remote, ice_role::controlling));
                    auto y = co_await open_udp(std::move(b), remote, local, ice_role::controlled);
                    auto x = co_await std::move(open);
                    co_await pace::with_task_group(
                        [&](pace::task_group& tasks) -> pace::task<void>
                        {
                            auto rx = tasks.spawn(x.run());
                            auto ry = tasks.spawn(y.run());
                            if (reject_client || reject_server)
                            {
                                auto check = tasks.spawn(expect_rejection(x, left, right.sdp, reject_server));
                                co_await expect_rejection(y, right, left.sdp, reject_client);
                                co_await std::move(check);
                            }
                            else
                            {
                                auto stale = left.sdp;
                                stale.ice = make_credentials();
                                try
                                {
                                    (void)co_await open_dtls(y, right.key, right.sdp, stale, 50ms);
                                    require(false, "accepted stale ICE generation");
                                }
                                catch (const std::invalid_argument&)
                                {
                                }
                                try
                                {
                                    (void)co_await open_dtls(y, right.key, right.sdp, left.sdp, 30ms);
                                    require(false, "accepted silent DTLS peer");
                                }
                                catch (const std::system_error& error)
                                {
                                    require(error.code() == std::errc::timed_out, "DTLS deadline");
                                }
                                auto start = tasks.spawn(open_dtls(x, left.key, left.sdp, right.sdp, 2s));
                                auto server = co_await open_dtls(y, right.key, right.sdp, left.sdp, 2s);
                                auto client = co_await std::move(start);
                                require(client.active() && !server.active(), "DTLS roles");
                                require(client.peer_certificates() == right.key->chain(), "peer chain");
                                co_await client.send(pace::as_bytes("hello"));
                                co_await client.send({});
                                auto message = co_await server.receive();
                                require(message && pace::as_string_view(*message) == "hello", "first record");
                                message = co_await server.receive();
                                require(message && message->empty(), "empty datagram");
                                co_await server.send(pace::as_bytes("reply"));
                                message = co_await client.receive();
                                require(message && pace::as_string_view(*message) == "reply", "return record");
                                co_await server.close();
                                require(!(co_await client.receive()), "DTLS close");
                                require(x.writable() && y.writable(), "independent ICE lifetime");
                            }
                            x.close();
                            y.close();
                            co_await std::move(rx);
                            co_await std::move(ry);
                        }
                    );
                }
            );
        }
    );
}

TEST_CASE("DTLS over nominated UDP keeps datagram boundaries and closes without closing ICE")
{
    loopback();
}

TEST_CASE("DTLS fingerprint rejection alerts the peer in both roles without waiting for timeout")
{
    loopback(true, false);
    loopback(false, true);
}
} // namespace
