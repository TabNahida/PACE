#include <pace/crypto/certificates.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/webrtc.hpp>
#include "crypto/hex.hpp"
#include "dns/wire.hpp"
#include "p2p/stun.hpp"
#include "support/pace_test.hpp"
#include "tls/wire.hpp"
#include "webrtc/dtls.hpp"

#include <array>
#include <chrono>
#include <fstream>
#include <iterator>

namespace
{
using namespace pace::webrtc;
using namespace std::chrono_literals;
using pace::test::require;

std::string description(std::string setup = "actpass")
{
    return "v=0\r\no=- 12 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\n"
           "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\n"
           "a=ice-ufrag:abcd\r\na=ice-pwd:1234567890123456789012\r\na=ice-options:trickle\r\n"
           "a=fingerprint:sha-256 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
           "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
           "a=setup:"
           + setup + "\r\na=mid:0\r\na=sctp-port:5000\r\na=max-message-size:262144\r\n";
}

TEST_CASE("WebRTC multicast DNS accepts exact A and AAAA answers and rejects malformed or ambiguous replies")
{
    namespace wire = pace::dns::wire;
    using pace::dns::record_type;
    using namespace std::string_literals;
    const auto q = wire::encode("peer.local", record_type::a, false, false);
    const auto v6 = wire::encode("peer.local", record_type::aaaa, false, false);
    const auto header = "\x00\x00\x84\x00\x00\x00\x00\x01\x00\x00\x00\x00"s;
    const auto name = "\x04PEER\x05local\x00"s;
    const auto a = "\x00\x01\x80\x01\x00\x00\x00\x78\x00\x04\xc0\x00\x02\x01"s;
    const auto aaaa = "\x00\x1c\x00\x01\x00\x00\x00\x78\x00\x10"s
                      + "\x20\x01\x0d\xb8\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01"s;
    auto packet = header + name + a;
    CHECK(wire::mdns_address(packet, q) == "192.0.2.1");
    CHECK(wire::mdns_address(header + name + aaaa, v6) == "2001:db8::1");
    CHECK_FALSE(wire::mdns_address(packet, v6));
    CHECK_FALSE(wire::mdns_address(header + name + aaaa, q));
    CHECK_FALSE(wire::decode_reply(packet, q, false, false));
    for (std::size_t i = 0; i < packet.size(); ++i)
    {
        CHECK_FALSE(wire::mdns_address(std::string_view(packet).substr(0, i), q));
    }
    auto compressed = header + q.packet.substr(12) + "\xc0\x0c"s + a;
    compressed[5] = 1;
    CHECK(wire::mdns_address(compressed, q) == "192.0.2.1");
    CHECK_FALSE(wire::mdns_address(header + "\xc0\x0c"s + a, q));
    packet[13] = 'x';
    CHECK_FALSE(wire::mdns_address(packet, q));
    packet = header + name + a;
    packet[header.size() + name.size() + 7] = 0;
    CHECK_FALSE(wire::mdns_address(packet, q));
    packet = header + name + a + name + a;
    packet[7] = 2;
    packet.back() = 2;
    CHECK_FALSE(wire::mdns_address(packet, q));
}

TEST_CASE("WebRTC limits mDNS lookups to single-label host candidates on explicit interfaces")
{
    remote_session remote;
    REQUIRE(remote.add_candidate("candidate:1 1 UDP 123 Peer.LOCAL 5555 typ host"));
    CHECK(remote.candidates().front().address == "peer.local");
    CHECK_THROWS_AS(remote.add_candidate("candidate:1 1 UDP 123 x.y.local 5555 typ host"), std::invalid_argument);
    CHECK_THROWS_AS(remote.add_candidate("candidate:1 1 UDP 123 x.local 5555 typ srflx"), std::invalid_argument);
    pace::run(
        [&](pace::io_context&) -> pace::task<void>
        {
            auto item = remote.candidates().front();
            try
            {
                (void)co_await resolve_mdns(item, {"0.0.0.0", 0});
                require(false, "wildcard mDNS interface accepted");
            }
            catch (const std::invalid_argument&)
            {
            }
            item.address = "example.org";
            try
            {
                (void)co_await resolve_mdns(item, {"127.0.0.1", 0});
                require(false, "non-local name queried");
            }
            catch (const std::invalid_argument&)
            {
            }
        }
    );
}

std::vector<std::byte> fragment(std::span<const std::byte> body, std::size_t offset, std::size_t size)
{
    using namespace pace::tls::wire;
    auto packet = pace::test::hex("16feff0000000000000000");
    integer(packet, 2, size + 12);
    integer(packet, 1, 1);
    integer(packet, 3, body.size());
    integer(packet, 2, 0);
    integer(packet, 3, offset);
    vector(packet, 3, body.subspan(offset, size));
    return packet;
}

std::vector<std::byte> hello_body()
{
    auto body = pace::test::hex("fefd");
    body.resize(34);
    const auto fields = pace::test::hex("00000004c02bc02f0100000400170000");
    body.insert(body.end(), fields.begin(), fields.end());
    return body;
}

TEST_CASE("DTLS first flight reassembles out-of-order, overlapping and coalesced fragments")
{
    const auto body = hello_body();
    auto first = fragment(body, 0, 30);
    auto last = fragment(body, 28, body.size() - 28);
    detail::hello_assembler assembler;
    CHECK_FALSE(assembler.push(last));
    CHECK_FALSE(assembler.push(last));
    const auto hello = assembler.push(first);
    REQUIRE(hello);
    CHECK(hello->fragments == 3);
    CHECK(hello->cipher_suites == std::vector<std::uint16_t>{0xc02b, 0xc02f});
    CHECK(hello->extensions == std::vector<std::uint16_t>{23});
    first.insert(first.end(), last.begin(), last.end());
    CHECK(detail::hello_assembler{}.push(first).has_value());
}

TEST_CASE("DTLS first flight bounds input and rejects conflicting fragments")
{
    auto body = hello_body();
    const auto packet = fragment(body, 0, body.size());
    for (std::size_t i = 1; i < packet.size(); ++i)
    {
        CHECK_THROWS_AS((void)detail::hello_assembler{}.push(std::span(packet).first(i)), std::system_error);
    }
    for (const auto index : {0, 1, 4, 13, 14, 18, 19, 22, 25})
    {
        auto invalid = packet;
        invalid[index] ^= std::byte{0x40};
        CHECK_THROWS_AS((void)detail::hello_assembler{}.push(invalid), std::system_error);
    }
    detail::hello_assembler assembler;
    const auto prefix = fragment(body, 0, 30);
    CHECK_FALSE(assembler.push(prefix));
    body[28] ^= std::byte{1};
    CHECK_THROWS_AS((void)assembler.push(fragment(body, 28, body.size() - 28)), std::system_error);
    detail::hello_assembler bounded;
    for (int i = 0; i < 256; ++i)
    {
        REQUIRE_FALSE(bounded.push(prefix));
    }
    CHECK_THROWS_AS((void)bounded.push(prefix), std::system_error);
}

TEST_CASE("WebRTC verifies the SHA-256 SDP fingerprint against the DER leaf")
{
    std::ifstream input(pace::test::certificates() / "localhost-chain.pem");
    const auto chain = pace::crypto::certificates_from_pem(std::string(std::istreambuf_iterator<char>(input), {}));
    REQUIRE(chain.size() >= 2);
    data_description data;
    data.fingerprint =
        "c3:68:4A:2F:2B:70:36:53:8C:59:84:64:18:52:CB:BA:CD:67:92:3D:0C:ED:6D:36:E1:CB:36:0B:19:35:D2:DD";
    CHECK(matches_fingerprint(data, chain.front()));
    CHECK_FALSE(matches_fingerprint(data, chain.back()));
    data.fingerprint[1] = '4';
    CHECK_FALSE(matches_fingerprint(data, chain.front()));
    CHECK_THROWS_AS((void)certificate_fingerprint({}), std::invalid_argument);
}

TEST_CASE("WebRTC one data media section and trickle in either order")
{
    remote_session remote;
    const std::string line = "candidate:1 1 udp 2122260223 127.0.0.1 4567 typ host generation 0 ufrag abcd";
    CHECK(remote.add_candidate(line));
    CHECK_FALSE(remote.add_candidate("a=" + line));
    CHECK(remote.add_candidate(""));
    remote.set_description(description() + "a=" + line + "\r\n");
    REQUIRE(remote.description());
    CHECK(remote.description()->sctp_port == 5000);
    CHECK(remote.description()->max_message_size == 262144);
    CHECK(remote.description()->ice.ufrag == "abcd");
    CHECK(remote.complete());
    CHECK(remote.candidates().size() == 1);
    CHECK_THROWS_AS(remote.add_candidate("candidate:2 1 UDP 1234 ::1 4568 typ host"), std::invalid_argument);
    remote.close();
    CHECK_FALSE(remote.description());
    CHECK(remote.candidates().empty());
    CHECK_THROWS_AS(remote.add_candidate(line), std::logic_error);
    CHECK_THROWS_AS(remote.set_description(description()), std::logic_error);

    remote_session answer;
    answer.set_description(description("active"));
    CHECK(answer.add_candidate("candidate:1 1 UDP 1234 ::1 4568 typ host"));
    CHECK(answer.add_candidate("candidate:2 1 udp 123 host.local 5678 typ host"));
    CHECK_FALSE(answer.add_candidate("candidate:3 1 tcp 123 ::1 9 typ host tcptype active"));
    CHECK_THROWS_AS(answer.add_candidate("candidate:2 1 udp 123 localhost 5678 typ host"), std::invalid_argument);
    CHECK_THROWS_AS(
        answer.add_candidate("candidate:2 1 udp 123 127.0.0.1 5678 typ host ufrag stale"),
        std::invalid_argument
    );
    CHECK(answer.add_candidate("a=end-of-candidates"));
}

TEST_CASE("WebRTC host description round-trips IPv6 and rejects line injection")
{
    remote_session origin;
    origin.set_description(description());
    auto local = *origin.description();
    local.ice = make_credentials();
    remote_session parsed;
    parsed.set_description(format_description(local, {"::1", 9000}));
    REQUIRE(parsed.candidates().size() == 1);
    CHECK(parsed.candidates()[0].address == "::1");
    CHECK(parsed.description()->ice.password == local.ice.password);
    CHECK_THROWS_AS((void)format_description(local, {"0.0.0.0", 9000}), std::invalid_argument);
    local.mid += "\r\na=mid:injected";
    CHECK_THROWS_AS((void)format_description(local, {"127.0.0.1", 9000}), std::invalid_argument);
}

TEST_CASE("WebRTC candidate exchange preserves the gathered ICE generation and mapped endpoint")
{
    remote_session local, remote;
    CHECK_THROWS_AS((void)remote.peer(), std::logic_error);
    local.set_description(description());
    pace::p2p::description gathered{
        make_credentials(),
        {{"1", "10.0.0.1", "host", {}, 2130706431, 4000}, {"2", "192.0.2.2", "srflx", {}, 1694498815, 5000}}
    };
    auto sdp = format_gathered(*local.description(), gathered);
    CHECK(sdp.find("typ srflx raddr 10.0.0.1 rport 4000") != std::string::npos);
    remote.set_description(sdp);
    auto peer = remote.peer();
    CHECK(remote.complete());
    CHECK(peer.ice.password == gathered.ice.password);
    CHECK(peer.ice.ufrag == gathered.ice.ufrag);
    CHECK(peer.candidates == gathered.candidates);
}

TEST_CASE("WebRTC trickles a host after signaling fresh credentials and rejects a stale generation")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            remote_session origin, peer;
            origin.set_description(description());
            auto data = *origin.description();
            data.ice = make_credentials();
            peer.set_description(format_trickle(data));
            require(peer.description()->trickle && !peer.complete() && peer.candidates().empty(), "early SDP");
            pace::udp::socket socket(io, {"127.0.0.1", 0});
            auto gathered = co_await gather(socket, {}, 1s, data.ice);
            const auto line = format_candidate(gathered, 0);
            require(peer.add_candidate(line) && !peer.add_candidate(line), "single trickle event");
            require(peer.candidates().front().ufrag == data.ice.ufrag, "early ICE credentials preserved");
            require(peer.add_candidate("") && peer.complete(), "end of candidates");
            gathered.candidates.front().ufrag = "oldgen";
            CHECK_THROWS_AS((void)format_candidate(gathered, 0), std::invalid_argument);
            CHECK_THROWS_AS((void)format_candidate(gathered, 1), std::invalid_argument);
        }
    );
}

