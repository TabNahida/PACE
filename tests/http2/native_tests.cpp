#include "http/field_compression.hpp"
#include "http2/frame.hpp"
#include "http2/hpack.hpp"
#include "http2/native.hpp"
#include "runtime/resource_limits.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

namespace
{
using namespace pace::http2;
namespace wire = pace::http2::wire;

std::string hex(std::string_view text)
{
    const auto digit = [](char c) { return c >= 'a' ? c - 'a' + 10 : c - '0'; };
    std::string bytes;
    for (std::size_t i = 0; i < text.size(); i += 2)
    {
        bytes.push_back(static_cast<char>(digit(text[i]) * 16 + digit(text[i + 1])));
    }
    return bytes;
}

std::string frame(std::uint8_t type, std::uint8_t flags, std::int32_t id, std::string_view bytes = {})
{
    std::string output;
    wire::write_frame(output, type, flags, id, bytes);
    return output;
}

template <bool replay>
struct basic_events
{
    using engine_type = wire::engine<basic_events>;
    engine_type* engine = nullptr;
    // Called when a request's field section ends.
    std::function<void(engine_type&, std::int32_t)> respond;
    // Supplies the body of a stream submitted with body_source::provided.
    std::function<wire::body_chunk(std::int32_t, std::span<std::uint8_t>)> body;

    void on_headers_begin(std::int32_t, wire::stream&, wire::block_kind)
    {
    }

    void on_fields(std::int32_t, wire::stream&, pace::http::header_map&, std::size_t)
    {
    }

    void on_fields(std::int32_t, wire::stream&, std::span<indexed_field>&, std::size_t)
    requires replay
    {
    }

    void on_headers_end(std::int32_t id, wire::stream&, wire::block_kind, bool)
    {
        if (respond)
        {
            respond(*engine, id);
        }
    }

    void on_data(std::int32_t, wire::stream&, std::string_view)
    {
    }

    void on_end_stream(std::int32_t, wire::stream&)
    {
    }

    void on_settings(bool)
    {
    }

    void on_goaway(std::uint32_t)
    {
    }

    void on_peer_reset(std::int32_t)
    {
    }

    void on_close(std::int32_t, wire::stream&, std::uint32_t)
    {
    }

    wire::body_chunk provide(std::int32_t id, wire::stream&, std::span<std::uint8_t> buffer)
    {
        return body(id, buffer);
    }
};

constexpr std::string_view get_block = "\x82\x86\x84\x01\x01x";

// A server engine past its connection preface. With `replay`, its handler takes borrowed request fields.
template <bool replay = false>
struct basic_server
{
    basic_events<replay> events;
    wire::engine<basic_events<replay>> engine;

    explicit basic_server(limits bounds = {})
        : engine(true, bounds, events)
    {
        events.engine = &engine;
        const std::array settings{wire::setting{wire::settings_max_concurrent_streams, 100}};
        engine.submit_settings(settings);
        receive(std::string(wire::client_preface) + frame(wire::settings, 0, 0));
        (void)send();
    }

    void receive(std::string_view input)
    {
        engine.receive(input);
    }

    std::string send()
    {
        std::string bytes;
        engine.take_output(bytes);
        return bytes;
    }

    void check_goaway(std::uint32_t code)
    {
        CHECK(engine.connection_error() == code);
        const auto response = send();
        const auto head = wire::read_frame_header(response);
        REQUIRE(head);
        CHECK(head->type == wire::goaway);
        CHECK(wire::read_uint(std::string_view(response).substr(13, 4)) == code);
    }
};

using server = basic_server<>;
using replaying_server = basic_server<true>;
} // namespace

TEST_CASE("HTTP/2 native frame header parses the exact wire fields")
{
    auto bytes = hex("00abcd090480000005");
    CHECK_FALSE(wire::read_frame_header(std::string_view(bytes).substr(0, 8)));
    const auto head = wire::read_frame_header(bytes);
    REQUIRE(head);
    CHECK(head->length == 0xabcd);
    CHECK(head->type == wire::continuation);
    CHECK(head->flags == wire::flag_end_headers);
    CHECK(head->stream_id == 5);
}

TEST_CASE("HPACK Appendix C requests preserve the dynamic table with and without Huffman")
{
    using pace::http::header_map;
    const header_map first{{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}};
    auto second = first;
    second.push_back({"cache-control", "no-cache"});
    const header_map third{
        {":method", "GET"},
        {":scheme", "https"},
        {":path", "/index.html"},
        {":authority", "www.example.com"},
        {"custom-key", "custom-value"}
    };
    const std::array plain{
        "828684410f7777772e6578616d706c652e636f6d",
        "828684be58086e6f2d6361636865",
        "828785bf400a637573746f6d2d6b65790c637573746f6d2d76616c7565"
    };
    const std::array coded{
        "828684418cf1e3c2e5f23a6ba0ab90f4ff",
        "828684be5886a8eb10649cbf",
        "828785bf408825a849e95ba97d7f8925a849e95bb8e8b4bf"
    };
    hpack encoder;
    for (const auto& blocks : {plain, coded})
    {
        hpack decoder;
        const std::array<const header_map*, 3> source{&first, &second, &third};
        for (std::size_t i = 0; i < source.size(); ++i)
        {
            const auto decoded = decoder.decode(hex(blocks[i]), 1024, 1024, 20);
            REQUIRE(decoded.error == hpack_error::none);
            REQUIRE(decoded.fields.size() == source[i]->size());
            for (std::size_t f = 0; f < decoded.fields.size(); ++f)
            {
                CHECK(decoded.fields[f].name == (*source[i])[f].name);
                CHECK(decoded.fields[f].value == (*source[i])[f].value);
            }
            if (blocks == coded)
            {
                CHECK(encoder.encode(*source[i]) == hex(coded[i]));
            }
        }
    }
}

TEST_CASE("HPACK sizes Huffman-decoded strings to what they hold")
{
    // Header limits count decoded bytes; a string that kept its growth slack would hold up to twice as much.
    using pace::http::header_map;
    hpack encoder;
    hpack decoder;
    const header_map fields{{"x-long-name-in-huffman", std::string(4000, 'a')}, {"x-mixed", std::string(3000, '%')}};
    const auto block = encoder.encode(fields);
    REQUIRE(block.size() < 7000);
    const auto decoded = decoder.decode(block, 16384, 16384, 10);
    REQUIRE(decoded.error == hpack_error::none);
    REQUIRE(decoded.fields.size() == 2);
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        CHECK(decoded.fields[i].name == fields[i].name);
        CHECK(decoded.fields[i].value == fields[i].value);
        CHECK(decoded.fields[i].value.capacity() < decoded.fields[i].value.size() + 32);
    }
}

