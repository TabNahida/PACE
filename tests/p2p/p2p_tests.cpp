#include <pace/p2p.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "p2p/consent.hpp"
#include "p2p/stun.hpp"
#include "p2p/stun_wire.hpp"
#include "p2p/turn.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <chrono>

namespace
{
using namespace pace::p2p;
using namespace std::chrono_literals;
using pace::test::require;
using pace::udp::socket;

pace::task<void> roundtrip(std::string address, ice_role a, ice_role b, bool learn = false)
{
    auto& io = pace::this_context();
    socket first(io, {address, 0}), second(io, {address, 0}), unused(io, {address, 0});
    const auto local = co_await gather(first);
    const auto other = co_await gather(second);
    auto signaled = other;
    auto stale = other.candidates.front();
    stale.port = unused.local_endpoint().port;
    stale.priority = 2147483647;
    if (learn)
    {
        signaled.candidates.clear();
    }
    signaled.candidates.push_back(stale);
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto left = group.spawn(connect(first, local, signaled, a, 2s));
            auto right = co_await connect(second, other, local, b, 2s);
            auto pair = co_await std::move(left);
            require(right.role != pair.role, "exactly one controller");
            require(
                pair.remote.port == second.local_endpoint().port && right.remote.port == first.local_endpoint().port,
                "selected live endpoints"
            );
            require(pair.remote.type == (learn ? "prflx" : "host"), "remote candidate type");
            require((right.role == ice_role::controlling ? right : pair).checks_sent >= 2, "regular nomination");
            co_await first.send_to(pace::as_bytes("data"), {pair.remote.address, pair.remote.port});
            std::array<std::byte, 256> buffer{};
            auto data = co_await pace::with_deadline(pace::deadline::after(500ms), second.receive_from(buffer));
            require(pace::as_string_view(std::span(buffer).first(data.size)) == "data", "same socket after nomination");
        }
    );
}

TEST_CASE("P2P regular nomination skips a stale candidate and resolves role conflicts")
{
    pace::run(roundtrip("127.0.0.1", ice_role::controlling, ice_role::controlled));
    pace::run(roundtrip("127.0.0.1", ice_role::controlling, ice_role::controlling));
    pace::run(roundtrip("::1", ice_role::controlled, ice_role::controlled));
}

TEST_CASE("P2P authenticates a peer-reflexive address before triggering a check")
{
    pace::run(roundtrip("127.0.0.1", ice_role::controlling, ice_role::controlled, true));
}

TEST_CASE("P2P trickle wakes an empty checklist and adds a live pair during retransmission backoff")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0}), stale(io, {"127.0.0.1", 0});
            auto local = co_await gather(a);
            auto remote = co_await gather(b);
            remote_candidates left(remote.ice), right(local.ice);
            auto wrong = remote.candidates.front();
            wrong.ufrag = "stale";
            CHECK_THROWS_AS(left.add(wrong), std::invalid_argument);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto first = group.spawn(connect(a, local, left, ice_role::controlling, 2s));
                    auto second = group.spawn(connect(b, remote, right, ice_role::controlled, 2s));
                    co_await io.sleep_for(10ms);
                    auto dead = remote.candidates.front();
                    dead.port = stale.local_endpoint().port;
                    require(left.add(dead) && !left.add(dead), "incremental deduplication");
                    std::array<std::byte, 512> buffer{};
                    (void)co_await pace::with_deadline(pace::deadline::after(300ms), stale.receive_from(buffer));
                    require(left.add(remote.candidates.front()), "live pair added");
                    // No signaled destination at B yet. Its authenticated triggered check must reach A.
                    const auto pair = co_await std::move(first);
                    auto other = co_await std::move(second);
                    require(
                        pair.remote.port == b.local_endpoint().port && other.remote.type == "prflx",
                        "selected pair"
                    );
                    require(
                        left.complete() && right.complete() && !right.add(local.candidates.front()),
                        "sealed feeds"
                    );
                }
            );
        }
    );
}

TEST_CASE("P2P trickle end-of-candidates wakes the reader and releases the socket")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0});
            auto local = co_await gather(a);
            remote_candidates empty(make_credentials());
            auto stop = io.call_after(20ms, [&] { empty.finish(); });
            try
            {
                (void)co_await connect(a, local, empty, ice_role::controlled, 500ms);
                require(false, "empty checklist succeeded");
            }
            catch (const std::invalid_argument&)
            {
                require(empty.complete(), "empty checklist rejected before end of candidates");
            }
            auto again = co_await gather(a);
            require(!again.candidates.empty(), "socket usable");
        }
    );
}