TEST_CASE("WebRTC rejects invalid SDP atomically and bounds candidates")
{
    remote_session session;
    CHECK_THROWS_AS(session.set_description(description("invalid")), std::invalid_argument);
    CHECK_THROWS_AS(
        session.set_description(description() + "m=audio 9 UDP/TLS/RTP/SAVPF 111\n"),
        std::invalid_argument
    );
    CHECK_THROWS_AS(session.set_description(description() + "a=sctp-port:1\n"), std::invalid_argument);
    CHECK_THROWS_AS(
        session.set_description(description() + "a=candidate:1 1 UDP 1 ::1 0 typ host\n"),
        std::invalid_argument
    );
    CHECK_FALSE(session.description());
    for (int i = 0; i < 64; ++i)
    {
        REQUIRE(session.add_candidate("candidate:1 1 udp 123 ::1 " + std::to_string(10000 + i) + " typ host"));
    }
    CHECK_THROWS_AS(session.add_candidate("candidate:1 1 udp 123 ::1 8888 typ host"), std::invalid_argument);
    session.set_description(description("passive"));
    CHECK(session.candidates().size() == 64);
}

TEST_CASE("ICE Binding request matches RFC 5769 section 2.1")
{
    auto bytes = pace::test::hex(
        "000100582112a442b7e7a701bc34d686fa87dfae802200105354554e207465737420636c69656e74"
        "002400046e0001ff80290008932ff9b151263b36000600096576746a3a68367659202020"
        "000800149aeaa70cbfd8cb56781ef2b5b2d3f249c1b571a280280004e57a3bcf"
    );
    const auto packet = pace::as_string_view(bytes);
    const auto password = "VOkJxbRl1RmTxUk/WvJxBt";
    const auto request = pace::p2p::detail::authenticate(packet, password);
    REQUIRE(request);
    CHECK(request->username == "evtj:h6vY");
    CHECK(request->role == ice_role::controlled);
    CHECK_FALSE(pace::p2p::detail::authenticate(packet, "incorrect"));
    for (std::size_t i = 0; i < packet.size(); ++i)
    {
        CHECK_FALSE(pace::p2p::detail::authenticate(packet.substr(0, i), password));
    }
    bytes.back() ^= std::byte{1};
    CHECK_FALSE(pace::p2p::detail::authenticate(packet, password));
}

