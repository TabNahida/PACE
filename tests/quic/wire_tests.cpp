#include "crypto/hex.hpp"
#include "quic/native/wire.hpp"

#include <array>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest/doctest.h>

namespace
{
using namespace pace::quic::wire;

buffer seed(const std::string& name)
{
    std::ifstream file(std::string(PACE_TEST_ROOT) + "/fuzz/corpus/quic_wire/" + name, std::ios::binary);
    REQUIRE(file.good());
    return pace::test::owned(std::string(std::istreambuf_iterator<char>(file), {}));
}

TEST_CASE("native QUIC authenticates the RFC 9001 and RFC 9369 server Initial and Retry vectors")
{
    const auto original = pace::test::bytes_of(0x83, 0x94, 0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08);
    for (auto version : {v1, v2})
    {
        const std::string suffix = version == v1 ? "9001" : "9369";
        auto packet = seed("initial-" + suffix);
        const auto h = inspect(packet, 8);
        REQUIRE(h.type == kind::initial);
        REQUIRE(h.version == version);
        auto rx = protection::initial(version, original, true, pace::crypto::direction::decrypt);
        auto plain = rx.open(packet, h.number_offset, 0);
        REQUIRE(plain.has_value());
        CHECK(plain->number == 1);
        reader frames{plain->payload};
        CHECK(read_frame(frames, h.type).type == 2);
        CHECK(read_frame(frames, h.type).data.size() == 90);
        CHECK(frames.rest.empty());
        auto header = prefix(h.type, version, h.destination, h.source);
        header.front() = std::byte{plain->flags};
        vector(header, {});
        varint(header, 2 + plain->payload.size() + 16);
        integer(header, 2, 1);
        auto tx = protection::initial(version, original, true, pace::crypto::direction::encrypt);
        CHECK(tx.seal(header, plain->payload, 1) == packet);
        packet.back() ^= std::byte{1};
        CHECK_FALSE(rx.open(packet, h.number_offset, 0));
        auto retry = seed("retry-" + suffix);
        CHECK(valid_retry(version, original, retry));
        retry.back() ^= std::byte{1};
        CHECK_FALSE(valid_retry(version, original, retry));
    }
}

TEST_CASE("native QUIC rejects invalid ACK ranges, frame levels and transport parameters")
{
    auto input = seed("ack-ranges");
    reader r{input};
    auto f = read_frame(r, kind::application);
    REQUIRE(f.ranges.size() == 2);
    CHECK(f.ranges[1].first == 3);
    input.back() = std::byte{20};
    r = {input};
    CHECK_THROWS_AS(read_frame(r, kind::application), error);
    r = {input};
    CHECK_THROWS_AS(read_frame(r, kind::early), error);
    auto encoded = seed("parameters");
    CHECK(parameters::decode(encoded, false).max_data == 64);
    encoded.insert(encoded.end(), {std::byte{4}, std::byte{1}, std::byte{0}});
    CHECK_THROWS_AS(parameters::decode(encoded, false), error);
    CHECK(recover_number(256, 255, 1) == 255);
    CHECK(recover_number(255, 0, 1) == 256);
}

TEST_CASE("RFC 10069 separates path nonces and bounds transport parameters and frames")
{
    parameters tp;
    for (auto limit : {0U, 1U, UINT32_MAX})
    {
        tp.initial_max_path_id = limit;
        CHECK(parameters::decode(tp.encode(), true).initial_max_path_id == limit);
    }
    auto bad = pace::test::bytes_of(0x3e, 8);
    varint(bad, UINT64_C(1) << 32);
    CHECK_THROWS_AS(parameters::decode(bad, true), error);
    buffer secret(32, std::byte{42});
    auto header = pace::test::bytes_of(0x43, 0x42, 0, 0, 0, 0);
    auto payload = pace::test::bytes_of(1, 0, 0);
    protection tx(v1, pace::crypto::cipher::aes_128_gcm, pace::crypto::direction::encrypt, secret, secret);
    protection rx(v1, pace::crypto::cipher::aes_128_gcm, pace::crypto::direction::decrypt, secret, secret);
    auto primary = tx.seal(header, payload, 0);
    auto extra = tx.seal(header, payload, 0, 0x01020304);
    CHECK(primary != extra);
    CHECK_FALSE(rx.open(extra, 2, 0));
    REQUIRE(rx.open(extra, 2, 0, 0x01020304));
    const auto frame = pace::test::bytes_of(0x7e, 0x78, 2, 0, 0, 1, 42, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    reader r{frame};
    auto cid = read_frame(r, kind::application);
    CHECK(cid.type == path_new_cid);
    CHECK(cid.path_id == 2);
    CHECK(cid.id == 0);
    CHECK(r.rest.empty());
    r = {frame};
    CHECK_THROWS_AS(read_frame(r, kind::early), error);
    const auto nonminimal = pace::test::bytes_of(0x40, 0x3e, 0, 0, 0, 0, 0);
    r = {nonminimal};
    CHECK_THROWS_AS(read_frame(r, kind::application), error);
}

TEST_CASE("DATAGRAM lengths include framing and respect encryption levels")
{
    const auto encoded = pace::test::bytes_of(0x31, 0x40, 0x01, 42, 0x30, 9, 8);
    reader r{encoded};
    auto first = read_frame(r, kind::application);
    CHECK(first.value == 4);
    REQUIRE(first.data.size() == 1);
    CHECK(first.data.front() == std::byte{42});
    auto last = read_frame(r, kind::early);
    CHECK(last.value == 3);
    CHECK(last.data.size() == 2);
    CHECK(r.rest.empty());
    r = {encoded};
    CHECK_THROWS_AS(read_frame(r, kind::handshake), error);
    r = {bytes(encoded).first(3)};
    CHECK_THROWS_AS(read_frame(r, kind::application), error);
}

TEST_CASE("QUIC consumes a run of canonical PADDING without consuming the following frame")
{
    buffer payload(16384);
    payload.push_back(std::byte{1});
    payload.resize(payload.size() + 3);
    reader input{payload};
    REQUIRE(read_frame(input, kind::application).type == 0);
    REQUIRE(input.rest.size() == 4);
    CHECK(read_frame(input, kind::application).type == 1);
    CHECK(read_frame(input, kind::application).type == 0);
    CHECK(input.rest.empty());

    const auto invalid = pace::test::bytes_of(0, 0, 0x40, 0);
    input = {invalid};
    CHECK(read_frame(input, kind::application).type == 0);
    CHECK_THROWS_AS(read_frame(input, kind::application), error);
}

TEST_CASE("native QUIC decodes core frame types with exact field boundaries")
{
    const std::vector<std::vector<std::uint8_t>> frames{
        {0},
        {1},
        {2, 0, 0, 0, 0},
        {3, 0, 0, 0, 0, 2, 3, 4},
        {4, 0, 1, 5},
        {5, 0, 1},
        {6, 0, 1, 45},
        {7, 1, 8},
        {8, 0, 1},
        {9, 0, 2},
        {10, 0, 1, 2},
        {11, 0, 1, 2},
        {12, 0, 1, 2},
        {13, 0, 1, 2},
        {14, 0, 1, 1, 2},
        {15, 0, 1, 1, 2},
        {16, 10},
        {17, 0, 10},
        {18, 3},
        {19, 4},
        {20, 10},
        {21, 0, 10},
        {22, 2},
        {23, 3},
        {24, 3, 0, 1, 7, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {25, 0},
        {26, 1, 2, 3, 4, 5, 6, 7, 8},
        {27, 1, 2, 3, 4, 5, 6, 7, 8},
        {28, 1, 0, 1, 45},
        {29, 0, 1, 45},
        {30}
    };
    for (const auto& octets : frames)
    {
        const auto view = std::as_bytes(std::span(octets));
        const buffer frame(view.begin(), view.end());
        reader r{frame};
        CHECK(read_frame(r, kind::application).type == octets.front());
        CHECK(r.rest.empty());
        if (frame.size() > 1 && !(octets.front() >= 8 && octets.front() <= 15 && !(octets.front() & 2)))
        {
            r = {bytes(frame).first(frame.size() - 1)};
            CHECK_THROWS_AS(read_frame(r, kind::application), error);
        }
    }
    buffer numbers;
    for (auto n : std::array<std::uint64_t, 8>{0, 63, 64, 16383, 16384, (1U << 30) - 1, 1U << 30, maximum})
    {
        varint(numbers, n);
    }
    reader r{numbers};
    for (auto n : std::array<std::uint64_t, 8>{0, 63, 64, 16383, 16384, (1U << 30) - 1, 1U << 30, maximum})
    {
        CHECK(r.varint() == n);
    }
    CHECK_THROWS_AS(varint(numbers, maximum + 1), std::length_error);
}

TEST_CASE("QUIC protection authenticates a long header and can open again after a bad tag")
{
    using pace::crypto::cipher;
    using pace::crypto::direction;
    std::array<std::byte, 32> secret{};
    for (auto algorithm : {cipher::aes_128_gcm, cipher::chacha20_poly1305})
    {
        protection tx(v1, algorithm, direction::encrypt, secret, secret);
        protection rx(v1, algorithm, direction::decrypt, secret, secret);
        constexpr std::size_t offset = 300;
        buffer header(offset, std::byte{0x17});
        header.front() = std::byte{0xc0};
        integer(header, 1, 255);
        const auto payload = pace::test::bytes_of(1, 2, 3);
        const auto packet = tx.seal(std::move(header), payload, 255);
        auto damaged = packet;
        damaged[offset - 1] ^= std::byte{1};
        CHECK_FALSE(rx.open(damaged, offset, 255));
        const auto plain = rx.open(packet, offset, 255);
        REQUIRE(plain);
        CHECK(plain->payload == payload);
        CHECK(plain->flags == 0xc0);
        CHECK(plain->number == 255);
    }
}
} // namespace
