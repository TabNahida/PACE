#include "http3/frame.hpp"
#include "http3/native.hpp"
#include "http3/qpack.hpp"
#include "support/pace_test.hpp"

#include <charconv>
#include <vector>

namespace
{
using pace::http3::qpack;
using namespace pace::http3::wire;

std::string hex(std::string_view text)
{
    std::string bytes;
    while (!text.empty())
    {
        if (text.front() == ' ')
        {
            text.remove_prefix(1);
            continue;
        }
        unsigned value = 0;
        const auto result = std::from_chars(text.data(), text.data() + 2, value, 16);
        REQUIRE(result.ec == std::errc{});
        bytes.push_back(static_cast<char>(value));
        text.remove_prefix(2);
    }
    return bytes;
}

void insert(qpack& codec, const std::string& wire)
{
    auto input = std::string_view(wire);
    while (!input.empty())
    {
        REQUIRE(codec.read_encoder(input));
    }
}

pace::http::header_map decode(qpack& codec, const std::string& wire)
{
    auto input = std::string_view(wire);
    const auto prefix = codec.read_prefix(input);
    return codec.decode(input, prefix, 8192, 100);
}

struct events
{
    std::vector<stream_id> heads, ends;
    pace::http::header_map fields;
    std::vector<std::pair<stream_id, std::uint64_t>> resets;
    std::vector<stream_id> goaway_ids;
    std::size_t data = 0, credit = 0;

    callbacks handlers()
    {
        return {
            [](void* state, stream_id id, pace::http::header_map&& headers, bool)
            {
                auto& self = *static_cast<events*>(state);
                self.heads.push_back(id);
                self.fields = std::move(headers);
            },
            [](void* state, stream_id, std::string_view data)
            {
                static_cast<events*>(state)->data += data.size();
                return std::size_t{0};
            },
            [](void* state, stream_id id) { static_cast<events*>(state)->ends.push_back(id); },
            [](void*, stream_id, std::size_t) {},
            [](void* state, stream_id id, std::uint64_t error)
            { static_cast<events*>(state)->resets.emplace_back(id, error); },
            [](void* state, stream_id id) { static_cast<events*>(state)->goaway_ids.push_back(id); },
            [](void* state, stream_id, std::size_t bytes) { static_cast<events*>(state)->credit += bytes; },
            [](void*, stream_id) { return body_chunk{{}, nullptr, true}; }
        };
    }
};

std::string frame(std::uint64_t type, std::string_view bytes)
{
    std::string result;
    append_frame(result, type, bytes);
    return result;
}

std::uint64_t error_for(engine& connection, stream_id id, std::string_view bytes, bool fin = false)
{
    try
    {
        (void)connection.read(id, bytes, fin);
        return no_error;
    }
    catch (const connection_error& error)
    {
        return error.code;
    }
}

std::string drain(engine& connection, stream_id id)
{
    std::string result;
    for (auto output = connection.write(); output.id >= 0; output = connection.write())
    {
        REQUIRE_FALSE(output.fin);
        std::size_t size = 0;
        for (auto chunk : output.chunks)
        {
            size += chunk.size();
            if (output.id == id)
            {
                result.append(chunk);
            }
        }
        connection.advance(output.id, size);
    }
    return result;
}
} // namespace

TEST_CASE("QPACK Appendix B decodes literal, post-base, duplicate and eviction examples")
{
    qpack decoder(220);
    CHECK(decode(decoder, hex("0000 510b 2f696e6465782e68746d6c"))[0].value == "/index.html");
    insert(decoder, hex("3fbd01 c00f 7777772e6578616d706c652e636f6d c10c 2f73616d706c652f70617468"));
    auto section = decode(decoder, hex("0381 10 11"));
    REQUIRE(section.size() == 2);
    CHECK(section[0].name == ":authority");
    CHECK(section[0].value == "www.example.com");
    CHECK(section[1].name == ":path");
    CHECK(section[1].value == "/sample/path");
    std::string feedback;
    decoder.acknowledge(4, 2, feedback);
    CHECK(feedback == hex("84"));

    insert(decoder, hex("4a637573746f6d2d6b6579 0c637573746f6d2d76616c7565"));
    feedback.clear();
    decoder.report_inserts(feedback);
    CHECK(feedback == hex("01"));
    auto delayed = hex("0500 80 c1 81");
    auto block = std::string_view(delayed);
    const auto prefix = decoder.read_prefix(block);
    CHECK(prefix.required == 4);
    CHECK(decoder.insert_count() == 3);
    feedback.clear();
    decoder.cancel(8, feedback);
    CHECK(feedback == hex("48"));
    insert(decoder, hex("02"));
    CHECK(decoder.decode(block, prefix, 8192, 100)[2].value == "custom-value");
    insert(decoder, hex("81 0d637573746f6d2d76616c756532"));
    CHECK(decode(decoder, hex("0600 80"))[0].value == "custom-value2");
    CHECK_THROWS_AS(decode(decoder, hex("0200 80")), const qpack::error&);
}