TEST_CASE("PACE peers authenticate both directions over a single UDP pair")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            for (const auto* address : {"127.0.0.1", "::1"})
            {
                pace::udp::socket a(io, {address, 0}), b(io, {address, 0});
                const auto left = make_credentials(), right = make_credentials();
                const auto first = a.local_endpoint(), second = b.local_endpoint();
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        auto check = group.spawn(check_pair(a, second, left, right, ice_role::controlling));
                        auto other = co_await check_pair(b, first, right, left, ice_role::controlled);
                        auto result = co_await std::move(check);
                        require(result.port == first.port && result.address == first.address, "controller endpoint");
                        require(other.port == second.port && other.address == second.address, "controlled endpoint");
                    }
                );
            }
        }
    );
}

TEST_CASE("Cancelled ICE checks release the caller's socket")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            pace::cancellation_source stop;
            auto cancel = io.call_after(10ms, [&] { (void)stop.request_cancellation(); });
            bool cancelled = false;
            try
            {
                (void)co_await pace::with_cancellation(
                    stop.token(),
                    check_pair(a, b.local_endpoint(), make_credentials(), make_credentials(), ice_role::controlling)
                );
            }
            catch (const std::system_error& error)
            {
                cancelled = error.code() == std::errc::operation_canceled;
            }
            require(cancelled, "check did not propagate cancellation");
            co_await b.send_to(pace::as_bytes("ok"), a.local_endpoint());
            std::array<std::byte, 2> buffer{};
            const auto reply = co_await pace::with_deadline(pace::deadline::after(1s), a.receive_from(buffer));
            require(reply.size == 2 && pace::as_string_view(buffer) == "ok", "socket reuse");
        }
    );
}

