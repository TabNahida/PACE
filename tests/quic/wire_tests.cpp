#include "crypto/hex.hpp"
#include "quic/native/frames.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <variant>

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
        CHECK(std::holds_alternative<ack_frame>(read_frame(frames, h.type)));
        CHECK(std::get<crypto_frame>(read_frame(frames, h.type)).data.size() == 90);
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
    auto f = std::get<ack_frame>(read_frame(r, kind::application));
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

TEST_CASE("QUIC distinguishes an omitted DATAGRAM limit from an explicit zero")
{
    const auto omitted = parameters::decode(parameters{}.encode(), false);
    CHECK_FALSE(omitted.max_datagram_frame_size.has_value());
    const auto disabled = parameters::decode(pace::test::bytes_of(0x20, 1, 0), false);
    CHECK(disabled.max_datagram_frame_size == 0);
    CHECK(parameters::decode(disabled.encode(), false).max_datagram_frame_size == 0);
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

    // The short header carries only the low four packet-number bytes.
    // The authenticated packet uses the full number as well as the path ID.
    constexpr std::uint64_t number = 0x0123456789abcdefULL;
    const auto truncated = pace::test::bytes_of(0x43, 0x42, 0x89, 0xab, 0xcd, 0xef);
    auto high = tx.seal(truncated, payload, number, 0x01020304);
    const auto restored = rx.open(high, 2, number, 0x01020304);
    if (!restored)
    {
        FAIL("could not open the high-numbered multipath packet");
        return;
    }
    CHECK(restored->number == number);
    CHECK(restored->payload == payload);
    const auto frame = pace::test::bytes_of(0x7e, 0x78, 2, 0, 0, 1, 42, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    reader r{frame};
    auto cid = std::get<path_new_connection_id_frame>(read_frame(r, kind::application));
    CHECK(cid.path_id == 2);
    CHECK(cid.id.sequence == 0);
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
    auto first = std::get<datagram_frame>(read_frame(r, kind::application));
    CHECK(first.size == 4);
    CHECK(first.length);
    REQUIRE(first.data.size() == 1);
    CHECK(first.data.front() == std::byte{42});
    auto last = std::get<datagram_frame>(read_frame(r, kind::early));
    CHECK(last.size == 3);
    CHECK_FALSE(last.length);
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
    const auto run = read_frame(input, kind::application);
    REQUIRE(std::holds_alternative<padding_frame>(run));
    CHECK(std::get<padding_frame>(run).length == 16384);
    REQUIRE(input.rest.size() == 4);
    CHECK(std::holds_alternative<ping_frame>(read_frame(input, kind::application)));
    CHECK(std::holds_alternative<padding_frame>(read_frame(input, kind::application)));
    CHECK(input.rest.empty());

    const auto invalid = pace::test::bytes_of(0, 0, 0x40, 0);
    input = {invalid};
    CHECK(std::holds_alternative<padding_frame>(read_frame(input, kind::application)));
    CHECK_THROWS_AS(read_frame(input, kind::application), error);
}

TEST_CASE("QUIC PADDING respects packet boundaries and every position of a following frame")
{
    for (auto offset : {0U, 1U, 7U, 15U, 31U})
    {
        buffer packet(offset + 192);
        for (unsigned n = 1; n <= 129; ++n)
        {
            const auto payload = bytes(packet).subspan(offset);
            reader input{payload.first(n)};
            CHECK(std::get<padding_frame>(read_frame(input, kind::application)).length == n);
            CHECK(input.rest.empty());

            // Plenty of zero bytes follow the PING inside the same packet.
            packet[offset + n] = std::byte{1};
            input = {payload};
            CHECK(std::get<padding_frame>(read_frame(input, kind::application)).length == n);
            CHECK(input.rest.data() == payload.subspan(n).data());
            CHECK(std::holds_alternative<ping_frame>(read_frame(input, kind::application)));
            packet[offset + n] = std::byte{};
        }
    }
}

TEST_CASE("QUIC writes a STREAM header into its exact packet slot at every varint boundary")
{
    constexpr std::array<std::uint64_t, 9>
        values{0, 63, 64, 16383, 16384, (1ULL << 30) - 1, 1ULL << 30, maximum - 1, maximum};
    for (const auto id : values)
    {
        for (const auto offset : values)
        {
            for (const auto length : values)
            {
                const bool fin = (length & 1) != 0;
                buffer expected;
                stream_frame::write_header(expected, id, offset, length, fin);
                REQUIRE(stream_frame::header_size(id, offset, length) == expected.size());
                std::array<std::byte, 27> packet{};
                auto slot = std::span(packet).subspan(1, expected.size());
                stream_frame::write_header(slot, id, offset, length, fin);
                CHECK(std::ranges::equal(slot, expected));
                CHECK(packet.front() == std::byte{});
                CHECK(packet[1 + expected.size()] == std::byte{});
            }
        }
    }
    std::array<std::byte, 11> slot{};
    CHECK_THROWS_AS(stream_frame::write_header(std::span(slot).first(3), 0, 0, 0, false), std::length_error);
    CHECK_THROWS_AS(stream_frame::write_header(slot, 0, 0, 0, false), std::length_error);
    slot.fill(std::byte{0xa5});
    const auto untouched = slot;
    CHECK_THROWS_AS(stream_frame::write_header(slot, maximum + 1, 0, 0, true), std::length_error);
    CHECK_THROWS_AS(stream_frame::write_header(slot, 0, maximum + 1, 0, true), std::length_error);
    CHECK_THROWS_AS(stream_frame::write_header(slot, 0, 0, maximum + 1, true), std::length_error);
    CHECK(slot == untouched);
}

TEST_CASE("QUIC writes the complete STREAM varint including its high bits at unaligned addresses")
{
    constexpr std::array<std::uint64_t, 4> values{0x2a, 0x2abc, 0x2abcdef0, 0x2abcdef012345678ULL};
    for (const auto field : values)
    {
        for (const auto fin : {false, true})
        {
            buffer expected;
            stream_frame::write_header(expected, field, field, field, fin);
            for (std::size_t start = 0; start < 8; ++start)
            {
                buffer actual(40, std::byte{0xa5});
                auto slot = std::span(actual).subspan(start, expected.size());
                stream_frame::write_header(slot, field, field, field, fin);
                CHECK(std::ranges::equal(slot, expected));
                CHECK(actual[start + expected.size()] == std::byte{0xa5});
                if (start)
                {
                    CHECK(actual[start - 1] == std::byte{0xa5});
                }
            }
        }
    }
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
        const auto decoded = read_frame(r, kind::application);
        CHECK(covers(decoded, octets.front()));
        CHECK(r.rest.empty());
        // Encoding the decoded frame and decoding it again gives the same frame.
        const auto encoded = encode(decoded);
        reader again{encoded};
        CHECK(encode(read_frame(again, kind::application)) == encoded);
        CHECK(again.rest.empty());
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

TEST_CASE("every QUIC frame type decodes, encodes and decodes again to the same frame")
{
    const auto input = seed("all-frames");
    reader r{input};
    std::set<std::size_t> seen;
    while (!r.rest.empty())
    {
        const auto decoded = read_frame(r, kind::application);
        seen.insert(decoded.index());
        const auto encoded = encode(decoded);
        reader again{encoded};
        const auto repeated = read_frame(again, kind::application);
        CHECK(again.rest.empty());
        CHECK(repeated.index() == decoded.index());
        CHECK(encode(repeated) == encoded);
    }
    CHECK(seen.size() == std::variant_size_v<frame>);
}

TEST_CASE("typed QUIC frames encode the bytes of the field-by-field 1.0 encoder")
{
    const auto fields = [](std::initializer_list<std::uint64_t> values)
    {
        buffer out;
        for (auto value : values)
        {
            varint(out, value);
        }
        return out;
    };
    CHECK(encode(ping_frame{}) == fields({1}));
    CHECK(encode(reset_stream_frame{4, 1, 900}) == fields({4, 4, 1, 900}));
    CHECK(encode(stop_sending_frame{8, 3}) == fields({5, 8, 3}));
    CHECK(encode(max_data_frame{1U << 20}) == fields({0x10, 1U << 20}));
    CHECK(encode(max_stream_data_frame{4, 70000}) == fields({0x11, 4, 70000}));
    CHECK(encode(max_streams_frame{100, false}) == fields({0x12, 100}));
    CHECK(encode(max_streams_frame{100, true}) == fields({0x13, 100}));
    CHECK(encode(data_blocked_frame{9}) == fields({0x14, 9}));
    CHECK(encode(stream_data_blocked_frame{2, 9}) == fields({0x15, 2, 9}));
    CHECK(encode(streams_blocked_frame{64, false}) == fields({0x16, 64}));
    CHECK(encode(streams_blocked_frame{64, true}) == fields({0x17, 64}));
    CHECK(encode(retire_connection_id_frame{3}) == fields({0x19, 3}));
    CHECK(encode(connection_close_frame{.error = 2}) == fields({0x1c, 2, 0, 0}));
    CHECK(encode(connection_close_frame{.error = 7, .application = true}) == fields({0x1d, 7, 0}));
    CHECK(encode(handshake_done_frame{}) == fields({0x1e}));
    CHECK(encode(path_abandon_frame{1, 0}) == fields({path_abandon, 1, 0}));
    CHECK(encode(path_status_frame{2, 5, true}) == fields({path_status_backup, 2, 5}));
    CHECK(encode(path_status_frame{2, 6, false}) == fields({path_status_available, 2, 6}));
    CHECK(encode(path_retire_connection_id_frame{1, {4}}) == fields({path_retire_cid, 1, 4}));
    CHECK(encode(max_path_id_frame{3}) == fields({max_path_id, 3}));
    CHECK(encode(paths_blocked_frame{3}) == fields({paths_blocked, 3}));
    CHECK(encode(path_cids_blocked_frame{2, 0}) == fields({path_cids_blocked, 2, 0}));
    CHECK(encode(ack_frequency_frame{1, 9, 5000, 3}) == fields({0xaf, 1, 9, 5000, 3}));
    CHECK(encode(immediate_ack_frame{}) == fields({0x1f}));
    CHECK(encode(reset_stream_at_frame{4, 7, 1024, 256}) == fields({0x24, 4, 7, 1024, 256}));

    const auto data = pace::test::bytes_of(1, 2, 3);
    auto crypto = fields({6, 1200});
    vector(crypto, data);
    CHECK(encode(crypto_frame{1200, data}) == crypto);
    // A STREAM frame always carries Offset and Length, also at offset 0.
    auto stream = fields({0x0f, 4, 0, 3});
    append(stream, data);
    CHECK(encode(stream_frame{4, 0, data, true}) == stream);
    const buffer cid(8, std::byte{0x11}), token(16, std::byte{0x22});
    auto issued = fields({0x18, 2, 0});
    integer(issued, 1, cid.size());
    append(issued, cid);
    append(issued, token);
    CHECK(encode(new_connection_id_frame{2, 0, cid, token}) == issued);
    auto path_issued = fields({path_new_cid, 1, 2, 0});
    integer(path_issued, 1, cid.size());
    append(path_issued, cid);
    append(path_issued, token);
    CHECK(encode(path_new_connection_id_frame{1, {2, 0, cid, token}}) == path_issued);
    auto datagram = fields({0x30});
    append(datagram, data);
    CHECK(encode(datagram_frame{data}) == datagram);
    auto challenge = fields({0x1a});
    append(challenge, cid);
    CHECK(encode(path_challenge_frame{cid}) == challenge);
}

TEST_CASE("ACK Frequency frames and min_ack_delay follow draft-ietf-quic-ack-frequency-14")
{
    const auto input = seed("ack-frequency");
    reader r{input};
    const auto first = std::get<ack_frequency_frame>(read_frame(r, kind::application));
    CHECK(first.sequence == 0);
    CHECK(first.threshold == 0);
    CHECK(first.max_delay == 1000);
    CHECK(first.reordering == 0);
    const auto second = std::get<ack_frequency_frame>(read_frame(r, kind::application));
    CHECK(second.sequence == 7);
    CHECK(second.threshold == 65536);
    CHECK(second.max_delay == 16383);
    CHECK(second.reordering == 100);
    CHECK(std::holds_alternative<immediate_ack_frame>(read_frame(r, kind::application)));
    // Both are ack-eliciting, not probing, and belong to 1-RTT packets only.
    for (const auto& octets : {buffer{std::byte{0x1f}}, encode(ack_frequency_frame{1, 1, 25000, 1})})
    {
        reader frame{octets};
        const auto decoded = read_frame(frame, kind::application);
        CHECK(ack_eliciting(decoded));
        CHECK_FALSE(probing(decoded));
        for (auto level : {kind::initial, kind::early, kind::handshake})
        {
            reader other{octets};
            CHECK_THROWS_AS(read_frame(other, level), error);
        }
    }

    const auto advertised = parameters::decode(seed("min-ack-delay"), true);
    REQUIRE(advertised.min_ack_delay);
    CHECK(*advertised.min_ack_delay == 1000);
    CHECK(parameters::decode(advertised.encode(), true).min_ack_delay == advertised.min_ack_delay);
    CHECK_FALSE(parameters::decode(parameters{}.encode(), true).min_ack_delay);
    // min_ack_delay, in microseconds, may not exceed max_ack_delay, in milliseconds.
    parameters slow;
    slow.ack_delay = 2;
    slow.min_ack_delay = 2000;
    CHECK(parameters::decode(slow.encode(), true).min_ack_delay == 2000);
    slow.min_ack_delay = 2001;
    try
    {
        (void)parameters::decode(slow.encode(), true);
        FAIL("min_ack_delay above max_ack_delay accepted");
    }
    catch (const error& e)
    {
        CHECK(e.code == 8);
    }
}

TEST_CASE("RESET_STREAM_AT and reset_stream_at follow draft-ietf-quic-reliable-stream-reset-11")
{
    const auto input = seed("reset-stream-at");
    reader r{input};
    for (const auto expected : {reset_stream_at_frame{0, 0, 0, 0}, {8, 5, 65536, 65536}, {1, 16, 1280, 256}})
    {
        const auto frame = std::get<reset_stream_at_frame>(read_frame(r, kind::application));
        CHECK(frame.stream_id == expected.stream_id);
        CHECK(frame.error == expected.error);
        CHECK(frame.final_size == expected.final_size);
        CHECK(frame.reliable_size == expected.reliable_size);
    }
    CHECK(r.rest.empty());
    // 0-RTT may carry it, as RESET_STREAM; the handshake levels may not.
    const auto encoded = encode(reset_stream_at_frame{4, 1, 100, 50});
    for (auto level : {kind::early, kind::application})
    {
        reader frame{encoded};
        CHECK(ack_eliciting(read_frame(frame, level)));
    }
    for (auto level : {kind::initial, kind::handshake})
    {
        reader frame{encoded};
        CHECK_THROWS_AS(read_frame(frame, level), error);
    }
    // A Reliable Size beyond the Final Size is a FRAME_ENCODING_ERROR.
    const auto beyond = encode(reset_stream_at_frame{4, 1, 100, 101});
    reader invalid{beyond};
    try
    {
        (void)read_frame(invalid, kind::application);
        FAIL("Reliable Size beyond Final Size accepted");
    }
    catch (const error& e)
    {
        CHECK(e.code == 7);
    }

    const auto advertised = parameters::decode(seed("reset-stream-at-parameter"), true);
    CHECK(advertised.reset_stream_at);
    CHECK(parameters::decode(advertised.encode(), true).reset_stream_at);
    CHECK_FALSE(parameters::decode(parameters{}.encode(), true).reset_stream_at);
    // The parameter is empty.
    buffer valued;
    varint(valued, reset_stream_at_parameter);
    varint(valued, 1);
    varint(valued, 0);
    try
    {
        (void)parameters::decode(valued, true);
        FAIL("non-empty reset_stream_at accepted");
    }
    catch (const error& e)
    {
        CHECK(e.code == 8);
    }
}