TEST_CASE("P2P trickle preserves parent cancellation and rejects reuse of a cancelled generation")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0});
            auto local = co_await gather(a);
            remote_candidates feed(make_credentials());
            pace::cancellation_source stop;
            auto timer = io.call_after(10ms, [&] { stop.request_cancellation(); });
            try
            {
                (void)co_await pace::with_cancellation(
                    stop.token(),
                    connect(a, local, feed, ice_role::controlling, 1s)
                );
                require(false, "cancelled check succeeded");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::operation_canceled && feed.complete(), "cancellation propagated");
            }
            try
            {
                (void)co_await connect(a, local, feed, ice_role::controlling, 50ms);
                require(false, "reused feed");
            }
            catch (const std::logic_error&)
            {
                require(!feed.add(local.candidates.front()), "cancelled feed sealed");
            }
        }
    );
}

TEST_CASE("P2P STUN discovery checks server, transaction, framing and duplicates")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket client(io, {"127.0.0.1", 0}), server(io, {"127.0.0.1", 0}), wrong(io, {"127.0.0.1", 0});
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto result = group.spawn(gather(client, {server.local_endpoint(), server.local_endpoint()}, 1s));
                    std::array<std::byte, 128> buffer{};
                    auto req = co_await server.receive_from(buffer);
                    auto packet = pace::as_string_view(std::span(buffer).first(req.size));
                    auto id = packet.substr(8, 12);
                    require(packet == detail::discovery(id), "binding request");
                    auto success = [](std::string_view transaction, unsigned port)
                    {
                        std::string msg("\x01\x01\x00\x0c\x21\x12\xa4\x42", 8);
                        msg += transaction;
                        msg.append("\x00\x20\x00\x08\x00\x01", 6);
                        msg.push_back(static_cast<char>((port >> 8) ^ 0x21));
                        msg.push_back(static_cast<char>(port ^ 0x12));
                        msg.append("\xe1\x12\xa6\x43", 4);
                        return msg;
                    };
                    const auto spoofed = success(id, 1111), stale = success("0123456789ab", 2222),
                               expected = success(id, 3333);
                    co_await wrong.send_to(pace::as_bytes(spoofed), req.sender);
                    co_await server.send_to(pace::as_bytes(stale), req.sender);
                    co_await server.send_to(pace::as_bytes(expected), req.sender);
                    auto local = co_await std::move(result);
                    require(local.candidates.size() == 2 && local.candidates[0].type == "host", "host and one mapping");
                    const auto& mapped = local.candidates[1];
                    require(
                        mapped.address == "192.0.2.1" && mapped.port == 3333 && mapped.type == "srflx",
                        "mapped address"
                    );
                }
            );
        }
    );
}

TEST_CASE("P2P discovery timeout preserves host and missing credentials never select a pair")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket client(io, {"127.0.0.1", 0}), server(io, {"127.0.0.1", 0});
            std::vector<pace::udp::endpoint> servers{server.local_endpoint()};
            auto local = co_await gather(client, servers, 30ms);
            require(local.candidates.size() == 1, "host fallback");
            auto remote = co_await gather(server);
            remote.ice.password.clear();
            try
            {
                (void)co_await connect(client, local, remote, ice_role::controlled, 100ms);
            }
            catch (const std::invalid_argument&)
            {
                co_return;
            }
            require(false, "empty password accepted");
        }
    );
}