TEST_CASE("HPACK borrows indexed fields within the exact section and decoder limits")
{
    hpack decoder;
    hpack_field_block fields;
    const auto block = hex("82be");
    REQUIRE_FALSE(decoder.decode_views(block, 100, 100, 2, fields));
    REQUIRE(decoder.decode(hex("4001780179"), 100, 100, 1).error == hpack_error::none);
    // :method GET and x: y account for 12 decoded bytes and two 32-byte field overheads.
    REQUIRE(decoder.decode_views(block, 76, 12, 2, fields));
    CHECK(fields.list_size == 76);
    CHECK(fields.count == 2);
    CHECK(fields.entries[0].value == "GET");
    CHECK(fields.entries[1].name == "x");
    CHECK(fields.entries[1].value == "y");
    CHECK_FALSE(decoder.decode_views(block, 75, 12, 2, fields));
    CHECK_FALSE(decoder.decode_views(block, 76, 11, 2, fields));
    CHECK_FALSE(decoder.decode_views(block, 76, 12, 1, fields));
    CHECK_FALSE(decoder.decode_views(hex("ff"), 76, 12, 2, fields));
    const auto literal = hex("048462539d5f");
    REQUIRE(decoder.decode_views(literal, 100, 100, 1, fields));
    CHECK(fields.entries[0].name == ":path");
    CHECK(fields.entries[0].value == decoder.decode(literal, 100, 100, 1).fields[0].value);
    CHECK_FALSE(decoder.decode_views(hex("0481ff"), 100, 100, 1, fields));
    CHECK_FALSE(decoder.decode_views(hex("140178"), 100, 100, 1, fields));
    decoder.decoder_limit(0);
    CHECK_FALSE(decoder.decode_views(block, 76, 12, 2, fields));
    REQUIRE(decoder.decode(hex("20"), 100, 100, 1).error == hpack_error::none);
    CHECK_FALSE(decoder.decode_views(block, 76, 12, 2, fields));
}

TEST_CASE("prepared HPACK fields track insertions and required table size updates")
{
    hpack encoder;
    hpack decoder;
    hpack_encoding cached;
    const pace::http::header_map fields{{":status", "200"}, {"x", "one"}};
    const auto round_trip = [&]
    {
        const auto block = encoder.encode(fields, cached);
        auto decoded = decoder.decode(block, 1024, 1024, 2);
        REQUIRE(decoded.error == hpack_error::none);
        REQUIRE(decoded.fields.size() == 2);
        CHECK(decoded.fields[1].value == "one");
    };
    round_trip();
    CHECK_FALSE(cached.revision);
    round_trip();
    CHECK(cached.revision);
    round_trip();
    REQUIRE(decoder.decode(encoder.encode({{"x", "two"}}), 1024, 1024, 2).error == hpack_error::none);
    round_trip();
    encoder.encoder_limit(0);
    decoder.decoder_limit(0);
    round_trip();
    CHECK_FALSE(cached.revision);
    round_trip();
}

TEST_CASE("HTTP/2 drains a buffered response across window updates before its trailers")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400000003")));
    h2.receive(frame(wire::headers, 5, 1, get_block));
    h2.engine.submit_trailer(1, {{"x", "end"}});
    h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = "abcdef"});
    CHECK(h2.send().ends_with(frame(wire::data, 0, 1, "abc")));
    CHECK(h2.send().empty());
    h2.receive(frame(wire::window_update, 0, 1, hex("00000003")));
    const auto output = h2.send();
    const auto data = frame(wire::data, 0, 1, "def");
    REQUIRE(output.starts_with(data));
    const auto trailers = wire::read_frame_header(std::string_view(output).substr(data.size()));
    REQUIRE(trailers);
    CHECK(trailers->type == wire::headers);
    CHECK(trailers->flags == (wire::flag_end_headers | wire::flag_end_stream));
}

TEST_CASE("HPACK Appendix C responses evict dynamic entries with and without Huffman")
{
    const std::array plain{
        "4803333032580770726976617465611d4d6f6e2c203231204f637420323031332032303a31333a323120474d546e1768747470733a2f2f"
        "7777772e6578616d706c652e636f6d",
        "4803333037c1c0bf",
        "88c1611d4d6f6e2c203231204f637420323031332032303a31333a323220474d54c05a04677a69707738666f6f3d4153444a4b48514b42"
        "5a584f5157454f50495541585157454f49553b206d61782d6167653d333630303b2076657273696f6e3d31",
    };
    const std::array coded{
        "488264025885aec3771a4b6196d07abe941054d444a8200595040b8166e082a62d1bff6e919d29ad171863c78f0b97c8e9ae82ae43d3",
        "4883640effc1c0bf",
        "88c16196d07abe941054d444a8200595040b8166e084a62d1bffc05a839bd9ab77ad94e7821dd7f2e6c7b335dfdfcd5b3960d5af27087f"
        "3672c1ab270fb5291f9587316065c003ed4ee5b1063d5007",
    };
    for (const auto& examples : {plain, coded})
    {
        hpack decoder(256);
        const auto first = decoder.decode(hex(examples[0]), 1024, 1024, 20);
        REQUIRE(first.error == hpack_error::none);
        CHECK(first.fields.get(":status") == "302");
        CHECK(first.fields.get("cache-control") == "private");
        CHECK(first.fields.get("location") == "https://www.example.com");
        const auto second = decoder.decode(hex(examples[1]), 1024, 1024, 20);
        REQUIRE(second.error == hpack_error::none);
        CHECK(second.fields.get(":status") == "307");
        CHECK(second.fields.get("date") == "Mon, 21 Oct 2013 20:13:21 GMT");
        const auto third = decoder.decode(hex(examples[2]), 1024, 1024, 20);
        REQUIRE(third.error == hpack_error::none);
        CHECK(third.fields.get(":status") == "200");
        CHECK(third.fields.get("date") == "Mon, 21 Oct 2013 20:13:22 GMT");
        CHECK(third.fields.get("content-encoding") == "gzip");
        CHECK(third.fields.get("set-cookie").starts_with("foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU"));
    }
}