TEST_CASE("QPACK encoder respects the blocked count and never indexes marked fields")
{
    qpack encoder(512), decoder(512);
    encoder.peer_settings(512, 1);
    const pace::http::header_map fields{
        {"x-test", "a long value worth a dynamic index"},
        {"cookie", "test=secret", true}
    };
    std::string encoder_wire, decoder_wire;
    const auto first = encoder.encode(0, fields, encoder_wire, 1024);
    CHECK(encoder.blocked_count() == 1);
    const auto second = encoder.encode(4, fields, encoder_wire, 1024);
    auto waiting = std::string_view(first), available = std::string_view(second);
    const auto waiting_prefix = decoder.read_prefix(waiting);
    CHECK(waiting_prefix.required == 1);
    CHECK(decoder.read_prefix(available).required == 0);
    insert(decoder, encoder_wire);
    auto decoded = decoder.decode(waiting, waiting_prefix, 8192, 100);
    REQUIRE(decoded.size() == 2);
    CHECK(decoded[0].value == fields[0].value);
    CHECK(decoded[1].never_index);
    CHECK(decoded[1].value == fields[1].value);
    decoder.cancel(0, decoder_wire);
    auto feedback = std::string_view(decoder_wire);
    CHECK(encoder.read_decoder(feedback));
    CHECK(encoder.blocked_count() == 0);
    decoder_wire.clear();
    decoder.report_inserts(decoder_wire);
    feedback = decoder_wire;
    CHECK_THROWS_AS(encoder.read_decoder(feedback), const qpack::error&);
    encoder.advance_encoder(encoder_wire.size() - 1);
    CHECK_THROWS_AS(encoder.read_decoder(feedback), const qpack::error&);
    encoder.advance_encoder(1);
    encoder_wire.clear();
    CHECK(encoder.read_decoder(feedback));
    auto third = encoder.encode(8, fields, encoder_wire, 1024);
    auto third_view = std::string_view(third);
    CHECK(decoder.read_prefix(third_view).required == 1);
    CHECK(encoder.blocked_count() == 0);
    CHECK(decode(decoder, third)[1].never_index);
}