TEST_CASE("P2P retransmits a lost UDP probe and answers repeated nominations only for the selected peer")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            const auto local = co_await gather(a);
            const auto remote = co_await gather(b);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto pending = group.spawn(connect(a, local, remote, ice_role::controlling, 3s));
                    std::array<std::byte, 2048> buffer{};
                    const auto first = co_await b.receive_from(buffer);
                    const std::string lost(pace::as_string_view(std::span(buffer).first(first.size)));
                    // With no traffic at all from B, A still needs a normal same-ID retransmission.
                    const auto retry = co_await pace::with_deadline(pace::deadline::after(2s), b.receive_from(buffer));
                    require(lost == pace::as_string_view(std::span(buffer).first(retry.size)), "same transaction");
                    const auto selected = co_await connect(b, remote, local, ice_role::controlled, 3s);
                    const auto controller = co_await std::move(pending);
                    require(controller.retransmissions > 0, "lost probe did not trigger retransmission");
                    const auto id = detail::random_id(12);
                    auto packet = detail::probe(id, local.ice, remote.ice, controller.role, detail::random_id(8), true);
                    auto answer = [&](const pace::udp::endpoint& sender)
                    { return reply_to_check(selected, remote.ice, local.ice, sender, packet); };
                    require(!answer(b.local_endpoint()), "wrong sender");
                    const auto ack = answer(a.local_endpoint());
                    require(ack.has_value(), "missing repeated nomination response");
                    const auto message = detail::authenticate(*ack, remote.ice.password);
                    require(message && message->transaction == id, "wrong repeated nomination response");
                    packet.back() ^= 1;
                    require(!answer(a.local_endpoint()), "invalid check");
                }
            );
        }
    );
}

TEST_CASE("P2P triggers a fresh check on inbound traffic and accepts a late success from the first transaction")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            const auto local = co_await gather(a);
            const auto remote = co_await gather(b);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto pending = group.spawn(connect(a, local, remote, ice_role::controlling, 3s));
                    std::array<std::byte, 2048> buffer{};
                    auto receive = [&](const credentials& receiver) -> pace::task<detail::binding>
                    {
                        const auto packet =
                            co_await pace::with_deadline(pace::deadline::after(2s), b.receive_from(buffer));
                        const auto data = pace::as_string_view(std::span(buffer).first(packet.size));
                        auto check = detail::authenticate(data, receiver.password);
                        require(check.has_value(), "authenticated STUN packet");
                        co_return *check;
                    };
                    const std::string first((co_await receive(remote.ice)).transaction);
                    const auto inbound = detail::random_id(12);
                    const auto probe = detail::probe(
                        inbound,
                        remote.ice,
                        local.ice,
                        ice_role::controlled,
                        detail::random_id(8),
                        false
                    );
                    co_await b.send_to(pace::as_bytes(probe), a.local_endpoint());
                    require((co_await receive(local.ice)).transaction == inbound, "inbound check acknowledged");
                    const auto triggered = co_await receive(remote.ice);
                    require(triggered.role && !triggered.nominate && triggered.transaction != first, "fresh check");
                    const auto late = detail::reply(a.local_endpoint(), first, remote.ice.password, false);
                    co_await b.send_to(pace::as_bytes(late), a.local_endpoint());
                    const auto nomination = co_await receive(remote.ice);
                    require(nomination.nominate && nomination.transaction != first, "separate nomination");
                    const auto ack =
                        detail::reply(a.local_endpoint(), nomination.transaction, remote.ice.password, false);
                    co_await b.send_to(pace::as_bytes(ack), a.local_endpoint());
                    const auto selected = co_await std::move(pending);
                    require(selected.checks_sent == 3 && !selected.retransmissions, "no retry timeout");
                }
            );
        }
    );
}

TEST_CASE("P2P consent accepts outstanding transactions once and cannot be revived after expiration")
{
    const auto start = pace::deadline::clock::now();
    detail::consent state(start);
    CHECK(state.wake().time() >= start + 4s);
    CHECK(state.wake().time() <= start + 6s);
    CHECK(state.issue(start + 3999ms).empty());
    auto first = state.issue(start + 6s);
    auto second = state.issue(start + 12s);
    REQUIRE(first.size() == 12);
    REQUIRE(second.size() == 12);
    CHECK(first != second);
    CHECK_FALSE(state.confirm("unknown12345", start + 13s, true));
    CHECK(state.confirm(first, start + 14s, false));
    CHECK_FALSE(state.confirm(first, start + 20s, true));
    CHECK(state.valid(start + 43s));
    CHECK_FALSE(state.confirm(second, start + 43s, false));
    auto last = state.issue(start + 43s);
    CHECK_FALSE(state.valid(start + 44s));
    CHECK_FALSE(state.confirm(last, start + 44s, false));
    CHECK(state.issue(start + 45s).empty());
    detail::consent revoked(start);
    const auto tx = revoked.issue(start + 6s);
    CHECK(revoked.confirm(tx, start + 7s, true));
    CHECK_FALSE(revoked.valid(start + 7s));
}

