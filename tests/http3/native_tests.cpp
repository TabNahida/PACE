#include <pace/runtime/io_context.hpp>
#include <pace/runtime/run.hpp>
#include "http/field_compression.hpp"
#include "http/header_storage.hpp"
#include "http/multiplex_fields.hpp"
#include "http3/frame.hpp"
#include "http3/native.hpp"
#include "http3/qpack.hpp"
#include "quic/driver.hpp"
#include "runtime/resource_limits.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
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
    // The whole body of every response.
    std::string_view body;
    bool large_frames = false;
    std::shared_ptr<const std::string> file;

    void on_headers(stream_id id, pace::http::header_map&& headers, bool)
    {
        heads.push_back(id);
        fields = std::move(headers);
    }

    std::size_t on_data(stream_id, std::string_view bytes)
    {
        data += bytes.size();
        return 0;
    }

    void on_end_stream(stream_id id)
    {
        ends.push_back(id);
    }

    void on_output_consumed(stream_id, std::size_t)
    {
    }

    void on_reset(stream_id id, std::uint64_t error)
    {
        resets.emplace_back(id, error);
    }

    void on_goaway(stream_id id)
    {
        goaway_ids.push_back(id);
    }

    void on_credit(stream_id, std::size_t bytes)
    {
        credit += bytes;
    }

    body_chunk provide(stream_id)
    {
        return {body, nullptr, true, false, large_frames, file ? &file : nullptr};
    }
};

std::string frame(std::uint64_t type, std::string_view bytes)
{
    std::string result;
    append_frame(result, type, bytes);
    return result;
}

template <class Handler>
std::uint64_t error_for(engine<Handler>& connection, stream_id id, std::string_view bytes, bool fin = false)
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

template <class Handler>
std::string drain(engine<Handler>& connection, stream_id id)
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

TEST_CASE("HTTP/3 completed input stays quiet only while all end signals are clear")
{
    using pace::quic::detail::driver;
    pace::quic::detail::stream_end_flags flags;
    const driver::signal_watch watch{&flags};
    CHECK(watch.quiet());
    for (unsigned mask = 0; mask < 8; ++mask)
    {
        flags.fin_acked = (mask & 1) != 0;
        flags.send_reset = (mask & 2) != 0;
        flags.receive_reset = (mask & 4) != 0;
        CHECK(watch.quiet() == (mask == 0));
        flags.fin_acked = true;
        CHECK_FALSE(watch.quiet());
        CHECK(flags.send_reset == ((mask & 2) != 0));
        CHECK(flags.receive_reset == ((mask & 4) != 0));
    }
}

TEST_CASE("HTTP/3 observes STOP, RESET and FIN acknowledgements without probing for input")
{
    using pace::quic::detail::driver;
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            const auto certs = pace::test::certificates();
            pace::tls::config server;
            pace::tls::config client;
            server.identity = pace::crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            client.trust =
                pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            server.alpn = client.alpn = {"h3"};
            pace::quic::listener listener(io, {"127.0.0.1", 0}, server);
            auto caller = co_await pace::quic::connect(client, listener.local_endpoint(), "localhost");
            auto peer = co_await listener.accept();
            auto request = co_await caller.open_stream();
            co_await request.write_all(pace::as_bytes("x"));
            CHECK_FALSE(driver::signal_watch{}.quiet());
            const auto request_end = driver::watch_signals(request);
            CHECK(request_end.quiet());
            CHECK(driver::signal_limit(caller) <= request.id());
            request.finish_write();
            auto response = co_await peer.accept_stream();
            std::array<std::byte, 1> scratch{};
            CHECK(co_await response.read_some(scratch) == 1);
            CHECK(co_await response.read_some(scratch) == 0);
            CHECK(driver::inspect_input(response).readable);
            const auto response_end = driver::watch_signals(response);
            CHECK(response_end.quiet());
            const auto quiet = driver::inspect_signals(response);
            CHECK_FALSE(quiet.readable);
            CHECK_FALSE(quiet.reset_or_stop);
            while (!driver::send_complete(request))
            {
                co_await driver::wait_events(request);
            }
            CHECK(driver::inspect_signals(request).write_fin_acked);
            CHECK_FALSE(request_end.quiet());
            CHECK(driver::signal_limit(caller) > request.id());

            // Even after the request FIN, the caller can cancel the response with code zero.
            request.stop_sending(0);
            while (!driver::peer_stop(response))
            {
                co_await driver::wait_events(response);
            }
            CHECK(driver::inspect_signals(response).reset_or_stop);
            CHECK_FALSE(response_end.quiet());
            CHECK(driver::signal_limit(peer) > response.id());
            CHECK(driver::peer_stop(response) == 0U);

            // A receive-only stream can observe RESET_STREAM without STOP_SENDING.
            auto send = co_await caller.open_stream(pace::quic::stream_type::unidirectional);
            co_await send.write_all(pace::as_bytes("y"));
            auto receive = co_await peer.accept_stream();
            CHECK_FALSE(driver::inspect_signals(receive).readable);
            CHECK(driver::inspect_input(receive).readable);
            const auto receive_end = driver::watch_signals(receive);
            CHECK(receive_end.quiet());
            // A local reset wakes the conservative scan, without becoming
            // a RESET_STREAM or STOP_SENDING from the peer.
            const auto sender_end = driver::watch_signals(send);
            CHECK(sender_end.quiet());
            send.reset(request_cancelled);
            CHECK_FALSE(sender_end.quiet());
            CHECK(driver::signal_limit(caller) > send.id());
            CHECK_FALSE(driver::inspect_signals(send).reset_or_stop);
            while (!driver::peer_reset(receive))
            {
                co_await driver::wait_events(receive);
            }
            CHECK(driver::inspect_signals(receive).reset_or_stop);
            CHECK_FALSE(receive_end.quiet());
            CHECK(driver::signal_limit(peer) > receive.id());
            CHECK(driver::peer_reset(receive) == request_cancelled);
            CHECK_FALSE(driver::peer_stop(receive));
        }
    );
}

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

TEST_CASE("QPACK encoder reports only complete insertions across short writes and eviction")
{
    qpack encoder(512);
    qpack decoder(512);
    encoder.peer_settings(512, 0);
    std::string wire;
    for (std::uint64_t round = 0; round < 6; ++round)
    {
        std::array<std::size_t, 5> ends{};
        for (std::size_t i = 0; i < ends.size(); ++i)
        {
            const auto id = (round * ends.size() + i) * 4;
            const pace::http::header_map fields{{"x-extra", std::string(40, 'a') + std::to_string(id)}};
            (void)encoder.encode(id, fields, wire, 1024);
            ends[i] = wire.size();
        }
        std::size_t offset = 0;
        for (const auto end : ends)
        {
            REQUIRE(end > offset + 1);
            const auto count = end - offset;
            insert(decoder, wire.substr(offset, count));
            std::string feedback;
            decoder.report_inserts(feedback);
            std::string_view update(feedback);
            encoder.advance_encoder(count - 1);
            CHECK_THROWS_AS(encoder.read_decoder(update), const qpack::error&);
            encoder.advance_encoder(1);
            REQUIRE(encoder.read_decoder(update));
            REQUIRE(update.empty());
            offset = end;
        }
        wire.clear();
    }
    CHECK(decoder.eviction_count() > 0);
}