TEST_CASE("HPACK keeps sensitive values out of its table and validates its bounded decoder")
{
    hpack encoder;
    hpack decoder;
    for (const auto* name : {"authorization", "cookie", "set-cookie"})
    {
        const pace::http::header_map field{{name, "a private value"}};
        const auto first = encoder.encode(field);
        REQUIRE(!first.empty());
        CHECK((static_cast<unsigned char>(first.front()) & 0xf0U) == 0x10U);
        CHECK(encoder.encode(field) == first);
        REQUIRE(decoder.decode(first, 256, 256, 10).fields.get(name) == "a private value");
    }
    CHECK(decoder.decode(hex("0081ff00"), 256, 256, 10).error == hpack_error::invalid_encoding);
    CHECK(decoder.decode(hex("0084ffffffff00"), 256, 256, 10).error == hpack_error::invalid_encoding);
    CHECK(decoder.decode(hex("ff808080808080808080ff"), 256, 256, 10).error == hpack_error::invalid_encoding);
    CHECK(decoder.decode(hex("82"), 41, 256, 10).error == hpack_error::header_limit);
    CHECK(decoder.decode(hex("82"), 256, 9, 10).error == hpack_error::header_limit);
    CHECK(decoder.decode(hex("8282"), 256, 256, 1).error == hpack_error::header_limit);
    hpack small(32);
    small.require_table_update();
    CHECK(small.decode(hex("82"), 256, 256, 10).error == hpack_error::invalid_encoding);
    CHECK(small.decode(hex("3f02"), 256, 256, 10).error == hpack_error::invalid_encoding);
    encoder.encoder_limit(0);
    encoder.encoder_limit(32);
    const auto update = encoder.encode(pace::http::header_map{{":method", "GET"}});
    CHECK(update == hex("203f0182"));
    CHECK(small.decode(update, 256, 256, 10).error == hpack_error::none);
}

TEST_CASE("HTTP/2 accounts for small bidirectional DATA when admitting bandwidth probes")
{
    limits bounds;
    bounds.max_pings_per_window = 1;
    bounds.max_active_pings_per_window = 101;
    server h2(bounds);
    bool ready = false;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [&](std::int32_t, std::span<std::uint8_t>)
    {
        if (!std::exchange(ready, false))
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        return wire::body_chunk{.size = 4, .status = wire::body_status::more, .borrowed = "echo"};
    };
    h2.receive(frame(wire::headers, 4, 1, get_block));
    REQUIRE(!h2.send().empty());
    const auto send_data = [&]
    {
        ready = true;
        h2.engine.resume_data(1);
        REQUIRE(h2.send().ends_with("echo"));
    };
    const auto request = frame(wire::data, 0, 1, "ping");
    const auto ping = frame(wire::ping, 0, 0, "12345678");
    const auto ack = frame(wire::ping, 1, 0, "12345678");
    // A first probe can precede the first echo and consume the ordinary budget.
    h2.receive(ping);
    REQUIRE(h2.send() == ack);
    SUBCASE("a hundred alternating exchanges still respect the absolute ceiling")
    {
        for (unsigned i = 0; i < 100; ++i)
        {
            h2.receive(request);
            send_data();
            h2.receive(ping);
            REQUIRE(h2.send() == ack);
        }
        h2.receive(request);
        send_data();
        h2.receive(ping);
    }
    SUBCASE("unidirectional short writes")
    {
        send_data();
        h2.receive(ping);
    }
    SUBCASE("receive only")
    {
        h2.receive(request + ping);
    }
    SUBCASE("padding does not count as progress")
    {
        h2.receive(frame(wire::data, 8, 1, hex("020000")));
        send_data();
        h2.receive(ping);
    }
    SUBCASE("probes cannot bank credit")
    {
        h2.receive(request + request);
        send_data();
        send_data();
        h2.receive(ping);
        REQUIRE(h2.send() == ack);
        send_data();
        h2.receive(ping);
    }
    SUBCASE("acknowledgments still consume the ordinary budget")
    {
        h2.receive(request);
        send_data();
        h2.receive(ack);
    }
    h2.check_goaway(wire::enhance_your_calm);
}

TEST_CASE("HTTP/2 outbound DATA permits BDP probes but cannot bypass the absolute PING limit")
{
    limits bounds;
    bounds.max_pings_per_window = 1;
    bounds.max_active_pings_per_window = 2;
    SUBCASE("progress")
    {
        server h2(bounds);
        const auto ping = frame(wire::ping, 0, 0, "12345678");
        const auto ack = frame(wire::ping, 1, 0, "12345678");
        const std::string payload(16384, 'p');
        for (unsigned i = 0; i < 3; ++i)
        {
            const auto id = 1 + 2 * i;
            h2.receive(frame(wire::headers, 5, id, get_block));
            h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = payload});
            REQUIRE(h2.send().ends_with(payload));
            h2.receive(ping);
            if (i < 2)
            {
                REQUIRE(h2.send() == ack);
            }
        }
        h2.check_goaway(wire::enhance_your_calm);
    }
    SUBCASE("zero still forbids probes even after progress")
    {
        bounds.max_pings_per_window = 0;
        server h2(bounds);
        const std::string payload(16384, 'p');
        h2.receive(frame(wire::headers, 5, 1, get_block));
        h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = payload});
        REQUIRE(h2.send().ends_with(payload));
        h2.receive(frame(wire::ping, 0, 0, "12345678"));
        h2.check_goaway(wire::enhance_your_calm);
    }
    SUBCASE("progress is not banked for an idle burst")
    {
        bounds.max_active_pings_per_window = 256;
        server h2(bounds);
        const std::string payload(49152, 'p');
        h2.receive(frame(wire::headers, 5, 1, get_block));
        h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = payload});
        (void)h2.send();
        const auto ping = frame(wire::ping, 0, 0, "12345678");
        h2.receive(ping + ping);
        REQUIRE(h2.send().size() == 2 * ping.size());
        h2.receive(ping);
        h2.check_goaway(wire::enhance_your_calm);
    }
}

TEST_CASE("HTTP/2 bounds control frames and fragmented header sections")
{
    limits bounds;
    bounds.max_resets_per_window = 1;
    bounds.max_pings_per_window = 1;
    bounds.max_settings_per_window = 1;
    bounds.max_empty_frames_per_window = 1;
    bounds.max_header_block_frames = 1;
    bounds.max_header_block_bytes = get_block.size();
    server h2(bounds);
    SUBCASE("RST_STREAM")
    {
        h2.receive(frame(wire::headers, 4, 1, get_block) + frame(wire::rst_stream, 0, 1, hex("00000008")));
        h2.receive(frame(wire::headers, 4, 3, get_block) + frame(wire::rst_stream, 0, 3, hex("00000008")));
    }
    SUBCASE("PING")
    {
        const auto request = frame(wire::ping, 0, 0, hex("0102030405060708"));
        h2.receive(request);
        const auto acknowledgment = h2.send();
        REQUIRE(acknowledgment == frame(wire::ping, 1, 0, hex("0102030405060708")));
        h2.receive(request);
    }
    SUBCASE("SETTINGS")
    {
        h2.receive(frame(wire::settings, 0, 0));
    }
    SUBCASE("empty DATA")
    {
        const auto empty = frame(wire::data, 0, 1);
        h2.receive(frame(wire::headers, 4, 1, get_block) + empty + empty);
    }
    SUBCASE("fragment count")
    {
        h2.receive(frame(wire::headers, 1, 1, get_block) + frame(wire::continuation, 4, 1));
    }
    SUBCASE("compressed size")
    {
        h2.receive(frame(wire::headers, 5, 1, std::string(get_block) + "x"));
    }
    h2.check_goaway(wire::enhance_your_calm);
}

