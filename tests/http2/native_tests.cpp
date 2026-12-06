#include "http/field_compression.hpp"
#include "http2/frame.hpp"
#include "http2/hpack.hpp"
#include "http2/native.hpp"
#include "support/pace_test.hpp"

#include <memory>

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

int ignore_frame(wire::session*, const wire::frame*, void*)
{
    return 0;
}

int ignore_header(wire::session*, const wire::frame*, pace::http::header_map&, std::size_t, void*)
{
    return 0;
}

int ignore_data(wire::session*, std::uint8_t, std::int32_t, const std::uint8_t*, std::size_t, void*)
{
    return 0;
}

int ignore_close(wire::session*, std::int32_t, wire::stream&, std::uint32_t, void*)
{
    return 0;
}

constexpr std::string_view get_block = "\x82\x86\x84\x01\x01x";

struct server
{
    std::unique_ptr<wire::session, decltype(&wire::del)> state;

    explicit server(
        limits bounds = {},
        wire::frame_callback received = ignore_frame,
        wire::indexed_callback indexed = nullptr
    )
        : state(
              wire::create(
                  true,
                  bounds,
                  nullptr,
                  ignore_frame,
                  ignore_header,
                  ignore_data,
                  received,
                  ignore_close,
                  indexed
              ),
              wire::del
          )
    {
        const wire::setting setting{wire::settings_max_concurrent_streams, 100};
        wire::submit_settings(state.get(), 0, &setting, 1);
        receive(std::string(wire::client_preface) + frame(wire::settings, 0, 0));
        (void)send();
    }

    void receive(std::string_view input)
    {
        CHECK(
            wire::mem_recv(state.get(), reinterpret_cast<const std::uint8_t*>(input.data()), input.size())
            == static_cast<std::ptrdiff_t>(input.size())
        );
    }

    std::string send()
    {
        std::string bytes;
        wire::take_output(state.get(), bytes);
        return bytes;
    }

    void check_goaway(std::uint32_t code)
    {
        CHECK(wire::connection_error(state.get()) == code);
        const auto response = send();
        const auto head = wire::read_frame_header(response);
        REQUIRE(head);
        CHECK(head->type == wire::goaway);
        CHECK(wire::read_uint(std::string_view(response).substr(13, 4)) == code);
    }
};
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
    wire::data_provider body;
    body.buffered = "abcdef";
    wire::submit_trailer(h2.state.get(), 1, {{"x", "end"}});
    wire::submit_response(h2.state.get(), 1, {{":status", "200"}}, &body);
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
        wire::check_timeout(h2.state.get(), std::chrono::steady_clock::now() + bounds.settings_ack_timeout);
        h2.check_goaway(wire::settings_timeout);
    }
    SUBCASE("acknowledged settings")
    {
        h2.receive(frame(wire::settings, 1, 0));
        wire::check_timeout(h2.state.get(), std::chrono::steady_clock::now() + bounds.settings_ack_timeout);
        CHECK(wire::connection_error(h2.state.get()) == wire::no_error);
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
        CHECK(wire::connection_error(h2.state.get()) == wire::no_error);
    }
}