TEST_CASE("QPACK accepts more insertions while a partially sent instruction still waits")
{
    qpack encoder(1024);
    encoder.peer_settings(1024, 0);
    std::string wire;
    const auto append = [&](std::uint64_t index)
    {
        const pace::http::header_map fields{{"x-extra", std::string(40, 'b') + std::to_string(index)}};
        const auto before = wire.size();
        (void)encoder.encode(4 * index, fields, wire, 1024);
        REQUIRE(wire.size() > before + 1);
        return wire.size() - before;
    };
    auto remaining = append(0);
    for (unsigned i = 1; i <= 15; ++i)
    {
        const auto size = append(i);
        encoder.advance_encoder(remaining + 1);
        wire.erase(0, remaining + 1);
        std::string_view increment("\x01");
        REQUIRE(encoder.read_decoder(increment));
        increment = "\x01";
        CHECK_THROWS_AS(encoder.read_decoder(increment), const qpack::error&);
        remaining = size - 1;
    }
    encoder.advance_encoder(remaining);
    std::string_view increment("\x01");
    REQUIRE(encoder.read_decoder(increment));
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
        engine<events> conn(server, {}, calls);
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
    engine<events> conn(true, {}, calls);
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
    engine<events> conn(true, bounds, calls);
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

TEST_CASE("HTTP/3 resumes blocked streams by ID after out-of-order arrivals and cancellation")
{
    events calls;
    pace::http3::limits bounds;
    bounds.max_dynamic_table_bytes = 220;
    bounds.max_qpack_blocked_streams = 64;
    bounds.max_concurrent_streams = 64;
    engine<events> conn(true, bounds, calls);
    conn.bind({3, 7, 11});
    const auto request = frame(1, hex("0381 10 11")) + frame(0, "data");
    for (stream_id i = 0; i < 64; ++i)
    {
        const auto id = (i * 37 % 64) * 4;
        (void)conn.read(id, request, true);
        REQUIRE(conn.blocked_input(id));
    }
    CHECK(calls.heads.empty());
    std::vector<stream_id> expected;
    for (stream_id i = 0; i < 64; ++i)
    {
        if (i % 5 == 0)
        {
            conn.close(i * 4, request_cancelled);
        }
        else
        {
            expected.push_back(i * 4);
        }
    }
    (void)conn.read(6, hex("02 3fbd01 c00f 7777772e6578616d706c652e636f6d c10c 2f73616d706c652f70617468"), false);
    CHECK(calls.heads == expected);
    CHECK(calls.ends == expected);
    CHECK(calls.data == expected.size() * 4);
    for (const auto id : expected)
    {
        CHECK_FALSE(conn.blocked_input(id));
        conn.close(id, no_error);
    }
}

TEST_CASE("HTTP/3 owns a blocked HEADERS payload after the receive buffer is reused")
{
    events calls;
    engine<events> conn(true, {.max_dynamic_table_bytes = 220}, calls);
    std::string bytes = frame(1, hex("0280 10")) + frame(0, "data");
    SUBCASE("headers and DATA in one read")
    {
        (void)conn.read(0, bytes, true);
    }
    SUBCASE("prefix and fields in separate reads")
    {
        (void)conn.read(0, std::string_view(bytes).substr(0, 3), false);
        (void)conn.read(0, std::string_view(bytes).substr(3), true);
    }
    REQUIRE(conn.blocked_input(0));
    bytes.assign(bytes.size(), 'x');
    (void)conn.read(6, hex("02 3fbd01 c003 616263"), false);
    REQUIRE_FALSE(conn.blocked_input(0));
    REQUIRE(calls.fields.size() == 1);
    CHECK(calls.fields[0].name == ":authority");
    CHECK(calls.fields[0].value == "abc");
    CHECK(calls.data == 4);
    CHECK(calls.ends == std::vector<stream_id>{0});
}

TEST_CASE("HTTP/3 graceful GOAWAY goes on the control stream with a nonincreasing identifier")
{
    events calls;
    engine<events> sender(true, {}, calls);
    sender.bind({3, 7, 11});
    sender.submit_goaway(100);
    sender.submit_goaway(104);
    sender.submit_goaway(4);
    const auto bytes = drain(sender, 3);
    engine<events> receiver(false, {}, calls);
    receiver.bind({2, 6, 10});
    for (const auto& byte : bytes)
    {
        CHECK(error_for(receiver, 3, std::string_view(&byte, 1)) == no_error);
    }
    CHECK(calls.goaway_ids == std::vector<stream_id>{100, 4});
}

TEST_CASE("HTTP/3 stream lookup preserves live references, order and sparse IDs across bursts")
{
    using table = pace::http3::stream_table<std::string>;
    pace::http3::stream_nodes nodes(8);
    table streams{nodes};
    const auto& view = streams;
    constexpr stream_id high = (stream_id{1} << 62) - 4;
    const auto saved = streams.try_emplace(8, "kept").first;
    const auto* stable = &saved->second;
    streams[high] = "sparse";
    for (stream_id id = stream_id{300} * 4; id >= 0; id -= 4)
    {
        streams.try_emplace(id, std::to_string(id));
    }
    streams[7] = "control";
    std::string duplicate = "ignored";
    CHECK_FALSE(streams.try_emplace(8, std::move(duplicate)).second);
    CHECK(duplicate == "ignored");
    CHECK(saved == view.find(8));
    CHECK(&view.at(8) == stable);
    CHECK(view.at(8) == "kept");
    CHECK(view.at(high) == "sparse");
    CHECK(view.size() == 303);
    CHECK(streams.lower_bound(-1)->first == 0);
    CHECK(streams.lower_bound(5)->first == 7);
    CHECK(streams.lower_bound(8) == saved);
    CHECK(streams.lower_bound(9)->first == 12);
    CHECK(streams.lower_bound(high - 1)->first == high);
    CHECK(streams.lower_bound(high + 1) == streams.end());
    CHECK(std::ranges::is_sorted(view, {}, [](const auto& row) { return row.first; }));
    for (auto it = streams.begin(); it != streams.end();)
    {
        const auto current = it++;
        if (current->first != 7 && current->first != high && current != saved)
        {
            streams.erase(current);
        }
    }
    CHECK(view.size() == 3);
    CHECK(view.contains(7));
    CHECK(view.find(4) == view.end());
    CHECK_THROWS_AS(view.at(4), const std::out_of_range&);
    CHECK(streams.lower_bound(0)->first == 7);
    CHECK(streams.lower_bound(8) == saved);
    CHECK(streams.lower_bound(9)->first == high);
    CHECK(&streams.at(8) == stable);
    streams.erase(7);
    streams.erase(7);
    streams.erase(saved);
    CHECK(view.begin()->first == high);
    streams.erase(high);
    CHECK(view.empty());
    CHECK(view.find(high) == view.end());
}

TEST_CASE("HTTP/3 retires ordered requests without shifting the whole signal index for each stream")
{
    struct watch
    {
        stream_id id = -1;
        std::size_t* moves = nullptr;

        watch() = default;

        watch(stream_id value, std::size_t& counter)
            : id(value)
            , moves(&counter)
        {
        }

        ~watch() = default;
        watch(const watch&) = default;
        watch(watch&&) = default;
        watch& operator=(const watch&) = default;

        watch& operator=(watch&& other) noexcept
        {
            id = std::exchange(other.id, -1);
            moves = std::exchange(other.moves, nullptr);
            if (moves)
            {
                ++*moves;
            }
            return *this;
        }
    };

    std::size_t moves = 0;
    pace::http3::stream_nodes nodes(8);
    pace::http3::stream_table<unsigned, watch> streams{nodes};
    // An ordinary response queue has no pinned control streams. Retiring
    // the front of a full table must not shift the remaining requests.
    for (stream_id id = 0; id < 256; id += 4)
    {
        const auto row = streams.try_emplace(id).first;
        streams.set_hint(row, streams.size() - 1, {id, moves});
    }
    moves = 0;
    while (!streams.empty())
    {
        streams.erase(streams.begin());
    }
    CHECK(moves == 0);
    CHECK(streams.lower_bound(0) == streams.end());

    constexpr std::array<stream_id, 6> control{2, 3, 6, 7, 10, 11};
    for (const auto id : control)
    {
        const auto row = streams.try_emplace(id).first;
        streams.set_hint(row, streams.size() - 1, {id, moves});
    }
    // Keep the control streams alive across several compactions.
    for (stream_id base = 16; base < 1024; base += 256)
    {
        for (stream_id id = base; id < base + 256; id += 4)
        {
            const auto row = streams.try_emplace(id).first;
            streams.set_hint(row, streams.size() - 1, {id, moves});
        }
        moves = 0;
        for (stream_id id = base; id < base + 256; id += 4)
        {
            streams.erase(id);
        }
        CHECK(moves > 0);
        CHECK(moves < 512); // Moving every remaining request would take 2,016 assignments.
        REQUIRE(streams.size() == control.size());
        CHECK_FALSE(streams.contains(0));
        CHECK(streams.lower_bound(0) == streams.begin());
        std::size_t offset = 0;
        const auto done = streams.skip_while(
            streams.begin(),
            offset,
            [&](auto row, const watch& signal) { return signal.id == row->first && signal.id == control[offset]; }
        );
        CHECK(done == streams.end());
        CHECK(offset == control.size());
        streams.try_emplace(4);
        CHECK(streams.lower_bound(4)->first == 4);
        streams.erase(4);
    }
}

TEST_CASE("HTTP/3 batch retirement preserves signal watches, gaps and rows across tree demotion")
{
    using table = pace::http3::stream_table<unsigned, stream_id>;
    pace::http3::stream_nodes nodes(8);
    table streams{nodes};
    streams.erase_batch({});
    for (stream_id id = 0; id < 64; id += 4)
    {
        const auto row = streams.try_emplace(id).first;
        streams.set_hint(row, streams.size() - 1, id);
    }
    streams.erase(0);
    const auto survivor = streams.find(28);
    streams.erase_batch(std::array{streams.find(8), streams.find(12), streams.find(16)});
    streams.erase_batch(std::array{streams.find(32), streams.find(24)});
    REQUIRE(streams.size() == 10);
    CHECK(streams.find(28) == survivor);
    CHECK_FALSE(streams.contains(8));
    CHECK_FALSE(streams.contains(32));
    std::size_t offset = 0;
    const std::array<stream_id, 10> expected{4, 20, 28, 36, 40, 44, 48, 52, 56, 60};
    const auto end = streams.skip_while(
        streams.begin(),
        offset,
        [&](auto row, stream_id id) { return row->first == id && id == expected[offset]; }
    );
    CHECK(end == streams.end());
    CHECK(offset == expected.size());
    std::vector<table::iterator> more;
    for (stream_id id = 64; id < 900; id += 4)
    {
        more.push_back(streams.try_emplace(id).first);
    }
    streams.erase_batch(more);
    REQUIRE(streams.size() == expected.size());
    CHECK(streams.find(28) == survivor);
    CHECK(streams.try_emplace(64).second);
    CHECK(streams.find(64) != streams.end());
}

TEST_CASE("HTTP/3 skips only explicitly watched rows above every end signal")
{
    using table = pace::http3::stream_table<unsigned, bool>;
    pace::http3::stream_nodes nodes(8);
    table streams{nodes};
    for (stream_id id : {0, 4, 8, 12, 16, 20, 24, 28})
    {
        streams.try_emplace(id);
    }
    const auto mark = [&]
    {
        std::size_t offset = 0;
        for (auto it = streams.begin(); it != streams.end(); ++it, ++offset)
        {
            if (it->first != 28)
            {
                streams.set_hint(it, offset, true);
            }
        }
    };
    std::vector<stream_id> checked;
    const auto scan = [&](stream_id limit, stream_id signal = -1)
    {
        checked.clear();
        std::size_t offset = 0;
        const auto it = streams.skip_while(
            streams.begin(),
            offset,
            [&](auto row, bool watched)
            {
                checked.push_back(row->first);
                return watched && row->first != signal;
            },
            limit
        );
        CHECK(offset == static_cast<std::size_t>(std::distance(streams.begin(), it)));
        return it == streams.end() ? stream_id{-1} : it->first;
    };
    mark();
    CHECK(scan(0) == 28);
    CHECK(checked == std::vector<stream_id>{28});
    CHECK(scan(13, 4) == 4);
    CHECK(scan(13, 12) == 12);
    CHECK(scan(13) == 28);
    CHECK(checked == std::vector<stream_id>{0, 4, 8, 12, 28});

    // Erasing both ends preserves the run. Inserting in a gap does not.
    streams.erase(0);
    streams.erase(24);
    CHECK(scan(0) == 28);
    CHECK(checked == std::vector<stream_id>{28});
    const auto extra = streams.try_emplace(6).first;
    CHECK(scan(0) == 6);
    mark();
    CHECK(scan(0) == 28);
    streams.erase(extra);
    CHECK(scan(0) == 28);

    // Tree promotion drops hints. Rebuilding the compact index cannot
    // restore coverage until the remaining rows are marked again.
    for (stream_id id = 32; id < 1000; id += 4)
    {
        streams.try_emplace(id);
    }
    CHECK(scan(0) == 4);
    for (stream_id id = 32; id < 1000; id += 4)
    {
        streams.erase(id);
    }
    CHECK(scan(0) == 4);
    mark();
    CHECK(scan(0) == 28);
    CHECK(checked == std::vector<stream_id>{28});
}

TEST_CASE("HTTP/3 stream scan preserves order across erases, late arrivals and tree fallback")
{
    using table = pace::http3::stream_table<unsigned, bool>;
    pace::http3::stream_nodes nodes(8);
    table streams{nodes};
    for (stream_id id : {0, 4, 12, 16})
    {
        streams.try_emplace(id);
    }
    auto quiet = [](auto, bool flag) { return flag; };
    streams.set_hint(streams.find(0), 0, true);
    streams.set_hint(streams.find(4), 1, true);
    streams.set_hint(streams.find(16), 3, true);
    streams.try_emplace(8);
    std::size_t offset = 0;
    auto it = streams.skip_while(streams.begin(), offset, quiet);
    REQUIRE(it == streams.find(8));
    CHECK(offset == 2);
    auto next = std::next(it);
    streams.erase(it);
    // The next row shifted left. A stale cursor may neither skip nor mark its sibling.
    streams.set_hint(next, ++offset, false);
    CHECK(streams.skip_while(next, offset, quiet) == next);
    offset = 0;
    CHECK(streams.skip_while(streams.begin(), offset, quiet) == next);
    ++offset;
    CHECK(streams.skip_while(std::next(next), offset, quiet) == streams.end());
    for (stream_id id = 20; id < 900; id += 4)
    {
        streams.try_emplace(id);
    }
    offset = 0;
    CHECK(streams.skip_while(streams.begin(), offset, quiet) == streams.begin());
    for (stream_id id = 20; id < 900; id += 4)
    {
        streams.erase(id);
    }
    CHECK(streams.skip_while(streams.begin(), offset, quiet) == streams.begin());
}

TEST_CASE("HTTP/3 stream lookup rolls back a failed open without moving other streams")
{
    struct state
    {
        explicit state(bool fail)
        {
            if (fail)
            {
                throw std::runtime_error("stream init");
            }
        }

        ~state() = default;
        state(const state&) = delete;
        state& operator=(const state&) = delete;
    };

    using table = pace::http3::stream_table<state>;
    pace::http3::stream_nodes nodes(2);
    table streams{nodes};
    const auto saved = streams.try_emplace(0, false).first;
    for (stream_id count : {1, 192, 300})
    {
        for (stream_id id = 0; id < count; ++id)
        {
            streams.try_emplace(id * 4, false);
        }
        CHECK_THROWS_AS(streams.try_emplace(6, true), const std::runtime_error&);
        CHECK_FALSE(streams.contains(6));
        CHECK(streams.size() == static_cast<std::size_t>(count));
        CHECK(streams.find(0) == saved);
        CHECK(streams.try_emplace(6, false).second);
        streams.erase(6);
    }
}

TEST_CASE("HTTP/3 releases only excess stream storage while the connection stays open")
{
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    pace::http3::stream_nodes nodes(8);
    using table = pace::http3::stream_table<unsigned>;
    table streams{nodes};
    const auto saved = streams.try_emplace(0, 42U).first;
    const auto burst = [&](stream_id count)
    {
        for (stream_id n = 1; n <= count; ++n)
        {
            streams.try_emplace(n * 4, 3U);
        }
        for (stream_id n = 1; n <= count; ++n)
        {
            streams.erase(n * 4);
        }
    };
    for (int round = 0; round < 2; ++round)
    {
        burst(32);
        CHECK(nodes.retained() == 8);
        CHECK(worker.poll_timeout(-1) == 0);
        burst(3);
        CHECK(worker.poll_timeout(-1) == 0);
        CHECK(nodes.retained() == 3);
        CHECK(worker.poll_timeout(-1) == -1);
        CHECK(nodes.retained() == 0);
        CHECK(streams.size() == 1);
        CHECK(streams.find(0) == saved);
        CHECK(saved->second == 42);
    }
}

TEST_CASE("HTTP/3 bounds idle stream and scheduler nodes without limiting active streams")
{
    using profile = pace::resource_profile;
    for (const auto& [selected, expected] : std::array{
             std::pair{profile::throughput, 16U},
             std::pair{profile::low_memory, 2U},
             std::pair{profile::low_cpu, 16U},
             std::pair{profile::balanced, 8U},
         })
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io({}, selected);
        const auto budget = pace::detail::limits_for(io.profile()).http3_idle_nodes;
        pace::http3::wire::detail::engine_state state(true, {}, false, budget);
        // Exercise the general scheduler, including its node budget.
        state.set_priority(0, state.streams[0].input, {3, true});
        for (stream_id id = 0; id < 32 * 4; id += 4)
        {
            state.queue_head(id, "head", false);
        }
        CHECK(state.streams.size() == 32);
        CHECK(state.sendable.size() == 32);
        for (stream_id id = 0; id < 32 * 4; id += 4)
        {
            state.close(id, no_error);
        }
        CHECK(state.wire_nodes.retained() == expected);
        CHECK(state.scheduler_nodes.retained() == expected);

        state.set_priority(128, state.streams[128].input, {3, true});
        state.queue_head(128, "next", false);
        CHECK(state.wire_nodes.retained() == expected - 1);
        CHECK(state.scheduler_nodes.retained() == expected - 1);
        state.close(128, no_error);
        CHECK(state.wire_nodes.retained() == expected);
        CHECK(state.scheduler_nodes.retained() == expected);
    }
}

TEST_CASE("HTTP/3 connections share vacant wire nodes without sharing live state")
{
    using pace::http3::stream_nodes;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    stream_nodes pool{stream_nodes::worker_limit};
    detail::engine_state first(true, {}, false, 8, &pool);
    detail::engine_state second(true, {}, false, 8, &pool);
    first.queue_head(0, "live", false);
    for (stream_id id = 4; id <= stream_id{80} * 4; id += 4)
    {
        first.queue_head(id, "temporary", false);
    }
    for (stream_id id = 4; id <= stream_id{80} * 4; id += 4)
    {
        first.close(id, no_error);
    }
    CHECK(pool.retained() == stream_nodes::worker_limit);
    CHECK(first.wire_nodes.retained() == 0);
    CHECK(worker.poll_timeout(-1) == 0);

    // Both connections have a live stream numbered zero. A recycled node
    // must be empty before the other connection schedules its response.
    second.queue_head(0, "other", false);
    CHECK(pool.retained() == stream_nodes::worker_limit - 1);
    CHECK(first.streams.at(0).output.framing.bytes() == "live");
    CHECK(second.streams.at(0).output.framing.bytes() == "other");
    second.close(0, no_error);
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(pool.retained() == 1);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(pool.retained() == 0);
    CHECK(first.streams.at(0).output.framing.bytes() == "live");
    first.close(0, no_error);
    CHECK(pool.retained() == 1);
}