TEST_CASE("HTTP/3 native engine maps connection errors to application codes")
{
    const auto settings = hex("000400");
    auto verify = [&](bool server, std::string input, std::uint64_t code, stream_id stream = 2, bool fin = false)
    {
        CAPTURE(code);
        events calls;
        engine conn(server, {}, &calls, calls.handlers());
        conn.bind(server ? std::array<stream_id, 3>{3, 7, 11} : std::array<stream_id, 3>{2, 6, 10});
        CHECK(error_for(conn, stream, input, fin) == code);
    };
    verify(true, hex("000700"), missing_settings);
    verify(true, settings + hex("0400"), frame_unexpected);
    verify(true, settings + hex("0100"), frame_unexpected);
    verify(true, settings + hex("0800"), frame_unexpected);
    verify(true, hex("0004020200"), settings_error);
    verify(true, hex("0004020801"), no_error);
    verify(true, hex("0004020802"), settings_error);
    verify(false, hex("0004020802"), settings_error, 3);
    verify(true, hex("00040401000100"), settings_error);
    verify(true, hex("00040101"), frame_error);
    verify(true, settings + hex("07020001"), frame_error);
    verify(true, settings + hex("070101070102"), id_error);
    verify(true, settings + hex("0d01010d0100"), id_error);
    verify(true, settings + hex("030100"), id_error);
    verify(true, settings, closed_critical_stream, 2, true);
    verify(true, hex("02"), closed_critical_stream, 6, true);
    verify(true, hex("03"), closed_critical_stream, 10, true);
    verify(true, hex("01"), stream_creation_error, 2);
    verify(false, hex("01"), id_error, 3);
    verify(false, settings + hex("0d0100"), frame_unexpected, 3);
    verify(false, settings + hex("070101"), id_error, 3);
    verify(false, settings + hex("030100"), id_error, 3);
    verify(true, settings + frame(0xf0700, hex("02")), id_error);
    verify(true, settings + frame(0xf0701, hex("00")), id_error);
    verify(false, settings + frame(0xf0700, hex("00")), frame_unexpected, 3);
    verify(false, frame(1, hex("0000d9")), stream_creation_error, 1);
    verify(true, hex("0500"), frame_unexpected, 0);
    verify(true, hex("000480100001"), excessive_load);
    verify(true, hex("2101"), frame_error, 0, true);
    verify(true, hex("0000"), frame_unexpected, 0);
    verify(true, hex("0400"), frame_unexpected, 0);
    verify(true, hex("010100"), 0x200, 0);
    verify(true, hex("0201"), 0x201, 6);
    verify(true, hex("0300"), 0x202, 10);
    verify(true, hex("0380"), 0x202, 10);

    events calls;
    engine conn(true, {}, &calls, calls.handlers());
    conn.bind({3, 7, 11});
    CHECK(error_for(conn, 2, settings) == no_error);
    CHECK(error_for(conn, 6, settings) == stream_creation_error);
    CHECK_THROWS_AS(conn.peer_reset(2), const connection_error&);
    CHECK(error_for(conn, 14, hex("21123456"), true) == no_error);

    std::string unexpected = frame(1, hex("0000d1")) + frame(1, hex("0000"));
    CHECK(error_for(conn, 0, unexpected + frame(0, "late")) == frame_unexpected);
    std::string priorities;
    for (std::uint64_t i = 1; i <= 33; ++i)
    {
        std::string id;
        write_varint(id, i * 4);
        append_frame(priorities, 0xf0700, id);
    }
    CHECK(error_for(conn, 2, priorities) == excessive_load);
}

TEST_CASE("HTTP/3 buffers and resumes a QPACK-blocked section, then cancels the next stream")
{
    events calls;
    pace::http3::limits bounds;
    bounds.max_dynamic_table_bytes = 220;
    bounds.max_qpack_blocked_streams = 1;
    engine conn(true, bounds, &calls, calls.handlers());
    conn.bind({3, 7, 11});
    (void)drain(conn, 11);
    const auto request = frame(1, hex("0381 10 11")) + frame(0, "body");
    CHECK_FALSE(conn.blocked_input(0));
    CHECK(conn.read(0, request, true) == request.size() - 6);
    CHECK(conn.blocked_input(0));
    CHECK_FALSE(conn.blocked_input(4));
    CHECK(calls.heads.empty());
    CHECK(error_for(conn, 4, request) == 0x200);
    (void)conn.read(6, hex("02 3fbd01 c00f 7777772e6578616d706c652e636f6d"), false);
    CHECK(conn.blocked_input(0));
    (void)conn.read(6, hex("c10c 2f73616d706c652f70617468"), false);
    CHECK_FALSE(conn.blocked_input(0));
    CHECK(calls.heads == std::vector<stream_id>{0});
    CHECK(calls.ends == std::vector<stream_id>{0});
    CHECK(calls.credit == 2);
    CHECK(calls.data == 4);
    CHECK(drain(conn, 11) == hex("01 80"));

    const auto delayed = frame(1, hex("0400 80"));
    (void)conn.read(8, delayed, false);
    CHECK(conn.blocked_input(8));
    conn.close(8, request_cancelled);
    CHECK_FALSE(conn.blocked_input(8));
    CHECK(drain(conn, 11) == hex("48"));
}