TEST_CASE("HTTP/2 applies RFC 9218 urgency and priority updates to DATA scheduling")
{
    const auto respond = +[](wire::session* state, const wire::frame* frame, void*) -> int
    {
        if (frame->hd.type == wire::headers)
        {
            const pace::http::header_map status{{":status", "200"}};
            wire::data_provider body;
            body.read_callback = +[](wire::session*,
                                     std::int32_t,
                                     std::uint8_t* bytes,
                                     std::size_t,
                                     std::uint32_t* flags,
                                     wire::data_source*,
                                     void*) -> std::ptrdiff_t
            {
                bytes[0] = 1;
                *flags = wire::data_flag_eof;
                return 1;
            };
            return wire::submit_response(state, frame->hd.stream_id, status, &body);
        }
        return 0;
    };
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
    server h2({}, respond);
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
    const auto respond = +[](wire::session* state, const wire::frame* frame, void*) -> int
    {
        if (frame->hd.type != wire::headers)
        {
            return 0;
        }
        const auto id = frame->hd.stream_id;
        const pace::http::header_map headers{{":status", "200"}};
        wire::data_provider body;
        body.read_callback = +[](wire::session*,
                                 std::int32_t,
                                 std::uint8_t*,
                                 std::size_t capacity,
                                 std::uint32_t* flags,
                                 wire::data_source*,
                                 void*) -> std::ptrdiff_t
        {
            CHECK(capacity == 0);
            *flags = wire::data_flag_eof;
            return 0;
        };
        const auto result = wire::submit_response(state, id, headers, &body);
        wire::mark_data_finished(state, id);
        return result;
    };
    server h2({}, respond);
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
    REQUIRE(wire::connection_error(h2.state.get()) == wire::no_error);
    h2.receive(frame(wire::settings, 1, 0));
    SUBCASE("peer sends a size update")
    {
        h2.receive(frame(wire::headers, 5, 5, hex("20") + std::string(get_block)));
        CHECK(wire::connection_error(h2.state.get()) == wire::no_error);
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
    CHECK(wire::connection_error(h2.state.get()) == wire::no_error);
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
    auto provide = [](wire::session*,
                      std::int32_t,
                      std::uint8_t*,
                      std::size_t size,
                      std::uint32_t* flags,
                      wire::data_source* source,
                      void*) -> std::ptrdiff_t
    {
        auto& remaining = *static_cast<std::size_t*>(source->ptr);
        const auto count = std::min(size, remaining);
        remaining -= count;
        if (remaining == 0)
        {
            *flags |= wire::data_flag_eof;
        }
        return static_cast<std::ptrdiff_t>(count);
    };
    std::size_t large = 192 * 1024, small = 1;
    const wire::data_provider first{{&large}, provide}, second{{&small}, provide};
    const pace::http::header_map response{{":status", "200"}};
    wire::submit_response(h2.state.get(), 1, response, &first);
    wire::submit_response(h2.state.get(), 3, response, &second);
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

TEST_CASE("gathered HTTP/2 DATA survives stream retirement and short writes within every slice")
{
    server h2;
    std::string expected;
    wire::output_batch batch;
    for (const auto id : {1, 3, 5})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& stream = wire::open_streams(h2.state.get()).at(id);
        stream.outgoing.assign(4096, static_cast<char>(id));
        wire::data_provider provider{.buffered = stream.outgoing};
        wire::submit_response(h2.state.get(), id, {{":status", "200"}}, &provider);
        expected += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
    }
    for (const auto id : {1, 3, 5})
    {
        expected += frame(wire::data, wire::flag_end_stream, id, std::string(4096, static_cast<char>(id)));
    }
    wire::take_output(h2.state.get(), batch);
    REQUIRE(wire::open_streams(h2.state.get()).empty());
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

TEST_CASE("gathered DATA counts toward the HTTP/2 output limit before another frame is admitted")
{
    limits bounds;
    bounds.max_queued_output_bytes = 5500;
    server h2(bounds);
    for (const auto id : {1, 3})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& stream = wire::open_streams(h2.state.get()).at(id);
        stream.outgoing.assign(4096, 'x');
        wire::data_provider provider{.buffered = stream.outgoing};
        wire::submit_response(h2.state.get(), id, {{":status", "200"}}, &provider);
    }
    wire::output_batch batch;
    wire::take_output(h2.state.get(), batch);
    CHECK(batch.bodies.empty());
    CHECK(batch.payload_bytes == 0);
    CHECK(wire::output_blocked(h2.state.get()));
    REQUIRE(wire::read_frame_header(batch.bytes));
    CHECK(wire::read_frame_header(batch.bytes)->type == wire::goaway);
}

TEST_CASE("repeated request fields respect stream flags, priority overrides and HPACK table changes")
{
    const auto indexed =
        +[](wire::session*, const wire::frame*, std::span<indexed_field>&, std::size_t, void*) { return 0; };
    server h2({}, ignore_frame, indexed);
    const auto send = [&](int id, int flags, std::string_view block)
    { h2.receive(frame(wire::headers, static_cast<std::uint8_t>(flags), id, block)); };
    // Insert content-length: 1 at dynamic index 62, then use it on successive open requests.
    send(1, 4, std::string(get_block) + hex("5c0131"));
    const auto replay = std::string(get_block) + hex("be");
    send(3, 4, replay);
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000005") + "u=1"));
    send(5, 4, replay);
    auto& streams = wire::open_streams(h2.state.get());
    REQUIRE(streams.at(5).content_length == 1);
    CHECK(streams.at(5).priority.urgency == 1);
    send(7, 5, replay);
    CHECK_FALSE(streams.contains(7));
    // An insertion changes the meaning of the same compressed octets.
    send(9, 4, std::string(get_block) + hex("5c0132"));
    send(11, 4, replay);
    CHECK(streams.at(11).content_length == 2);
    CHECK(wire::connection_error(h2.state.get()) == wire::no_error);
}

TEST_CASE("a TCP batch keeps its granted DATA prefix after a reset releases the unsent suffix")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400000080")));
    (void)h2.send();
    h2.receive(frame(wire::headers, 5, 1, get_block));
    auto& stream = wire::open_streams(h2.state.get()).at(1);
    stream.outgoing = std::string(128, 'a') + std::string(512, 'b');
    wire::data_provider provider{.buffered = stream.outgoing};
    wire::submit_response(h2.state.get(), 1, {{":status", "200"}}, &provider);
    wire::output_batch first;
    wire::take_output(h2.state.get(), first);
    REQUIRE(first.bodies.size() == 1);
    CHECK(first.bodies.front().bytes() == std::string(128, 'a'));
    h2.receive(frame(wire::window_update, 0, 1, hex("00000040")));
    wire::output_batch second;
    wire::take_output(h2.state.get(), second);
    REQUIRE(second.bodies.size() == 1);
    CHECK(second.bodies.front().owner == first.bodies.front().owner);
    h2.receive(frame(wire::rst_stream, 0, 1, hex("00000008")));
    REQUIRE(wire::open_streams(h2.state.get()).empty());
    CHECK(first.bodies.front().bytes() == std::string(128, 'a'));
    CHECK(second.bodies.front().bytes() == std::string(64, 'b'));
}

TEST_CASE("acknowledging a smaller HPACK table invalidates a previously validated request block")
{
    const auto indexed =
        +[](wire::session*, const wire::frame*, std::span<indexed_field>&, std::size_t, void*) { return 0; };
    limits bounds;
    bounds.max_dynamic_table_bytes = 0;
    server h2(bounds, ignore_frame, indexed);
    h2.receive(frame(wire::headers, 5, 1, get_block));
    h2.receive(frame(wire::headers, 5, 3, get_block));
    REQUIRE(wire::connection_error(h2.state.get()) == wire::no_error);
    h2.receive(frame(wire::settings, wire::flag_ack, 0));
    h2.receive(frame(wire::headers, 5, 5, get_block));
    h2.check_goaway(wire::compression_error);
}