TEST_CASE("HTTP/3 serves ready rows in ID order across gaps, resets and late arrivals")
{
    detail::engine_state state(true, {}, false, 8);
    for (stream_id id : {8, 16, 0, 4})
    {
        state.queue_head(id, "head", false);
    }
    // Inserting idle streams may promote the stream index without moving any row.
    for (stream_id id = 0; id <= 2048; id += 4)
    {
        state.streams.try_emplace(id);
    }
    REQUIRE(state.queued() == 4);
    CHECK(state.sendable.empty());
    CHECK(state.choose().id == 0);
    state.close(4, no_error);
    state.block(8, true);
    state.close(0, no_error);
    CHECK(state.choose().id == 16);
    state.block(8, false);
    state.queue_head(12, "head", false);
    CHECK(state.choose().id == 8);
    state.streams.at(8).output.last_service = 1;
    state.sent_body_bytes = detail::fair_interval;
    CHECK(state.choose().id == 12);
    state.stop_output(12);
    CHECK(state.choose().id == 16);
    state.close(16, no_error);
    state.close(8, no_error);
    CHECK(state.queued() == 0);
    CHECK(state.scheduler_nodes.retained() == 0);
}

TEST_CASE("HTTP/3 hands off the ready front across new streams, a control write and a blocked sibling")
{
    events calls;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    const auto open = [&](stream_id id)
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, false);
    };
    const auto finish = [&](stream_id id)
    {
        auto output = conn.write();
        REQUIRE(output.id == id);
        REQUIRE(output.fin);
        conn.advance(id, output.chunks[0].size());
        conn.close(id, no_error);
    };
    open(0);
    open(8);
    open(12);
    finish(0);
    conn.block(8, true);
    open(4);
    open(16);
    conn.submit_goaway(20);
    auto control = conn.write();
    REQUIRE(control.id == 3);
    conn.advance(3, control.chunks[0].size());
    finish(4);
    conn.close(16, no_error);
    conn.block(8, false);
    finish(8);
    finish(12);
    CHECK(conn.write().id < 0);
}

TEST_CASE("HTTP/3 falls back to priority ordering for sparse and reprioritized responses")
{
    detail::engine_state state(true, {}, false, 8);
    for (stream_id id : {0, 4, 8})
    {
        state.queue_head(id, "head", false);
    }
    state.block(4, true);
    SUBCASE("sparse stream IDs")
    {
        state.queue_head(1'000'000, "head", false);
        CHECK(state.choose().id == 0);
    }
    SUBCASE("a priority change before the next write")
    {
        state.set_priority(8, state.streams.at(8).input, {0, true});
        CHECK(state.choose().id == 8);
        state.block(4, false);
    }
    REQUIRE(state.sendable.size() == 3);
    state.streams.at(0).output.last_service = 9;
    state.streams.at(8).output.last_service = 8;
    state.sent_body_bytes = detail::fair_interval;
    CHECK(state.choose().id != 0);
}

TEST_CASE("HTTP/3 keeps a static HEADERS frame and the first DATA prefix inline until the buffer fills")
{
    detail::output_framing framing;
    const auto head = frame(detail::headers_frame, std::string(119, 'h'));
    std::string prefix;
    write_varint(prefix, detail::data_frame);
    write_varint(prefix, detail::fair_interval);
    framing.append(head);
    framing.append(prefix);
    CHECK(std::holds_alternative<detail::inline_framing>(framing.storage));
    CHECK(framing.bytes() == head + prefix);
    framing.append("x");
    CHECK(std::holds_alternative<std::string>(framing.storage));
    framing.append("more");
    CHECK(framing.bytes() == head + prefix + "xmore");
    framing.clear();
    CHECK(framing.bytes().empty());
    framing.append(prefix);
    CHECK(framing.bytes() == prefix);
    CHECK(std::holds_alternative<detail::inline_framing>(framing.storage));
}

TEST_CASE("HTTP/3 lends a short body to the transport across partial framing and body writes")
{
    events calls;
    static constexpr std::string_view body = "a short body";
    calls.body = body;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    conn.submit(0, {{":status", "200"}}, true);
    auto out = conn.write();
    REQUIRE(out.id == 0);
    REQUIRE(out.fin);
    REQUIRE(out.chunks[1].data() == body.data());
    const auto framing = std::string(out.chunks[0]);
    REQUIRE(framing.size() > 1);
    conn.advance(0, 1);
    out = conn.write();
    CHECK(out.chunks[0] == std::string_view(framing).substr(1));
    CHECK(out.chunks[1] == body);
    conn.advance(0, out.chunks[0].size() + 2);
    out = conn.write();
    CHECK(out.chunks[0].empty());
    CHECK(out.chunks[1] == body.substr(2));
    CHECK(out.fin);
}

TEST_CASE("HTTP/3 repeated generated heads respect changed fields and late peer field limits")
{
    events calls;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    stream_id id = 0;
    auto submit = [&](response_head head)
    {
        conn.submit_generated(id, head, false);
        const auto out = conn.write();
        REQUIRE(out.id == id);
        REQUIRE(out.fin);
        qpack decoder(0);
        auto bytes = out.chunks[0];
        frame_header header;
        REQUIRE(read_frame_header(bytes, header));
        REQUIRE(header.type == 1);
        REQUIRE(header.length == bytes.size());
        const auto decoded = decode(decoder, std::string(bytes));
        const auto fields = head.fields();
        REQUIRE(decoded.size() == fields.size());
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            CHECK(decoded[i].name == fields[i].name);
            CHECK(decoded[i].value == fields[i].value);
        }
        conn.close(id, no_error);
        id += 4;
    };
    submit({200, 64, "application/octet-stream"});
    submit({200, 64, "application/octet-stream"});
    submit({200, 65, "application/octet-stream"});
    submit({201, 65, "text/plain"});
    submit({201, std::numeric_limits<std::uint64_t>::max(), "text/plain"});
    submit({204, {}, {}});
    (void)conn.read(2, hex("00 04 02 06 29"), false); // 41 bytes, one below :status 204.
    conn.submit_generated(id, {204, {}, {}}, false);
    REQUIRE(calls.resets.size() == 1);
    CHECK(calls.resets.front().first == id);
    CHECK(calls.resets.front().second == request_cancelled);
}

TEST_CASE("HTTP/3 reuses only matching static QPACK sections and rechecks late field limits")
{
    events calls;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    stream_id id = 0;
    unsigned builds = 0;
    auto submit = [&](std::size_t length, const pace::http::header_map& extra, bool reuse)
    {
        const auto before = builds;
        conn.submit_generated(
            id,
            {200, length, "text/html"},
            false,
            &extra,
            [&](auto& fields)
            {
                ++builds;
                for (const auto& field : extra)
                {
                    fields.push_back(field);
                }
            }
        );
        CHECK(builds == before + (reuse ? 0 : 1));
        if (calls.resets.empty())
        {
            const auto out = conn.write();
            REQUIRE(out.id == id);
            REQUIRE(out.fin);
            auto bytes = out.chunks[0];
            frame_header header;
            REQUIRE(read_frame_header(bytes, header));
            REQUIRE(header.type == 1);
            REQUIRE(header.length == bytes.size());
            qpack decoder(0);
            const auto decoded = decode(decoder, std::string(bytes));
            REQUIRE(decoded.size() == extra.size() + 3);
            CHECK(decoded[1].value == std::to_string(length));
            for (std::size_t i = 0; i < extra.size(); ++i)
            {
                CHECK(decoded[i + 3].name == extra[i].name);
                CHECK(decoded[i + 3].value == extra[i].value);
                if (extra[i].never_index)
                {
                    CHECK(decoded[i + 3].never_index);
                }
            }
        }
        conn.close(id, no_error);
        id += 4;
    };
    const pace::http::header_map file{{"etag", "abc"}, {"vary", "accept-encoding"}};
    submit(10, file, false);
    submit(11, file, false);
    submit(10, file, true);
    submit(10, {{"etag", "def"}, {"vary", "accept-encoding"}}, false);
    submit(10, {{"vary", "accept-encoding"}, {"etag", "def"}}, false);
    submit(10, {{"vary", "accept-encoding"}, {"etag", "def", true}}, false);
    for (int i = 0; i < 2; ++i)
    {
        submit(11, {{"set-cookie", "secret"}}, false);
        submit(12, {{"x-test", std::string(qpack::min_dynamic_value_size, 'x')}}, false);
    }
    // A shared buffer may also hold application data. Its extra fields
    // are not file metadata, even if they repeat exactly.
    const pace::http::header_map custom{{"etag", "abc"}, {"x-note", "short"}};
    submit(13, custom, false);
    submit(13, custom, pace::http::detail::cache_request_fields);
    submit(42, file, false);
    submit(11, file, true);
    submit(42, file, true);
    // Walk across the end of the table. The ninth collision replaces
    // only the home entry, leaving the other seven candidates usable.
    for (std::size_t i = 0; i < 9; ++i)
    {
        submit(30 + 31 * i, file, false);
    }
    submit(30 + 31 * 8, file, true);
    submit(61, file, true);
    submit(30, file, false);
    submit(30 + 31 * 7, file, true);
    REQUIRE(calls.resets.empty());
    (void)conn.read(2, hex("00 04 02 06 29"), false);
    submit(11, file, true);
    REQUIRE(calls.resets.size() == 1);
    CHECK(calls.resets.front().second == request_cancelled);
}

TEST_CASE("HTTP/3 reuses a validated DATA prefix without retaining response bytes")
{
    events calls;
    calls.body = "one";
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    response_head head{200, 3, "text/plain"};
    constexpr std::string_view date = "Thu, 01 Jan 1970 00:00:00 GMT";
    std::ranges::copy(date, head.date.begin());
    conn.submit_generated(0, head, true);
    auto output = conn.write();
    REQUIRE(output.fin);
    REQUIRE(output.chunks[1] == "one");
    const std::string prefix(output.chunks[0]);
    REQUIRE(prefix.ends_with(hex("00 03")));
    conn.advance(0, prefix.size() + 3);
    conn.close(0, no_error);

    // HEAD advertises the representation length but carries no DATA.
    conn.submit_generated(4, head, false);
    output = conn.write();
    REQUIRE(output.fin);
    CHECK(output.chunks[0] == std::string_view(prefix).substr(0, prefix.size() - 2));
    CHECK(output.chunks[1].empty());
    conn.close(4, no_error);

    std::string body(detail::data_chunk_size + 1, 'n');
    std::string storage;
    CHECK_FALSE(conn.try_buffered(8, 200, "text/plain", date, body, storage));
    body = "two";
    CHECK_FALSE(conn.try_buffered(8, 201, "text/plain", date, body, storage));
    CHECK_FALSE(conn.try_buffered(8, 200, "text/plain", "stale date", body, storage));
    CHECK_FALSE(conn.try_buffered(8, 200, "text/html", date, body, storage));
    CHECK(body == "two");
    REQUIRE(conn.try_buffered(8, 200, "text/plain", date, body, storage));
    output = conn.write();
    REQUIRE(output.id == 8);
    REQUIRE(output.fin);
    CHECK(output.chunks[0] == prefix);
    CHECK(output.chunks[1] == "two");
    conn.advance(8, 2);
    output = conn.write();
    CHECK(output.chunks[0] == std::string_view(prefix).substr(2));
    conn.advance(8, prefix.size() - 1);
    output = conn.write();
    CHECK(output.chunks[0].empty());
    CHECK(output.chunks[1] == "wo");
    CHECK(output.fin);
    conn.close(8, no_error);

    // A later SETTINGS can make even a previously valid head too large.
    (void)conn.read(2, hex("00 04 02 06 29"), false);
    body = "new";
    CHECK(conn.try_buffered(12, 200, "text/plain", date, body, storage));
    REQUIRE(calls.resets.size() == 1);
    CHECK(calls.resets[0].first == 12);
    CHECK(calls.resets[0].second == request_cancelled);
    CHECK(body == "new");
    CHECK_FALSE(conn.has_scheduled_output());
}

TEST_CASE("HTTP/3 emits the current response length and DATA across digit and frame boundaries")
{
    events calls;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    response_head head{200, 1, "text/plain"};
    constexpr std::string_view date = "Thu, 01 Jan 1970 00:00:00 GMT";
    std::ranges::copy(date, head.date.begin());
    stream_id id = 0;
    qpack decoder(0);
    std::size_t previous = 0;
    for (const std::size_t length : {1, 9, 11, 63, 64, 1024, 16383, 16384, 7, 7})
    {
        std::string bytes(length, 'x');
        std::string storage;
        calls.body = bytes;
        const bool accepted = conn.try_buffered(id, head.status, head.content_type, date, bytes, storage);
        if constexpr (pace::http::detail::cache_request_fields)
        {
            CHECK(accepted == (previous == length));
        }
        else
        {
            CHECK(accepted == (previous != 0));
        }
        if (!accepted)
        {
            head.length = length;
            conn.submit_generated(id, head, true);
        }
        const auto output = conn.write();
        REQUIRE(output.id == id);
        CHECK(output.fin);
        auto prefix = output.chunks[0];
        frame_header header;
        REQUIRE(read_frame_header(prefix, header));
        REQUIRE(header.type == 1);
        REQUIRE(header.length <= prefix.size());
        const auto fields = decode(decoder, std::string(prefix.substr(0, header.length)));
        REQUIRE(fields.size() == 4);
        CHECK(fields[0].value == "200");
        CHECK(fields[1].name == "content-length");
        CHECK(fields[1].value == std::to_string(length));
        CHECK(fields[2].value == date);
        CHECK(fields[3].value == "text/plain");
        prefix.remove_prefix(header.length);
        REQUIRE(read_frame_header(prefix, header));
        CHECK(header.type == 0);
        CHECK(header.length == length);
        CHECK(prefix.empty());
        CHECK(output.chunks[1] == std::string(length, 'x'));
        conn.close(id, no_error);
        previous = length;
        id += 4;
    }
}