TEST_CASE("Unresponsive ICE peer respects the deadline")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::udp::socket a(io, {"127.0.0.1", 0}), b(io, {"127.0.0.1", 0});
            try
            {
                (void)co_await check_pair(
                    a,
                    b.local_endpoint(),
                    make_credentials(),
                    make_credentials(),
                    ice_role::controlling,
                    40ms
                );
            }
            catch (const std::system_error& error)
            {
                require(error.code() == std::errc::timed_out, "deadline error");
                co_return;
            }
            require(false, "inactive peer accepted");
        }
    );
}

TEST_CASE("WebRTC ICE restart stages a clean generation and preserves DTLS and SCTP identity")
{
    remote_session current;
    current.set_description(description());
    current.add_candidate("candidate:1 1 UDP 100 192.0.2.1 3456 typ host");
    current.add_candidate("");
    auto local = *current.description();
    local.session_id = 123;
    local.session_version = 2;
    local.ice = make_credentials();
    const auto valid = format_trickle(local);
    CHECK(valid.find("o=- 123 2 IN IP4") != std::string::npos);
    auto next = current.restart(valid);
    CHECK_FALSE(next.complete());
    CHECK(next.candidates().empty());
    CHECK_THROWS_AS(
        next.add_candidate("candidate:1 1 UDP 100 192.0.2.1 3456 typ host ufrag abcd"),
        std::invalid_argument
    );
    CHECK_THROWS_AS((void)current.restart(description()), std::invalid_argument);
    auto wrong = local;
    wrong.ice.password = current.description()->ice.password;
    CHECK_THROWS_AS((void)current.restart(format_trickle(wrong)), std::invalid_argument);
    wrong = local;
    wrong.fingerprint[0] = '1';
    CHECK_THROWS_AS((void)current.restart(format_trickle(wrong)), std::invalid_argument);
    CHECK(current.complete());
    CHECK(current.candidates().size() == 1);
    pace::p2p::description relay{local.ice, {{"r", "192.0.2.9", "relay", {}, 16777215, 49000}}};
    auto sdp = format_gathered(local, relay);
    CHECK(sdp.find("typ relay raddr 0.0.0.0 rport 0") != std::string::npos);
    auto forced = current.restart(sdp);
    REQUIRE(forced.candidates().size() == 1);
    CHECK(forced.candidates()[0].type == "relay");
}
} // namespace