TEST_CASE("P2P managed UDP preserves message boundaries, drops foreign datagrams and stops on close")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0}), foreign(io, {"127.0.0.1", 0});
            const auto local = co_await gather(a);
            const auto remote = co_await gather(b);
            const auto dest = b.local_endpoint();
            remote_candidates trickle(remote.ice);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto opening = group.spawn(open_udp(std::move(a), local, trickle, ice_role::controlling, 2s));
                    require(trickle.add(remote.candidates.front()), "trickled peer");
                    auto right = co_await open_udp(std::move(b), remote, local, ice_role::controlled, 2s);
                    auto left = co_await std::move(opening);
                    require(left.writable() && right.writable() && trickle.complete(), "sessions ready");
                    co_await pace::with_task_group(
                        [&](pace::task_group& pumps) -> pace::task<void>
                        {
                            auto sender = pumps.spawn(left.run());
                            auto receiver = pumps.spawn(right.run());
                            co_await foreign.send_to(pace::as_bytes("wrong peer"), dest);
                            co_await left.send({});
                            co_await left.send(pace::as_bytes("hello"));
                            auto first = co_await pace::with_deadline(pace::deadline::after(1s), right.receive());
                            require(first && first->empty(), "empty datagram");
                            auto second = co_await pace::with_deadline(pace::deadline::after(1s), right.receive());
                            require(second && pace::as_string_view(*second) == "hello", "second datagram");
                            for (int i = 0; i < 33; ++i)
                            {
                                co_await left.send(pace::as_bytes("queued"));
                                if (i % 8 == 0)
                                {
                                    co_await io.sleep_for(1ms);
                                }
                            }
                            const auto limit = pace::deadline::after(1s);
                            while (!right.stats().dropped_datagrams && !limit.expired())
                            {
                                co_await io.sleep_for(1ms);
                            }
                            require(right.stats().dropped_datagrams == 1, "bounded inbox drops excess datagram");
                            auto waiting = pumps.spawn(left.receive());
                            co_await io.sleep_for(5ms);
                            left.close();
                            right.close();
                            require(!(co_await std::move(waiting)), "close signals EOF");
                            for (int i = 0; i < 32; ++i)
                            {
                                auto queued = co_await right.receive();
                                require(queued && pace::as_string_view(*queued) == "queued", "drain on close");
                            }
                            require(!(co_await right.receive()), "queue drained");
                            co_await std::move(sender);
                            co_await std::move(receiver);
                        }
                    );
                    require(!left.writable() && !right.writable(), "closed sessions");
                }
            );
        }
    );
}

TEST_CASE("P2P TCP active and passive peers return unframed streams after mutual checks")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto a = make_credentials(), b = make_credentials();
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto pending = group.spawn(dial_tcp(listener.local_endpoint(), a, b, 2s));
                    auto passive = co_await accept_tcp(listener, b, a, 2s);
                    co_await passive.write_all(pace::as_bytes("first"));
                    auto active = co_await std::move(pending);
                    auto data = co_await active.read_exact(5);
                    require(pace::as_string_view(data) == "first", "application bytes after nomination");
                    co_await active.write_all(pace::as_bytes("reply"));
                    data = co_await passive.read_exact(5);
                    require(pace::as_string_view(data) == "reply", "reverse stream");
                }
            );
        }
    );
}

TEST_CASE("P2P TCP rejects an invalid check and bounds the passive handshake")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"::1", 0});
            const auto a = make_credentials(), b = make_credentials();
            for (bool silent : {false, true})
            {
                pace::tcp::stream raw(io);
                co_await raw.connect(listener.local_endpoint());
                if (!silent)
                {
                    auto packet = detail::probe(
                        detail::random_id(12),
                        a,
                        make_credentials(),
                        ice_role::controlling,
                        detail::random_id(8),
                        false
                    );
                    std::string frame(2, '\0');
                    frame[1] = static_cast<char>(packet.size());
                    frame += packet;
                    co_await raw.write_all(pace::as_bytes(frame));
                }
                try
                {
                    (void)co_await accept_tcp(listener, b, a, 150ms);
                    require(false, "accepted an unauthenticated peer");
                }
                catch (const std::system_error& e)
                {
                    require(e.code() == (silent ? std::errc::timed_out : std::errc::protocol_error), "handshake error");
                }
            }
        }
    );
}