TEST_CASE("HTTP/3 counts each decimal length and keeps an unfinished informational prefix")
{
    events calls;
    SUBCASE("a longer length crosses the field budget")
    {
        pace::http3::limits limits;
        limits.max_header_bytes = 89; // 42 bytes for :status 200 and 47 for Content-Length 9.
        engine<events> conn(true, limits, calls);
        conn.submit_generated(0, {200, 9, {}}, false);
        conn.close(0, no_error);
        CHECK_THROWS_AS(conn.submit_generated(4, {200, 10, {}}, false), std::invalid_argument);
    }
    SUBCASE("a partially written informational head leaves no inline space")
    {
        engine<events> conn(true, {}, calls);
        response_head head{200, 3, "text/plain"};
        constexpr std::string_view date = "Thu, 01 Jan 1970 00:00:00 GMT";
        std::ranges::copy(date, head.date.begin());
        calls.body = "old";
        conn.submit_generated(0, head, true);
        const auto prefix = std::string(conn.write().chunks[0]);
        conn.close(0, no_error);

        conn.submit_informational(4, {{":status", "103"}, {"x-info", std::string(240, 'x')}});
        auto output = conn.write();
        REQUIRE(output.id == 4);
        const std::string partial(output.chunks[0].substr(3));
        conn.advance(4, 3);
        std::string body = "new";
        std::string storage;
        REQUIRE(conn.try_buffered(4, head.status, head.content_type, date, body, storage));
        output = conn.write();
        CHECK(output.chunks[0] == partial + prefix);
        CHECK(output.chunks[1] == "new");
        CHECK(output.fin);
        conn.close(4, no_error);
    }
}

TEST_CASE("HTTP/3 generated response heads enforce local byte and field limits")
{
    events calls;
    pace::http3::limits bounds;
    bounds.max_header_bytes = 42; // name, value and QPACK overhead for :status 200.
    bounds.max_header_fields = 1;
    engine<events> conn(true, bounds, calls);
    conn.submit_generated(0, {200, {}, {}}, false);
    REQUIRE(conn.write().id == 0);
    conn.close(0, no_error);
    CHECK_THROWS_AS(conn.submit_generated(4, {200, 0, {}}, false), std::invalid_argument);
    CHECK_THROWS_AS(conn.submit_generated(8, {200, {}, std::string(100, 'a')}, false), std::invalid_argument);

    bounds.max_header_bytes = 1024;
    engine<events> one_field(true, bounds, calls);
    CHECK_THROWS_AS(one_field.submit_generated(0, {200, 0, {}}, false), std::invalid_argument);
}

TEST_CASE("HTTP/3 shares a DATA prefix without changing service slices or partial writes")
{
    events calls;
    constexpr auto slice = detail::data_chunk_size;
    constexpr auto turn = detail::fair_interval;
    calls.file = std::make_shared<const std::string>(turn + slice + 33, 's');
    calls.body = *calls.file;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    for (const auto id : {0, 4})
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    }
    auto write = conn.write();
    REQUIRE(write.id == 0);
    REQUIRE(write.backing == &calls.file);
    REQUIRE(write.chunks[1].size() == slice);
    std::string prefix;
    write_varint(prefix, detail::data_frame);
    write_varint(prefix, turn);
    REQUIRE(write.chunks[0].ends_with(prefix));
    // Stop in the length, then in the first scheduling slice.
    conn.advance(0, write.chunks[0].size() - 1);
    write = conn.write();
    REQUIRE(write.chunks[0] == std::string_view(prefix).substr(prefix.size() - 1));
    conn.advance(0, 1 + 17);
    std::size_t sent = 17;
    while (sent < turn)
    {
        write = conn.write();
        REQUIRE(write.id == 0);
        REQUIRE(write.chunks[0].empty());
        REQUIRE(write.backing == &calls.file);
        REQUIRE(write.chunks[1].data() == calls.file->data() + sent);
        REQUIRE(write.chunks[1].size() == slice - sent % slice);
        REQUIRE_FALSE(write.fin);
        sent += write.chunks[1].size();
        conn.advance(0, write.chunks[1].size());
    }
    // The other stream still gets its turn on the original byte budget.
    REQUIRE(conn.write().id == 4);
    conn.block(4, true);
    write = conn.write();
    REQUIRE(write.id == 0);
    prefix.clear();
    write_varint(prefix, detail::data_frame);
    write_varint(prefix, slice + 33);
    REQUIRE(write.chunks[0] == prefix);
    REQUIRE(write.chunks[1].size() == slice);
    conn.advance(0, prefix.size() + slice);
    write = conn.write();
    CHECK(write.chunks[0].empty());
    CHECK(write.chunks[1].size() == 33);
    CHECK(write.fin);
}

TEST_CASE("HTTP/3 combines immutable DATA writes only within credit, service and batch bounds")
{
    constexpr auto slice = detail::data_chunk_size;
    constexpr auto turn = detail::fair_interval;
    events calls;
    calls.file = std::make_shared<const std::string>(turn + slice + 33, 's');
    calls.body = *calls.file;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    for (const auto id : {0, 4})
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    }
    auto write = conn.write();
    REQUIRE(write.id == 0);
    const auto head = write.chunks[0].size();
    const auto room = turn + head;

    SUBCASE("a partial write can stop inside any continuation or the short tail")
    {
        CHECK(conn.extend_body(write, head + 2 * slice - 1, 4) == 0);
        CHECK(write.chunks[1].size() == slice);
        CHECK(conn.extend_body(write, room, 2) == 1);
        CHECK(write.chunks[1].size() == 2 * slice);
        // An unaccepted offer leaves both the data and the service cursor unchanged.
        write = conn.write();
        CHECK(conn.extend_body(write, room, 4) == 3);
        REQUIRE(write.chunks[1].size() == turn);
        CHECK_FALSE(write.fin);
        conn.advance(0, head + slice + 17);
        write = conn.write();
        CHECK(write.chunks[0].empty());
        CHECK(write.chunks[1].data() == calls.file->data() + slice + 17);
        CHECK(write.chunks[1].size() == slice - 17);
        CHECK(conn.extend_body(write, room, 4) == 2);
        CHECK(write.chunks[1].size() == turn - slice - 17);
        conn.advance(0, slice - 17);
        write = conn.write();
        CHECK(conn.extend_body(write, room, 4) == 1);
        REQUIRE(write.chunks[1].size() == 2 * slice);
        conn.advance(0, 2 * slice);
        write = conn.write();
        REQUIRE(write.id == 4);
        CHECK(conn.extend_body(write, room, 4) == 0);
        conn.block(4, true);
        write = conn.write();
        REQUIRE(write.id == 0);
        CHECK(conn.extend_body(write, room, 4) == 1);
        REQUIRE(write.chunks[1].size() == slice + 33);
        CHECK(write.fin);
        conn.advance(0, write.chunks[0].size() + slice + 11);
        write = conn.write();
        CHECK(write.chunks[0].empty());
        CHECK(write.chunks[1].data() == calls.file->data() + turn + slice + 11);
        CHECK(write.chunks[1].size() == 22);
        CHECK(write.fin);
    }

    SUBCASE("a hard limit can join part of a continuation and resume within the same fairness turn")
    {
        REQUIRE(conn.extend_body(write, head + slice + 17, 4, true) == 1);
        REQUIRE(write.chunks[1].size() == slice + 17);
        CHECK_FALSE(write.fin);
        conn.advance(0, head + slice + 17);
        write = conn.write();
        REQUIRE(write.id == 0);
        REQUIRE(write.chunks[1].data() == calls.file->data() + slice + 17);
        REQUIRE(write.chunks[1].size() == slice - 17);
        CHECK(conn.extend_body(write, slice - 16, 1, true) == 0);
        CHECK(conn.extend_body(write, slice - 16, 2) == 0);
        CHECK(conn.extend_body(write, slice - 16, 2, true) == 1);
        REQUIRE(write.chunks[1].size() == slice - 16);
        conn.advance(0, slice - 16);
        write = conn.write();
        CHECK(conn.extend_body(write, room, 4, true) == 1);
        REQUIRE(write.chunks[1].size() == 2 * slice - 1);
        conn.advance(0, 2 * slice - 1);
        CHECK(conn.write().id == 4);
        conn.block(4, true);
        write = conn.write();
        REQUIRE(write.id == 0);
        const auto end = write.chunks[0].size() + slice + 32;
        CHECK(conn.extend_body(write, end, 2, true) == 1);
        CHECK_FALSE(write.fin);
        conn.advance(0, end);
        write = conn.write();
        CHECK(write.chunks[1].size() == 1);
        CHECK(write.chunks[1].data() == calls.file->data() + calls.file->size() - 1);
        CHECK(write.fin);
    }

    SUBCASE("a previous stream consumed part of this fairness interval")
    {
        conn.advance(0, head + 17);
        conn.block(0, true);
        write = conn.write();
        REQUIRE(write.id == 4);
        CHECK(conn.extend_body(write, room, 4) == 2);
        CHECK(write.chunks[1].size() == 3 * slice);
    }

    SUBCASE("incremental streams still rotate after one slice")
    {
        std::string updates = hex("000400");
        for (const auto id : {0, 4})
        {
            std::string update;
            write_varint(update, id);
            update.append("u=0, i");
            append_frame(updates, 0xf0700, update);
        }
        (void)conn.read(2, updates, false);
        write = conn.write();
        REQUIRE(write.id == 0);
        CHECK(conn.extend_body(write, room, 4) == 0);
        conn.advance(0, head + slice);
        CHECK(conn.write().id == 4);
    }
}

TEST_CASE("HTTP/3 joins a short final slice that ends at a fairness boundary")
{
    constexpr auto slice = detail::data_chunk_size;
    constexpr auto turn = detail::fair_interval;
    events calls;
    calls.file = std::make_shared<const std::string>(turn - slice - 33, 's');
    calls.body = *calls.file;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    for (const auto id : {0, 4, 8})
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    }

    auto write = conn.write();
    REQUIRE(write.id == 0);
    REQUIRE(conn.extend_body(write, turn, 4) == 2);
    REQUIRE(write.fin);
    conn.advance(0, write.chunks[0].size() + write.chunks[1].size());
    conn.close(0, no_error);

    calls.file = std::make_shared<const std::string>(slice + 33, 'a');
    calls.body = *calls.file;
    write = conn.write();
    REQUIRE(write.id == 4);
    const auto room = write.chunks[0].size() + slice + 33;
    CHECK(conn.extend_body(write, room - 1, 2) == 0);
    CHECK_FALSE(write.fin);
    REQUIRE(conn.extend_body(write, room, 2) == 1);
    REQUIRE(write.fin);
    CHECK(write.chunks[1].size() == slice + 33);
    conn.advance(4, room);
    conn.close(4, no_error);
    CHECK(conn.write().id == 8);
}

TEST_CASE("HTTP/3 joins solo immutable slices without moving a waiting stream's fairness turn")
{
    constexpr auto slice = detail::data_chunk_size;
    constexpr auto turn = detail::fair_interval;
    events calls;
    calls.file = std::make_shared<const std::string>(4 * turn + 39, 's');
    calls.body = *calls.file;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    const auto submit = [&](stream_id id)
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    };
    submit(0);
    auto write = conn.write();
    const auto prefix = write.chunks[0].size();
    REQUIRE(write.chunks[1].size() == slice);
    CHECK(conn.extend_body(write, prefix + 4 * turn, 1) == 0);
    REQUIRE(conn.extend_body(write, prefix + 4 * turn, 16) == 15);
    CHECK(write.chunks[1].size() == 4 * turn);
    CHECK_FALSE(write.fin);

    SUBCASE("a short write ends just beyond the second turn")
    {
        conn.advance(0, prefix + 2 * turn + 19);
        submit(4);
        write = conn.write();
        REQUIRE(write.id == 0);
        REQUIRE(write.chunks[0].empty());
        CHECK(write.chunks[1].data() == calls.file->data() + 2 * turn + 19);
        REQUIRE(conn.extend_body(write, 4 * turn, 16) == 3);
        REQUIRE(write.chunks[1].size() == turn - 19);
        conn.advance(0, turn - 19);
        CHECK(conn.write().id == 4);
    }
    SUBCASE("a hard limit ends exactly at a turn")
    {
        write = conn.write();
        REQUIRE(conn.extend_body(write, prefix + 2 * turn, 16, true) == 7);
        REQUIRE(write.chunks[1].size() == 2 * turn);
        conn.advance(0, prefix + 2 * turn);
        submit(4);
        CHECK(conn.write().id == 4);
    }
    SUBCASE("the body can continue under incremental priority")
    {
        conn.advance(0, prefix + turn + slice);
        submit(4);
        std::string updates = hex("000400");
        for (const auto id : {0, 4})
        {
            std::string update;
            write_varint(update, id);
            update.append("u=3, i");
            append_frame(updates, 0xf0700, update);
        }
        (void)conn.read(2, updates, false);
        write = conn.write();
        REQUIRE(write.id == 4);
        CHECK(conn.extend_body(write, 4 * turn, 16) == 0);
        conn.advance(4, write.chunks[0].size() + slice);
        write = conn.write();
        CHECK(write.id == 0);
        CHECK(conn.extend_body(write, 4 * turn, 16) == 0);
    }
}