TEST_CASE("HTTP/2 validates settings acknowledgment, flow-control and stream concurrency")
{
    limits bounds;
    bounds.max_concurrent_streams = 1;
    server h2(bounds);
    SUBCASE("missing settings ACK")
    {
        h2.engine.check_timeout(std::chrono::steady_clock::now() + bounds.settings_ack_timeout);
        h2.check_goaway(wire::settings_timeout);
    }
    SUBCASE("acknowledged settings")
    {
        h2.receive(frame(wire::settings, 1, 0));
        h2.engine.check_timeout(std::chrono::steady_clock::now() + bounds.settings_ack_timeout);
        CHECK(h2.engine.connection_error() == wire::no_error);
    }
    SUBCASE("connection receive window charges the entire padded frame")
    {
        const std::string padding(16283, 'x');
        const auto payload = std::string("\x03", 1) + padding + "xxx";
        h2.receive(frame(wire::headers, 4, 1, get_block));
        const auto data = frame(wire::data, 8, 1, payload);
        h2.receive(data + data + data + data + data);
        h2.check_goaway(wire::flow_control_error);
    }
    SUBCASE("maximum concurrent streams")
    {
        h2.receive(frame(wire::headers, 4, 1, get_block));
        h2.receive(frame(wire::headers, 5, 3, get_block));
        CHECK(h2.send() == frame(wire::rst_stream, 0, 3, hex("00000007")));
        CHECK(h2.engine.connection_error() == wire::no_error);
    }
}

TEST_CASE("HTTP/2 applies RFC 9218 urgency and priority updates to DATA scheduling")
{
    hpack client;
    const auto request = [&](std::int32_t id, std::string priority)
    {
        const pace::http::header_map fields{
            {":method", "GET"},
            {":scheme", "http"},
            {":path", "/"},
            {":authority", "x"},
            {"priority", std::move(priority)}
        };
        return frame(wire::headers, 5, id, client.encode(fields));
    };
    server h2;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [](std::int32_t, std::span<std::uint8_t> bytes)
    {
        bytes[0] = 1;
        return wire::body_chunk{1, wire::body_status::end};
    };
    h2.receive(request(1, "u=5"));
    h2.receive(request(3, "u=2"));
    h2.receive(request(5, "u=7, i"));
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000005") + "u=0, i"));
    const auto output = h2.send();
    std::vector<std::int32_t> ids;
    auto bytes = std::string_view(output);
    while (const auto head = wire::read_frame_header(bytes))
    {
        if (head->type == wire::data)
        {
            ids.push_back(head->stream_id);
        }
        bytes.remove_prefix(wire::frame_header_size + head->length);
    }
    CHECK(ids == (std::vector<std::int32_t>{5, 3, 1}));
}

TEST_CASE("HTTP/2 can finish empty DATA at a zero stream flow-control window")
{
    server h2;
    h2.events.respond = [](auto& engine, std::int32_t id)
    {
        engine.submit_response(id, {{":status", "200"}}, {.provided = true});
        engine.mark_data_finished(id);
    };
    h2.events.body = [](std::int32_t, std::span<std::uint8_t> buffer)
    {
        CHECK(buffer.empty());
        return wire::body_chunk{0, wire::body_status::end};
    };
    h2.receive(frame(wire::settings, 0, 0, hex("000400000000")));
    h2.receive(frame(wire::headers, 5, 1, get_block));
    const auto bytes = h2.send();
    CHECK(bytes.ends_with(frame(wire::data, wire::flag_end_stream, 1)));
}

TEST_CASE("HTTP/2 bounds pending native control output and serialized bytes")
{
    SUBCASE("control reply count")
    {
        limits bounds;
        bounds.max_queued_control_frames = 2;
        server h2(bounds);
        const auto ping = frame(wire::ping, 0, 0, "12345678");
        h2.receive(ping + ping + ping);
        h2.check_goaway(wire::enhance_your_calm);
    }
    SUBCASE("serialized bytes")
    {
        limits bounds;
        bounds.max_queued_output_bytes = 128;
        server h2(bounds);
        const auto ping = frame(wire::ping, 0, 0, "12345678");
        h2.receive(ping + ping + ping + ping + ping + ping + ping + ping);
        h2.check_goaway(wire::enhance_your_calm);
    }
}

TEST_CASE("HTTP/2 native HPACK keeps its initial table until SETTINGS ACK")
{
    limits bounds;
    bounds.max_dynamic_table_bytes = 0;
    server h2(bounds);
    const auto insert = hex("4001780179");
    h2.receive(frame(wire::headers, 5, 1, std::string(get_block) + insert));
    h2.receive(frame(wire::headers, 5, 3, std::string(get_block) + hex("be")));
    REQUIRE(h2.engine.connection_error() == wire::no_error);
    h2.receive(frame(wire::settings, 1, 0));
    SUBCASE("peer sends a size update")
    {
        h2.receive(frame(wire::headers, 5, 5, hex("20") + std::string(get_block)));
        CHECK(h2.engine.connection_error() == wire::no_error);
    }
    SUBCASE("peer keeps using the old table")
    {
        h2.receive(frame(wire::headers, 5, 5, get_block));
        h2.check_goaway(wire::compression_error);
    }
}

TEST_CASE("HPACK emits a literal for a marked field even when its value is already indexed")
{
    hpack encoder;
    hpack decoder;
    const pace::http::header_map fields{{"x-private", "secret"}};
    const auto indexed = encoder.encode(fields);
    REQUIRE(decoder.decode(indexed, 256, 256, 10).error == hpack_error::none);
    REQUIRE(encoder.encode(fields) == hex("be"));
    const auto literal = encoder.encode({{"x-private", "secret", true}});
    REQUIRE((static_cast<unsigned char>(literal.front()) & 0xf0U) == 0x10U);
    const auto decoded = decoder.decode(literal, 256, 256, 10);
    REQUIRE(decoded.fields.size() == 1);
    CHECK(decoded.fields.front().never_index);
    CHECK(decoded.fields.front().value == "secret");
    CHECK(decoder.decode(hex("be"), 256, 10, 10).error == hpack_error::header_limit);
}

