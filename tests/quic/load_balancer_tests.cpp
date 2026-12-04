#include <pace/quic/engine_impl.hpp>
#include <pace/quic/load_balancer.hpp>
#include <pace/runtime.hpp>
#include "crypto/hex.hpp"
#include "quic/native/wire.hpp"
#include "support/pace_test.hpp"

#include <charconv>
#include <set>

namespace
{
using buffer = std::vector<std::byte>;
using pace::quic::cid::lb_config;
using pace::quic::cid::quic_lb;

buffer hex(std::string_view text)
{
    buffer out;
    while (!text.empty())
    {
        if (text.size() < 2)
        {
            throw std::invalid_argument("incomplete hex octet");
        }
        unsigned value{};
        const auto parsed = std::from_chars(text.data(), text.data() + 2, value, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + 2)
        {
            throw std::invalid_argument("invalid hex octet");
        }
        out.push_back(static_cast<std::byte>(value));
        text.remove_prefix(2);
    }
    return out;
}

TEST_CASE("QUIC-LB matches the draft and QUICHE routing vectors in both directions")
{
    auto key = hex("8f95f09245765f80256934e50c66207f");
    auto check = [](const lb_config& cfg, const char* sid, const char* nonce, const char* wire)
    {
        auto id = hex(sid), cid = hex(wire);
        CHECK(cfg.encode(id, hex(nonce)) == cid);
        REQUIRE(cfg.decode(cid) == id);
    };
    // draft-ietf-quic-load-balancers-22 section 5.4.2.4 and Appendix B.
    check({0, 3, 4, hex("fdf726a9893ec05c0632d3956680baf0")}, "31441a", "9c69c275", "0767947d29be054a");
    check({0, 3, 4}, "c4605e", "4504cc4f", "07c4605e4504cc4f");
    // B.1 row 2 has an odd number of nonce nibbles. Exercise the octet-aligned
    // encoding and a separate, published QUICHE cleartext vector.
    check({1, 5, 5}, "350d28b420", "03487d970b", "2a350d28b42003487d970b");
    check({1, 8, 5}, "ed793a51d49b8f5f", "ee15da27c4", "2ded793a51d49b8f5fee15da27c4");
    check({0, 3, 4, key}, "ed793a", "ee080dbf", "0720b1d07b359d3c");
    check({1, 10, 5, key}, "ed793a51d49b8f5fab65", "ee080dbf48", "2fcc381bc74cb4fbad2823a3d1f8fed2");
    check({2, 8, 8, key}, "ed793a51d49b8f5f", "ee080dbf48c0d1e5", "504dd2d05a7b0de9b2b9907afb5ecf8cc3");
    // B.2 prints slot 3 beside a slot-0 CID. QUICHE's DecoderTestVectors uses slot 0.
    check({0, 9, 9, key}, "ed793a51d49b8f5fab", "ee080dbf48c0d1e55d", "125779c9cc86beb3a3a4a3ca96fce4bfe0cdbc");
    check({3, 9, 9, key}, "ed793a51d49b8f5fab", "ee080dbf48c0d1e55d", "725779c9cc86beb3a3a4a3ca96fce4bfe0cdbc");
}

TEST_CASE("QUIC-LB validates configuration and decodes bounded server-use suffixes")
{
    CHECK_THROWS_AS(lb_config(7, 1, 4), std::invalid_argument);
    CHECK_THROWS_AS(lb_config(0, 0, 4), std::invalid_argument);
    CHECK_THROWS_AS(lb_config(0, 1, 3), std::invalid_argument);
    CHECK_THROWS_AS(lb_config(0, 1, SIZE_MAX), std::invalid_argument);
    CHECK_THROWS_AS(lb_config(0, 1, 4, buffer(15)), std::invalid_argument);
    const buffer key(16, std::byte{123});
    for (std::size_t sid = 1; sid <= 15; ++sid)
    {
        for (std::size_t nonce = 4; sid + nonce <= 19; ++nonce)
        {
            lb_config cfg(6, sid, nonce, key, false);
            buffer server(sid, std::byte{42});
            auto cid = cfg.encode(server, buffer(nonce, std::byte{0xc6}));
            CHECK(cfg.decode(cid) == server);
            cid.resize(20, std::byte{0xad});
            CHECK(cfg.decode(cid) == server);
            cid.push_back(std::byte{0xff});
            CHECK_FALSE(cfg.decode(cid));
            cid.resize(cfg.cid_size() - 1);
            CHECK_FALSE(cfg.decode(cid));
        }
    }
    const lb_config cfg(0, 1, 4);
    auto cid = cfg.encode(pace::test::bytes_of(3), buffer(4));
    cid.push_back(std::byte{0x48});
    CHECK_FALSE(cfg.decode(cid));
    cid.front() = static_cast<std::byte>(std::to_integer<unsigned>(cid.front()) + 1);
    CHECK(cfg.decode(cid) == pace::test::bytes_of(3));
    cid.front() |= std::byte{0xe0};
    CHECK_FALSE(cfg.decode(cid));
    CHECK_FALSE(cfg.decode({}));
}

TEST_CASE("QUIC-LB shares nonce allocation and rotates issuers without changing old routing slots")
{
    lb_config first(0, 1, 4), next(5, 1, 4, buffer(16, std::byte{11}));
    const auto sid = pace::test::bytes_of(7);
    quic_lb issuer(first, sid), copy = issuer;
    std::set<buffer> seen;
    for (unsigned i = 0; i < 512; ++i)
    {
        auto cid = (i % 2 ? issuer : copy)();
        REQUIRE(first.decode(cid) == sid);
        REQUIRE(seen.insert(cid).second);
    }
    CHECK_THROWS_AS(copy.rotate(next, {}), std::invalid_argument);
    CHECK_THROWS_AS(copy.rotate(first, sid), std::invalid_argument);
    CHECK_THROWS_AS(copy.rotate({1, 1, 5}, sid), std::invalid_argument);
    auto before = copy();
    issuer.rotate(next, pace::test::bytes_of(9));
    CHECK_THROWS_AS(copy.rotate({6, 1, 4, buffer(16, std::byte{11})}, pace::test::bytes_of(9)), std::invalid_argument);
    auto after = copy();
    CHECK(first.decode(before) == sid);
    CHECK(next.decode(after) == pace::test::bytes_of(9));
    CHECK_FALSE(next.decode(before));
    CHECK_FALSE(first.decode(after));
}

class observing_socket : public pace::udp::socket
{
public:
    using pace::udp::socket::socket;
    static inline std::set<buffer> sent_cids;