TEST_CASE("HTTP/3 graceful GOAWAY goes on the control stream with a nonincreasing identifier")
{
    events calls;
    engine sender(true, {}, &calls, calls.handlers());
    sender.bind({3, 7, 11});
    sender.submit_goaway(100);
    sender.submit_goaway(104);
    sender.submit_goaway(4);
    const auto bytes = drain(sender, 3);
    engine receiver(false, {}, &calls, calls.handlers());
    receiver.bind({2, 6, 10});
    for (const auto& byte : bytes)
    {
        CHECK(error_for(receiver, 3, std::string_view(&byte, 1)) == no_error);
    }
    CHECK(calls.goaway_ids == std::vector<stream_id>{100, 4});
}

TEST_CASE("HTTP/3 priority updates reserve a turn for waiting lower-priority streams")
{
    events calls;
    auto cb = calls.handlers();
    const std::string body(128 * 1024, 'a');

    struct scheduling_state
    {
        events& calls;
        const std::string& body;
    } state{calls, body};

    cb.headers = [](void* opaque, stream_id id, pace::http::header_map&&, bool)
    { static_cast<scheduling_state*>(opaque)->calls.heads.push_back(id); };
    cb.body = [](void* opaque, stream_id)
    { return body_chunk{static_cast<scheduling_state*>(opaque)->body, nullptr, true}; };

    engine conn(true, {}, &state, cb);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    std::string update;
    write_varint(update, 4);
    update.append("u=0, i");
    (void)conn.read(2, hex("000400") + frame(0xf0700, update), false);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    (void)conn.read(0, request, false);
    (void)conn.read(4, request, false);
    const pace::http::header_map head{{":status", "200"}};
    conn.submit(0, head, true);
    conn.submit(4, head, true);
    const auto consume = [&](output write)
    {
        std::size_t count = 0;
        for (const auto chunk : write.chunks)
        {
            count += chunk.size();
        }
        conn.advance(write.id, count);
    };
    auto write = conn.write();
    REQUIRE(write.id == 4);
    for (unsigned i = 0; i < 4; ++i)
    {
        REQUIRE(write.id == 4);
        REQUIRE(write.chunks[1].size() == 16384);
        consume(write);
        write = conn.write();
    }
    CHECK(write.id == 0);
}

TEST_CASE("HTTP/3 bounds blocked field bytes and queued control output independently")
{
    events calls;
    pace::http3::limits bounds;
    bounds.max_qpack_blocked_bytes = 1;
    bounds.max_control_bytes = 256;
    engine conn(true, bounds, &calls, calls.handlers());
    conn.bind({3, 7, 11});
    CHECK(error_for(conn, 0, frame(1, hex("0381 10 11"))) == no_error);
    REQUIRE(calls.resets.size() == 1);
    CHECK(calls.resets[0].second == excessive_load);
    conn.close(0, excessive_load);
    CHECK(drain(conn, 11) == hex("03 40"));
    CHECK(error_for(conn, 4, frame(1, hex("0000 d1"))) == no_error);
    CHECK(calls.heads == std::vector<stream_id>{4});
    CHECK_THROWS_AS(conn.submit_priority(4, std::string(256, 'x')), const connection_error&);
}

TEST_CASE("QPACK checks a large indexed field against the decoded section budget")
{
    qpack encoder(32 * 1024), decoder(32 * 1024);
    encoder.peer_settings(32 * 1024, 1);
    const pace::http::header_map fields{{"x-large", std::string(5000, 'a')}};
    std::string encoder_wire;
    const auto encoded = encoder.encode(0, fields, encoder_wire, 32 * 1024);
    insert(decoder, encoder_wire);
    auto block = std::string_view(encoded);
    const auto prefix = decoder.read_prefix(block);
    REQUIRE(prefix.required == 1);
    try
    {
        (void)decoder.decode(block, prefix, 4096, 100);
        FAIL("large indexed field exceeded the decoded budget");
    }
    catch (const qpack::error& error)
    {
        CHECK(error.code == qpack::error_code::field_limit);
    }
    CHECK(decoder.decode(block, prefix, 8192, 100)[0].value == fields[0].value);
}