TEST_CASE("HTTP/2 native rejects invalid pseudo-header values before dispatch")
{
    server h2;
    std::int32_t id = 1;
    const pace::http::header_map
        valid{{":method", "GET"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/"}};
    hpack client;
    for (const auto& malformed :
         {pace::http::header_field{":method", "bad method"},
          pace::http::header_field{":scheme", "9http"},
          pace::http::header_field{":authority", "person@localhost"},
          pace::http::header_field{":authority", "[invalid]"},
          pace::http::header_field{":path", "/malformed%2g"},
          pace::http::header_field{":path", "/path#fragment"},
          pace::http::header_field{":protocol", "two tokens"}})
    {
        auto fields = valid;
        if (malformed.name == ":protocol")
        {
            fields.front().value = "CONNECT";
            fields.push_back(malformed);
        }
        else
        {
            for (auto& field : fields)
            {
                if (field.name == malformed.name)
                {
                    field.value = malformed.value;
                }
            }
        }
        h2.receive(frame(wire::headers, 5, id, client.encode(fields)));
        CHECK(h2.send() == frame(wire::rst_stream, 0, id, hex("00000001")));
        id += 2;
    }
    // An http(s) request needs an authority: neither :authority nor Host is malformed (RFC 9113 section 8.3.1).
    const pace::http::header_map without_authority{{":method", "GET"}, {":scheme", "http"}, {":path", "/"}};
    h2.receive(frame(wire::headers, 5, id, client.encode(without_authority)));
    CHECK(h2.send() == frame(wire::rst_stream, 0, id, hex("00000001")));
    id += 2;
    h2.receive(frame(wire::headers, 5, id, get_block));
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 native services an incremental stream during a large nonincremental reply")
{
    server h2;
    hpack client;
    const pace::http::header_map request{
        {":method", "GET"},
        {":scheme", "http"},
        {":authority", "localhost"},
        {":path", "/"},
        {"priority", "u=3, i"}
    };
    h2.receive(
        frame(wire::settings, 0, 0, hex("000400040000")) + frame(wire::window_update, 0, 0, hex("00040000"))
        + frame(wire::headers, 5, 1, get_block) + frame(wire::headers, 5, 3, client.encode(request))
    );
    std::size_t large = 192 * 1024, small = 1;
    h2.events.body = [&](std::int32_t id, std::span<std::uint8_t> buffer)
    {
        auto& remaining = id == 1 ? large : small;
        const auto count = std::min(buffer.size(), remaining);
        remaining -= count;
        return wire::body_chunk{count, remaining == 0 ? wire::body_status::end : wire::body_status::more};
    };
    const pace::http::header_map response{{":status", "200"}};
    h2.engine.submit_response(1, response, {.provided = true});
    h2.engine.submit_response(3, response, {.provided = true});
    while (small && large)
    {
        const auto bytes = h2.send();
        REQUIRE(!bytes.empty());
    }
    CHECK(large > 0);
    CHECK(small == 0);
}

TEST_CASE("the shared Huffman decoder preserves partial output and rejects EOS and excessive padding")
{
    using namespace pace::http::compression;
    constexpr std::string_view encoded{"\x00\x01", 2}; // Three '0' codes and one padding bit.
    std::string output = "prefix ";
    std::size_t size = output.size();
    CHECK(decode_huffman(encoded, &output, size, 9) == string_error::header_limit);
    CHECK(output == "prefix 00");
    CHECK(size == 9);

    size = 0;
    CHECK(decode_huffman(encoded, nullptr, size, 3) == string_error::none);
    CHECK(size == 3);
    size = 0;
    CHECK(decode_huffman("\xff", nullptr, size, 0) == string_error::invalid_encoding);
    CHECK(size == 0);
    CHECK(decode_huffman("\xff\xff\xff\xff", nullptr, size, 0) == string_error::invalid_encoding);
    CHECK(size == 0);
}

TEST_CASE("HTTP/2 low-memory releases large idle buffers and preserves the next partial frame")
{
    using profile = pace::resource_profile;
    for (const auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        CAPTURE(pace::to_string(selected));
        const bool trim = pace::detail::limits_for(selected).trim_http2_buffers;
        server h2;
        wire::output_batch batch;
        const std::string payload(wire::default_frame_size, 'x');
        const auto request = frame(wire::headers, wire::flag_end_headers, 1, get_block)
                             + frame(wire::data, 0, 1, payload) + frame(wire::data, wire::flag_end_stream, 1, payload);
        h2.receive(std::string_view(request).substr(0, 4));
        h2.receive(std::string_view(request).substr(4));
        h2.engine.take_output(batch, trim);
        REQUIRE(h2.engine.scratch_capacity() >= request.size());

        // Fill both alternating output buffers. A new request can arrive during a short write.
        const std::string body(24 * 1024, 'r');
        h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = body});
        h2.engine.take_output(batch, trim);
        REQUIRE(batch.bytes.size() > body.size());
        std::array<std::string_view, 1> tail;
        REQUIRE(batch.buffers(batch.size() - 512, tail) == 1);
        h2.receive(frame(wire::headers, wire::flag_end_headers | wire::flag_end_stream, 3, get_block));
        h2.engine.submit_response(3, {{":status", "200"}}, {.buffered = body});
        CHECK(tail[0] == std::string_view(body).substr(body.size() - 512));
        h2.engine.take_output(batch, trim);
        REQUIRE(batch.bytes.size() > body.size());
        REQUIRE(h2.engine.open_streams().empty());

        const auto ping = frame(wire::ping, 0, 0, "12345678");
        h2.receive(std::string_view(ping).substr(0, 4));
        h2.engine.take_output(batch, trim);
        REQUIRE(batch.size() == 0);
        h2.receive(std::string_view(ping).substr(4));
        h2.engine.take_output(batch, trim);
        REQUIRE(batch.bytes == frame(wire::ping, wire::flag_ack, 0, "12345678"));
        h2.engine.take_output(batch, trim);
        const auto retained = h2.engine.scratch_capacity() + batch.bytes.capacity();
        if (selected == profile::low_memory)
        {
            CHECK(retained < wire::default_frame_size);
        }
        else
        {
            CHECK(retained >= request.size() + 2 * body.size());
        }
    }
}

TEST_CASE("gathered HTTP/2 DATA survives stream retirement and short writes within every slice")
{
    server h2;
    std::string expected;
    wire::output_batch batch;
    for (const auto id : {1, 3, 5})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& stream = h2.engine.open_streams().at(id);
        stream.outgoing.assign(4096, static_cast<char>(id));
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = stream.outgoing});
        expected += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
    }
    for (const auto id : {1, 3, 5})
    {
        expected += frame(wire::data, wire::flag_end_stream, id, std::string(4096, static_cast<char>(id)));
    }
    h2.engine.take_output(batch, true);
    REQUIRE(h2.engine.open_streams().empty());
    REQUIRE(batch.bodies.size() == 3);
    REQUIRE(batch.size() == expected.size());
    for (std::size_t offset = 0; offset < batch.size(); ++offset)
    {
        std::array<std::string_view, 2> parts;
        auto position = offset;
        const auto count = batch.buffers(offset, parts);
        REQUIRE(count > 0);
        for (const auto part : std::span(parts).first(count))
        {
            REQUIRE(part == std::string_view(expected).substr(position, part.size()));
            position += part.size();
        }
    }
}