    auto send_to(std::span<const std::byte> data, pace::udp::endpoint to)
    {
        auto wire = std::span<const std::byte>(reinterpret_cast<const std::byte*>(data.data()), data.size());
        auto h = pace::quic::wire::inspect(wire, 12);
        if (!h.source.empty())
        {
            sent_cids.emplace(h.source.begin(), h.source.end());
        }
        return pace::udp::socket::send_to(data, std::move(to));
    }
};

struct routed : pace::quic::default_policies
{
    using connection_id = quic_lb;
    using packet_io = observing_socket;
};

TEST_CASE("native listener issues routable six-byte CIDs on Retry and handshake across a live rotation")
{
    namespace quic = pace::quic;
    pace::tls::config server, client;
    auto certs = pace::test::certificates();
    server.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    quic::transport_options transport;
    transport.require_retry(true);
    client.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    lb_config first(1, 1, 4, buffer(16, std::byte{37})), next(2, 1, 4, buffer(16, std::byte{89}));
    auto sid = pace::test::bytes_of(23);
    quic_lb issuer(first, sid);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            quic::basic_endpoint<routed> listener(io, {"127.0.0.1", 0}, server, issuer, transport);
            quic::connection original(io, client);
            observing_socket::sent_cids.clear();
            co_await original.connect(listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            REQUIRE(observing_socket::sent_cids.size() >= 2);
            for (const auto& cid : observing_socket::sent_cids)
            {
                CHECK(first.decode(cid) == sid);
            }

            issuer.rotate(next, sid);
            observing_socket::sent_cids.clear();
            quic::connection fresh(io, client);
            co_await fresh.connect(listener.local_endpoint(), "localhost");
            auto second = co_await listener.accept();
            REQUIRE_FALSE(observing_socket::sent_cids.empty());
            for (const auto& cid : observing_socket::sent_cids)
            {
                CHECK(next.decode(cid) == sid);
            }
            original.send_datagram(pace::as_bytes("old"));
            fresh.send_datagram(pace::as_bytes("new"));
            CHECK(std::ranges::equal(co_await peer.receive_datagram(), pace::as_bytes("old")));
            CHECK(std::ranges::equal(co_await second.receive_datagram(), pace::as_bytes("new")));
        }
    );
}
} // namespace