TEST_CASE("P2P restart preserves a pending reader, rejects reused credentials and switches sockets")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            auto x = co_await gather(a);
            auto y = co_await gather(b);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto start = group.spawn(open_udp(std::move(a), x, y, ice_role::controlling, 2s));
                    auto right = co_await open_udp(std::move(b), y, x, ice_role::controlled, 2s);
                    auto left = co_await std::move(start);
                    co_await pace::with_task_group(
                        [&](pace::task_group& pumps) -> pace::task<void>
                        {
                            auto rx = pumps.spawn(left.run());
                            auto tx = pumps.spawn(right.run());
                            for (bool reuse : {true, false})
                            {
                                auto pending =
                                    pumps.spawn(pace::with_deadline(pace::deadline::after(2s), left.receive()));
                                socket c(io, {"127.0.0.1", 0}), d(io, {"127.0.0.1", 0});
                                auto u = co_await gather(c);
                                auto v = co_await gather(d);
                                if (reuse)
                                {
                                    u.ice.password = x.ice.password;
                                }
                                auto opening = pumps.spawn(open_udp(std::move(c), u, v, ice_role::controlling, 2s));
                                auto replacement = co_await open_udp(std::move(d), v, u, ice_role::controlled, 2s);
                                try
                                {
                                    co_await left.restart(co_await std::move(opening));
                                    require(!reuse, "partial credential rotation accepted");
                                    co_await right.restart(std::move(replacement));
                                    require(
                                        left.matches_generation(u.ice, v.ice)
                                            && left.pair().remote.port == v.candidates[0].port,
                                        "new generation"
                                    );
                                }
                                catch (const std::invalid_argument&)
                                {
                                    require(
                                        reuse && left.matches_generation(x.ice, y.ice),
                                        "old generation still usable"
                                    );
                                }
                                co_await right.send(pace::as_bytes("still open"));
                                auto data = co_await std::move(pending);
                                require(data && pace::as_string_view(*data) == "still open", "pending reader survives");
                            }
                            co_await left.shutdown();
                            co_await right.shutdown();
                            co_await std::move(rx);
                            co_await std::move(tx);
                        }
                    );
                }
            );
        }
    );
}

TEST_CASE("TURN indications require the allocation server, exact framing and a permitted IP")
{
    namespace wire = pace::p2p::stun_wire;
    pace::p2p::detail::turn_path path({{"127.0.0.1", 3478}, "test", "test"});
    pace::udp::endpoint peer{"192.0.2.5", 40000};
    auto packet = path.wrap(peer, "hi");
    CHECK(wire::get(packet, 0) == 0x16);
    packet[1] = 0x17;
    auto sender = path.server;
    std::string_view body = packet;
    CHECK_FALSE(path.unwrap(sender, body));
    path.peers.push_back(peer);
    sender.port = 3456;
    CHECK_FALSE(path.unwrap(sender, body));
    sender = path.server;
    body.remove_suffix(1);
    CHECK_FALSE(path.unwrap(sender, body));
    body = packet;
    REQUIRE(path.unwrap(sender, body));
    CHECK(body == "hi");
    CHECK(sender.address == peer.address);
    CHECK(sender.port == peer.port);
    CHECK_THROWS_AS((void)path.wrap(peer, std::string(65500, 'a')), std::length_error);
}