TEST_CASE("HTTP/2 synchronous DATA owns the remaining frames before the producer resumes")
{
    bool pause = false;
    SUBCASE("the final slice ends the stream")
    {
    }
    SUBCASE("the producer pauses and reuses its storage")
    {
        pause = true;
    }
    for (const auto sent : {0U, 3U, 9U, 5000U, 16393U, 16395U, 18500U, 32786U})
    {
        server h2;
        std::string body = std::string(16384, 'a') + std::string(16384, 'b');
        std::string_view remaining;
        h2.events.respond = [](auto& engine, std::int32_t id)
        { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
        h2.events.body = [&](std::int32_t, std::span<std::uint8_t> buffer)
        {
            if (remaining.empty())
            {
                return wire::body_chunk{.status = wire::body_status::deferred};
            }
            const auto chunk = remaining.substr(0, buffer.size());
            remaining.remove_prefix(chunk.size());
            return wire::body_chunk{
                .size = chunk.size(),
                .status = !remaining.empty() ? wire::body_status::more
                                             : (pause ? wire::body_status::pause : wire::body_status::end),
                .borrowed = chunk.data()
            };
        };
        h2.receive(frame(wire::headers, 5, 1, get_block));
        REQUIRE(!h2.send().empty());
        remaining = body;
        h2.engine.resume_data(1);
        wire::output_batch batch;
        batch.synchronous_write = true;
        h2.engine.take_output(batch);
        const auto expected =
            frame(wire::data, 0, 1, body.substr(0, 16384))
            + frame(wire::data, pause ? wire::flag_none : wire::flag_end_stream, 1, body.substr(16384));
        REQUIRE(batch.size() == expected.size());
        REQUIRE(batch.bodies.size() == 2);
        CHECK(batch.bodies[0].bytes().data() == body.data());
        CHECK(batch.bodies[1].bytes().data() == body.data() + 16384);
        batch.finish_borrow(sent);
        body.assign(body.size(), 'x');
        if (pause)
        {
            CHECK_FALSE(h2.engine.want_write());
            h2.engine.resume_data(1);
            CHECK(h2.engine.want_write());
        }
        for (const auto& part : batch.bodies)
        {
            CHECK(part.borrowed == nullptr);
            CHECK(part.payload.empty() == (part.wire_end <= sent));
        }
        std::array<std::string_view, 4> parts;
        const auto count = batch.buffers(sent, parts);
        std::string retry;
        for (const auto part : std::span(parts).first(count))
        {
            retry.append(part);
        }
        CHECK(retry == expected.substr(sent));
    }
}

TEST_CASE("gathered DATA counts toward the HTTP/2 output limit before another frame is admitted")
{
    limits bounds;
    bounds.max_queued_output_bytes = 5500;
    server h2(bounds);
    for (const auto id : {1, 3})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& stream = h2.engine.open_streams().at(id);
        stream.outgoing.assign(4096, 'x');
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = stream.outgoing});
    }
    wire::output_batch batch;
    h2.engine.take_output(batch);
    CHECK(batch.bodies.empty());
    CHECK(batch.payload_bytes == 0);
    CHECK(h2.engine.output_blocked());
    REQUIRE(wire::read_frame_header(batch.bytes));
    CHECK(wire::read_frame_header(batch.bytes)->type == wire::goaway);
}

TEST_CASE("repeated request fields respect stream flags, priority overrides and HPACK table changes")
{
    replaying_server h2;
    const auto send = [&](int id, int flags, std::string_view block)
    { h2.receive(frame(wire::headers, static_cast<std::uint8_t>(flags), id, block)); };
    // Insert content-length: 1 at dynamic index 62, then use it on successive open requests.
    send(1, 4, std::string(get_block) + hex("5c0131"));
    const auto replay = std::string(get_block) + hex("be");
    send(3, 4, replay);
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000005") + "u=1"));
    send(5, 4, replay);
    auto& streams = h2.engine.open_streams();
    REQUIRE(streams.at(5).content_length == 1);
    CHECK(streams.at(5).priority.urgency == 1);
    send(7, 5, replay);
    CHECK_FALSE(streams.contains(7));
    // An insertion changes the meaning of the same compressed octets.
    send(9, 4, std::string(get_block) + hex("5c0132"));
    send(11, 4, replay);
    CHECK(streams.at(11).content_length == 2);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("a TCP batch keeps its granted DATA prefix after a reset releases the unsent suffix")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400000080")));
    (void)h2.send();
    h2.receive(frame(wire::headers, 5, 1, get_block));
    auto& stream = h2.engine.open_streams().at(1);
    stream.outgoing = std::string(128, 'a') + std::string(512, 'b');
    h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = stream.outgoing});
    wire::output_batch first;
    h2.engine.take_output(first);
    REQUIRE(first.bodies.size() == 1);
    CHECK(first.bodies.front().bytes() == std::string(128, 'a'));
    h2.receive(frame(wire::window_update, 0, 1, hex("00000040")));
    wire::output_batch second;
    h2.engine.take_output(second);
    REQUIRE(second.bodies.size() == 1);
    CHECK(second.bodies.front().owner == first.bodies.front().owner);
    h2.receive(frame(wire::rst_stream, 0, 1, hex("00000008")));
    REQUIRE(h2.engine.open_streams().empty());
    CHECK(first.bodies.front().bytes() == std::string(128, 'a'));
    CHECK(second.bodies.front().bytes() == std::string(64, 'b'));
}

TEST_CASE("acknowledging a smaller HPACK table invalidates a previously validated request block")
{
    limits bounds;
    bounds.max_dynamic_table_bytes = 0;
    replaying_server h2(bounds);
    h2.receive(frame(wire::headers, 5, 1, get_block));
    h2.receive(frame(wire::headers, 5, 3, get_block));
    REQUIRE(h2.engine.connection_error() == wire::no_error);
    h2.receive(frame(wire::settings, wire::flag_ack, 0));
    h2.receive(frame(wire::headers, 5, 5, get_block));
    h2.check_goaway(wire::compression_error);
}

namespace
{
// The type, flags and stream of each frame in `bytes`.
std::vector<std::array<std::uint32_t, 3>> frames_of(std::string_view bytes)
{
    std::vector<std::array<std::uint32_t, 3>> result;
    while (const auto head = wire::read_frame_header(bytes))
    {
        result.push_back({head->type, head->flags, static_cast<std::uint32_t>(head->stream_id)});
        bytes.remove_prefix(wire::frame_header_size + head->length);
    }
    return result;
}
} // namespace