TEST_CASE("HTTP/3 larger buffered DATA frames preserve partial writes and the next fairness turn")
{
    events calls;
    const std::string body(192 * 1024, 'a');
    calls.body = body;
    calls.large_frames = true;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    for (const auto id : {0, 4})
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    }
    const auto first = conn.write();
    REQUIRE(first.id == 0);
    const auto length = first.chunks[1].size();
    REQUIRE(length > 16 * 1024);
    REQUIRE(length < 32 * 1024);
    conn.advance(0, first.chunks[0].size() + 17);
    const auto rest = conn.write();
    REQUIRE(rest.id == 0);
    CHECK(rest.chunks[0].empty());
    REQUIRE(rest.chunks[1] == std::string_view(body).substr(17, length - 17));
    conn.advance(0, rest.chunks[1].size());

    std::size_t sent = length;
    while (sent < 64 * 1024)
    {
        const auto part = conn.write();
        REQUIRE(part.id == 0);
        REQUIRE_FALSE(part.chunks[1].empty());
        sent += part.chunks[1].size();
        conn.advance(0, part.chunks[0].size() + part.chunks[1].size());
    }
    CHECK(sent == 64 * 1024);
    CHECK(conn.write().id == 4);
}

TEST_CASE("HTTP/3 credits the last buffered DATA slice before choosing a fairness turn")
{
    events calls;
    const std::string body(std::size_t{64} * 1024, 'a');
    calls.body = body;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    (void)conn.read(2, hex("000400"), false);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    for (const auto id : {0, 4, 8})
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    }
    const auto update = [&](stream_id id, std::string_view value)
    {
        std::string bytes;
        write_varint(bytes, id);
        bytes.append(value);
        (void)conn.read(2, frame(0xf0700, bytes), false);
    };

    SUBCASE("the final byte after a short write starts a new fairness turn")
    {
        update(0, "u=7");
        update(4, "u=0");
        for (unsigned i = 0; i < 4; ++i)
        {
            const auto part = conn.write();
            REQUIRE(part.id == 4);
            REQUIRE(part.chunks[1].size() == 16 * 1024);
            REQUIRE(part.fin == (i == 3));
            conn.advance(part.id, part.chunks[0].size() + part.chunks[1].size() - (i == 3 ? 1 : 0));
        }
        const auto final = conn.write();
        REQUIRE(final.id == 4);
        REQUIRE(final.fin);
        CHECK(final.chunks[0].empty());
        REQUIRE(final.chunks[1] == "a");
        conn.close_buffered(final.id, final.chunks[1].size());
        const auto next = conn.write();
        REQUIRE(next.id == 0);
        conn.advance(0, next.chunks[0].size() + 1);
        CHECK(conn.write().id == 8);
    }

    SUBCASE("finishing an incremental response keeps the rotation cursor")
    {
        calls.body = "reply";
        for (const auto id : {0, 4, 8})
        {
            update(id, "u=1, i");
        }
        conn.block(0, true);
        const auto first = conn.write();
        REQUIRE(first.id == 4);
        REQUIRE(first.fin);
        REQUIRE(first.chunks[1] == "reply");
        conn.close_buffered(first.id, first.chunks[1].size());
        conn.block(0, false);
        CHECK(conn.write().id == 8);
    }
}

TEST_CASE("HTTP/3 buffered slices still yield to control output and resume at the exact cursor")
{
    events calls;
    calls.body = "abcdef";
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    conn.submit(0, {{":status", "200"}}, true);
    const auto first = conn.write();
    REQUIRE(first.id == 0);
    REQUIRE(first.fin);
    REQUIRE(first.chunks[0].size() > 1);
    const auto prefix = std::string(first.chunks[0].substr(1));
    conn.advance(0, 1);
    conn.submit_goaway(4);
    const auto control = conn.write();
    REQUIRE(control.id == 3);
    conn.advance(3, control.chunks[0].size());
    const auto rest = conn.write();
    CHECK(rest.id == 0);
    CHECK(rest.chunks[0] == prefix);
    CHECK(rest.chunks[1] == "abcdef");
    conn.advance(0, prefix.size() + 2);
    conn.block(0, true);
    CHECK(conn.write().id < 0);
    conn.block(0, false);
    const auto end = conn.write();
    REQUIRE(end.id == 0);
    REQUIRE(end.fin);
    CHECK(end.chunks[0].empty());
    CHECK(end.chunks[1] == "cdef");
    conn.close_buffered(end.id, end.chunks[1].size());
    CHECK_FALSE(conn.has_scheduled_output());
    CHECK(conn.write().id < 0);
}