TEST_CASE("TURN allocation ignores unsigned and forged replies, retries a stale nonce and sends lifetime zero")
{
    namespace wire = pace::p2p::stun_wire;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket server(io, {"127.0.0.1", 0}), client(io, {"127.0.0.1", 0});
            turn_server config{server.local_endpoint(), "alice", "pass"};
            const auto key = pace::crypto::legacy::md5(pace::as_bytes("alice:lab:pass"));
            co_await pace::with_task_group(
                [&](pace::task_group& tasks) -> pace::task<void>
                {
                    auto start = tasks.spawn(allocate_turn(std::move(client), config, 2s));
                    std::array<std::byte, 2048> buffer;
                    for (int stage = 0; stage < 3; ++stage)
                    {
                        auto msg = co_await pace::with_deadline(pace::deadline::after(1s), server.receive_from(buffer));
                        auto req = pace::as_string_view(std::span(buffer).first(msg.size));
                        require(wire::get(req, 0) == 3, "allocate request");
                        require(
                            !stage || req.find(stage == 1 ? "first" : "second") != std::string_view::npos,
                            "nonce changed"
                        );
                        auto reply = wire::header(stage == 2 ? 0x103 : 0x113, req.substr(8, 12));
                        if (stage == 2)
                        {
                            std::string ttl;
                            wire::put(ttl, 600, 4);
                            wire::attribute(reply, 0xd, ttl);
                            wire::attribute(reply, 0x16, wire::xor_address({"192.0.2.7", 4567}, reply));
                            auto bad = reply;
                            bad.back() ^= 1; // A different relayed IP must never be accepted.
                            wire::length(bad, 0);
                            co_await server.send_to(pace::as_bytes(bad), msg.sender);
                            wire::finish(bad, "wrong");
                            co_await server.send_to(pace::as_bytes(bad), msg.sender);
                            co_await io.sleep_for(5ms);
                            wire::finish(reply, pace::as_string_view(key));
                        }
                        else
                        {
                            std::string error;
                            wire::put(error, stage ? 0x426 : 0x401, 4);
                            wire::attribute(reply, 9, error);
                            wire::attribute(reply, 0x14, "lab");
                            wire::attribute(reply, 0x15, stage ? "second" : "first");
                            if (stage)
                            {
                                wire::finish(reply, pace::as_string_view(key));
                            }
                            else
                            {
                                wire::length(reply, 0);
                            }
                        }
                        co_await server.send_to(pace::as_bytes(reply), msg.sender);
                    }
                    auto allocation = co_await std::move(start);
                    const auto& c = allocation.local().candidates.at(0);
                    require(c.type == "relay" && c.address == "192.0.2.7" && c.port == 4567, "only relay address");
                    require(c.priority == 0x00ffffffu, "relay defaults to lowest preference");
                    allocation.prefer_for_restart();
                    allocation.prefer_for_restart();
                    require(c.priority == 0x69ffffffu && c.type == "relay", "explicit restart preference");
                    co_await allocation.release();
                    CHECK_THROWS_AS(allocation.prefer_for_restart(), std::logic_error);
                    auto msg = co_await pace::with_deadline(pace::deadline::after(1s), server.receive_from(buffer));
                    auto req = pace::as_string_view(std::span(buffer).first(msg.size));
                    require(
                        wire::get(req, 0) == 4 && wire::get(req, 20) == 0xd && wire::get(req, 24, 4) == 0,
                        "explicit release"
                    );
                }
            );
        }
    );
}

// A local TURN server that answers a peer's ICE checks through indications.
// The direct peer is deliberately silent in the fallback cases.
struct relay_fixture
{
    socket server{pace::this_context(), {"127.0.0.1", 0}};
    socket mapped{pace::this_context(), {"127.0.0.1", 0}};
    ice_role role;
    bool transferred = false, deleted = false, permission = false, silent = false;

    explicit relay_fixture(ice_role role)
        : role(role)
    {
    }