TEST_CASE("an HTTP/2 handler that throws fails the connection with INTERNAL_ERROR and keeps the exception")
{
    server h2;
    SUBCASE("a field section event")
    {
        h2.events.respond = [](auto&, std::int32_t) { throw std::runtime_error("handler failed"); };
        h2.receive(frame(wire::headers, 5, 1, get_block));
        h2.check_goaway(wire::internal_error);
    }
    SUBCASE("a body request")
    {
        h2.events.respond = [](auto& engine, std::int32_t id)
        { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
        h2.events.body = [](std::int32_t, std::span<std::uint8_t>) -> wire::body_chunk
        { throw std::runtime_error("handler failed"); };
        h2.receive(frame(wire::headers, 5, 1, get_block));
        // The engine asks for the body as it produces output. The failure discards the queued HEADERS.
        const auto output = h2.send();
        CHECK(h2.engine.connection_error() == wire::internal_error);
        const auto sent = frames_of(output);
        REQUIRE(sent.size() == 1);
        CHECK(sent[0][0] == wire::goaway);
        CHECK(wire::read_uint(std::string_view(output).substr(13, 4)) == wire::internal_error);
    }
    const auto failure = h2.engine.handler_failure();
    REQUIRE(failure);
    CHECK_THROWS_WITH_AS(std::rethrow_exception(failure), "handler failed", std::runtime_error);
}

TEST_CASE("the preferred HTTP/2 payload fits one gathered TLS write including DATA headers")
{
    server h2;
    const std::string body(wire::preferred_payload, 'b');
    std::string_view remaining;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [&](std::int32_t, std::span<std::uint8_t> buffer)
    {
        if (remaining.empty())
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        const auto chunk = remaining.substr(0, buffer.size());
        remaining.remove_prefix(chunk.size());
        return wire::body_chunk{
            .size = chunk.size(),
            .status = remaining.empty() ? wire::body_status::end : wire::body_status::more,
            .borrowed = chunk.data()
        };
    };
    h2.receive(frame(wire::headers, 5, 1, get_block));
    REQUIRE(!h2.send().empty());
    remaining = body;
    h2.engine.resume_data(1);
    const auto bytes = h2.send();
    CHECK(bytes.size() == wire::write_budget);
    CHECK(remaining.empty());
    CHECK(h2.send().empty());
    CHECK(h2.engine.open_streams().empty());
    std::string decoded;
    auto input = std::string_view(bytes);
    while (!input.empty())
    {
        const auto head = wire::read_frame_header(input);
        REQUIRE(head);
        REQUIRE(head->type == wire::data);
        REQUIRE(head->length <= wire::default_frame_size);
        input.remove_prefix(wire::frame_header_size);
        REQUIRE(input.size() >= head->length);
        decoded.append(input.substr(0, head->length));
        input.remove_prefix(head->length);
        CHECK(bool(head->flags & wire::flag_end_stream) == input.empty());
    }
    CHECK(decoded == body);
}

TEST_CASE("HTTP/2 grows only an inline TLS handoff with ready bulk DATA from distinct streams")
{
    wire::output_batch batch;
    batch.fit_data_to_write = batch.synchronous_write = true;
    batch.inline_limit = 2 * wire::write_budget;
    limits bounds;
    std::size_t first = wire::preferred_payload / 2;
    std::size_t rest = first;
    bool grow = false;
    SUBCASE("several ready bulk streams")
    {
        grow = true;
    }
    SUBCASE("smaller negotiated records")
    {
        batch.inline_limit = 4096;
        batch.synchronous_write = false;
    }
    SUBCASE("ordinary inline budget")
    {
        batch.inline_limit = wire::write_budget;
    }
    SUBCASE("a bounded output queue")
    {
        bounds.max_queued_output_bytes = wire::write_budget;
    }
    SUBCASE("small responses do not qualify a single bulk producer")
    {
        first = 1024;
        rest = wire::write_budget;
    }
    server h2(bounds);
    h2.receive(frame(wire::window_update, 0, 0, hex("00080000")));
    for (int id = 1; id < 12; id += 2)
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& item = h2.engine.open_streams().at(id);
        item.outgoing.assign(id == 1 ? first : rest, 'a');
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = item.outgoing});
    }
    h2.engine.take_output(batch);
    CHECK(batch.write_limit == (grow ? 2 : 1) * wire::write_budget);
    CHECK(batch.size() == batch.write_limit);
    // Only the actual DATA bytes consume flow credit, including inline
    // payloads that did not fit the retention budget for gathered owners.
    std::array<std::string_view, 64> parts;
    const auto count = batch.buffers(0, parts);
    std::string bytes;
    for (const auto part : std::span(parts).first(count))
    {
        bytes += part;
    }
    REQUIRE(bytes.size() == batch.size());
    std::int64_t credit = wire::initial_window + 524288;
    auto input = std::string_view(bytes);
    while (!input.empty())
    {
        const auto head = wire::read_frame_header(input);
        REQUIRE(head);
        input.remove_prefix(wire::frame_header_size);
        REQUIRE(head->length <= input.size());
        if (head->type == wire::data)
        {
            CHECK(head->length <= wire::default_frame_size);
            credit -= head->length;
        }
        input.remove_prefix(head->length);
    }
    CHECK(h2.engine.connection_send_window() == credit);
    CHECK(h2.engine.connection_error() == wire::no_error);
    // A parked writer can be reused for a later batch with a smaller limit.
    batch.inline_limit = wire::write_budget;
    h2.engine.take_output(batch);
    CHECK(batch.write_limit == wire::write_budget);
    CHECK(batch.size() <= batch.write_limit);
}