TEST_CASE("HTTP/3 priority updates reserve a turn for waiting lower-priority streams")
{
    events calls;
    calls.large_frames = true;
    const std::string body(128 * 1024, 'a');
    calls.body = body;
    engine<events> conn(true, {}, calls);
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

TEST_CASE("HTTP/3 schedules queued responses after priority updates")
{
    events calls;
    const std::string body(128 * 1024, 'a');
    calls.body = body;
    engine<events> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    (void)conn.read(2, hex("000400"), false);
    const auto request = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    for (const auto id : {0, 4, 8, 12})
    {
        (void)conn.read(id, request, true);
        conn.submit(id, {{":status", "200"}}, true);
    }
    const auto update = [&](stream_id id, std::string_view value)
    {
        std::string bytes;
        write_varint(bytes, id);
        bytes.append(value);
        (void)conn.read(2, frame(0xf0700, bytes), false);
    };
    const auto send_body = [&](stream_id expected, std::size_t count = 1)
    {
        const auto out = conn.write();
        REQUIRE(out.id == expected);
        REQUIRE(out.chunks[1].size() >= count);
        conn.advance(out.id, out.chunks[0].size() + count);
    };

    SUBCASE("non-incremental wins a tie, then incremental service wraps by stream ID")
    {
        update(0, "u=1, i");
        update(4, "u=1, i");
        update(8, "u=1");
        send_body(8);
        update(8, "u=1, i");
        // Stream 12 is less urgent. Rotation must wrap to 0 after 8.
        for (const auto id : {0, 4, 8, 0})
        {
            send_body(id);
        }
        conn.block(4, true);
        update(4, "u=0");
        send_body(8);
        conn.block(4, false);
        send_body(4);
    }

    SUBCASE("the first unserved peer wins a fairness turn within one priority class")
    {
        for (unsigned i = 0; i < 4; ++i)
        {
            send_body(0, std::size_t{16} * 1024);
        }
        conn.block(4, true);
        send_body(8);
        conn.block(4, false);
        send_body(0);
    }

    SUBCASE("a priority change between write and advance still consumes the original stream")
    {
        const auto out = conn.write();
        REQUIRE(out.id == 0);
        const auto framing = out.chunks[0].size();
        update(8, "u=0");
        conn.advance(0, framing + 17);
        conn.block(0, true);
        send_body(8);
        conn.block(8, true);
        conn.block(0, false);
        const auto rest = conn.write();
        REQUIRE(rest.id == 0);
        CHECK(rest.chunks[0].empty());
        CHECK(rest.chunks[1].size() == 16 * 1024 - 17);
    }

    SUBCASE("the fairness turn breaks ties by ID even after a stream rejoins the queue")
    {
        update(8, "u=0");
        update(0, "u=7");
        conn.block(0, true);
        for (unsigned i = 0; i < 4; ++i)
        {
            send_body(8, 16 * 1024);
        }
        conn.block(0, false);
        send_body(0);
        send_body(8);
    }
}

TEST_CASE("HTTP/3 bounds blocked field bytes and queued control output independently")
{
    events calls;
    pace::http3::limits bounds;
    bounds.max_qpack_blocked_bytes = 1;
    bounds.max_control_bytes = 256;
    engine<events> conn(true, bounds, calls);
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

TEST_CASE("Huffman field views reuse bounded scratch and replace earlier overflow bytes")
{
    using namespace pace::http::compression;
    const auto encoded = hex("0001"); // Three zeroes and one padding bit.
    std::array<char, 4> scratch{};
    std::string spill = "previous";
    std::string_view value;
    REQUIRE(decode_huffman_view(encoded, scratch, spill, value, 3) == string_error::none);
    CHECK(value == "000");
    CHECK(value.data() == scratch.data());
    CHECK(spill == "previous");

    const auto shorter = std::span(scratch).first(3);
    REQUIRE(decode_huffman_view(encoded, shorter, spill, value, 3) == string_error::none);
    CHECK(value == "000");
    CHECK(value.data() == spill.data());
    for (auto space : {std::span<char>(scratch), shorter})
    {
        CHECK(decode_huffman_view(encoded, space, spill, value, 2) == string_error::header_limit);
        CHECK(value == "00");
        CHECK(decode_huffman_view("\xff", space, spill, value, 2) == string_error::invalid_encoding);
    }
}

TEST_CASE("QPACK short dynamic indices retain the absolute reference and byte budgets")
{
    qpack codec(4096);
    std::string instructions;
    pace::http::compression::write_integer(instructions, 4096, 5, 0x20);
    for (unsigned i = 0; i < 64; ++i)
    {
        instructions += hex("c0 01");
        instructions.push_back(static_cast<char>('a' + i % 26));
    }
    insert(codec, instructions);
    // 0 and 62 fit the prefix, 63 needs a continuation byte.
    const auto bytes = hex("41 00 d1 80 be bf 00");
    auto block = std::string_view(bytes);
    const auto prefix = codec.read_prefix(block);
    REQUIRE(prefix.required == 64);
    REQUIRE(prefix.base == 64);
    constexpr std::size_t budget = 42 + 3 * 43;
    const auto fields = codec.decode(block, prefix, budget, 4);
    REQUIRE(fields.size() == 4);
    CHECK(fields[0].value == "GET");
    CHECK(fields[1].value == "l");
    CHECK(fields[2].value == "b");
    CHECK(fields[3].value == "a");
    CHECK_THROWS_AS(codec.decode(block, prefix, budget - 1, 4), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(block, prefix, budget, 3), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(hex("80"), (qpack::prefix{64, 0}), budget, 1), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(hex("80"), (qpack::prefix{63, 64}), budget, 1), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(hex("be"), prefix, budget, 1), const qpack::error&);
}

TEST_CASE("QPACK zero delta keeps blocked and wrapped insert counts distinct")
{
    qpack codec(128);
    insert(codec, hex("3f 61"));
    for (char c : std::string_view("abcdefgh"))
    {
        insert(codec, hex("c0 01") + c);
    }
    CHECK(decode(codec, hex("01 00 80")).front().value == "h");
    CHECK(decode(codec, hex("08 00 80")).front().value == "g");
    CHECK_THROWS_AS(decode(codec, hex("02 00 80")), const qpack::error&);
    CHECK_THROWS_AS(decode(codec, hex("01 00 80 82")), const qpack::error&);
    CHECK_THROWS_AS(decode(codec, hex("09 00 80")), const qpack::error&);
    CHECK_THROWS_AS(decode(codec, hex("ff 00")), const qpack::error&);
}

TEST_CASE("QPACK indexed static fields at the prefix boundary obey the section budgets")
{
    qpack codec(0);
    // Index 62 fits the prefix, 63 requires a zero continuation.
    const auto encoded = hex("0000 fe ff00");
    auto block = std::string_view(encoded);
    const auto prefix = codec.read_prefix(block);
    CHECK(prefix.required == 0);
    CHECK(prefix.base == 0);
    constexpr auto size = std::size_t{2} * 32 + std::string_view("x-xss-protection1; mode=block:status100").size();
    const auto fields = codec.decode(block, prefix, size, 2);
    REQUIRE(fields.size() == 2);
    CHECK(fields[0].name == "x-xss-protection");
    CHECK(fields[0].value == "1; mode=block");
    CHECK_FALSE(fields[0].never_index);
    CHECK(fields[1].name == ":status");
    CHECK(fields[1].value == "100");
    CHECK_THROWS_AS(codec.decode(block, prefix, size, 1), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(block, prefix, size - 1, 2), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(block, prefix, 32, 2), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(block.substr(0, 2), prefix, size, 2), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(block, (qpack::prefix{1, 1}), size, 2), const qpack::error&);
}

TEST_CASE("QPACK name references and literal lengths require continuations at their prefix limits")
{
    qpack codec(0);
    for (const unsigned length : {0U, 1U, 126U, 127U, 128U, 255U})
    {
        const std::string value(length, 'v');
        std::string block = hex("7e"); // Static index 14, marked never indexed.
        pace::http::compression::write_integer(block, length, 7, 0);
        block += value;
        block += hex("5f 00 03") + "GET"; // Static index 15.
        const auto fields = codec.decode(block, {}, 8192, 2);
        REQUIRE(fields.size() == 2);
        CHECK(fields[0].name == "set-cookie");
        CHECK(fields[0].value == value);
        CHECK(fields[0].never_index);
        CHECK(fields[1].name == ":method");
        CHECK(fields[1].value == "GET");
        CHECK_FALSE(fields[1].never_index);
    }
    CHECK_THROWS_AS(codec.decode(hex("5f"), {}, 8192, 2), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(hex("51 7f"), {}, 8192, 2), const qpack::error&);
    CHECK_THROWS_AS(codec.decode(hex("51 7f 00") + std::string(126, 'v'), {}, 8192, 2), const qpack::error&);
}

TEST_CASE("QPACK checks both short literal ranges against decoded bytes")
{
    // The ten-bit Huffman code for '!' with six EOS padding bits. Each
    // literal uses two encoded bytes but costs only one decoded byte.
    qpack codec(0);
    const auto section = hex("2a fe3f 82 fe3f");
    const auto fields = codec.decode(section, {}, 34, 1);
    REQUIRE(fields.size() == 1);
    CHECK(fields.front().name == "!");
    CHECK(fields.front().value == "!");
    try
    {
        (void)codec.decode(section, {}, 33, 1);
        FAIL("accepted an oversized value");
    }
    catch (const qpack::error& error)
    {
        CHECK(error.code == qpack::error_code::field_limit);
    }
}

TEST_CASE("QPACK consumes one complete encoder instruction and owns each inserted value")
{
    qpack codec(512);
    insert(codec, hex("3f e1 03")); // Capacity 512.
    const std::string name(31, 'a');
    const std::string value(127, 'b');
    const auto first = hex("5f 00") + name + hex("7f 00") + value;
    const auto second = hex("80 82 fe3f"); // Dynamic name reference, Huffman '!'.
    for (const auto& instruction : {first, second})
    {
        const auto before = codec.insert_count();
        for (std::size_t i = 0; i < instruction.size(); ++i)
        {
            auto part = std::string_view(instruction).substr(0, i);
            CHECK_FALSE(codec.read_encoder(part));
            CHECK(part.size() == i);
            CHECK(codec.insert_count() == before);
        }
        auto bytes = instruction + hex("00");
        auto input = std::string_view(bytes);
        REQUIRE(codec.read_encoder(input));
        CHECK(input == hex("00"));
        CHECK(codec.insert_count() == before + 1);
        bytes.assign(bytes.size(), 'x');
    }
    const auto fields = codec.decode(hex("81 80"), {2, 2}, 512, 2);
    REQUIRE(fields.size() == 2);
    CHECK(fields[0].name == name);
    CHECK(fields[0].value == value);
    CHECK(fields[1].name == name);
    CHECK(fields[1].value == "!");
}

TEST_CASE("QPACK waits for the complete value before resolving a name reference")
{
    qpack codec(512);
    insert(codec, hex("3f e1 03"));
    const auto instruction = hex("80 02 61 62"); // No dynamic names have been inserted.
    auto input = std::string_view(instruction).substr(0, 3);
    CHECK_FALSE(codec.read_encoder(input));
    CHECK(input.size() == 3);
    input = instruction;
    try
    {
        (void)codec.read_encoder(input);
        FAIL("accepted an unknown dynamic name");
    }
    catch (const qpack::error& error)
    {
        CHECK(error.code == qpack::error_code::encoder_stream);
    }
    CHECK(input == instruction);
    CHECK(codec.insert_count() == 0);
}

TEST_CASE("QPACK keeps Huffman names and values distinct across short and long literals")
{
    // Five bits per character give 32/33 encoded name bytes and 64/65 encoded value bytes.
    const pace::http::header_map fields{
        {std::string(51, 'a'), std::string(102, 'e')},
        {std::string(52, 'c'), std::string(103, 'o'), true},
        {"aaa", "eee"},
        {std::string(52, 's'), std::string(103, 't')}
    };
    qpack codec(0);
    std::string instructions;
    const auto encoded = codec.encode(0, fields, instructions, 0);
    auto block = std::string_view(encoded);
    const auto prefix = codec.read_prefix(block);
    std::size_t budget = 0;
    for (const auto& field : fields)
    {
        budget += 32 + field.name.size() + field.value.size();
    }
    const auto decoded = codec.decode(block, prefix, budget, fields.size());
    REQUIRE(decoded.size() == fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        CHECK(decoded[i].name == fields[i].name);
        CHECK(decoded[i].value == fields[i].value);
        CHECK(decoded[i].never_index == fields[i].never_index);
    }
    const auto reject = [&](std::string_view data, std::size_t limit, qpack::error_code expected)
    {
        try
        {
            (void)codec.decode(data, prefix, limit, fields.size());
            FAIL("accepted an invalid QPACK section");
        }
        catch (const qpack::error& error)
        {
            CHECK(error.code == expected);
        }
    };
    reject(block, budget - 1, qpack::error_code::field_limit);
    // The Huffman codes for "a" and "0" each need three one bits of padding.
    reject(hex("29 18 81 07"), 34, qpack::error_code::decompression);
    reject(hex("29 1f 81 00"), 34, qpack::error_code::decompression);
}

TEST_CASE("QPACK field visitors borrow literal bytes and reuse Huffman scratch without joining fields")
{
    qpack codec(0);
    // A never-indexed literal name and value, then two Huffman-encoded values (RFC 7541 Appendix C).
    const auto data = hex("31 78 03 726177 50 8c f1e3c2e5f23a6ba0ab90f4ff 50 8c f1e3c2e5f23a6ba0ab90f4ff");

    struct capture final : qpack::field_sink
    {
        const std::string& wire;
        unsigned count = 0;

        explicit capture(const std::string& bytes)
            : wire(bytes)
        {
        }

        void field(std::string_view name, std::string_view value, bool never_index) override
        {
            if (count++ == 0)
            {
                CHECK(never_index);
                CHECK(name.data() == wire.data() + 1);
                CHECK(value.data() == wire.data() + 3);
                CHECK(value == "raw");
            }
            else
            {
                CHECK_FALSE(never_index);
                CHECK(name == ":authority");
                CHECK(value == "www.example.com");
            }
        }
    } result{data};

    codec.decode(data, {0, 0}, 256, 3, result);
    CHECK(result.count == 3);
}

TEST_CASE("HTTP/3 QPACK checks consecutive full references at field boundaries")
{
    detail::engine_state state(true, {}, false, 8);
    const auto insert = [&](std::string_view bytes)
    {
        REQUIRE(state.compression.read_encoder(bytes));
        REQUIRE(bytes.empty());
    };
    // A 128-byte table with :authority "a" and accept-encoding "br".
    insert(hex("3f 61"));
    insert(hex("c0 01 61"));
    insert(hex("df 02 6272"));
    const qpack::prefix prefix{2, 2};
    const auto read = [&](std::string_view bytes)
    {
        decoded_request head;
        state.read_request(bytes, prefix, head);
        return head;
    };
    // One run follows :path "/x", another follows a name reference with the new value "ok".
    const auto fields = hex("51 02 2f78 d7 81 d1 80 df 40 02 6f6b 80");
    auto head = read(fields);
    REQUIRE_FALSE(head.invalid);
    CHECK(head.count == 8);
    REQUIRE(head.fields.size() == 4);
    CHECK(head.pseudo[pseudo_index(":authority")] == "a");
    CHECK(head.unchecked().empty());
    CHECK(head.fields[0].value == "br");
    CHECK(head.fields[2].value == "ok");
    const auto reference = state.compression.decode(fields, prefix, 2048, 8);
    std::size_t size = 0;
    for (const auto& entry : reference)
    {
        size += 32 + entry.name.size() + entry.value.size();
    }
    REQUIRE(head.bytes == size);
    state.bounds.max_header_bytes = size;
    state.bounds.max_header_fields = 8;
    CHECK_FALSE(read(fields).invalid);
    --state.bounds.max_header_fields;
    CHECK_THROWS_AS(read(fields), const qpack::error&);
    ++state.bounds.max_header_fields;
    --state.bounds.max_header_bytes;
    CHECK_THROWS_AS(read(fields), const qpack::error&);
    ++state.bounds.max_header_bytes;
    CHECK(read(hex("81 d7 c1 d1 80 d1")).invalid);
    CHECK(read(hex("d1 d7 d1 81 80")).invalid);
    CHECK_THROWS_AS(read(hex("d1 d7 81 81")), const qpack::error&);
    const auto reject = [&](qpack::error_code expected)
    {
        try
        {
            (void)read(hex("d1 d7 81 80 82"));
            FAIL("invalid dynamic reference accepted");
        }
        catch (const qpack::error& failure)
        {
            CHECK(failure.code == expected);
        }
    };
    // The fifth field costs a slot before its dynamic index is checked.
    state.bounds.max_header_fields = 4;
    reject(qpack::error_code::field_limit);
    state.bounds.max_header_fields = 8;
    reject(qpack::error_code::decompression);
    // Shrinking the table invalidates the references but not the delivered values.
    insert(hex("20"));
    CHECK_THROWS_AS(read(fields), const qpack::error&);
    CHECK(head.pseudo[pseudo_index(":authority")] == "a");
    CHECK(head.fields[0].value == "br");
}

TEST_CASE("HTTP/3 saturates the ordinary field prefix without hiding subsequent fields")
{
    pace::http3::limits bounds;
    bounds.max_header_fields = 400;
    bounds.max_header_bytes = 64000;
    detail::engine_state state(true, bounds, false, 8);
    const std::string fields(300, static_cast<char>(0xdf));
    decoded_request head;
    state.read_request(fields + hex("c4"), {}, head);
    REQUIRE(head.fields.size() == 301);
    REQUIRE_FALSE(head.unchecked().empty());
    CHECK(head.unchecked().back().name == "content-length");
    CHECK(head.unchecked().size() == 46);
    CHECK(head.count == 301);
}

TEST_CASE("HTTP/3 rechecks values, ordering and context after every QPACK name reference")
{
    detail::engine_state state(true, {}, false, 8);
    auto read = [&](std::string_view block, qpack::prefix prefix = {})
    {
        decoded_request head;
        state.read_request(block, prefix, head);
        return head;
    };
    const auto agent = hex("5f 50");
    auto valid = read(agent + hex("02") + "ok");
    REQUIRE(valid.fields.size() == 1);
    CHECK(valid.fields.front().name == "user-agent");
    CHECK(valid.unchecked().empty());
    for (std::string_view value : {" a", "a ", "a\r", "\nb"})
    {
        auto invalid = read(agent + hex("02") + std::string(value));
        REQUIRE(invalid.unchecked().size() == 1);
        CHECK(invalid.unchecked().front().value == value);
    }
    // A prefix of plain fields does not hide cookies, Content-Length,
    // a later Priority field or an invalid subsequent pseudo-field.
    auto mixed = read(hex("df c5 c4 df"));
    REQUIRE(mixed.unchecked().size() == 3);
    CHECK(mixed.unchecked().front().name == "cookie");
    CHECK(mixed.unchecked()[1].name == "content-length");
    CHECK(read(hex("df d1")).invalid);
    auto never = read(hex("7f 50 02") + "ok");
    REQUIRE(never.unchecked().empty());
    CHECK(never.fields.front().never_index);

    const auto insert = [&](std::string_view bytes)
    {
        REQUIRE(state.compression.read_encoder(bytes));
        REQUIRE(bytes.empty());
    };
    insert(hex("3f 61"));
    insert(hex("df 02") + "br");
    auto indexed = read(hex("80"), {1, 1});
    CHECK(indexed.unchecked().empty());
    CHECK(indexed.fields.front().value == "br");
    auto copied = indexed;
    indexed.fields.front().value = "deflate";
    auto post_base = read(hex("10"), {1, 0});
    CHECK(post_base.unchecked().empty());
    auto changed = read(hex("60 02") + "ok", {1, 1});
    CHECK(changed.fields.front().never_index);
    CHECK(changed.fields.front().value == "ok");
    CHECK(changed.unchecked().empty());
    CHECK(read(hex("40 02") + " x", {1, 1}).unchecked().size() == 1);
    CHECK(read(hex("00 02") + "x ", {1, 0}).unchecked().size() == 1);
    CHECK_THROWS_AS(read(hex("80 81"), {1, 1}), qpack::error);
    CHECK_THROWS_AS(read(hex("80"), {1, 0}), qpack::error);
    // Duplicate, replace its value, then evict the entries. A copied
    // request remains independent while old absolute indices expire.
    insert(hex("00"));
    CHECK(read(hex("80"), {2, 2}).unchecked().empty());
    insert(hex("80 02") + "a ");
    CHECK(read(hex("80"), {3, 3}).unchecked().size() == 1);
    CHECK_THROWS_AS(read(hex("80"), {1, 1}), qpack::error);
    insert(hex("45") + "x-tag" + hex("01") + "a");
    CHECK(read(hex("80"), {4, 4}).unchecked().empty());
    for (const auto* name : {"host", "cookie", "content-length", "te", "priority", "connection", "X-A"})
    {
        const std::string_view text = name;
        insert(std::string(1, static_cast<char>(0x40U | text.size())) + name + hex("01") + "1");
        const auto n = state.compression.insert_count();
        auto current = read(hex("80"), {n, n});
        REQUIRE(current.unchecked().size() == 1);
        CHECK(current.unchecked().front().name == name);
    }
    CHECK(copied.fields.front().name == "accept-encoding");
    CHECK(copied.fields.front().value == "br");
    CHECK(copied.unchecked().empty());
    // A failed field section remains a compression error even after a
    // malformed value. Insertion with a replacement value can evict its source.
    CHECK_THROWS_AS(read(agent + hex("02") + "x " + hex("80")), qpack::error);
    insert(hex("20"));
    CHECK_THROWS_AS(read(hex("80"), {4, 4}), qpack::error);
    insert(hex("3f 21"));
    insert(hex("45") + "x-new" + hex("03") + "one");
    const auto old = state.compression.insert_count();
    insert(hex("80 03") + "two");
    auto replacement = read(hex("80"), {old + 1, old + 1});
    CHECK(replacement.unchecked().empty());
    CHECK(replacement.fields.front().value == "two");
    CHECK_THROWS_AS(read(hex("80"), {old, old}), qpack::error);
}

TEST_CASE("HTTP/3 rechecks replacements for indexed QPACK authority values")
{
    detail::engine_state state(true, {}, false, 8);
    auto& table = state.compression;
    const auto read = [&](std::string_view block, qpack::prefix reference)
    {
        decoded_request head;
        state.read_request(block, reference, head);
        return head;
    };
    constexpr auto authority = pseudo_index(":authority");
    insert(table, hex("3f 61 c0 04") + "a:80");
    auto indexed = read(hex("d1 d7 80 c1"), {1, 1});
    CHECK_FALSE(indexed.invalid);
    CHECK(indexed.count == 4);
    CHECK(indexed.pseudo[authority] == "a:80");
    CHECK(indexed.site_host);
    CHECK_FALSE(indexed.never_index_host);
    CHECK(read(hex("10"), {1, 0}).pseudo[authority] == "a:80");
    CHECK(read(hex("10"), {1, 0}).site_host);
    CHECK(read(hex("80 80"), {1, 1}).invalid);
    CHECK(read(hex("df 80"), {1, 1}).invalid);
    CHECK(read(hex("40 02") + "a/", {1, 1}).invalid);
    CHECK(read(hex("00 02") + "a ", {1, 0}).invalid);
    auto changed = read(hex("60 01") + "b", {1, 1});
    CHECK_FALSE(changed.invalid);
    CHECK(changed.never_index_host);
    CHECK(changed.pseudo[authority] == "b");
    CHECK_FALSE(changed.site_host);
    CHECK_FALSE(read(hex("00 03") + "a:0", {1, 0}).site_host);

    // A malformed value must still enter the compression table. Its
    // replacement, even if the original was evicted, has its own grammar.
    insert(table, hex("00 80 02") + "a/");
    CHECK(table.insert_count() == 3);
    CHECK_THROWS_AS(read(hex("80"), {1, 1}), qpack::error);
    CHECK(read(hex("80"), {3, 3}).invalid);
    CHECK(read(hex("10"), {3, 2}).invalid);
    CHECK_THROWS_AS(read(hex("80 82"), {3, 3}), qpack::error);
    CHECK_FALSE(read(hex("40 01") + "c", {3, 3}).invalid);
    insert(table, hex("80 05") + "[::1]");
    CHECK_FALSE(read(hex("80"), {4, 4}).invalid);
    CHECK_FALSE(read(hex("80"), {4, 4}).site_host);
    insert(table, hex("80 01") + "z");
    CHECK(read(hex("80"), {5, 5}).pseudo[authority] == "z");
    CHECK(indexed.pseudo[authority] == "a:80");

    // Exercise multibyte relative and post-base references as well.
    insert(table, hex("3f e1 1f") + std::string(63, '\0'));
    CHECK(read(hex("bf 00"), {5, 68}).pseudo[authority] == "z");
    CHECK(read(hex("1f 30"), {68, 4}).pseudo[authority] == "z");
    CHECK(read(hex("4f 30 02") + "a/", {5, 68}).invalid);
    CHECK(read(hex("0f 38 01") + "b", {68, 4}).never_index_host);
    CHECK(read(hex("bf 00"), {5, 68}).site_host);
    CHECK_FALSE(read(hex("0f 38 01") + "b", {68, 4}).site_host);
}

TEST_CASE("only complete QPACK entries with a validated site may skip repeated authority parsing")
{
    const auto check = [](std::string_view value, bool eligible)
    {
        CAPTURE(value);
        detail::engine_state state(true, {}, false, 8);
        insert(state.compression, hex("3f 61 c0") + static_cast<char>(value.size()) + std::string(value));
        for (int i = 0; i < 2; ++i)
        {
            decoded_request head;
            state.read_request(hex("d1 d7 80 c1"), {1, 1}, head);
            CHECK_FALSE(head.invalid);
            CHECK(head.site_host == eligible);
            CHECK(head.pseudo[pseudo_index(":authority")] == value);
        }
    };
    check("127.0.0.1:8443", true);
    check("A.Example.Test.:443", true);
    check("name:0", false);
    check("name:65536", false);
    check("a_b", false);
    check("[::1]:443", false);
}

TEST_CASE("HTTP/3 classifies complete pseudo-field names before expanding regular fields")
{
    decoded_request head;
    head.add(":method", "CONNECT", false);
    head.add(":authority", "example.org", true);
    head.add(":protocol", "websocket", false);
    head.add(":scheme", "https", false);
    head.add(":path", "/chat", false);
    head.add("x-role", "client", false);
    head.add("x-role", "owner", true);
    CHECK_FALSE(head.invalid);
    CHECK(head.count == 7);
    CHECK(head.seen == 31);
    CHECK(head.pseudo[0] == "CONNECT");
    CHECK(head.pseudo[1] == "https");
    CHECK(head.pseudo[2] == "example.org");
    CHECK(head.pseudo[3] == "/chat");
    CHECK(head.pseudo[4] == "websocket");
    CHECK(head.never_index_host);
    REQUIRE(head.fields.size() == 2);
    CHECK(head.fields.front().value == "client");
    CHECK_FALSE(head.fields.front().never_index);
    CHECK(head.fields.back().value == "owner");
    CHECK(head.fields.back().never_index);

    for (std::string_view name : {":", ":stat", ":status", ":scheme-", ":Path", ":authorization", ":proto", ":methods"})
    {
        decoded_request bad;
        bad.add(name, "x", false);
        CHECK(bad.invalid);
        CHECK(bad.seen == 0);
    }
}

TEST_CASE("HTTP/3 static QPACK request fields preserve validation and accounting")
{
    detail::engine_state state(true, {}, false, 8);
    const auto check = [&](std::string_view block)
    {
        decoded_request expected;
        decoded_request actual;
        for (const auto& field : state.compression.decode(block, {}, 8192, 100))
        {
            expected.add(field.name, field.value, field.never_index);
        }
        state.read_request(block, {}, actual);
        CHECK(actual.seen == expected.seen);
        CHECK(actual.invalid == expected.invalid);
        CHECK(actual.pseudo == expected.pseudo);
        CHECK(actual.bytes == expected.bytes);
        CHECK(actual.count == expected.count);
        CHECK(actual.never_index_host == expected.never_index_host);
        REQUIRE(actual.fields.size() == expected.fields.size());
        // This request must not skip a contextual field or a malformed
        // value just because an indexed field preceded it.
        REQUIRE(actual.checked <= actual.fields.size());
        for (std::size_t i = 0; i < actual.checked; ++i)
        {
            const auto& field = actual.fields[i];
            CHECK(pace::http::multiplex_fields::valid_regular_field(field.name, field.value));
            CHECK(pace::http::multiplex_fields::valid_field_value(field.value));
            CHECK(field.name != "host");
            CHECK(field.name != "content-length");
            CHECK(field.name != "cookie");
            CHECK(field.name != "priority");
            CHECK(field.name != "te");
        }
        for (std::size_t i = 0; i < expected.fields.size(); ++i)
        {
            CHECK(actual.fields[i].name == expected.fields[i].name);
            CHECK(actual.fields[i].value == expected.fields[i].value);
            CHECK(actual.fields[i].never_index == expected.fields[i].never_index);
        }
    };
    for (unsigned i = 0; i < 99; ++i)
    {
        std::string field;
        pace::http::compression::write_integer(field, i, 6, 0xc0);
        check(field);
        check(field + field);
        check(hex("c4") + field);
    }
    // Name references still carry an untrusted literal value, even for a
    // name that has a complete entry in the static table.
    check(hex("5f 02 03") + "G T");
    check(hex("51 03") + "/%x");
    check(hex("70 03") + "one" + hex("d1 d7 c1 c4"));
}

TEST_CASE("HTTP/3 checks individual request pseudo-field grammars even when path arrives before method")
{
    using field = std::pair<std::string_view, std::string_view>;
    for (const auto& [name, value] : {
             field{":method", "GE T"},
             field{":protocol", "a/b"},
             field{":scheme", "9http"},
             field{":path", "/a%a"},
             field{":path", "/bad path"},
             field{":path", "/a#b"},
             field{":authority", " invalid"},
             field{":authority", ""},
             field{":authority", "name:abc"},
             field{":authority", "name%2Z"},
             field{":authority", std::string_view("x\0z", 3)},
             field{":authority", std::string_view("[::1\0x]", 7)},
             field{":authority", "[v1.]"},
             field{":method", "GET\t"},
             field{":scheme", "https "},
         })
    {
        decoded_request head;
        head.add(name, value, false);
        CHECK(head.invalid);
    }
    for (const auto* value : {"a%2Eb:8042", "[::1]:443", "[v1.a:b]", "example.org:"})
    {
        decoded_request head;
        head.add(":authority", value, false);
        CHECK_FALSE(head.invalid);
        CHECK(head.pseudo[pseudo_index(":authority")] == value);
    }
    decoded_request options;
    options.add(":path", "*", false);
    options.add(":method", "OPTIONS", false);
    CHECK_FALSE(options.invalid);
    CHECK(options.pseudo[3] == "*");
}

TEST_CASE("multiplexed header reuse keeps the recently used arrays within the worker byte budget")
{
    using pace::http::header_map;
    using pace::http::detail::idle_headers;
    constexpr auto profile = pace::resource_profile::balanced;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    idle_headers pool;
    for (std::size_t i = 0; i < idle_headers::slots; ++i)
    {
        header_map fields{{"host", "example.test"}, {"x-tag", "short"}};
        pool.put(fields, profile);
    }
    REQUIRE(pool.count == idle_headers::slots);
    REQUIRE(pool.count >= 100);
    CHECK(worker.poll_timeout(-1) == 0);
    // Leave only the bottom array cold. Exercise overlapping compaction
    // and the prefix sums used to charge variable-size fields.
    const auto first = pool.charged[1];
    std::vector<header_map> active(pool.count - 1);
    for (auto& fields : active)
    {
        pool.take(fields, 2);
    }
    REQUIRE(pool.count == 1);
    active.back()[1].value = std::string(128, 'a');
    const auto* last = active.back().begin();
    for (auto& fields : active)
    {
        pool.put(fields, profile);
    }
    REQUIRE(pool.count == idle_headers::slots);
    const auto before = pool.charged[pool.count];
    CHECK(worker.poll_timeout(-1) == 0);
    REQUIRE(pool.count == active.size());
    CHECK(pool.charged[pool.count] == before - first);
    header_map live;
    pool.take(live, 2);
    CHECK(live.begin() == last);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(pool.count == 0);
    CHECK(live[1].value.capacity() >= 128);

    for (std::size_t i = 0; i < idle_headers::slots; ++i)
    {
        header_map large{{"host", "example.test"}, {"x-tag", std::string(1300, 'b')}};
        pool.put(large, profile);
        if (!large.empty())
        {
            CHECK(large[1].value.size() == 1300);
            break;
        }
    }
    REQUIRE(pool.count > 0);
    CHECK(pool.count < idle_headers::slots);
    CHECK(pool.charged[pool.count] <= std::size_t{128} * 1024);
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(live[1].value.capacity() >= 128);
}

TEST_CASE("HTTP/3 reuses empty path storage after validating each new target")
{
    using targets = pace::http::detail::idle_targets;
    auto& pool = targets::local();
    constexpr auto path_index = pseudo_index(":path");
    if (pool.count == targets::slots)
    {
        decoded_request other;
        other.add(":path", "/" + std::string(70, 'y'), false);
    }
    auto path = "/private?key=" + std::string(128, 'x');
    const auto copy = path;
    const auto before = pool.count;
    targets::release(path, pace::resource_profile::balanced);
    REQUIRE(pool.count == before + 1);
    decoded_request invalid;
    invalid.add(":path", "/bad%X!" + std::string(70, 'x'), false);
    CHECK(invalid.invalid);
    CHECK(pool.count == before + 1);
    decoded_request decoded;
    const auto target = "/other?a=" + std::string(81, 'z');
    decoded.add(":path", target, false);
    CHECK_FALSE(decoded.invalid);
    CHECK(pool.count == before);
    CHECK(decoded.pseudo[path_index] == target);
    decoded.add(":path", "/different", false);
    CHECK(decoded.invalid);
    CHECK(decoded.pseudo[path_index] == target);
    CHECK(copy == "/private?key=" + std::string(128, 'x'));
}

TEST_CASE("HTTP/3 overwrites every member of a recycled first request field")
{
    auto& pool = pace::http::detail::idle_headers::local();
    if (pool.count == pace::http::detail::idle_headers::slots)
    {
        pace::http::header_map old;
        pool.take(old, 0);
    }
    const std::string old_value(140, 'a');
    pace::http::header_map previous{{"x-old", old_value}, {"host", "old.example"}};
    const auto saved = previous;
    const auto* data = previous.begin();
    const auto before = pool.count;
    pool.put(previous, pace::resource_profile::balanced);
    REQUIRE(pool.count == before + 1);
    decoded_request head;
    head.add(":authority", "new.example", false);
    CHECK(pool.count == before + 1);
    const std::string new_value(68, 'b');
    head.add("x-new", new_value, true);
    CHECK(pool.count == before);
    REQUIRE(head.fields.size() == 1);
    CHECK(head.fields.begin() == data);
    CHECK(head.fields.front().name == "x-new");
    CHECK(head.fields.front().value == new_value);
    CHECK(head.fields.front().never_index);
    head.add("x-second", "short", false);
    REQUIRE(head.fields.size() == 2);
    CHECK(head.fields.back().name == "x-second");
    CHECK_FALSE(head.fields.back().never_index);
    CHECK(saved.front().value == old_value);
    CHECK(saved.back().value == "old.example");
}

TEST_CASE("HTTP/3 distinguishes FIN on the initial fields from further frames and QPACK waits")
{
    struct receiver : events
    {
        std::vector<stream_id> finished;

        void on_request(stream_id id, decoded_request& head)
        {
            heads.push_back(id);
            if (head.ends_stream)
            {
                finished.push_back(id);
            }
        }
    } calls;

    engine<receiver> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    const auto head = frame(1, hex("0000 d1 d7 c1 50 01 61"));
    (void)conn.read(0, head, true);
    (void)conn.read(4, head, false);
    (void)conn.read(8, std::string_view(head).substr(0, 3), false);
    (void)conn.read(8, std::string_view(head).substr(3), true);
    (void)conn.read(12, head + frame(0, ""), true);
    const auto blocked = frame(1, hex("0200 d1 d7 c1 80"));
    (void)conn.read(16, blocked, true);
    (void)conn.read(20, blocked + frame(0, ""), true);
    REQUIRE(calls.heads == std::vector<stream_id>{0, 4, 8, 12});
    (void)conn.read(2, hex("02 3f61 c0 01 61"), false);
    CHECK(calls.heads == std::vector<stream_id>{0, 4, 8, 12, 16, 20});
    CHECK(calls.finished == std::vector<stream_id>{0, 8, 16});
    CHECK(calls.ends == std::vector<stream_id>{0, 8, 12, 16, 20});
    CHECK(calls.resets.empty());
}

TEST_CASE("HTTP/3 delivers decoded request fields only after validating the complete QPACK section")
{
    struct receiver : events
    {
        std::optional<decoded_request> request;

        void on_request(stream_id, decoded_request& head)
        {
            if (head.invalid)
            {
                throw stream_error{message_error};
            }
            request = std::move(head);
        }
    } calls;

    engine<receiver> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    const auto head = hex("0000 d1 d7 c1 70 09") + "localhost" + hex("c4");
    auto input = frame(1, head);
    CHECK(conn.read(0, input, true) == input.size());
    input.assign(input.size(), 'x');
    REQUIRE(calls.request.has_value());
    CHECK(calls.request->count == 5);
    CHECK(calls.request->seen == 15);
    CHECK(calls.request->pseudo[2] == "localhost");
    CHECK(calls.request->never_index_host);
    REQUIRE(calls.request->fields.size() == 1);
    CHECK(calls.request->fields.front().name == "content-length");
    // A pseudo-field after a regular field is a message error. A broken QPACK index later
    // in that same section must still close the connection with QPACK_DECOMPRESSION_FAILED.
    CHECK(error_for(conn, 4, frame(1, head + hex("d1"))) == no_error);
    REQUIRE(calls.resets.size() == 1);
    CHECK(calls.resets.front().second == message_error);
    CHECK(error_for(conn, 8, frame(1, head + hex("d1 ff"))) == 0x200);
}

TEST_CASE("HTTP/3 repeated requests keep per-stream QPACK feedback and independently owned fields")
{
    struct receiver : events
    {
        void on_request(stream_id id, decoded_request& head)
        {
            heads.push_back(id);
            CHECK(head.pseudo[0] == "GET");
            CHECK(head.pseudo[2] == "one");
            CHECK(head.pseudo[3] == "/");
            head.pseudo[2] = "only this request";
        }
    } calls;

    pace::http3::limits bounds;
    bounds.max_dynamic_table_bytes = 128;
    engine<receiver> conn(true, bounds, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 11);
    // Set capacity to 128, insert :authority=one, then reference absolute entry zero.
    (void)conn.read(6, hex("02 3f61 c003") + "one", false);
    (void)drain(conn, 11);
    const auto input = frame(1, hex("0200 d1 d7 c1 80"));
    for (stream_id id : {0, 4, 8})
    {
        CHECK(conn.read(id, input, true) == input.size());
        CHECK(drain(conn, 11) == std::string(1, static_cast<char>(0x80 | id)));
    }
    CHECK(calls.heads == std::vector<stream_id>{0, 4, 8});
    // A capacity reduction evicts the entry without changing the insert count.
    (void)conn.read(6, hex("20"), false);
    CHECK(error_for(conn, 12, input) == 0x200);
    CHECK(calls.heads.size() == 3);
}

TEST_CASE("HTTP/3 request reuse compares absolute QPACK references and applies current field limits")
{
    pace::http3::limits bounds;
    bounds.max_dynamic_table_bytes = 128;
    detail::engine_state state(true, bounds, false, 1);
    insert(state.compression, hex("3f61 c003") + "one" + hex("c003") + "two");
    const auto block = hex("d1 d7 c1 80");
    const auto read = [&](qpack::prefix prefix)
    {
        decoded_request head;
        state.read_request(block, prefix, head);
        return head;
    };
    CHECK(read({1, 1}).pseudo[2] == "one");
    CHECK(read({1, 1}).pseudo[2] == "one");
    CHECK(static_cast<bool>(state.previous_request) == pace::http::detail::cache_request_fields);
    CHECK_THROWS_AS(read({1, 0}), const qpack::error&);
    CHECK_THROWS_AS(read({2, 1}), const qpack::error&);
    CHECK(read({2, 2}).pseudo[2] == "two");
    auto head = read({2, 2});
    state.bounds.max_header_bytes = head.bytes - 1;
    CHECK_THROWS_AS(read({2, 2}), const qpack::error&);
    state.bounds.max_header_bytes = head.bytes;
    state.bounds.max_header_fields = head.count - 1;
    CHECK_THROWS_AS(read({2, 2}), const qpack::error&);
    state.bounds.max_header_fields = head.count;
    CHECK(read({2, 2}).pseudo[2] == "two");
}

TEST_CASE("HTTP/3 repeated requests own their recycled field arrays")
{
    detail::engine_state state(true, {}, false, 8);
    const auto block = hex("d1 d7 c1 50 03") + "www" + hex("5f 50 03") + "new";
    const auto read = [&]
    {
        decoded_request head;
        state.read_request(block, {}, head);
        return head;
    };
    auto first = read();
    auto second = read();
    CHECK(static_cast<bool>(state.previous_request) == pace::http::detail::cache_request_fields);
    auto& pool = pace::http::detail::idle_headers::local();
    if (!pool.count)
    {
        pace::http::header_map old{{"x-old", std::string(48, 'x')}, {"host", "old.example"}};
        pool.put(old, pace::resource_profile::balanced);
    }
    const auto before = pool.count;
    REQUIRE(before != 0);
    auto third = read();
    CHECK(pool.count + 1 == before);
    REQUIRE(third.fields.size() == 1);
    CHECK(third.fields.front().name == "user-agent");
    CHECK(third.fields.front().value == "new");
    CHECK_FALSE(third.fields.front().never_index);
    CHECK(third.unchecked().empty());
    CHECK(third.bytes == first.bytes);
    CHECK(third.count == first.count);
    CHECK(third.pseudo == first.pseudo);
    third.fields.front().value = "changed";
    third.fields.push_back({"host", "www"});
    CHECK(first.fields.front().value == "new");
    CHECK(second.fields.front().value == "new");
    auto fourth = read();
    REQUIRE(fourth.fields.size() == 1);
    CHECK(fourth.fields.front().value == "new");
    state.bounds.max_header_bytes = first.bytes - 1;
    CHECK_THROWS_AS(read(), const qpack::error&);
}

TEST_CASE("HTTP/3 request reuse checks all encoded bytes across out-of-order streams")
{
    struct receiver : events
    {
        void on_request(stream_id id, decoded_request& head)
        {
            heads.push_back(id);
            CHECK(head.pseudo[2] == (id == 4 ? "two" : "one"));
        }
    } calls;

    engine<receiver> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    for (stream_id id : {8, 0, 16, 4, 12})
    {
        const auto input = frame(1, hex("0000 d1 d7 c1 50 03") + (id == 4 ? "two" : "one"));
        CHECK(conn.read(id, input, true) == input.size());
    }
    CHECK(calls.heads == std::vector<stream_id>{8, 0, 16, 4, 12});
}

TEST_CASE("HTTP/3 request reuse excludes never-indexed, sensitive and oversized sections")
{
    const auto retained = [](const std::string& block)
    {
        detail::engine_state state(true, {}, false, 1);
        for (int i = 0; i < 3; ++i)
        {
            decoded_request head;
            state.read_request(block, {0, 0}, head);
            REQUIRE_FALSE(head.invalid);
        }
        return state.previous_request != nullptr;
    };
    const auto normal = hex("d1 d7 c1 50 03") + "one";
    CHECK(retained(normal) == pace::http::detail::cache_request_fields);
    CHECK_FALSE(retained(hex("d1 d7 c1 70 03") + "one")); // Never-indexed :authority.
    CHECK_FALSE(retained(normal + hex("75 01 61")));      // Never-indexed cookie.
    CHECK_FALSE(retained(normal + hex("55 01 61")));      // Cookie even without N.
    CHECK_FALSE(retained(normal + hex("76 01 78")));      // Never-indexed name reference.
    CHECK_FALSE(retained(normal + std::string(17, static_cast<char>(0xdd))));
    CHECK_FALSE(retained(hex("d1 d7 c1 50 7f 85 03") + std::string(516, 'a')));
}

TEST_CASE("HTTP/3 queued informational and final framing survives a partial write across inline storage")
{
    events calls;
    engine<events> conn(true, {}, calls);
    pace::http::header_map interim{{":status", "103"}, {"x-hint", std::string(96, 'a')}};
    conn.submit_informational(0, interim);
    const auto first = std::string(conn.write().chunks.front());
    REQUIRE(first.size() > 64);
    REQUIRE(first.size() <= 127);
    conn.advance(0, 2);
    conn.submit_informational(0, interim);
    conn.submit(0, {{":status", "200"}}, false);
    const auto pending = conn.write();
    REQUIRE(pending.fin);
    std::string wire = first.substr(0, 2) + std::string(pending.chunks.front());
    REQUIRE(wire.size() > 127);
    auto bytes = std::string_view(wire);
    qpack decoder(0);
    for (const auto status : {"103", "103", "200"})
    {
        frame_header frame;
        REQUIRE(read_frame_header(bytes, frame));
        REQUIRE(frame.type == 1);
        REQUIRE(frame.length <= bytes.size());
        const auto fields = decode(decoder, std::string(bytes.substr(0, frame.length)));
        CHECK(fields.get(":status") == status);
        bytes.remove_prefix(frame.length);
    }
    CHECK(bytes.empty());
    conn.close(0, no_error);
    conn.submit_generated(4, {204, {}, {}}, false);
    CHECK(conn.write().id == 4);
}

TEST_CASE("an HTTP/3 handler's stream error resets the stream and any other exception leaves the read")
{
    struct throwing : events
    {
        bool fatal = false;

        void on_headers(stream_id, pace::http::header_map&&, bool)
        {
            if (fatal)
            {
                throw std::runtime_error("handler failed");
            }
            throw stream_error{message_error};
        }
    } calls;

    engine<throwing> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    const auto request = frame(1, hex("0000 d1 d7 c1 70 09") + "localhost" + hex("c4"));
    CHECK(conn.read(0, request, true) == 0);
    CHECK(calls.resets == std::vector<std::pair<stream_id, std::uint64_t>>{{0, message_error}});
    calls.fatal = true;
    CHECK_THROWS_WITH_AS(conn.read(4, request, true), "handler failed", std::runtime_error);
    CHECK(calls.resets.size() == 1);
}

TEST_CASE("an HTTP/3 body the handler defers waits for resume")
{
    struct deferring : events
    {
        bool ready = false;

        body_chunk provide(stream_id)
        {
            return ready ? body_chunk{"late", nullptr, true} : body_chunk{};
        }
    } calls;

    engine<deferring> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    conn.submit(0, {{":status", "200"}}, true);
    auto out = conn.write();
    REQUIRE(out.id == 0);
    CHECK_FALSE(out.fin);
    CHECK(out.chunks[1].empty());
    conn.advance(0, out.chunks[0].size());
    CHECK(conn.write().id == -1);
    calls.ready = true;
    CHECK(conn.write().id == -1);
    conn.resume(0);
    out = conn.write();
    REQUIRE(out.id == 0);
    CHECK(out.fin);
    CHECK(out.chunks[1] == "late");
}

TEST_CASE("an HTTP/3 body the handler ends with trailers sends them after its DATA")
{
    struct trailing : events
    {
        pace::http::header_map trailers{{"x-trailer", "end"}};

        body_chunk provide(stream_id)
        {
            return {"body", &trailers, true};
        }
    } calls;

    engine<trailing> conn(true, {}, calls);
    conn.bind({3, 7, 11});
    (void)drain(conn, 3);
    conn.submit(0, {{":status", "200"}}, true);
    auto out = conn.write();
    REQUIRE(out.id == 0);
    CHECK_FALSE(out.fin);
    CHECK(out.chunks[1] == "body");
    conn.advance(0, out.chunks[0].size() + out.chunks[1].size());
    out = conn.write();
    REQUIRE(out.id == 0);
    CHECK(out.fin);
    CHECK(out.chunks[1].empty());
    auto trailer = out.chunks[0];
    frame_header header;
    REQUIRE(read_frame_header(trailer, header));
    CHECK(header.type == 1);
    CHECK(header.length == trailer.size());
    const auto encoded = std::string(out.chunks[0]);
    conn.advance(0, 1);
    out = conn.write();
    REQUIRE(out.id == 0);
    CHECK(out.fin);
    CHECK(out.chunks[0] == std::string_view(encoded).substr(1));
    conn.advance(0, out.chunks[0].size());
    // The stream stays schedulable until the driver closes it after the FIN.
    conn.close(0, no_error);
    CHECK(conn.write().id == -1);
}

TEST_CASE("QPACK decodes an encoder instruction only once all of it has arrived")
{
    qpack decoder(220);
    insert(decoder, hex("3fbd01"));
    // Insert with Literal Name: an invalid Huffman name (the EOS code), then a value of ten bytes. The stream delivers
    // it a byte at a time, and each byte parses it again from the start: until it is whole, nothing is decoded, so
    // the name's error does not show yet.
    const auto invalid = hex("64 ffffffff 0a 61626364656667686970");
    for (std::size_t size = 1; size < invalid.size(); ++size)
    {
        auto partial = std::string_view(invalid).substr(0, size);
        CHECK_FALSE(decoder.read_encoder(partial));
        CHECK(partial.size() == size);
    }
    auto whole = std::string_view(invalid);
    CHECK_THROWS_AS(decoder.read_encoder(whole), qpack::error);
    qpack valid(220);
    insert(valid, hex("3fbd01"));
    const auto instruction = hex("4a637573746f6d2d6b6579 8925a849e95bb8e8b4bf");
    for (std::size_t size = 1; size < instruction.size(); ++size)
    {
        auto partial = std::string_view(instruction).substr(0, size);
        CHECK_FALSE(valid.read_encoder(partial));
    }
    insert(valid, instruction);
    CHECK(valid.insert_count() == 1);
}