    pace::task<void> serve(const description& local, const description& peer)
    {
        namespace wire = pace::p2p::stun_wire;
        namespace protocol = pace::p2p::detail;
        const auto key = pace::crypto::legacy::md5(pace::as_bytes("alice:lab:pass"));
        bool challenged = false;
        std::array<std::byte, 2048> data;
        const auto tie = protocol::random_id(8);
        const auto& target = peer.candidates.front();
        protocol::turn_path path({server.local_endpoint(), "alice", "pass"});
        while (!deleted)
        {
            const auto msg = co_await pace::with_deadline(pace::deadline::after(3s), server.receive_from(data));
            const auto req = pace::as_string_view(std::span(data).first(msg.size));
            const auto method = wire::get(req, 0);
            if (method == 4)
            {
                require(wire::get(req, 20) == 0xd && wire::get(req, 24, 4) == 0, "delete unused relay");
                deleted = true;
                co_return;
            }
            if (method == 0x16)
            {
                require(permission, "relay permission first");
                require(wire::get(req, 20) == 0x12 && wire::get(req, 32) == 0x13, "send indication");
                const auto inner = req.substr(36, wire::get(req, 34));
                if (inner == "relayed")
                {
                    transferred = true;
                    continue;
                }
                const auto check = protocol::authenticate(inner, peer.ice.password);
                if (!check || !check->role)
                {
                    continue;
                }
                require(check->role == role, "one local ICE role");
                auto reply = protocol::reply(mapped.local_endpoint(), check->transaction, peer.ice.password, false);
                const auto controlling = role == ice_role::controlled;
                auto inbound = protocol::probe(
                    protocol::random_id(12),
                    peer.ice,
                    local.ice,
                    controlling ? ice_role::controlling : ice_role::controlled,
                    tie,
                    controlling
                );
                for (const auto* packet : {&reply, &inbound})
                {
                    auto indication = path.wrap({target.address, target.port}, *packet);
                    indication[1] = 0x17;
                    co_await server.send_to(pace::as_bytes(indication), msg.sender);
                }
                continue;
            }
            require(method == 3 || method == 8, "allocation or permission");
            auto response = wire::header(challenged ? method | 0x100 : 0x113, req.substr(8, 12));
            if (!challenged)
            {
                std::string error;
                wire::put(error, 0x401, 4);
                wire::attribute(response, 9, error);
                wire::attribute(response, 0x14, "lab");
                wire::attribute(response, 0x15, "nonce");
                wire::length(response, 0);
                challenged = true;
            }
            else
            {
                if (method == 3)
                {
                    std::string ttl;
                    wire::put(ttl, 600, 4);
                    wire::attribute(response, 0xd, ttl);
                    wire::attribute(response, 0x16, wire::xor_address(mapped.local_endpoint(), response));
                }
                else
                {
                    permission = true;
                    if (silent)
                    {
                        continue;
                    }
                }
                wire::finish(response, pace::as_string_view(key));
            }
            co_await server.send_to(pace::as_bytes(response), msg.sender);
        }
    }
};

enum class attempt
{
    direct,
    lost_first_check,
    conflict,
    fallback,
    invalid,
    timeout,
    cancel,
    cancel_session,
    reject_restart
};

pace::task<void> check_automatic(ice_role role, attempt mode)
{
    auto& io = pace::this_context();
    relay_fixture relay(role);
    const bool fallback =
        mode == attempt::fallback || mode == attempt::cancel_session || mode == attempt::reject_restart;
    socket direct(io, {"127.0.0.1", 0}), reserved(io, {"127.0.0.1", 0}), peer(io, {"127.0.0.1", 0});
    auto local = co_await gather(direct);
    auto remote = co_await gather(peer);
    turn_server config{relay.server.local_endpoint(), "alice", "pass"};
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto server = group.spawn(relay.serve(local, remote));
            auto backup = co_await allocate_turn(std::move(reserved), config);
            auto combined = with_relay(local, backup);
            require(combined.candidates.size() == 2 && combined.ice.ufrag == local.ice.ufrag, "one ICE generation");
            CHECK_THROWS_AS((void)with_relay(combined, backup), std::invalid_argument);
            if (mode == attempt::invalid)
            {
                ++combined.candidates.back().port;
                CHECK_THROWS_AS(
                    (void)co_await open_ice(std::move(direct), combined, std::move(backup), remote, role),
                    std::invalid_argument
                );
                co_return;
            }
            ice_options options{.relay_delay = 125ms, .timeout = 1800ms};
            if (mode == attempt::lost_first_check)
            {
                options.relay_delay = 350ms;
            }
            if (mode == attempt::timeout || mode == attempt::cancel)
            {
                relay.silent = true;
                options.relay_delay = 10ms;
                options.timeout = mode == attempt::timeout ? 80ms : 1500ms;
                pace::cancellation_source cancel;
                if (mode == attempt::cancel)
                {
                    (void)group.spawn(
                        [cancel, &io]() -> pace::task<void>
                        {
                            co_await io.sleep_for(40ms);
                            cancel.request_cancellation();
                        }
                    );
                }
                try
                {
                    (void)co_await pace::with_cancellation(
                        cancel.token(),
                        open_ice(std::move(direct), combined, std::move(backup), remote, role, options)
                    );
                    require(false, "silent peer selected");
                }
                catch (const std::system_error& e)
                {
                    const auto expected =
                        mode == attempt::timeout ? std::errc::timed_out : std::errc::operation_canceled;
                    require(e.code() == expected && relay.permission, "both checks stopped");
                }
                co_return;
            }
            const auto start = std::chrono::steady_clock::now();
            auto selected =
                group.spawn(open_ice(std::move(direct), combined, std::move(backup), remote, role, options));
            if (!fallback)
            {
                if (mode == attempt::lost_first_check)
                {
                    // Simulate a NAT discarding the probe that preceded the peer's first outbound packet.
                    std::array<std::byte, 2048> buffer{};
                    (void)co_await pace::with_deadline(pace::deadline::after(1s), peer.receive_from(buffer));
                }
                const auto other = mode == attempt::conflict
                                       ? role
                                       : (role == ice_role::controlled ? ice_role::controlling : ice_role::controlled);
                auto answer = co_await open_udp(std::move(peer), remote, combined, other, 1500ms);
                require(answer.pair().remote.type == "host", "peer picked direct");
            }
            auto session = co_await std::move(selected);
            require(session.matches_generation(local.ice, remote.ice), "direct credentials retained");
            require(session.pair().local.type == (fallback ? "relay" : "host"), "selected route");
            if (fallback)
            {
                require(std::chrono::steady_clock::now() - start >= options.relay_delay, "direct first");
                co_await session.send(pace::as_bytes("relayed"));
            }
            if (mode == attempt::cancel_session)
            {
                try
                {
                    co_await pace::with_deadline(pace::deadline::after(40ms), session.run());
                    require(false, "session should have timed out");
                }
                catch (const std::system_error& error)
                {
                    require(error.code() == std::errc::timed_out && !session.writable(), "session cancellation");
                }
            }
            else if (mode == attempt::reject_restart)
            {
                socket x(io, {"127.0.0.1", 0}), y(io, {"127.0.0.1", 0});
                auto a = co_await gather(x);
                auto b = co_await gather(y);
                a.ice.password = local.ice.password;
                auto start_old = group.spawn(open_udp(std::move(x), a, b, role, 1500ms));
                auto other = co_await open_udp(std::move(y), b, a, ice_role::controlled, 1500ms);
                auto old = co_await std::move(start_old);
                CHECK_THROWS_AS(co_await old.restart(std::move(session)), std::invalid_argument);
                require(old.writable() && old.matches_generation(a.ice, b.ice), "previous session still active");
                co_await old.shutdown();
                co_await other.shutdown();
            }
            else
            {
                co_await session.shutdown();
            }
            co_await std::move(server);
        }
    );
    require(relay.deleted && relay.transferred == fallback, "allocation lifecycle");
}