TEST_CASE("HTTP/2 TLS DATA shares a single wire budget across control, gathered and streamed bytes")
{
    server h2;
    wire::output_batch batch;
    batch.fit_data_to_write = true;
    h2.receive(
        frame(wire::ping, 0, 0, "12345678") + frame(wire::headers, 5, 1, get_block)
        + frame(wire::headers, 5, 3, get_block)
    );
    auto& first = h2.engine.open_streams().at(1);
    first.outgoing.assign(8192, 'a');
    h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = first.outgoing});
    h2.engine.submit_response(3, {{":status", "200"}}, {.provided = true});
    std::string source(65000, 'b');
    std::string_view remaining(source);
    h2.events.body = [&](std::int32_t id, std::span<std::uint8_t> buffer)
    {
        CHECK(id == 3);
        const auto part = remaining.substr(0, buffer.size());
        remaining.remove_prefix(part.size());
        return wire::body_chunk{
            part.size(),
            remaining.empty() ? wire::body_status::end : wire::body_status::more,
            part.data()
        };
    };
    h2.engine.take_output(batch);
    REQUIRE(batch.size() == wire::write_budget);
    CHECK(batch.payload_bytes == 8192);
    const auto sent = source.size() - remaining.size();
    CHECK(h2.engine.connection_send_window() == wire::initial_window - 8192 - static_cast<std::int64_t>(sent));
    CHECK(h2.engine.open_streams().at(3).send_window == wire::initial_window - static_cast<std::int64_t>(sent));
    // Mutating the producer's released prefix must not change a pending socket write.
    std::fill_n(source.begin(), sent, 'x');
    std::string decoded;
    while (!batch.bytes.empty())
    {
        std::array<std::string_view, 16> parts;
        std::string bytes;
        const auto count = batch.buffers(0, parts);
        for (const auto part : std::span(parts).first(count))
        {
            bytes += part;
        }
        REQUIRE(bytes.size() == batch.size());
        auto input = std::string_view(bytes);
        while (!input.empty())
        {
            const auto head = wire::read_frame_header(input);
            REQUIRE(head);
            REQUIRE(head->length <= wire::default_frame_size);
            input.remove_prefix(wire::frame_header_size);
            REQUIRE(head->length <= input.size());
            if (head->type == wire::data && head->stream_id == 3)
            {
                decoded += input.substr(0, head->length);
            }
            input.remove_prefix(head->length);
        }
        if (!h2.engine.connection_send_window())
        {
            h2.receive(frame(wire::window_update, 0, 0, hex("00010000")));
        }
        h2.engine.take_output(batch);
        REQUIRE(batch.size() <= wire::write_budget);
    }
    CHECK(decoded == std::string(65000, 'b'));
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("HTTP/2 TLS DATA handles short tails and empty END_STREAM without credit")
{
    for (const bool empty : {false, true})
    {
        CAPTURE(empty);
        for (const auto room : {0U, 8U, 9U, 10U, 17U})
        {
            CAPTURE(room);
            server h2;
            wire::output_batch batch;
            batch.fit_data_to_write = true;
            h2.receive(frame(wire::headers, 5, 1, get_block) + frame(wire::headers, 5, 3, get_block));
            // Two ten-byte response heads and four DATA frame headers.
            const std::string body(wire::preferred_payload - 20 - room, 'a');
            h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = body});
            if (!empty)
            {
                h2.engine.submit_response(3, {{":status", "200"}}, {.buffered = "next payload"});
                h2.engine.take_output(batch);
                CHECK(batch.size() == wire::write_budget - room);
                REQUIRE(h2.engine.want_write());
                h2.engine.take_output(batch);
                CHECK(batch.bytes == frame(wire::data, wire::flag_end_stream, 3, "next payload"));
                CHECK(h2.engine.open_streams().empty());
                continue;
            }
            // An empty END_STREAM only needs room for its header.
            h2.engine.submit_response(3, {{":status", "200"}}, {.provided = true});
            h2.engine.open_streams().at(3).send_window = 0;
            h2.engine.mark_data_finished(3);
            h2.events.body = [](std::int32_t, std::span<std::uint8_t> buffer)
            {
                CHECK(buffer.empty());
                return wire::body_chunk{0, wire::body_status::end};
            };
            h2.engine.take_output(batch);
            CHECK(batch.size() <= wire::write_budget);
            if (room < wire::frame_header_size)
            {
                REQUIRE(h2.engine.want_write());
                h2.engine.take_output(batch);
            }
            CHECK(batch.bytes.ends_with(frame(wire::data, wire::flag_end_stream, 3)));
            CHECK(h2.engine.open_streams().empty());
        }
    }
}

TEST_CASE("HTTP/2 sends a paused slice once and continues a ready sibling in the same batch")
{
    server h2;
    int calls = 0;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [&](std::int32_t id, std::span<std::uint8_t> buffer)
    {
        if (id == 1 && ++calls == 1)
        {
            buffer[0] = 'a';
            return wire::body_chunk{1, wire::body_status::pause};
        }
        buffer[0] = id == 1 ? 'b' : 'x';
        return wire::body_chunk{1, wire::body_status::end};
    };
    h2.receive(frame(wire::headers, 5, 1, get_block) + frame(wire::headers, 5, 3, get_block));
    const auto batch = h2.send();
    CHECK(batch.ends_with(frame(wire::data, 0, 1, "a") + frame(wire::data, wire::flag_end_stream, 3, "x")));
    CHECK_FALSE(h2.engine.want_write());
    CHECK(h2.send().empty());
    CHECK(calls == 1);
    h2.engine.resume_data(1);
    CHECK(h2.send() == frame(wire::data, wire::flag_end_stream, 1, "b"));
    CHECK(calls == 2);
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("HTTP/2 a deferred provider leaves the fair turn to the next waiting stream")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400040000")) + frame(wire::window_update, 0, 0, hex("00040000")));
    std::vector<std::int32_t> order;
    h2.events.body = [&](std::int32_t id, std::span<std::uint8_t> buffer)
    {
        order.push_back(id);
        if (id == 3)
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        return wire::body_chunk{buffer.size(), id == 1 ? wire::body_status::more : wire::body_status::end};
    };
    for (int id : {1, 3, 5})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        h2.engine.submit_response(id, {{":status", "200"}}, {.provided = true});
    }
    (void)h2.send();
    (void)h2.send();
    REQUIRE(order.size() >= 6);
    CHECK(order[4] == 3);
    CHECK(order[5] == 5);
}

TEST_CASE("an HTTP/2 body the handler defers waits for resume_data")
{
    server h2;
    bool ready = false;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [&](std::int32_t, std::span<std::uint8_t> buffer)
    {
        if (!ready)
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        buffer[0] = 'x';
        return wire::body_chunk{1, wire::body_status::end};
    };
    h2.receive(frame(wire::headers, 5, 1, get_block));
    const auto head = frames_of(h2.send());
    REQUIRE(head.size() == 1);
    CHECK(head[0][0] == wire::headers);
    CHECK(h2.send().empty());
    ready = true;
    CHECK(h2.send().empty());
    h2.engine.resume_data(1);
    CHECK(h2.send() == frame(wire::data, wire::flag_end_stream, 1, "x"));
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("an HTTP/2 body the handler ends with trailers sends them after its DATA")
{
    server h2;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [&](std::int32_t id, std::span<std::uint8_t> buffer)
    {
        buffer[0] = 'x';
        h2.engine.submit_trailer(id, {{"x-trailer", "end"}});
        return wire::body_chunk{1, wire::body_status::trailers};
    };
    h2.receive(frame(wire::headers, 5, 1, get_block));
    const auto output = h2.send();
    const auto sent = frames_of(output);
    REQUIRE(sent.size() == 3);
    CHECK(sent[1] == std::array<std::uint32_t, 3>{wire::data, wire::flag_none, 1});
    CHECK(sent[2] == std::array<std::uint32_t, 3>{wire::headers, wire::flag_end_headers | wire::flag_end_stream, 1});
    CHECK(output.find(frame(wire::data, wire::flag_none, 1, "x")) != std::string::npos);
    CHECK(h2.engine.open_streams().empty());
}