TEST_CASE("automatic ICE prefers direct and releases TURN on selection or invalid signaling")
{
    pace::run(check_automatic(ice_role::controlling, attempt::direct));
    pace::run(check_automatic(ice_role::controlled, attempt::direct));
    pace::run(check_automatic(ice_role::controlling, attempt::invalid));
}

TEST_CASE("automatic ICE shares its role across sockets and releases the allocation after timeout or cancellation")
{
    pace::run(check_automatic(ice_role::controlling, attempt::conflict));
    pace::run(check_automatic(ice_role::controlled, attempt::conflict));
    pace::run(check_automatic(ice_role::controlling, attempt::timeout));
    pace::run(check_automatic(ice_role::controlled, attempt::cancel));
}

TEST_CASE("automatic ICE keeps the direct route when the first probe precedes the NAT mapping")
{
    pace::run(check_automatic(ice_role::controlling, attempt::lost_first_check));
}

TEST_CASE("automatic ICE falls back to the allocated relay under both nomination roles")
{
    pace::run(check_automatic(ice_role::controlling, attempt::fallback));
    pace::run(check_automatic(ice_role::controlled, attempt::fallback));
}

TEST_CASE("TURN releases a nominated allocation after session cancellation or rejected restart")
{
    SUBCASE("session cancellation")
    {
        pace::run(check_automatic(ice_role::controlled, attempt::cancel_session));
    }
    SUBCASE("reused ICE credentials")
    {
        pace::run(check_automatic(ice_role::controlling, attempt::reject_restart));
    }
}

TEST_CASE("TURN allocation observes the total deadline on a silent server")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            socket server(io, {"127.0.0.1", 0}), client(io, {"127.0.0.1", 0});
            turn_server config{server.local_endpoint(), "alice", "pass"};
            try
            {
                (void)co_await allocate_turn(std::move(client), config, 25ms);
                require(false, "silent server accepted");
            }
            catch (const std::system_error& e)
            {
                require(e.code() == std::errc::timed_out, "TURN timeout");
            }
        }
    );
}
} // namespace
