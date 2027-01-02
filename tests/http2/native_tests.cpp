#include "http/field_compression.hpp"
#include "http/header_storage.hpp"
#include "http/request_cache.hpp"
#include "http/response_head_cache.hpp"
#include "http2/frame.hpp"
#include "http2/hpack.hpp"
#include "http2/native.hpp"
#include "runtime/resource_limits.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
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
    static constexpr bool stable_buffered_close = true;
    using engine_type = wire::engine<basic_events>;
    engine_type* engine = nullptr;
    // Called when a request's field section ends.
    std::function<void(engine_type&, std::int32_t)> respond;
    // Supplies the body of a stream submitted with body_source::provided.
    std::function<wire::body_chunk(std::int32_t, std::size_t)> body;

    std::function<void(std::span<indexed_field>)> inspect_fields;
    bool ended_at_begin = false;
    unsigned individual_closes = 0;

    void on_headers_begin(std::int32_t, wire::stream&, wire::block_kind, bool end_stream)
    {
        ended_at_begin = end_stream;
    }

    void on_fields(std::int32_t, wire::stream&, pace::http::header_map&, std::size_t)
    {
    }

    void on_fields(std::int32_t, wire::stream&, std::span<indexed_field>& fields, std::size_t)
    requires replay
    {
        if (inspect_fields)
        {
            inspect_fields(fields);
        }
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
        ++individual_closes;
    }

    wire::body_chunk provide(std::int32_t id, wire::stream&, std::size_t capacity)
    {
        return body(id, capacity);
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

TEST_CASE("shared response metadata recycling isolates edits, retained responses and idle workers")
{
    using pace::http::response;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    pace::http::detail::idle_file_headers pool;
    const response metadata{
        .content_type = std::string(72, 't'),
        .headers = {{"ETag", std::string(72, 'e')}, {"Accept-Ranges", "bytes"}},
    };
    response first{.content_type = {}};
    pool.copy(first, metadata);
    first.headers.push_back({"Content-Encoding", "br"});
    first.headers.push_back({"Vary", "Accept-Encoding"});
    const auto* original = first.headers.begin();
    const auto* type = first.content_type.data();
    const auto saved = first;
    first.headers[0].value = "edited";
    first.content_type[0] = 'x';
    pool.put(first);
    CHECK(first.headers.empty());
    CHECK(pool.spare_type.empty());
    REQUIRE(pool.spare.size() == 4);
    for (const auto& field : pool.spare)
    {
        CHECK(field.name.empty());
        CHECK(field.value.empty());
    }
    response next{.content_type = {}};
    pool.copy(next, metadata);
    CHECK(next.content_type.data() == type);
    CHECK(next.content_type == metadata.content_type);
    CHECK(next.headers.begin() == original);
    CHECK(next.headers.size() == 2);
    CHECK(next.headers.get("etag") == std::string(72, 'e'));
    CHECK(next.headers.get("vary").empty());
    CHECK(saved.headers.get("content-encoding") == "br");
    response concurrent{.content_type = {}};
    pool.copy(concurrent, metadata);
    CHECK(concurrent.content_type.data() != type);
    CHECK(concurrent.headers.begin() != original);
    concurrent.headers[0].never_index = true;
    pool.put(concurrent);
    CHECK(concurrent.headers.size() == 2);
    CHECK(concurrent.content_type == metadata.content_type);
    concurrent.headers[0] = {"big", std::string(4096, 'b')};
    pool.put(concurrent);
    CHECK(concurrent.headers.size() == 2);
    CHECK(concurrent.content_type == metadata.content_type);
    pool.put(next);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(pool.spare.capacity() == 0);
    CHECK(pool.spare_type.capacity() == std::string().capacity());
    CHECK(saved.headers.get("etag") == std::string(72, 'e'));
    CHECK(concurrent.headers.get("big").size() == 4096);
    next = metadata;
    next.content_type.assign(4096, 'm');
    pool.put(next);
    CHECK(pool.spare_type.capacity() == std::string().capacity());
}

TEST_CASE("multiplexed target buffers are empty on release, bounded and retired on idle workers")
{
    using pool_type = pace::http::detail::idle_targets;
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    auto& pool = pool_type::local();
    const std::string path = "/files/" + std::string(96, 'x');
    while (pool.count)
    {
        std::string unused;
        pool_type::assign(unused, path);
    }
    auto first = path;
    const auto saved = first;
    pool_type::release(first, pace::resource_profile::balanced);
    REQUIRE(pool.count == 1);
    CHECK(pool.buffers[0].empty());
    std::string next;
    pool_type::assign(next, "/");
    CHECK(pool.count == 1);
    pool_type::assign(next, std::string(pool_type::bytes + 1, 'y'));
    pool_type::release(next, pace::resource_profile::balanced);
    CHECK(pool.count == 1);
    std::string live;
    const auto replacement = "/other?q=" + std::string(61, 'a');
    pool_type::assign(live, replacement);
    CHECK(pool.count == 0);
    for (unsigned i = 0; i < 10; ++i)
    {
        auto spare = path;
        pool_type::release(spare, pace::resource_profile::low_memory);
    }
    CHECK(pool.count == 8);
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(pool.count == 0);
    CHECK(live == replacement);
    CHECK(saved == path);
}

TEST_CASE("multiplexed header slots age while live maps and saved copies stay independent")
{
    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    pace::http::detail::idle_headers pool;
    constexpr auto profile = pace::resource_profile::balanced;
    pace::http::header_map first{{"host", "example.test"}, {"x-token", std::string(90, 't')}};
    const auto copy = first;
    const auto* original = first.begin();
    pool.put(first, profile);
    CHECK(first.empty());
    REQUIRE(pool.count == 1);
    if constexpr (!pace::http::detail::cache_request_fields)
    {
        REQUIRE(pool.buffers[0].size() == 2);
        for (const auto& field : pool.buffers[0])
        {
            CHECK(field.name.empty());
            CHECK(field.value.empty());
        }
        CHECK(pool.buffers[0][1].value.capacity() >= 90);
    }
    pace::http::header_map next;
    pool.take(next, 2);
    REQUIRE(next.begin() == original);
    next[0] = {"host", "other.test"};
    next[1] = {"other", "value"};
    CHECK(copy.get("x-token") == std::string(90, 't'));
    CHECK(copy.get("host") == "example.test");
    pace::http::header_map spare{{"host", "a"}, {"x", "one"}};
    pool.put(spare, profile);
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(pool.count == 0);
    CHECK(next.get("host") == "other.test");
    CHECK(next.get("other") == "value");
    next[1].never_index = true;
    pool.put(next, profile);
    CHECK(pool.count == 0);
    CHECK(next.get("other") == "value");
    next[1] = {"big", std::string(4096, 'x')};
    pool.put(next, profile);
    CHECK(pool.count == 0);
}

TEST_CASE("shared response heads keep adjacent lengths when a different length maps to the same slot")
{
    struct head
    {
        unsigned length = 0;
    };

    pace::http::detail::shared_head_cache<head> table;
    auto lookup = [&](unsigned length) -> head&
    { return table.candidate(length, [length](const auto& prior) { return prior.length == length; }); };
    for (unsigned i = 1; i <= 8; ++i)
    {
        lookup(i).length = i;
    }
    // 32 has the same home as 1 in the 31-slot cache. Eight adjacent
    // occupied slots need not displace the entry at that home.
    lookup(32).length = 32;
    for (unsigned i = 1; i <= 8; ++i)
    {
        CHECK(lookup(i).length == i);
    }
    CHECK(lookup(32).length == 32);
}

TEST_CASE("shared response heads age independently across collisions and idle bursts")
{
    struct head
    {
        unsigned length{};
        std::shared_ptr<unsigned> owned;
    };

    pace::detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    pace::http::detail::shared_head_cache<head> table;
    auto lookup = [&](unsigned n) -> head&
    { return table.candidate(n, [n](const auto& prior) { return prior.length == n; }); };
    auto own = [&](unsigned n)
    {
        auto& entry = lookup(n);
        entry = {n, std::make_shared<unsigned>(n)};
        return std::weak_ptr<unsigned>(entry.owned);
    };
    auto cold = own(30);
    auto hot = own(61);
    auto kept = own(92).lock();
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(lookup(61).owned == hot.lock());
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(cold.expired());
    CHECK_FALSE(hot.expired());
    CHECK(kept.use_count() == 1);
    CHECK(lookup(61).owned == hot.lock());
    auto collision = own(123);
    CHECK(lookup(61).owned == hot.lock());
    CHECK(worker.poll_timeout(-1) == 0);
    CHECK(worker.poll_timeout(-1) == -1);
    CHECK(hot.expired());
    CHECK(collision.expired());
    CHECK(lookup(61).length == 0);
    CHECK_FALSE(own(61).expired());
    CHECK(*kept == 92);
}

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

TEST_CASE("Huffman decoding keeps padding, EOS and output limits consistent across scratch and spill")
{
    using namespace pace::http::compression;
    std::array<char, 64> local{};
    std::string spill;
    for (const auto capacity : {std::size_t{0}, local.size()})
    {
        auto space = std::span{local}.first(capacity);
        std::string_view decoded;
        const auto valid = hex("f1e3c2e5f23a6ba0ab90f4ff");
        CHECK(decode_huffman_view(valid, space, spill, decoded, 15) == string_error::none);
        CHECK(decoded == "www.example.com");
        CHECK(decode_huffman_view(valid, space, spill, decoded, 14) == string_error::header_limit);
        CHECK(decoded == "www.example.co");
        for (const auto* invalid : {"ff", "ffff", "ffffffff", "f1e3c2e5f23a6ba0ab90f4fe"})
        {
            CHECK(decode_huffman_view(hex(invalid), space, spill, decoded, 64) == string_error::invalid_encoding);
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

TEST_CASE("HPACK owning fields survive growth and eviction while discarded inserts stay synchronized")
{
    hpack decoder(64);
    const auto dropped = decoder.decode(hex("4001780179"), 34, 2, 1, false);
    REQUIRE(dropped.error == hpack_error::none);
    CHECK(dropped.fields.empty());
    CHECK(dropped.list_size == 34);

    // Index 62 is x: y. Grow beyond the small initial reservation, keep
    // one never-indexed literal and evict x: y with user-agent: a.
    const auto block = hex("be9090909090909090100178017a7a0161");
    const auto many = decoder.decode(block, 591, 239, 11);
    REQUIRE(many.error == hpack_error::none);
    REQUIRE(many.fields.size() == 11);
    CHECK(many.list_size == 591);
    CHECK(many.fields[0].name == "x");
    CHECK(many.fields[0].value == "y");
    CHECK(many.fields[8].name == "accept-encoding");
    CHECK(many.fields[9].value == "z");
    CHECK(many.fields[9].never_index);
    CHECK(many.fields[10].name == "user-agent");
    const auto single = decoder.decode(hex("be"), 43, 11, 1);
    REQUIRE(single.error == hpack_error::none);
    REQUIRE(single.fields.size() == 1);
    CHECK(single.fields[0].name == "user-agent");
    CHECK(single.fields[0].value == "a");
    CHECK(decoder.decode(hex("be82"), 1000, 1000, 1).error == hpack_error::header_limit);
    CHECK(decoder.decode(hex("be82"), 1000, 1000, 1, false).error == hpack_error::header_limit);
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

TEST_CASE("HPACK charges the full decoded size of each repeated dynamic reference")
{
    hpack decoder;
    hpack_field_block views;
    const auto entry = hex("4001787f01") + std::string(128, 'a'); // x: (128 bytes) at index 62.
    REQUIRE(decoder.decode(entry, 161, 129, 1).error == hpack_error::none);
    constexpr auto count = hpack_field_block::capacity;
    const auto fields = std::string(count - 1, '\xbe') + hex("0f2f026162"); // Last field borrows the name only.
    constexpr auto decoded = 129 * (count - 1) + 3;
    constexpr auto list = decoded + 32 * count;
    REQUIRE(decoder.decode_views(fields, list, decoded, count, views));
    REQUIRE(views.count == count);
    CHECK(views.list_size == list);
    CHECK(views.entries.front().value.size() == 128);
    CHECK(views.entries.back().value == "ab");
    CHECK_FALSE(decoder.decode_views(fields, list, decoded - 1, count, views));
    CHECK(views.count == 0);
    CHECK_FALSE(decoder.decode_views(fields, list - 1, decoded, count, views));
    CHECK(views.list_size == 0);
    CHECK_FALSE(decoder.decode_views(fields, list, decoded, count - 1, views));
    CHECK(decoder.decode(fields, list, decoded - 1, count).error == hpack_error::header_limit);
    CHECK(decoder.decode(fields, list - 1, decoded, count).error == hpack_error::header_limit);
    REQUIRE(decoder.decode_views(fields, list, decoded, count, views));
    CHECK(views.entries.back().name == "x");
}

TEST_CASE("HPACK borrowed fields handle extended indices and adjacent literals within exact limits")
{
    hpack decoder;
    hpack_field_block views;
    // Fill indices 62 through 127. Index 127 no longer fits in one octet.
    for (unsigned i = 0; i < 66; ++i)
    {
        auto update = hex("400178");
        pace::http::compression::write_string(update, std::to_string(i));
        REQUIRE(decoder.decode(update, 100, 100, 1).error == hpack_error::none);
    }
    // Indexed 126 and 127, empty Huffman literal, then the same indexed name
    // with a long Huffman value, a raw value, and another indexed field.
    const std::string text(200, '0');
    auto block = hex("feff0004800f70");
    pace::http::compression::write_string(block, text);
    block += hex("04022f78be");
    const auto decoded = decoder.decode(block, 4096, 4096, 6);
    REQUIRE(decoded.error == hpack_error::none);
    const auto bytes = decoded.list_size - std::size_t{6} * 32;
    CHECK_FALSE(decoder.decode_views(block, decoded.list_size, bytes - 1, 6, views));
    CHECK_FALSE(decoder.decode_views(hex("ff01"), 100, 100, 1, views));
    CHECK_FALSE(decoder.decode_views(hex("80"), 100, 100, 1, views));
    REQUIRE(decoder.decode_views(block, decoded.list_size, bytes, 6, views));
    std::fill(block.begin(), block.end(), '!');
    REQUIRE(views.count == 6);
    CHECK(views.entries[0].value == "1");
    CHECK(views.entries[1].value == "0");
    CHECK(views.entries[2].value.empty());
    CHECK(views.entries[3].name == "x");
    CHECK(views.entries[3].value == text);
    CHECK(views.entries[4].value == "/x");
    CHECK(views.entries[5].value == "65");
    CHECK_FALSE(decoder.decode_views(hex("04022f78"), 39, 6, 1, views));
    REQUIRE(decoder.decode_views(hex("04022f78"), 39, 7, 1, views));
    CHECK(views.entries[0].value == "/x");
}

TEST_CASE("HPACK borrowed literals preserve expanded values at the compact block limits")
{
    hpack decoder;
    hpack_field_block views;
    // Five bits per zero, two bytes for the string length and one for the indexed name.
    const std::string value(404, '0');
    auto block = hex("04");
    pace::http::compression::write_string(block, value);
    REQUIRE(block.size() == 256);
    REQUIRE(decoder.decode_views(block, 441, 409, 1, views));
    CHECK(views.entries[0].value == value);
    CHECK_FALSE(decoder.decode_views(block, 441, 408, 1, views));
    CHECK_FALSE(decoder.decode_views(block + hex("82"), 1024, 1024, 2, views));
    block.clear();
    for (std::size_t i = 0; i < views.entries.size(); ++i)
    {
        block += hex("0101");
        block += static_cast<char>('a' + i);
    }
    REQUIRE(decoder.decode_views(block, 1024, 1024, 32, views));
    REQUIRE(views.count == views.entries.size());
    for (std::size_t i = 0; i < views.count; ++i)
    {
        CHECK(views.entries[i].value == std::string(1, static_cast<char>('a' + i)));
    }
    CHECK_FALSE(decoder.decode_views(block + hex("0100"), 1024, 1024, 32, views));
}

TEST_CASE("HPACK keeps multiple unindexed values stable across growth, reuse and fallback")
{
    hpack decoder;
    hpack_field_block views;
    // Empty, Huffman, indexed, large raw, then another Huffman literal.
    const auto block = hex("0100048462539d5f820f2b60") + std::string(96, 'z') + hex("048462539d5f");
    const auto decoded = decoder.decode(block, 4096, 4096, 5);
    REQUIRE(decoded.error == hpack_error::none);
    const auto bytes = decoded.list_size - std::size_t{5} * 32;
    REQUIRE(decoder.decode_views(block, decoded.list_size, bytes, 5, views));
    CHECK(views.list_size == decoded.list_size);
    REQUIRE(views.count == 5);
    for (std::size_t i = 0; i < views.count; ++i)
    {
        CHECK(views.entries[i].name == decoded.fields[i].name);
        CHECK(views.entries[i].value == decoded.fields[i].value);
    }
    CHECK_FALSE(decoder.decode_views(block, decoded.list_size - 1, bytes, 5, views));
    CHECK_FALSE(decoder.decode_views(block, decoded.list_size, bytes - 1, 5, views));
    CHECK_FALSE(decoder.decode_views(block, decoded.list_size, bytes, 4, views));
    CHECK_FALSE(decoder.decode_views(block + hex("0481ff"), 4096, 4096, 6, views));
    CHECK_FALSE(decoder.decode_views(block + hex("140178"), 4096, 4096, 6, views));
    CHECK_FALSE(decoder.decode_views(block + hex("4001780179"), 4096, 4096, 6, views));
    CHECK_FALSE(decoder.decode_views(hex("be"), 4096, 4096, 6, views));
    REQUIRE(decoder.decode_views(hex("04022f780f0d0139"), 4096, 4096, 2, views));
    CHECK(views.entries[0].value == "/x");
    CHECK(views.entries[1].name == "content-length");
    CHECK(views.entries[1].value == "9");
}

TEST_CASE("HPACK compact requests own permuted pseudo-fields and repeated headers at the exact limits")
{
    hpack decoder;
    // Authority at 62, User-Agent at 63.
    REQUIRE(decoder.decode(hex("7a0261624103613a31"), 4096, 4096, 2).error == hpack_error::none);
    const auto target = "/articles/" + std::string(126, '0') + "?q=%20";
    auto path = hex("04");
    pace::http::compression::write_string(path, target);
    const std::array pseudo{hex("83"), hex("87"), path, hex("be")};
    std::array order{0, 1, 2, 3};
    do
    {
        std::string block;
        for (const auto i : order)
        {
            block += pseudo[i];
        }
        block += hex("bf90bf");
        const auto full = decoder.decode(block, 4096, 4096, 7);
        REQUIRE(full.error == hpack_error::none);
        const auto bytes = full.list_size - full.fields.size() * 32;
        hpack_request row;
        REQUIRE(decoder.decode_request(block, full.list_size, bytes, 7, row));
        std::fill(block.begin(), block.end(), '!');
        CHECK(row.fields == 7);
        CHECK(row.list_size == full.list_size);
        CHECK(row.port == 443);
        CHECK(row.site);
        CHECK(row.request.method == "POST");
        CHECK(row.request.target == target);
        const auto& fields = row.request.headers;
        REQUIRE(fields.size() == 4);
        CHECK(fields.front().name == "host");
        CHECK(fields.front().value == "a:1");
        for (std::size_t i = 1; i < fields.size(); ++i)
        {
            CHECK(fields[i].name == full.fields[i + 3].name);
            CHECK(fields[i].value == full.fields[i + 3].value);
            CHECK_FALSE(fields[i].never_index);
        }
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_CASE("HPACK compact requests trim extended references and preserve saved strings through eviction")
{
    hpack decoder;
    // Shift User-Agent to 127, encoded in two octets. It is repeated
    // in the request so the decoded and list charges count it twice.
    const std::string agent(80, 'x');
    REQUIRE(decoder.decode(hex("7a50") + agent, 256, 256, 1).error == hpack_error::none);
    for (unsigned i = 0; i < 64; ++i)
    {
        REQUIRE(decoder.decode(hex("4001780179"), 256, 256, 1).error == hpack_error::none);
    }
    REQUIRE(decoder.decode(hex("4103613a31"), 256, 256, 1).error == hpack_error::none);
    auto block = hex("828604032f6f6bbeff00ff00");
    const auto full = decoder.decode(block, 1024, 1024, 6);
    REQUIRE(full.error == hpack_error::none);
    const auto bytes = full.list_size - full.fields.size() * 32;
    const auto misses = [&](std::size_t list, std::size_t decoded, std::size_t fields)
    {
        hpack_request row;
        CHECK_FALSE(decoder.decode_request(block, list, decoded, fields, row));
    };
    misses(full.list_size - 1, bytes, 6);
    misses(full.list_size, bytes - 1, 6);
    misses(full.list_size, bytes, 5);
    hpack_request row;
    REQUIRE(decoder.decode_request(block, full.list_size, bytes, 16, row));
    std::fill(block.begin(), block.end(), '!');
    decoder.decoder_limit(0);
    hpack_request pending;
    CHECK_FALSE(decoder.decode_request(hex("828684be"), 1024, 1024, 4, pending));
    REQUIRE(decoder.decode(hex("20"), 1024, 1024, 1).error == hpack_error::none);
    CHECK(row.fields == 6);
    CHECK(row.list_size == full.list_size);
    CHECK(row.port == 80);
    CHECK(row.request.target == "/ok");
    REQUIRE(row.request.headers.size() == 3);
    CHECK(row.request.headers.front().value == "a:1");
    CHECK(row.request.headers[1].value == agent);
    CHECK(row.request.headers[2].value == agent);
}

TEST_CASE("HPACK compact request misses cannot change the dynamic table or inherit checked values")
{
    hpack decoder;
    REQUIRE(decoder.decode(hex("4103613a31"), 1024, 1024, 1).error == hpack_error::none);
    for (const auto* bytes : {
             "828684",             // Missing authority.
             "82868484",           // Duplicate path.
             "828690be84",         // Pseudo-field after regular field.
             "828684be82",         // Duplicate method.
             "828684be80",         // Invalid index.
             "828684beff",         // Truncated extension.
             "82860481ffbe",       // Invalid Huffman padding.
             "828604022f25be",     // Bad path escape.
             "828604012abe",       // Only OPTIONS accepts *.
             "8286840f2f03613a78", // Borrowing :authority's name does not validate a:x.
             "828684be0f2b010d",   // Unchecked User-Agent.
             "828684be7a0178",     // Table insertion.
             "20828684be",         // Table size update.
             "828614012fbe",       // Never-indexed path.
             "828684be0f0d0131",   // Content-Length requires stream validation.
         })
    {
        CAPTURE(bytes);
        hpack_request row;
        CHECK_FALSE(decoder.decode_request(hex(bytes), 1024, 1024, 16, row));
    }
    hpack_request row;
    REQUIRE(decoder.decode_request(hex("828684be"), 1024, 1024, 4, row));
    CHECK(row.request.header("host") == "a:1");
    CHECK(row.request.target == "/");

    // Dynamic paths carry their name, never a blanket grammar check.
    REQUIRE(decoder.decode(hex("44032f6f6b44022f25"), 1024, 1024, 2).error == hpack_error::none);
    hpack_request dynamic;
    REQUIRE(decoder.decode_request(hex("8286bfc0"), 1024, 1024, 4, dynamic));
    CHECK(dynamic.request.target == "/ok");
    hpack_request invalid;
    CHECK_FALSE(decoder.decode_request(hex("8286bec0"), 1024, 1024, 4, invalid));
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

TEST_CASE("HPACK repeated lengths do not evict validators on every response")
{
    // Five 51-byte lengths and five 54-byte validators just exceed 512.
    // The final insertion evicts only the very first Content-Length.
    hpack encoder;
    hpack decoder;
    encoder.encoder_limit(512);
    decoder.decoder_limit(512);
    std::array<hpack_encoding, 5> prepared;
    const auto send = [&](unsigned i)
    {
        const pace::http::header_map fields{
            {":status", "200"},
            {"content-length", std::to_string(10000U + i)},
            {"etag", std::string(1, '"') + std::string(16, static_cast<char>('a' + i)) + '"'}
        };
        const auto block = encoder.encode(fields, prepared[i]);
        auto decoded = decoder.decode(block, 1024, 1024, 3);
        REQUIRE(decoded.error == hpack_error::none);
        REQUIRE(decoded.fields.size() == fields.size());
        for (std::size_t j = 0; j < fields.size(); ++j)
        {
            CHECK(decoded.fields[j].name == fields[j].name);
            CHECK(decoded.fields[j].value == fields[j].value);
            CHECK_FALSE(decoded.fields[j].never_index);
        }
        return block.size();
    };
    for (unsigned i = 0; i < prepared.size(); ++i)
    {
        send(i);
    }
    for (unsigned pass = 0; pass < 3; ++pass)
    {
        CHECK(send(0) > 3);
        CHECK(prepared[0].revision);
        for (unsigned i = 1; i < prepared.size(); ++i)
        {
            CHECK(send(i) == 3);
        }
    }

    // Pending reductions must evict the old validators, even after a
    // subsequent increase before the next response. Send both limits.
    for (auto limit : {256U, 32U, 128U, 512U})
    {
        encoder.encoder_limit(limit);
        decoder.decoder_limit(limit);
    }
    CHECK(send(4) > 3);
    CHECK(prepared[4].bytes.starts_with(hex("3f013fe103")));
    CHECK(send(4) == 3);
    for (unsigned i = 0; i < prepared.size(); ++i)
    {
        send(i);
    }

    // Dropping then restoring the table must permit a fresh insertion.
    encoder.encoder_limit(0);
    decoder.decoder_limit(0);
    CHECK(send(0) > 3);
    encoder.encoder_limit(512);
    decoder.decoder_limit(512);
    CHECK(send(0) > 3);
    CHECK(send(0) == 3);
}

TEST_CASE("HTTP/2 single-field trailers use only live HPACK indices and preserve update order")
{
    using pace::http::header_map;
    hpack encoder;
    hpack decoder;
    const auto send = [&](const header_map& fields)
    {
        const auto block = encoder.encode(fields);
        const auto decoded = decoder.decode(block, 1024, 1024, 1);
        REQUIRE(decoded.error == hpack_error::none);
        REQUIRE(decoded.fields.size() == 1);
        CHECK(decoded.fields.front().name == fields.front().name);
        CHECK(decoded.fields.front().value == fields.front().value);
        CHECK(decoded.fields.front().never_index == fields.front().never_index);
        return block.size();
    };
    const header_map trailer{{"x-final", "ok"}};
    CHECK(send(trailer) > 1);
    CHECK(send(trailer) == 1);
    CHECK(send({{"x-final", "retry"}}) > 1);
    CHECK(send({{"x-final", "ok", true}}) > 1);
    CHECK(send(trailer) == 1);

    // Retain the matching index but require the smallest pending table
    // capacity to be sent before it.
    encoder.encoder_limit(256);
    encoder.encoder_limit(1024);
    decoder.decoder_limit(256);
    decoder.decoder_limit(1024);
    CHECK(send(trailer) > 1);
    CHECK(send(trailer) == 1);
    encoder.encoder_limit(0);
    CHECK(send(trailer) > 1);
    CHECK(send(trailer) > 1);
    encoder.encoder_limit(4096);
    decoder.decoder_limit(4096);
    CHECK(send(trailer) > 1);
    CHECK(send(trailer) == 1);
}

TEST_CASE("HTTP/2 short frame appends preserve lengths, flags, payload and stream identifiers")
{
    std::string bytes = "before";
    wire::write_frame(bytes, wire::window_update, 0, 0, hex("00120001"));
    wire::write_frame(bytes, wire::headers, wire::flag_end_headers, 0x71230405, hex("88bebfc0"));
    wire::write_frame(bytes, wire::data, wire::flag_end_stream, 0x71230405, hex("00ff8000"));
    wire::write_frame(bytes, wire::rst_stream, 0, 17, hex("00000008"));
    wire::write_frame(bytes, wire::data, 0, 19, "abc");
    wire::write_frame(bytes, wire::data, 0, 19, "12345");
    wire::write_frame(bytes, wire::data, wire::flag_end_stream, 19, {});
    CHECK(
        bytes
        == "before"
               + hex(
                   "00000408000000000000120001"
                   "00000401047123040588bebfc0"
                   "00000400017123040500ff8000"
                   "00000403000000001100000008"
                   "000003000000000013616263"
                   "0000050000000000133132333435"
                   "000000000100000013"
               )
    );
}

TEST_CASE("HTTP/2 independent field blocks retain only live HPACK positions")
{
    hpack encoder;
    hpack decoder;
    hpack_indices hints;
    hints.generated_date = true;
    pace::http::header_map fields{
        {":status", "200"},
        {"content-length", "71"},
        {"date", "Sun, 06 Nov 1994 08:49:37 GMT"},
        {"content-type", "text/plain"}
    };
    const auto round_trip = [&]
    {
        const auto block = encoder.encode(fields, hints);
        const auto decoded = decoder.decode(block, 1024, 1024, 4);
        REQUIRE(decoded.error == hpack_error::none);
        REQUIRE(decoded.fields.size() == fields.size());
        for (std::size_t i = 0; i < fields.size(); ++i)
        {
            CHECK(decoded.fields[i].name == fields[i].name);
            CHECK(decoded.fields[i].value == fields[i].value);
            CHECK(decoded.fields[i].never_index == fields[i].never_index);
        }
        return block;
    };
    round_trip();
    round_trip();
    CHECK(hints.count == 0);
    round_trip();
    REQUIRE(hints.count == 4);
    const auto block = round_trip();
    REQUIRE(block.size() == hints.count);
    for (std::size_t i = 0; i < block.size(); ++i)
    {
        CHECK(static_cast<unsigned char>(block[i]) == (128U | hints.positions[i]));
    }
    fields.remove("content-type");
    round_trip();
    REQUIRE(hints.count == 3);
    CHECK(round_trip().size() == 3);
    fields.push_back({"content-type", "text/plain"});
    round_trip();
    REQUIRE(hints.count == 4);
    CHECK(round_trip().size() == 4);
    REQUIRE(decoder.decode(encoder.encode({{"x", "new"}}), 1024, 1024, 4).error == hpack_error::none);
    round_trip();
    encoder.encoder_limit(0);
    round_trip();
    CHECK(hints.count == 0);
    encoder.encoder_limit(4096);
    round_trip();
    round_trip();
    CHECK(hints.count == 4);
    fields[1].never_index = true;
    hints = {};
    round_trip();
    round_trip();
    CHECK(hints.count == 0);
}

TEST_CASE("HTTP/2 HPACK promotes only a repeated generated Date and follows table changes")
{
    hpack encoder;
    hpack decoder;
    hpack_encoding cached;
    cached.generated_date = true;
    pace::http::header_map fields{{":status", "200"}, {"date", "Sun, 06 Nov 1994 08:49:37 GMT"}};
    const auto send = [&](hpack_encoding& slot)
    {
        const auto block = encoder.encode(fields, slot);
        auto decoded = decoder.decode(block, 1024, 1024, 2);
        REQUIRE(decoded.error == hpack_error::none);
        REQUIRE(decoded.fields.size() == 2);
        CHECK(decoded.fields[1].name == "date");
        CHECK(decoded.fields[1].value == fields[1].value);
        CHECK(decoded.fields[1].never_index == fields[1].never_index);
        return block.size();
    };
    // No other insertions in this head. The first literal still needs a second look.
    CHECK(send(cached) > 2);
    CHECK_FALSE(cached.revision);
    CHECK(send(cached) > 2);
    CHECK_FALSE(cached.revision);
    CHECK(send(cached) == 2);
    CHECK(cached.revision);
    CHECK(send(cached) == 2);

    hpack_encoding supplied;
    CHECK(send(supplied) > 2);
    CHECK(send(supplied) > 2);
    fields[1].never_index = true;
    supplied = {};
    CHECK(send(supplied) > 2);
    fields[1].never_index = false;

    hpack_encoding next;
    next.generated_date = true;
    fields[1].value = "Sun, 06 Nov 1994 08:49:38 GMT";
    CHECK(send(next) > 2);
    CHECK(send(next) > 2);
    CHECK(send(next) == 2);
    fields[1].value = "Sun, 06 Nov 1994 08:49:37 GMT";
    CHECK(send(cached) == 2);

    // Once evicted, this block must insert the date again before using a short index.
    for (unsigned i = 0; i < 128; ++i)
    {
        auto block = encoder.encode({{"x-evict", std::to_string(i)}});
        REQUIRE(decoder.decode(block, 1024, 1024, 1).error == hpack_error::none);
    }
    CHECK(send(cached) > 2);
    CHECK(send(cached) == 2);

    for (auto limit : {0U, 128U, 4096U})
    {
        encoder.encoder_limit(limit);
        decoder.decoder_limit(limit);
        CHECK(send(cached) > 2);
        CHECK_FALSE(cached.revision);
        CHECK((send(cached) == 2) == (limit == 4096));
        CHECK((send(cached) == 2) == (limit == 4096));
    }
}

TEST_CASE("HTTP/2 drains a buffered response across window updates before its trailers")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400000003")));
    h2.receive(frame(wire::headers, 5, 1, get_block));
    h2.engine.open_streams().at(1).extension().trailers = {{"x", "end"}};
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
    h2.events.body = [&](std::int32_t, std::size_t)
    {
        if (!std::exchange(ready, false))
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        return wire::body_chunk{.bytes = "echo", .borrow_through_write = true};
    };
    h2.receive(frame(wire::headers, 4, 1, get_block));
    REQUIRE(!h2.send().empty());
    const auto send_data = [&]
    {
        ready = true;
        h2.engine.open_streams().at(1).resume_data();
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

TEST_CASE("HTTP/2 bounds complete and continued HEADERS by field block bytes")
{
    limits bounds;
    bounds.max_header_block_frames = 2;
    bounds.max_header_block_bytes = get_block.size();
    replaying_server h2(bounds);
    std::vector<std::int32_t> delivered;
    h2.events.respond = [&](auto&, std::int32_t id) { delivered.push_back(id); };
    const auto prefixed = hex("020000000010") + std::string(get_block) + hex("0000");
    const auto flags = wire::flag_padded | wire::flag_priority | wire::flag_end_headers | wire::flag_end_stream;
    h2.receive(
        frame(wire::headers, flags, 1, prefixed) + frame(wire::headers, 1, 3, get_block.substr(0, 1))
        + frame(wire::continuation, 4, 3, get_block.substr(1)) + frame(wire::headers, 5, 5, get_block)
    );
    REQUIRE(delivered == std::vector<std::int32_t>{1, 3, 5});
    SUBCASE("oversize complete section")
    {
        h2.receive(frame(wire::headers, 5, 7, std::string(get_block) + hex("90")));
    }
    SUBCASE("oversize initial fragment")
    {
        h2.receive(frame(wire::headers, 1, 7, std::string(get_block) + hex("90")));
    }
    SUBCASE("oversize final fragment")
    {
        h2.receive(frame(wire::headers, 1, 7, get_block) + frame(wire::continuation, 4, 7, hex("90")));
    }
    CHECK(delivered.size() == 3);
    h2.check_goaway(wire::enhance_your_calm);
}

TEST_CASE("HTTP/2 upload heads use the input delivery that completes the field section")
{
    using clock = std::chrono::steady_clock;
    replaying_server h2;
    std::vector<clock::time_point> opened;
    h2.events.respond = [&](auto& engine, std::int32_t) { opened.push_back(engine.received_at()); };
    h2.receive(frame(wire::headers, 0, 1, get_block.substr(0, 2)));
    CHECK(opened.empty());

    const auto before = clock::now();
    h2.receive(
        frame(wire::continuation, 4, 1, get_block.substr(2)) + frame(wire::headers, 4, 3, get_block)
        + frame(wire::data, 1, 3, "body")
    );
    REQUIRE(opened.size() == 2);
    CHECK(opened[0] >= before);
    CHECK(opened[0] == opened[1]);
    CHECK(opened[1] <= clock::now());

    const auto later = clock::now();
    h2.receive(frame(wire::headers, 4, 5, get_block) + frame(wire::data, 1, 1, "body"));
    REQUIRE(opened.size() == 3);
    CHECK(opened[2] >= later);
    CHECK(h2.engine.connection_error() == wire::no_error);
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
    h2.events.body = [](std::int32_t, std::size_t capacity)
    {
        CHECK(capacity != 0);
        return wire::body_chunk{"\1", wire::body_status::end};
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
        engine.open_streams().at(id).mark_data_finished();
    };
    h2.events.body = [](std::int32_t, std::size_t capacity)
    {
        CHECK(capacity == 0);
        return wire::body_chunk{.status = wire::body_status::end};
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
          pace::http::header_field{":method", "\tGET"},
          pace::http::header_field{":scheme", "9http"},
          pace::http::header_field{":scheme", "http "},
          pace::http::header_field{":protocol", "chat\r"},
          pace::http::header_field{":path", "/path\n"},
          pace::http::header_field{":path", std::string("/a\0b", 4)},
          pace::http::header_field{":authority", "person@localhost"},
          pace::http::header_field{":authority", "[invalid]"},
          pace::http::header_field{":authority", "[v1.a%20]"},
          pace::http::header_field{":authority", "host%2"},
          pace::http::header_field{":path", "/a?x=%"},
          pace::http::header_field{":path", "/a%2"},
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
    auto accepted = valid;
    accepted[2].value = "[vF.test:zone]:8443";
    accepted[3].value = "/a:b/@c%2F?next=/x?y=%3a%2B";
    std::int32_t dispatched = 0;
    h2.events.respond = [&](auto&, std::int32_t stream_id) { dispatched = stream_id; };
    h2.receive(frame(wire::headers, 5, id, client.encode(accepted)));
    CHECK(dispatched == id);
    id += 2;
    h2.receive(frame(wire::headers, 5, id, get_block));
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 pseudo-field lookup requires the full spelling before dispatch")
{
    replaying_server h2;
    hpack client;
    std::int32_t id = 1;
    for (const auto* name : {":", ":x", ":xethod", ":schem", ":patH", ":authOrity", ":protocols", ":stats"})
    {
        const pace::http::header_map
            fields{{":method", "GET"}, {":scheme", "http"}, {":authority", "localhost"}, {":path", "/"}, {name, "x"}};
        // The second block may borrow the invalid field from the dynamic table.
        for (int repeat = 0; repeat < 2; ++repeat)
        {
            h2.receive(frame(wire::headers, 5, id, client.encode(fields)));
            CHECK(h2.send() == frame(wire::rst_stream, 0, id, hex("00000001")));
            id += 2;
        }
    }
    std::int32_t dispatched = 0;
    h2.events.respond = [&](auto&, std::int32_t stream_id) { dispatched = stream_id; };
    h2.receive(frame(wire::headers, 5, id, get_block));
    CHECK(dispatched == id);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("borrowed HPACK names follow eviction and new literal values retain their own validation")
{
    replaying_server h2;
    std::int32_t id = 1;
    std::int32_t delivered = 0;
    h2.events.respond = [&](auto&, std::int32_t stream_id) { delivered = stream_id; };
    const auto send = [&](std::string_view bytes, bool valid)
    {
        CAPTURE(bytes);
        delivered = 0;
        h2.receive(frame(wire::headers, 5, id, hex(bytes)));
        CHECK(delivered == (valid ? id : 0));
        CHECK(h2.send() == (valid ? std::string{} : frame(wire::rst_stream, 0, id, hex("00000001"))));
        id += 2;
    };

    // A 64-byte table holds one of these fields. BE borrows the entire
    // newest entry (62), while 0F 2F borrows just its name.
    send("3f21828644022f78010178", true); // Insert :path /x.
    send("8286be010178", true);
    send("82860f2f022f79010178", true);
    send("82860f2f0161010178", false); // Invalid path.
    send("8286840101787a0161", true);  // Evict :path with user-agent.
    send("828684010178be", true);
    send("8286840101780f2f010d", false); // Invalid field value.
    // A stream error still leaves the table synchronized. The indexed
    // content-length is 1, but the new value 0 agrees with END_STREAM.
    send("8286840101785c0131", false);
    send("828684010178be", false);
    send("8286840101780f2f0130", true);
    // The authority value is intrinsic to a fully indexed entry. Both
    // literals borrowing its name and a separate Host are still checked.
    send("8286844103613a31", true); // :authority a:1
    send("828684be", true);
    send("8286840f2f03623a32", true);    // :authority b:2
    send("8286840f2f03623a78", false);   // :authority b:x
    send("828684be0f1703623a32", false); // Host b:2 disagrees with a:1
    send("828684bebe", false);
    send("828684be", true);
    send("8286844103613a78", false); // Evict with an invalid a:x
    send("828684be", false);
    send("8286840f2f0161", true);
    send("8286840101787a03206162", false); // User-Agent with leading space
    send("828684010178be", false);
    send("8286840101780f2f0161", true);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 only trusts a complete indexed site authority")
{
    replaying_server h2;
    std::int32_t id = 1;
    const auto send = [&](std::string_view bytes, bool eligible)
    {
        CAPTURE(bytes);
        h2.receive(frame(wire::headers, 5, id, hex(bytes)));
        REQUIRE(h2.send().empty());
        CHECK(h2.engine.open_streams().at(id).site_host == eligible);
        id += 2;
    };
    const auto reject = [&](std::string_view bytes)
    {
        CAPTURE(bytes);
        h2.receive(frame(wire::headers, 5, id, hex(bytes)));
        CHECK(h2.send() == frame(wire::rst_stream, 0, id, hex("00000001")));
        id += 2;
    };
    send("8287844103613a31", false); // Insert a:1.
    send("828784be", true);
    send("828784be", true);                     // Replayed block.
    send("828784be0f1703613a31", false);        // Matching Host still needs full checks.
    reject("828784be0f1703623a31");             // Host disagrees with :authority.
    reject("828784be0f1703613a310f1703613a31"); // Duplicate Host.
    reject("828784bebe");                       // Duplicate :authority.
    send("8287840f2f03613a30", false);          // Reuse its name only, a:0.
    reject("8287840f2f03613a78");               // Reuse the name with an invalid value.
    send("8287844103613a30", false);            // Insert a:0.
    send("828784be", false);                    // Valid URI authority, invalid site.
    send("828784bf", true);                     // a:1 shifted to 63.
    send("82878441093132372e302e302e31", false);
    send("828784be", true);
    send("8287844103785f79", false); // x_y.
    send("828784be", false);
    send("82878441085b3a3a315d3a3830", false); // [::1]:80 uses the ordinary parser.
    send("828784be", false);
}

TEST_CASE("HTTP/2 validates complete indexed pseudo-fields in any order and rechecks every literal")
{
    replaying_server h2;
    std::int32_t id = 1;
    std::int32_t delivered = 0;
    h2.events.respond = [&](auto&, std::int32_t stream_id) { delivered = stream_id; };
    const auto send = [&](std::string_view bytes, bool valid)
    {
        CAPTURE(bytes);
        delivered = 0;
        h2.receive(frame(wire::headers, 5, id, hex(bytes)));
        CHECK(delivered == (valid ? id : 0));
        CHECK(h2.send() == (valid ? std::string{} : frame(wire::rst_stream, 0, id, hex("00000001"))));
        id += 2;
    };

    // The two dynamic entries are :authority x (63) and user-agent y (62).
    send("8287844101787a0179", true);
    const std::array<std::string_view, 4> parts{"82", "87", "04022f71", "bf"};
    std::array order{0U, 1U, 2U, 3U};
    do
    {
        std::string block;
        for (const auto position : order)
        {
            block += parts[position];
        }
        send(block + "be90", true);
    } while (std::next_permutation(order.begin(), order.end()));

    send("838685bfbe", true);        // POST, http, /index.html
    send("828784bf", true);          // No regular fields.
    send("828784bfbe84", false);     // Late :path.
    send("828784bf82", false);       // Duplicate :method.
    send("828782bfbe", false);       // Duplicate in the prefix, missing :path.
    send("8287be84bf", false);       // Regular field before :path.
    send("888784bfbe", false);       // :status in a request.
    send("828784bf0f170179", false); // Host y disagrees with :authority.
    send("828784bf0f0d0131", false); // Nonzero Content-Length with END_STREAM.

    // Each literal uses a name whose complete static or dynamic entry was valid.
    send("02034720548784bfbe", false);            // Method containing a space.
    send("8206013984bfbe", false);                // Scheme beginning with a digit.
    send("828704012abfbe", false);                // Asterisk with GET.
    send("828705042f257a7abfbe", false);          // Invalid escape.
    send("8287840f3003613a78be", false);          // Non-numeric port.
    send("828784bf0f01010d", false);              // Accept-Encoding.
    send("828784bf0f10010a", false);              // Content-Type.
    send("828784bf0f2b0120", false);              // User-Agent.
    send("828784bf0f2f0120", false);              // Dynamic User-Agent.
    send("02074f5054494f4e538704012abfbe", true); // OPTIONS *.
    send("828784bfbe", true);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 validates semantic and ordinary fields on both literal and indexed requests")
{
    replaying_server h2;
    hpack client;
    std::int32_t id = 1;
    std::int32_t dispatched = 0;
    h2.events.respond = [&](auto&, std::int32_t stream_id) { dispatched = stream_id; };
    const pace::http::header_map request{
        {":path", "/example.Service/Call"},
        {":scheme", "https"},
        {":authority", "localhost"},
        {":method", "POST"},
    };
    for (const auto& bad : {
             pace::http::header_field{"te", "trailers "},
             pace::http::header_field{"te", "trailers, gzip"},
             pace::http::header_field{"content-length", "+0"},
             pace::http::header_field{"content-length", std::string("0\0", 2)},
             pace::http::header_field{"content-length", "18446744073709551616"},
             pace::http::header_field{"content-type", "application/grpc\r"},
             pace::http::header_field{"user-agent", " client"},
             pace::http::header_field{"accept-encoding", "br\n"},
             pace::http::header_field{"user-AgeNt", "client"},
             pace::http::header_field{"transfer-encoding", "chunked"},
         })
    {
        auto fields = request;
        fields.push_back(bad);
        for (int repeat = 0; repeat < 2; ++repeat)
        {
            h2.receive(frame(wire::headers, 5, id, client.encode(fields)));
            CHECK(h2.send() == frame(wire::rst_stream, 0, id, hex("00000001")));
            CHECK(dispatched == 0);
            id += 2;
        }
    }

    auto fields = request;
    fields.push_back({"content-type", "application/grpc"});
    fields.push_back({"te", "Trailers"});
    fields.push_back({"content-length", "0"});
    fields.push_back({"content-length", "00"});
    for (int repeat = 0; repeat < 2; ++repeat)
    {
        h2.receive(frame(wire::headers, 5, id, client.encode(fields)));
        CHECK(dispatched == id);
        id += 2;
    }
    fields[1].value = "app+v1.2";
    fields[3].value = "PROPFIND";
    h2.receive(frame(wire::headers, 5, id, client.encode(fields)));
    CHECK(dispatched == id);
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
    const std::string payload(wire::default_frame_size, 'd');
    h2.events.body = [&](std::int32_t id, std::size_t capacity)
    {
        auto& remaining = id == 1 ? large : small;
        const auto count = std::min(capacity, remaining);
        remaining -= count;
        return wire::body_chunk{
            std::string_view(payload).substr(0, count),
            remaining == 0 ? wire::body_status::end : wire::body_status::more
        };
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

TEST_CASE("Huffman views preserve partial codes and byte limits across an eight-byte prefix")
{
    using namespace pace::http::compression;
    std::array<char, 24> scratch{};
    std::string spill = "unchanged";
    std::string_view view;
    // Nineteen five-bit zeroes, plus one padding bit. The thirteenth code straddles byte eight.
    const auto encoded = hex("000000000000000000000001");
    REQUIRE(decode_huffman_view(encoded, scratch, spill, view, 19) == string_error::none);
    CHECK(view == std::string(19, '0'));
    for (const std::size_t limit : {11U, 12U, 13U, 15U, 16U, 18U})
    {
        REQUIRE(decode_huffman_view(encoded, scratch, spill, view, limit) == string_error::header_limit);
        CHECK(view == std::string(limit, '0'));
    }

    // Each '&' fills one byte. EOS ends just before, at, or after the prefix boundary.
    for (const std::size_t count : {3U, 4U, 5U})
    {
        const auto invalid = std::string(count, '\xf8') + hex("fffffffff8");
        REQUIRE(decode_huffman_view(invalid, scratch, spill, view, 32) == string_error::invalid_encoding);
        CHECK(view == std::string(count, '&'));
    }
    CHECK(spill == "unchanged");
}

TEST_CASE("HTTP Huffman decodes every octet at all bit alignments across chunk boundaries")
{
    using namespace pace::http::compression;
    std::array<char, 2560> scratch{};
    std::string spill;
    for (std::size_t shift = 0; shift < 8; ++shift)
    {
        CAPTURE(shift);
        // The five-bit prefix symbols move the whole alphabet through
        // every bit offset and keep the wire form shorter than the literal.
        std::string value(1024 + shift, '0');
        for (unsigned octet = 0; octet < 256; ++octet)
        {
            value.push_back(static_cast<char>(octet));
        }
        std::string field;
        write_string(field, value);
        REQUIRE((static_cast<unsigned char>(field.front()) & 0x80U) != 0);
        std::string_view bytes = field;
        std::uint64_t length = 0;
        REQUIRE(read_integer(bytes, 7, length) == parse_result::complete);
        REQUIRE(length == bytes.size());

        std::string output;
        std::size_t count = 0;
        REQUIRE(decode_huffman(bytes, &output, count, value.size()) == string_error::none);
        CHECK(output == value);
        CHECK(count == value.size());

        std::string_view view;
        REQUIRE(decode_huffman_view(bytes, scratch, spill, view, value.size()) == string_error::none);
        CHECK(view.data() == scratch.data());
        CHECK(view == value);
        REQUIRE(decode_huffman_view(bytes, scratch, spill, view, value.size() - 1) == string_error::header_limit);
        CHECK(view == std::string_view(value).substr(0, value.size() - 1));
    }
}

TEST_CASE("Huffman appends count only the current field and preserve earlier literals")
{
    using namespace pace::http::compression;
    std::string output = "earlier-field-value:";
    const std::string first = output;
    // RFC 7541 C.4.1. The decoder appends to an existing buffer while the
    // field limit counts just the new value.
    const auto name = hex("f1e3c2e5f23a6ba0ab90f4ff");
    std::size_t size = 0;
    REQUIRE(decode_huffman(name, &output, size, 15) == string_error::none);
    CHECK(output == first + "www.example.com");
    CHECK(size == 15);

    size = 0;
    const auto zeroes = hex("0001");
    REQUIRE(decode_huffman(zeroes, &output, size, 2) == string_error::header_limit);
    CHECK(output == first + "www.example.com00");
    CHECK(size == 2);

    size = 0;
    REQUIRE(decode_huffman("", &output, size, 0) == string_error::none);
    CHECK(output == first + "www.example.com00");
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

TEST_CASE("HTTP/2 reuses a gathered TLS batch across interleaved control frames and shared DATA")
{
    server h2;
    wire::output_batch batch;
    batch.fit_data_to_write = true;
    batch.synchronous_write = true;
    batch.inline_limit = 2 * wire::write_budget;
    batch.bytes.assign(wire::write_budget, 'x');
    auto id = 1;
    std::size_t sent = 0;
    for (int turn = 0; turn < 3; ++turn)
    {
        const std::string ping(8, static_cast<char>('1' + turn));
        h2.receive(frame(wire::ping, 0, 0, ping));
        auto heads = frame(wire::ping, wire::flag_ack, 0, ping);
        std::string data;
        for (int i = 0; i < 6; ++i, id += 2)
        {
            h2.receive(frame(wire::headers, 5, id, get_block));
            auto& item = h2.engine.open_streams().at(id);
            const std::size_t length = turn == 1 && i % 2 != 0 ? 8192 : 1024;
            item.split_body = std::make_shared<std::string>(length, static_cast<char>('a' + i));
            h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *item.split_body});
            heads += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
            data += frame(wire::data, wire::flag_end_stream, id, *item.split_body);
            sent += length;
        }
        const auto expected = heads + data;
        h2.engine.take_output(batch);
        REQUIRE(h2.engine.open_streams().empty());
        CHECK(batch.bytes.capacity() >= wire::write_budget);
        CHECK(h2.engine.scratch_capacity() < wire::default_frame_size);
        CHECK(h2.engine.connection_send_window() == wire::initial_window - static_cast<std::int64_t>(sent));
        for (const auto offset : {std::size_t{0}, heads.size() - 1, expected.size() / 2, expected.size() - 1})
        {
            std::array<std::string_view, 16> parts;
            const auto suffix = batch.write_prefix(offset, parts);
            std::string bytes;
            for (const auto piece : suffix.parts)
            {
                bytes.append(piece);
            }
            CHECK(suffix.size == expected.size() - offset);
            CHECK(bytes == expected.substr(offset));
        }
    }
}

TEST_CASE("HTTP/2 idle reclamation leaves partial input and outstanding writes intact")
{
    server h2;
    wire::output_batch batch;
    const auto request = frame(wire::headers, wire::flag_end_headers | wire::flag_end_stream, 1, get_block);
    h2.receive(request);
    const std::string body(std::size_t{24} * 1024, 'b');
    h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = body});
    h2.engine.take_output(batch);
    REQUIRE(batch.size() > body.size());
    std::array<std::string_view, 1> tail;
    REQUIRE(batch.buffers(batch.size() - 512, tail) == 1);
    h2.engine.trim_scratch(batch);
    CHECK(tail[0] == std::string_view(body).substr(body.size() - 512));

    h2.engine.take_output(batch);
    REQUIRE(batch.size() == 0);
    REQUIRE(batch.bytes.capacity() + h2.engine.scratch_capacity() >= body.size());
    batch.bodies.reserve(8);
    const auto ping = frame(wire::ping, 0, 0, "12345678");
    h2.receive(std::string_view(ping).substr(0, 4));
    h2.engine.trim_scratch(batch);
    CHECK(batch.bodies.capacity() == 0);
    CHECK(batch.bytes.capacity() + h2.engine.scratch_capacity() < wire::default_frame_size);
    h2.receive(std::string_view(ping).substr(4));
    h2.engine.take_output(batch);
    CHECK(batch.bytes == frame(wire::ping, wire::flag_ack, 0, "12345678"));

    h2.receive(frame(wire::headers, wire::flag_end_headers | wire::flag_end_stream, 3, get_block));
    h2.engine.take_output(batch);
    batch.bytes.reserve(32768);
    h2.engine.trim_scratch(batch);
    CHECK(batch.bytes.capacity() >= 32768);
    h2.engine.submit_response(3, {{":status", "200"}}, {.buffered = body});
    h2.engine.take_output(batch);
    CHECK(batch.size() > body.size());
}

TEST_CASE("small complete HTTP/2 bodies share a write without losing frame boundaries")
{
    for (const bool mixed : {false, true})
    {
        server h2;
        std::string headers;
        std::string bodies;
        for (int id = 1; id < 48; id += 2)
        {
            h2.receive(frame(wire::headers, 5, id, get_block));
            auto& stream = h2.engine.open_streams().at(id);
            const auto size = mixed && id == 17 ? 1024u : id % 4 == 1 ? 1u : 64u;
            stream.outgoing.assign(size, static_cast<char>(id));
            h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = stream.outgoing});
            headers += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
            bodies += frame(wire::data, wire::flag_end_stream, id, stream.outgoing);
        }
        wire::output_batch batch;
        h2.engine.take_output(batch, true);
        REQUIRE(h2.engine.open_streams().empty());
        REQUIRE(batch.bodies.size() == (mixed ? 1 : 0));
        const auto expected = headers + bodies;
        REQUIRE(batch.size() == expected.size());
        for (std::size_t offset = 0; offset < expected.size(); ++offset)
        {
            std::array<std::string_view, 3> parts;
            const auto count = batch.buffers(offset, parts);
            auto rest = std::string_view(expected).substr(offset);
            for (const auto part : std::span(parts).first(count))
            {
                REQUIRE(rest.starts_with(part));
                rest.remove_prefix(part.size());
            }
            REQUIRE(rest.empty());
        }
    }
}

TEST_CASE("HTTP/2 TLS prefixes account for contiguous output, slice limits and partial retries")
{
    wire::output_batch batch;
    const auto verify = [&](std::string_view wire, std::size_t first)
    {
        for (std::size_t offset = first; offset <= wire.size(); ++offset)
        {
            for (std::size_t budget = 1; budget <= wire.size() + 1; ++budget)
            {
                batch.write_limit = budget;
                std::array<std::string_view, 6> parts;
                for (std::size_t capacity = 1; capacity <= parts.size(); ++capacity)
                {
                    std::size_t sent = offset;
                    do
                    {
                        const auto reply = batch.write_prefix(sent, std::span(parts).first(capacity));
                        REQUIRE(reply.parts.size() <= capacity);
                        REQUIRE(reply.size <= budget);
                        std::string bytes;
                        for (const auto part : reply.parts)
                        {
                            bytes.append(part);
                        }
                        REQUIRE(bytes.size() == reply.size);
                        REQUIRE(bytes == wire.substr(sent, reply.size));
                        REQUIRE((reply.size == 0) == (sent == wire.size()));
                        sent += reply.size;
                    } while (sent < wire.size());
                }
            }
        }
    };
    batch.bytes = "ABCD";
    verify("ABCD", 0);
    batch.payload_bytes = 6;
    batch.bodies.push_back({.header_end = 1, .wire_end = 4, .borrowed = "123", .length = 3});
    batch.bodies.push_back({.header_end = 3, .wire_end = 9, .payload = "456", .length = 3});
    verify("A123BC456D", 0);
    batch.finish_borrow(2);
    verify("A123BC456D", 2);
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

TEST_CASE("HTTP/2 keeps a whole small shared response inline but retains a split tail")
{
    server h2;
    std::string expected;
    const auto tiny = std::make_shared<const std::string>(64, 'a');
    const auto split = std::make_shared<const std::string>(wire::default_frame_size + 64, 'b');
    for (const auto id : {1, 3})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& stream = h2.engine.open_streams().at(id);
        stream.split_body = id == 1 ? tiny : split;
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *stream.split_body});
        expected += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
    }
    expected += frame(wire::data, wire::flag_end_stream, 1, *tiny);
    expected += frame(wire::data, wire::flag_none, 3, std::string_view(*split).substr(0, wire::default_frame_size));
    expected += frame(wire::data, wire::flag_end_stream, 3, std::string_view(*split).substr(wire::default_frame_size));
    wire::output_batch batch;
    h2.engine.take_output(batch);
    REQUIRE(batch.bodies.size() == 2);
    CHECK(batch.retained_capacity == split->capacity());
    CHECK_FALSE(batch.bodies[0].owner);
    CHECK(batch.bodies[0].bytes().data() == split->data());
    CHECK(batch.bodies[1].owner == split);
    CHECK(split.use_count() == 2);
    CHECK(batch.bodies[1].bytes().size() == 64);
    std::array<std::string_view, 4> parts;
    const auto count = batch.buffers(0, parts);
    std::string actual;
    for (const auto part : std::span(parts).first(count))
    {
        actual.append(part);
    }
    CHECK(actual == expected);
}

TEST_CASE("HTTP/2 charges a shared response once across DATA frames and short writes")
{
    server h2;
    constexpr std::size_t chunk = wire::default_frame_size;
    const auto large = std::make_shared<std::string>(3 * chunk, 'a');
    // Both payloads fit in the write. Retaining both allocations would exceed the budget.
    const auto other = std::make_shared<std::string>(1024, 'b');
    other->reserve(2 * chunk);
    REQUIRE(large->capacity() <= wire::write_budget);
    REQUIRE(other->capacity() <= wire::write_budget);
    REQUIRE(large->capacity() + other->capacity() > wire::write_budget);
    std::string expected;
    for (const auto id : {1, 3})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& stream = h2.engine.open_streams().at(id);
        stream.split_body = id == 1 ? large : other;
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *stream.split_body});
        expected += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
    }
    for (std::size_t offset = 0; offset < large->size(); offset += chunk)
    {
        const auto flags = offset + chunk == large->size() ? wire::flag_end_stream : wire::flag_none;
        expected += frame(wire::data, flags, 1, std::string_view(*large).substr(offset, chunk));
    }
    expected += frame(wire::data, wire::flag_end_stream, 3, *other);

    wire::output_batch batch;
    h2.engine.take_output(batch);
    REQUIRE(h2.engine.open_streams().empty());
    REQUIRE(batch.size() == expected.size());
    REQUIRE(batch.bodies.size() == 3);
    CHECK(batch.retained_capacity == large->capacity());
    CHECK(large.use_count() == 2);
    CHECK(batch.bodies.back().owner == large);
    CHECK(batch.payload_bytes == large->size());
    const auto check_tail = [&](std::size_t sent)
    {
        std::array<std::string_view, 7> parts;
        const auto count = batch.buffers(sent, parts);
        auto remaining = std::string_view(expected).substr(sent);
        for (const auto part : std::span(parts).first(count))
        {
            REQUIRE(remaining.starts_with(part));
            remaining.remove_prefix(part.size());
        }
        CHECK(remaining.empty());
    };
    check_tail(0);
    for (std::size_t i = 0; i < batch.bodies.size(); ++i)
    {
        const auto& part = batch.bodies[i];
        CHECK(part.bytes().data() == large->data() + i * chunk);
        check_tail(part.wire_end - 1);
        check_tail(part.wire_end);
        check_tail(part.wire_end + 1);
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
        body[4991] = 'x';
        body[18482] = 'y';
        std::string_view remaining;
        h2.events.respond = [](auto& engine, std::int32_t id)
        { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
        h2.events.body = [&](std::int32_t, std::size_t capacity)
        {
            if (remaining.empty())
            {
                return wire::body_chunk{.status = wire::body_status::deferred};
            }
            const auto chunk = remaining.substr(0, capacity);
            remaining.remove_prefix(chunk.size());
            return wire::body_chunk{
                .bytes = chunk,
                .status = !remaining.empty() ? wire::body_status::more
                                             : (pause ? wire::body_status::pause : wire::body_status::end),
                .borrow_through_write = true
            };
        };
        h2.receive(frame(wire::headers, 5, 1, get_block));
        REQUIRE(!h2.send().empty());
        remaining = body;
        h2.engine.open_streams().at(1).resume_data();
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
            h2.engine.open_streams().at(1).resume_data();
            CHECK(h2.engine.want_write());
        }
        for (const auto& part : batch.bodies)
        {
            CHECK(part.borrowed == nullptr);
            const auto left = part.wire_end > sent ? std::min(part.length, part.wire_end - sent) : 0;
            CHECK(part.payload.size() == left);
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

TEST_CASE("HTTP/2 only pins oversized shared storage until the inline write completes")
{
    constexpr auto chunk = wire::default_frame_size;
    const auto expected = frame(wire::headers, wire::flag_end_headers, 1, hex("88"))
                          + frame(wire::data, wire::flag_none, 1, std::string(chunk, 'a'))
                          + frame(wire::data, wire::flag_end_stream, 1, std::string(chunk, 'b'));
    for (const bool synchronous : {false, true})
    {
        for (const std::size_t sent : std::array<std::size_t, 5>{0, 10, 25, chunk + 19, expected.size()})
        {
            server h2;
            h2.receive(frame(wire::headers, 5, 1, get_block));
            auto body = std::make_shared<std::string>();
            body->reserve(8 * wire::write_budget);
            body->append(chunk, 'a');
            body->append(chunk, 'b');
            const std::weak_ptr<const std::string> retained = body;
            h2.engine.open_streams().at(1).split_body = body;
            h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = *body});
            body.reset();
            wire::output_batch batch;
            batch.synchronous_write = synchronous;
            h2.engine.take_output(batch);
            REQUIRE(h2.engine.open_streams().empty());
            REQUIRE(batch.size() == expected.size());
            REQUIRE(batch.bodies.size() == (synchronous ? 2 : 0));
            CHECK(batch.retained_capacity == 0);
            CHECK(retained.expired() == !synchronous);
            if (synchronous)
            {
                REQUIRE(batch.bodies.front().borrowed != nullptr);
                CHECK(batch.bodies.back().borrowed == batch.bodies.front().borrowed + chunk);
                batch.finish_borrow(sent);
                CHECK(retained.expired());
                for (const auto& part : batch.bodies)
                {
                    CHECK(part.borrowed == nullptr);
                    CHECK(part.payload.empty() == (part.wire_end <= sent));
                }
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
}

TEST_CASE("HTTP/2 drops inline pins for shared DATA that would exceed the aggregate retention limit")
{
    constexpr auto chunk = wire::default_frame_size;
    const auto expected = frame(wire::headers, wire::flag_end_headers, 1, hex("88"))
                          + frame(wire::headers, wire::flag_end_headers, 3, hex("88"))
                          + frame(wire::data, wire::flag_end_stream, 1, std::string(chunk, 'a'))
                          + frame(wire::data, wire::flag_none, 3, std::string(chunk, 'b'))
                          + frame(wire::data, wire::flag_end_stream, 3, std::string(chunk, 'b'));
    for (const bool synchronous : {false, true})
    {
        for (const auto sent : std::array<std::size_t, 5>{0, chunk + 38, chunk + 50, 2 * chunk + 48, expected.size()})
        {
            server h2;
            std::weak_ptr<const std::string> second;
            for (const auto id : {1, 3})
            {
                h2.receive(frame(wire::headers, 5, id, get_block));
                auto body = std::make_shared<std::string>();
                body->reserve(2 * chunk + 4096);
                body->append(id == 1 ? chunk : 2 * chunk, id == 1 ? 'a' : 'b');
                REQUIRE(body->capacity() <= wire::write_budget);
                if (id == 3)
                {
                    second = body;
                }
                h2.engine.open_streams().at(id).split_body = body;
                h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *body});
            }
            wire::output_batch batch;
            batch.fit_data_to_write = true;
            batch.synchronous_write = synchronous;
            h2.engine.take_output(batch);
            REQUIRE(h2.engine.open_streams().empty());
            REQUIRE(batch.size() == expected.size());
            REQUIRE(batch.bodies.size() == (synchronous ? 3 : 1));
            REQUIRE(batch.bodies.front().owner);
            CHECK(batch.retained_capacity == batch.bodies.front().owner->capacity());
            CHECK(second.expired() == !synchronous);
            if (synchronous)
            {
                CHECK(batch.bodies[1].borrowed != nullptr);
                CHECK(batch.bodies[2].borrowed != nullptr);
                batch.finish_borrow(sent);
                CHECK(second.expired());
            }
            std::array<std::string_view, 7> parts;
            const auto count = batch.buffers(sent, parts);
            std::string retry;
            for (const auto part : std::span(parts).first(count))
            {
                retry.append(part);
            }
            CHECK(retry == expected.substr(sent));
        }
    }
}

TEST_CASE("HTTP/2 gathers shared pieces across full TLS records without changing the DATA sequence")
{
    constexpr auto chunk = wire::default_frame_size / 4;
    for (const bool full : {false, true})
    {
        server h2;
        std::string heads;
        std::string data;
        for (int id = 1; id < 16; id += 2)
        {
            h2.receive(frame(wire::headers, 5, id, get_block));
            auto& item = h2.engine.open_streams().at(id);
            item.split_body = std::make_shared<std::string>(chunk, static_cast<char>('a' + id));
            h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *item.split_body});
            heads += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
            data += frame(wire::data, wire::flag_end_stream, id, *item.split_body);
        }
        wire::output_batch batch;
        batch.fit_data_to_write = true;
        batch.synchronous_write = full;
        batch.inline_limit = full ? 2 * wire::write_budget : chunk;
        h2.engine.take_output(batch);
        CHECK(h2.engine.open_streams().empty());
        CHECK(h2.engine.connection_send_window() == wire::initial_window - 8 * chunk);
        REQUIRE(batch.bodies.size() == (full ? 4 : 8));
        if (full)
        {
            // The fourth and eighth pieces cross a record boundary. Neither
            // prevents the next record from gathering its first full piece.
            constexpr std::array ids{1, 7, 9, 15};
            for (std::size_t i = 0; i < ids.size(); ++i)
            {
                CHECK(batch.bodies[i].bytes() == std::string(chunk, static_cast<char>('a' + ids[i])));
            }
        }
        const auto expected = heads + data;
        for (const auto sent :
             {0U, wire::default_frame_size - 1, wire::default_frame_size, 2 * wire::default_frame_size})
        {
            std::array<std::string_view, 16> parts;
            const auto count = batch.buffers(sent, parts);
            std::string retry;
            for (const auto part : std::span(parts).first(count))
            {
                retry.append(part);
            }
            CHECK(retry == expected.substr(sent));
        }
    }
}

TEST_CASE("HTTP/2 TLS transient short DATA pins survive a partial write without retaining oversized bodies")
{
    constexpr auto chunk = wire::default_frame_size;
    constexpr auto tail = chunk / 4;
    for (const bool oversized : {false, true})
    {
        server h2;
        std::weak_ptr<const std::string> last;
        for (const int id : {1, 3})
        {
            h2.receive(frame(wire::headers, 5, id, get_block));
            auto body = std::make_shared<std::string>();
            body->reserve(id == 3 && oversized ? 2 * wire::write_budget : 2 * chunk + 4096);
            body->append(id == 1 ? chunk : tail, id == 1 ? 'a' : 'b');
            h2.engine.open_streams().at(id).split_body = body;
            h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *body});
            last = body;
        }
        wire::output_batch batch;
        batch.fit_data_to_write = batch.synchronous_write = true;
        batch.inline_limit = 2 * wire::write_budget;
        h2.engine.take_output(batch);
        REQUIRE(batch.bodies.size() == (oversized ? 1 : 2));
        CHECK(last.expired() == oversized);
        REQUIRE(batch.bodies.front().owner);
        CHECK(batch.retained_capacity == batch.bodies.front().owner->capacity());
        const auto sent = batch.size() - tail + 13;
        const auto borrowed = batch.finish_borrow(sent);
        CHECK(borrowed == !oversized);
        CHECK(last.expired());
        // An owned retry cannot authorize another inline plaintext release.
        CHECK_FALSE(batch.finish_borrow(sent));
        std::array<std::string_view, 1> parts;
        REQUIRE(batch.buffers(sent, parts) == 1);
        CHECK(parts.front() == std::string(tail - 13, 'b'));
    }
}

TEST_CASE("HTTP/2 pins a shared file once across consecutive streams and retries a split prefix")
{
    wire::output_batch batch;
    std::weak_ptr<const std::string> file;
    std::string expected;
    constexpr auto chunk = wire::default_frame_size;
    {
        server h2;
        auto shared = std::make_shared<const std::string>(chunk + 300, 's');
        file = shared;
        for (const auto id : {1, 3, 5})
        {
            h2.receive(frame(wire::headers, 5, id, get_block));
            h2.engine.open_streams().at(id).split_body = shared;
            h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *shared});
            expected += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
        }
        for (const auto id : {1, 3, 5})
        {
            expected += frame(wire::data, wire::flag_none, id, std::string_view(*shared).substr(0, chunk));
            expected += frame(wire::data, wire::flag_end_stream, id, std::string_view(*shared).substr(chunk));
        }
        batch.bodies.reserve(1);
        h2.engine.take_output(batch);
        REQUIRE(h2.engine.open_streams().empty());
        CHECK(batch.retained_capacity == shared->capacity());
    }
    REQUIRE(batch.bodies.size() == 6);
    REQUIRE(file.use_count() == 1);
    // Resume inside a non-owning slice after the stream table and the
    // library's file cache have both dropped their references.
    auto sent = batch.bodies.front().wire_end - 11;
    batch.finish_borrow(sent);
    batch.write_limit = 127;
    std::array<std::string_view, 3> parts;
    while (sent < expected.size())
    {
        const auto prefix = batch.write_prefix(sent, parts);
        REQUIRE(prefix.size > 0);
        for (const auto bytes : prefix.parts)
        {
            REQUIRE(std::string_view(expected).substr(sent).starts_with(bytes));
            sent += bytes.size();
        }
    }
    CHECK(sent == expected.size());
    batch.bodies.clear();
    CHECK(file.expired());
}

TEST_CASE("HTTP/2 moves a large buffered response once and preserves the suffix across window updates")
{
    server h2;
    h2.receive(frame(wire::headers, 5, 1, get_block));
    auto& state = h2.engine.open_streams().at(1);
    const std::string first(wire::initial_window, 'a');
    const std::string last(wire::default_frame_size, 'b');
    state.outgoing = first + last;
    h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = state.outgoing});
    wire::output_batch batch;
    batch.synchronous_write = true;
    h2.engine.take_output(batch);
    REQUIRE(h2.engine.connection_send_window() == 0);
    REQUIRE(state.split_body);
    const std::weak_ptr<const std::string> owner = state.split_body;
    CHECK(state.buffered_body == last);
    CHECK(state.buffered_body.data() == state.split_body->data() + first.size());
    REQUIRE_FALSE(batch.bodies.empty());
    CHECK(batch.bodies.back().owner == state.split_body);
    CHECK(owner.use_count() == 2);
    batch.finish_borrow(0);
    std::string payload;
    for (const auto& part : batch.bodies)
    {
        CHECK_FALSE(part.owner);
        payload.append(part.bytes());
    }
    CHECK(payload == first);
    CHECK_FALSE(owner.expired());

    h2.receive(frame(wire::window_update, 0, 0, hex("00004000")) + frame(wire::window_update, 0, 1, hex("00004000")));
    h2.engine.take_output(batch);
    REQUIRE(h2.engine.open_streams().empty());
    REQUIRE(batch.bodies.size() == 1);
    CHECK(batch.bodies[0].owner == owner.lock());
    CHECK(batch.bodies[0].bytes() == last);
    batch.finish_borrow(wire::frame_header_size + 3);
    CHECK(owner.expired());
    std::array<std::string_view, 2> parts;
    REQUIRE(batch.buffers(wire::frame_header_size + 3, parts) == 1);
    CHECK(parts.front() == std::string_view(last).substr(3));
    CHECK(batch.bodies.front().payload.size() == last.size() - 3);
    REQUIRE(batch.buffers(batch.size() - 1, parts) == 1);
    CHECK(parts.front() == std::string_view(last).substr(last.size() - 1));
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

TEST_CASE("HTTP/2 client submission returns the queued stream with its own initial windows")
{
    basic_events<false> events;
    wire::engine engine(false, limits{}, events);
    events.engine = &engine;
    engine.receive(frame(wire::settings, 0, 0, hex("000400001000")));
    auto [id, first] = engine.submit_request(
        {{":method", "HEAD"}, {":scheme", "https"}, {":authority", "a.example"}, {":path", "/"}},
        {}
    );
    first.client().result_index = 42;
    auto [next_id, second] = engine.submit_request(
        {{":method", "POST"}, {":scheme", "https"}, {":authority", "a.example"}, {":path", "/"}},
        {.provided = true}
    );
    CHECK(id == 1);
    CHECK(next_id == 3);
    CHECK(first.send_window == 4096);
    CHECK(second.send_window == 4096);
    CHECK(first.head_request);
    CHECK_FALSE(second.head_request);
    CHECK(second.provided);
    CHECK(&first == &engine.open_streams().at(id));
    CHECK(engine.open_streams().at(id).client().result_index == 42);
    CHECK(&second == &engine.open_streams().at(next_id));
}

TEST_CASE("HTTP/2 defers upload data and trailers until the peer opens a stream slot")
{
    basic_events<false> events;
    wire::engine engine(false, limits{}, events);
    events.engine = &engine;
    // SETTINGS_MAX_CONCURRENT_STREAMS = 0. Drain the preface and SETTINGS acknowledgement.
    engine.receive(frame(wire::settings, 0, 0, hex("000300000000")));
    std::string output;
    engine.take_output(output);
    output.clear();
    auto [id, upload] = engine.submit_request(
        {{":method", "POST"}, {":scheme", "https"}, {":authority", "a.example"}, {":path", "/"}},
        {.buffered = "abc", .provided = true}
    );
    upload.extension().trailers = {{"x-finish", "yes"}};
    engine.take_output(output);
    CHECK(output.empty());
    CHECK_FALSE(engine.want_write());

    engine.receive(frame(wire::settings, 0, 0, hex("000300000001")));
    engine.take_output(output);
    std::string_view bytes = output;
    std::vector<std::uint8_t> types;
    while (const auto head = wire::read_frame_header(bytes))
    {
        REQUIRE(bytes.size() >= wire::frame_header_size + head->length);
        if (head->stream_id != 0)
        {
            CHECK(head->stream_id == id);
            types.push_back(head->type);
            CHECK(((head->flags & wire::flag_end_stream) != 0) == (types.size() == 3));
            if (head->type == wire::data)
            {
                CHECK(bytes.substr(wire::frame_header_size, head->length) == "abc");
            }
        }
        bytes.remove_prefix(wire::frame_header_size + head->length);
    }
    CHECK(bytes.empty());
    CHECK(types == (std::vector<std::uint8_t>{wire::headers, wire::data, wire::headers}));
}

TEST_CASE("HTTP/2 finishes decoding a continued field section after local cancellation")
{
    const auto check = [](auto& h2)
    {
        std::vector<std::int32_t> delivered;
        h2.events.respond = [&](auto&, std::int32_t id) { delivered.push_back(id); };
        // A timeout can close a stream between HEADERS and CONTINUATION.
        // The peer still inserts Content-Length: 1 in the connection's HPACK table.
        h2.receive(frame(wire::headers, 0, 1, get_block));
        h2.engine.submit_reset(1, wire::cancel);
        REQUIRE(h2.send() == frame(wire::rst_stream, 0, 1, hex("00000008")));
        REQUIRE(h2.engine.open_streams().empty());
        h2.receive(frame(wire::continuation, wire::flag_end_headers, 1, hex("5c0131")));
        CHECK(delivered.empty());
        h2.receive(frame(wire::headers, wire::flag_end_headers, 3, std::string(get_block) + hex("be")));
        REQUIRE(h2.engine.connection_error() == wire::no_error);
        REQUIRE(delivered.size() == 1);
        CHECK(delivered.front() == 3);
        CHECK(h2.engine.open_streams().at(3).content_length == 1);
    };
    server owned;
    check(owned);
    replaying_server borrowed;
    check(borrowed);
}

TEST_CASE("HTTP/2 passes END_STREAM from HEADERS even when the field section continues or replays")
{
    replaying_server h2;
    h2.receive(frame(wire::headers, wire::flag_end_headers, 1, get_block));
    CHECK_FALSE(h2.events.ended_at_begin);
    h2.receive(frame(wire::headers, wire::flag_end_stream, 3, get_block.substr(0, 1)));
    h2.receive(frame(wire::continuation, wire::flag_end_headers, 3, get_block.substr(1)));
    CHECK(h2.events.ended_at_begin);
    h2.receive(frame(wire::headers, wire::flag_end_headers, 5, get_block));
    CHECK_FALSE(h2.events.ended_at_begin);
    h2.receive(frame(wire::headers, wire::flag_end_headers | wire::flag_end_stream, 7, get_block));
    CHECK(h2.events.ended_at_begin);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 opens skipped stream IDs with the negotiated windows and still finds earlier trailers")
{
    replaying_server h2;
    h2.receive(frame(wire::settings, wire::flag_ack, 0));
    h2.receive(frame(wire::headers, wire::flag_end_headers, 1, get_block));
    h2.receive(frame(wire::data, 0, 1, "abc"));
    // The peer sets its receive window to zero. Our receive window only
    // changes when the corresponding local SETTINGS is acknowledged.
    h2.receive(frame(wire::settings, 0, 0, hex("000400000000")));
    const std::array settings{wire::setting{wire::settings_initial_window_size, 128}};
    h2.engine.submit_settings(settings);
    (void)h2.send();
    h2.receive(frame(wire::settings, wire::flag_ack, 0));
    h2.receive(frame(wire::headers, wire::flag_end_stream, 7, get_block.substr(0, 2)));
    h2.receive(frame(wire::continuation, wire::flag_end_headers, 7, get_block.substr(2)));
    auto& streams = h2.engine.open_streams();
    REQUIRE(streams.size() == 2);
    CHECK(streams.at(1).receive_window.available == 125);
    CHECK(streams.at(7).receive_window.available == 128);
    CHECK(streams.at(7).send_window == 0);
    CHECK(streams.at(7).remote_closed);
    CHECK_FALSE(streams.at(1).remote_closed);
    h2.receive(frame(wire::headers, wire::flag_end_headers | wire::flag_end_stream, 1, hex("0001780179")));
    CHECK(streams.at(1).remote_closed);
    h2.receive(frame(wire::settings, 0, 0, hex("000400000400")));
    h2.receive(frame(wire::headers, wire::flag_end_headers, 15, get_block));
    REQUIRE(streams.size() == 3);
    CHECK(streams.at(15).send_window == 1024);
    CHECK(streams.at(15).receive_window.available == 128);
    CHECK_FALSE(streams.at(15).remote_closed);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 keeps a stalled stream across sparse batches retired out of order")
{
    limits bounds;
    bounds.max_concurrent_streams = 6;
    server h2(bounds);
    const auto open = [](std::int32_t id) { return frame(wire::headers, 5, id, get_block); };
    const auto head = [](std::int32_t id) { return frame(wire::headers, wire::flag_end_headers, id, hex("88")); };
    const auto reset = [](std::int32_t id) { return frame(wire::rst_stream, 0, id, hex("00000008")); };
    const auto grant = [](std::int32_t id) { return frame(wire::window_update, 0, id, hex("00000001")); };
    auto& streams = h2.engine.open_streams();
    h2.receive(frame(wire::settings, 0, 0, hex("000400000002")) + open(1) + open(3));
    auto& old = streams.at(3);
    old.outgoing = "abc";
    h2.engine.submit_response(3, {{":status", "200"}}, {.buffered = old.outgoing});
    REQUIRE(h2.send() == frame(wire::settings, wire::flag_ack, 0) + head(3) + frame(wire::data, 0, 3, "ab"));

    // Stream 3 has exhausted its window. Fill the four available slots, then retire them out of order.
    auto credit = wire::initial_window - 2;
    for (const auto id : {5, 13, 21, 29, 37, 45, 0x10000001, 0x70000001, 0x7ffffff1})
    {
        CAPTURE(id);
        h2.receive(open(id) + open(id + 2) + open(id + 4) + open(id + 6));
        REQUIRE(streams.size() == 6);
        REQUIRE(&streams.at(3) == &old);
        h2.receive(reset(id + 2) + reset(id + 6));
        h2.engine.submit_response(id + 4, {{":status", "200"}}, {.buffered = "XYZ"});
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = "123"});
        // HEADERS follow submission order. Equally eligible DATA streams follow increasing IDs.
        REQUIRE(
            h2.send() == head(id + 4) + head(id) + frame(wire::data, 0, id, "12") + frame(wire::data, 0, id + 4, "XY")
        );
        h2.receive(grant(id + 4));
        REQUIRE(h2.send() == frame(wire::data, wire::flag_end_stream, id + 4, "Z"));
        h2.receive(grant(id));
        REQUIRE(h2.send() == frame(wire::data, wire::flag_end_stream, id, "3"));
        credit -= 6;
        CHECK(h2.engine.connection_send_window() == credit);
        REQUIRE(streams.size() == 2);
        CHECK(h2.engine.credit_starved());
    }
    h2.receive(reset(1) + grant(3));
    REQUIRE(h2.send() == frame(wire::data, wire::flag_end_stream, 3, "c"));
    REQUIRE(streams.empty());

    constexpr std::int32_t last = 0x7fffffff;
    h2.receive(open(last));
    h2.engine.submit_response(last, {{":status", "200"}}, {.buffered = "ok"});
    CHECK(h2.send() == head(last) + frame(wire::data, wire::flag_end_stream, last, "ok"));
    CHECK(h2.engine.connection_send_window() == credit - 3);
    CHECK(streams.empty());
    CHECK(h2.engine.connection_error() == wire::no_error);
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

TEST_CASE("HTTP/2 consumes only applicable idle priorities when stream IDs skip ahead")
{
    limits bounds;
    bounds.max_concurrent_streams = 4;
    replaying_server h2(bounds);
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000003") + "u=1"));
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000007") + "u=2"));
    h2.receive(frame(wire::priority_update, 0, 0, hex("0000000b") + "u=4"));
    for (auto id : {1, 5, 7, 11})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
    }
    auto& open = h2.engine.open_streams();
    REQUIRE(open.size() == 4);
    CHECK_FALSE(open.at(1).priority_overridden);
    CHECK_FALSE(open.at(5).priority_overridden);
    CHECK(open.at(7).priority_overridden);
    CHECK(open.at(7).priority.urgency == 2);
    CHECK(open.at(11).priority_overridden);
    CHECK(open.at(11).priority.urgency == 4);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 validates raw controls and escapes in both Host and authority")
{
    for (const auto* name : {":authority", "host"})
    {
        const auto accepted = [&](std::string value)
        {
            server h2;
            hpack encoder;
            const pace::http::header_map
                fields{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {name, std::move(value)}};
            h2.receive(frame(wire::headers, 5, 1, encoder.encode(fields)));
            CHECK(h2.engine.connection_error() == wire::no_error);
            return h2.engine.open_streams().contains(1);
        };
        CHECK(accepted("app%2ename:443"));
        CHECK(accepted("[::1]:8443"));
        CHECK(accepted("[v1.zone]:8443"));
        CHECK_FALSE(accepted("app%2"));
        CHECK_FALSE(accepted("app.example:443 "));
        CHECK_FALSE(accepted("app.\tname"));
        CHECK_FALSE(accepted("a\r\nb"));
        CHECK_FALSE(accepted(std::string("localhost\0extra", 15)));
        CHECK_FALSE(accepted(std::string("[::1\0extra]", 11)));
    }
}

TEST_CASE("HTTP/2 decodes identical field sections afresh when request caching is disabled")
{
    replaying_server h2;
    unsigned heads = 0;
    h2.events.inspect_fields = [&](std::span<indexed_field> fields)
    {
        ++heads;
        REQUIRE(fields.size() == 4);
        CHECK(fields.back().value == "x");
        if constexpr (!pace::http::detail::cache_request_fields)
        {
            // Overwrite only the scratch view. A new decode must repopulate it.
            fields.back().value = {};
        }
    };
    for (int id : {1, 3, 5})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
    }
    CHECK(heads == 3);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 field views remain stable while handlers drive another connection")
{
    replaying_server outer;
    replaying_server inner;
    const auto first = hex("828704042f6f6e650103612e62");
    const auto second = hex("828704042f74776f0103632e64");
    bool nested = false;
    inner.events.inspect_fields = [&](std::span<indexed_field> fields)
    {
        REQUIRE(fields.size() == 4);
        CHECK(fields[2].value == "/two");
        CHECK(fields[3].value == "c.d");
        nested = true;
        throw std::runtime_error("nested handler failed");
    };
    unsigned count = 0;
    outer.events.inspect_fields = [&](std::span<indexed_field> fields)
    {
        REQUIRE(fields.size() == 4);
        const auto path = fields[2].value;
        const auto authority = fields[3].value;
        if (++count == 1)
        {
            inner.receive(frame(wire::headers, 5, 1, second));
        }
        CHECK(fields[2].value == "/one");
        CHECK(fields[3].value == "a.b");
        CHECK(path == "/one");
        CHECK(authority == "a.b");
    };
    outer.receive(frame(wire::headers, 5, 1, first) + frame(wire::headers, 5, 3, first));
    CHECK(nested);
    CHECK(count == 2);
    CHECK(outer.engine.connection_error() == wire::no_error);
    CHECK(inner.engine.handler_failure());
    inner.check_goaway(wire::internal_error);
}

TEST_CASE("HTTP/2 does not replace borrowed request fields on recursive input")
{
    replaying_server h2;
    unsigned count = 0;
    h2.events.inspect_fields = [&](std::span<indexed_field> fields)
    {
        REQUIRE(fields.size() == 4);
        if (++count == 1)
        {
            h2.receive(frame(wire::headers, 5, 3, hex("828684010179")));
            CHECK(fields.back().value == "x");
        }
    };
    SUBCASE("complete")
    {
        h2.receive(frame(wire::headers, 5, 1, get_block));
    }
    SUBCASE("continued")
    {
        h2.receive(frame(wire::headers, 1, 1, get_block.substr(0, 2)));
        h2.receive(frame(wire::continuation, 4, 1, get_block.substr(2)));
    }
    CHECK(count == 1);
    h2.check_goaway(wire::protocol_error);
}

TEST_CASE("HTTP/2 replays a request with several literals only while the block and framing agree")
{
    replaying_server h2;
    const auto block = hex("838601017804022f780f0d0139");
    const auto send = [&](int id, std::uint8_t flags, std::string_view payload)
    { h2.receive(frame(wire::headers, flags, id, payload)); };
    send(1, 4, block);
    send(3, 4, block);
    auto& streams = h2.engine.open_streams();
    REQUIRE(streams.at(3).content_length == 9);
    send(5, 5, block);
    CHECK_FALSE(streams.contains(5));
    auto changed = block;
    changed.back() = '7';
    send(7, 4, changed);
    CHECK(streams.at(7).content_length == 7);
    send(9, 4, block);
    CHECK(streams.at(9).content_length == 9);
    send(11, 4, block + hex("0f0d0138"));
    CHECK_FALSE(streams.contains(11));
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

TEST_CASE("HTTP/2 short reads preserve stream admission, GOAWAY and DATA credit")
{
    replaying_server h2;
    // A one-byte window, then a complete request inserting authority a:1.
    h2.receive(frame(wire::settings, 0, 0, hex("000400000001")) + frame(wire::headers, 5, 1, hex("8287844103613a31")));
    h2.engine.submit_response(1, {{":status", "204"}}, {});
    REQUIRE_FALSE(h2.send().empty());
    REQUIRE(h2.engine.open_streams().empty());
    const auto indexed = hex("828784be");
    const auto batch = frame(wire::headers, 5, 3, indexed) + frame(wire::headers, 5, 5, indexed);

    struct row : hpack_request
    {
        std::int32_t id;
        std::string body;
    };

    std::vector<row> rows;
    std::vector<std::int32_t> admitted;
    const auto prepare = [&](std::int32_t id) -> row&
    {
        auto& part = rows.emplace_back();
        part.id = id;
        part.body = id == 3 ? "x" : "yz";
        return part;
    };
    const auto collect = [](const row& part)
    {
        CHECK(part.site);
        CHECK(part.fields == 4);
        CHECK(part.request.header("host") == "a:1");
        return true;
    };
    const auto admit = [&](const row& request) { admitted.push_back(request.id); };
    SUBCASE("bulk admission publishes all checked IDs together, including across gaps")
    {
        std::size_t count = 0;
        const auto all = [&](std::size_t size) noexcept
        {
            count += size;
            return true;
        };
        const auto complete = batch + frame(wire::headers, 5, 9, indexed);
        const auto partial = std::string_view(complete).substr(0, complete.size() - 1);
        CHECK_FALSE(h2.engine.collect_requests(partial, 3, rows, prepare, collect, admit, all));
        CHECK(count == 0);
        rows.clear();
        REQUIRE(h2.engine.collect_requests(complete, 3, rows, prepare, collect, admit, all));
        CHECK(count == 3);
        CHECK(admitted.empty());
        rows.clear();
        CHECK_FALSE(h2.engine.collect_requests(batch, 3, rows, prepare, collect, admit, all));
        CHECK(count == 3);
        h2.engine.terminate(wire::no_error);
        const auto bytes = h2.send();
        const auto head = wire::read_frame_header(bytes);
        REQUIRE(head.value_or(wire::frame_header{}).type == wire::goaway);
        REQUIRE(bytes.size() >= wire::frame_header_size + 8);
        CHECK(wire::read_uint(std::string_view(bytes).substr(wire::frame_header_size, 4)) == 9);
    }
    SUBCASE("one complete stream shares the same preflight, output and credit checks")
    {
        REQUIRE(h2.engine.collect_requests(frame(wire::headers, 5, 3, indexed), 1, rows, prepare, collect, admit));
        CHECK(admitted == std::vector<std::int32_t>{3});
        hpack_encoding cached;
        h2.engine.submit_short_head(3, {{":status", "200"}}, cached);
        const auto credit = h2.engine.connection_send_window();
        std::string staging;
        REQUIRE(h2.engine.finish_short(rows, staging, true));
        CHECK(h2.engine.connection_send_window() == credit - 1);
        CHECK(h2.engine.sent_data_bytes() == 1);
        CHECK(h2.send() == frame(wire::headers, wire::flag_end_headers, 3, hex("88")) + frame(wire::data, 1, 3, "x"));
        CHECK(h2.engine.open_streams().empty());
    }
    SUBCASE("no partial publication on a limit, a split, or a control frame")
    {
        CHECK_FALSE(h2.engine.collect_requests(batch, 1, rows, prepare, collect, admit));
        rows.clear();
        CHECK_FALSE(
            h2.engine
                .collect_requests(std::string_view(batch).substr(0, batch.size() - 1), 2, rows, prepare, collect, admit)
        );
        rows.clear();
        const auto ping = frame(wire::ping, 0, 0, "12345678");
        CHECK_FALSE(h2.engine.collect_requests(batch + ping, 3, rows, prepare, collect, admit));
        CHECK(admitted.empty());
        h2.receive(batch + ping);
        CHECK(h2.send() == frame(wire::ping, wire::flag_ack, 0, "12345678"));
        CHECK(h2.engine.open_streams().size() == 2);
        CHECK(h2.engine.connection_error() == wire::no_error);
    }
    SUBCASE("a rejected stream still inserts fields exactly once on fallback")
    {
        // The second request inserts User-Agent, then sends a late pseudo-field.
        // The new index must be 62, with the old authority now at 63.
        const auto bytes = frame(wire::headers, 5, 3, indexed) + frame(wire::headers, 5, 5, indexed + hex("7a017882"));
        CHECK_FALSE(h2.engine.collect_requests(bytes, 2, rows, prepare, collect, admit));
        CHECK(admitted.empty());
        h2.receive(bytes);
        CHECK(h2.send() == frame(wire::rst_stream, 0, 5, hex("00000001")));
        bool delivered = false;
        h2.events.inspect_fields = [&](std::span<indexed_field> fields)
        {
            REQUIRE(fields.size() == 5);
            CHECK(fields[3].name == ":authority");
            CHECK(fields[3].value == "a:1");
            CHECK(fields[4].name == "user-agent");
            CHECK(fields[4].value == "x");
            delivered = true;
        };
        h2.receive(frame(wire::headers, 1, 7, hex("828784bf")) + frame(wire::continuation, 4, 7, hex("be")));
        CHECK(delivered);
        CHECK(h2.engine.connection_error() == wire::no_error);
    }
    SUBCASE("a later HPACK error takes precedence over a malformed pseudo-field")
    {
        const auto bytes = frame(wire::headers, 5, 3, indexed + hex("8280"));
        CHECK_FALSE(h2.engine.collect_requests(bytes, 1, rows, prepare, collect, admit));
        CHECK(admitted.empty());
        h2.receive(bytes);
        h2.check_goaway(wire::compression_error);
    }
    SUBCASE("a throwing selection does not report the following request as processed")
    {
        const auto select = [&](const row& request)
        {
            admit(request);
            if (request.id == 5)
            {
                throw std::runtime_error("failed route selection");
            }
        };
        REQUIRE(
            h2.engine.collect_requests(batch + frame(wire::headers, 5, 7, indexed), 3, rows, prepare, collect, select)
        );
        CHECK(admitted == std::vector<std::int32_t>{3, 5});
        CHECK(h2.engine.handler_failure() != nullptr);
        CHECK(h2.engine.connection_error() == wire::internal_error);
        const auto bytes = h2.send();
        const auto head = wire::read_frame_header(bytes);
        REQUIRE(head.value_or(wire::frame_header{}).type == wire::goaway);
        REQUIRE(bytes.size() >= wire::frame_header_size + 8);
        CHECK(wire::read_uint(std::string_view(bytes).substr(wire::frame_header_size, 4)) == 5);
    }
    SUBCASE("a stall on the second stream causes no partial credit or frame commit")
    {
        REQUIRE(h2.engine.collect_requests(batch, 2, rows, prepare, collect, admit));
        CHECK(admitted == std::vector<std::int32_t>{3, 5});
        hpack_encoding cached;
        for (const auto& part : rows)
        {
            h2.engine.submit_short_head(part.id, {{":status", "200"}}, cached);
        }
        const auto credit = h2.engine.connection_send_window();
        std::string staging;
        bool pair = false;
        SUBCASE("HEADERS before DATA")
        {
        }
        SUBCASE("interleaved HEADERS and DATA")
        {
            pair = true;
        }
        CHECK_FALSE(h2.engine.finish_short(rows, staging, pair));
        CHECK(h2.engine.connection_send_window() == credit);
        CHECK(h2.engine.sent_data_bytes() == 0);
        for (const auto& part : rows)
        {
            auto& stream = h2.engine.expand_request(part.id);
            stream.set_body({.buffered = part.body, .provided = true});
        }
        const auto sent = h2.send();
        const auto frames = frames_of(sent);
        REQUIRE(frames.size() == 4);
        CHECK(frames[0][0] == wire::headers);
        CHECK(frames[1][0] == wire::headers);
        CHECK(sent.ends_with(frame(wire::data, 1, 3, "x") + frame(wire::data, 0, 5, "y")));
        CHECK(h2.engine.connection_send_window() == credit - 2);
        CHECK(h2.engine.sent_data_bytes() == 2);
        h2.receive(frame(wire::window_update, 0, 5, hex("00000001")));
        CHECK(h2.send() == frame(wire::data, 1, 5, "z"));
        CHECK(h2.engine.connection_send_window() == credit - 3);
        CHECK(h2.engine.open_streams().empty());
    }
}

TEST_CASE("HTTP/2 speculative TLS pairs publish DATA only after the whole turn")
{
    replaying_server h2;
    std::string scratch = "storage from an earlier turn";
    decltype(h2.engine)::short_pairs pending(&scratch);
    const auto credit = h2.engine.connection_send_window();
    const pace::http::header_map fields{{":status", "200"}, {"content-length", "3"}, {"content-type", "text/plain"}};
    hpack_indices hints;
    hpack reference;
    hpack_indices expected;
    const auto first = frame(wire::headers, 4, 1, reference.encode(fields, expected));
    const auto second = frame(wire::headers, 4, 3, reference.encode(fields, expected));
    h2.engine.submit_short_pair(pending, 1, fields, hints, "one");
    h2.engine.submit_short_pair(pending, 3, fields, hints, "two");
    REQUIRE(pending.frames);
    CHECK(h2.engine.sent_data_bytes() == 0);
    CHECK(h2.engine.connection_send_window() == credit);
    SUBCASE("a complete turn preserves exact HPACK and DATA order")
    {
        h2.engine.commit_short_pairs(pending, 3);
        auto bytes = first;
        bytes += frame(wire::data, 1, 1, "one");
        bytes += second;
        bytes += frame(wire::data, 1, 3, "two");
        CHECK(h2.send() == bytes);
        CHECK(h2.engine.sent_data_bytes() == 6);
        CHECK(h2.engine.connection_send_window() == credit - 6);
    }
    SUBCASE("a later handler suspends after the first head updated the table")
    {
        h2.engine.restore_short_heads(pending);
        CHECK(h2.send() == first + second);
        CHECK(h2.engine.sent_data_bytes() == 0);
        CHECK(h2.engine.connection_send_window() == credit);
    }
    CHECK_FALSE(pending.frames);
    h2.engine.submit_short_head(5, fields, hints);
    CHECK(h2.send() == frame(wire::headers, 4, 5, reference.encode(fields, expected)));
}

TEST_CASE("HTTP/2 short pair output preserves both frame IDs and the full inline body")
{
    replaying_server h2;
    std::string scratch;
    decltype(h2.engine)::short_pairs pending(&scratch);
    hpack_encoding cached;
    // Every field is in the static table, so the entire block is four bytes.
    const pace::http::header_map fields{{":status", "200"}, {"accept", ""}, {"etag", ""}, {"server", ""}};
    const auto block = hex("8893a2b6");
    const std::string body(decltype(h2.engine)::inline_body_limit, '\0');
    h2.engine.submit_short_pair(pending, 1, fields, cached, body);
    h2.engine.submit_short_pair(pending, 0x1020305, fields, cached, "a");
    REQUIRE(pending.frames);
    h2.engine.commit_short_pairs(pending, 0x1020305);
    CHECK(
        h2.send()
        == frame(wire::headers, 4, 1, block) + frame(wire::data, 1, 1, body) + frame(wire::headers, 4, 0x1020305, block)
               + frame(wire::data, 1, 0x1020305, "a")
    );
}

TEST_CASE("HTTP/2 speculative TLS pairs restore HEADERS at the original DATA limits")
{
    limits bounds;
    bool fairness = false;
    bool window = false;
    SUBCASE("the second DATA exceeds the peer window")
    {
        window = true;
    }
    SUBCASE("the second DATA has less than the minimum framing room")
    {
        bounds.max_queued_output_bytes = 44;
    }
    SUBCASE("the second DATA reaches a fairness turn")
    {
        fairness = true;
    }
    replaying_server h2(bounds);
    if (window)
    {
        h2.receive(frame(wire::settings, 0, 0, hex("000400000001")));
        REQUIRE(h2.send() == frame(wire::settings, wire::flag_ack, 0));
    }
    if (fairness)
    {
        h2.receive(frame(wire::window_update, 0, 0, hex("00010000")) + frame(wire::headers, 5, 1, get_block));
        auto& stream = h2.engine.open_streams().at(1);
        stream.outgoing.assign(65535, 'x');
        h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = stream.outgoing, .provided = true});
        (void)h2.send();
        (void)h2.send();
        REQUIRE(h2.engine.sent_data_bytes() == 65535);
    }
    const auto credit = h2.engine.connection_send_window();
    const auto sent = h2.engine.sent_data_bytes();
    std::string scratch;
    decltype(h2.engine)::short_pairs pending(&scratch);
    hpack_encoding cached;
    h2.engine.submit_short_pair(pending, 3, {{":status", "200"}}, cached, "a");
    REQUIRE(pending.frames);
    h2.engine.submit_short_pair(pending, 5, {{":status", "200"}}, cached, "bc");
    CHECK_FALSE(pending.frames);
    CHECK(h2.engine.connection_send_window() == credit);
    CHECK(h2.engine.sent_data_bytes() == sent);
    CHECK(h2.send() == frame(wire::headers, 4, 3, hex("88")) + frame(wire::headers, 4, 5, hex("88")));
}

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
        h2.events.body = [](std::int32_t, std::size_t) -> wire::body_chunk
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
    h2.events.body = [&](std::int32_t, std::size_t capacity)
    {
        if (remaining.empty())
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        const auto chunk = remaining.substr(0, capacity);
        remaining.remove_prefix(chunk.size());
        return wire::body_chunk{
            .bytes = chunk,
            .status = remaining.empty() ? wire::body_status::end : wire::body_status::more,
            .borrow_through_write = true
        };
    };
    h2.receive(frame(wire::headers, 5, 1, get_block));
    REQUIRE(!h2.send().empty());
    remaining = body;
    h2.engine.open_streams().at(1).resume_data();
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
    CHECK(batch.write_limit == (grow ? wire::bulk_write_budget : wire::write_budget));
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

TEST_CASE("HTTP/2 bulk handoffs leave room for TLS records and resume the split DATA frame")
{
    server h2;
    h2.receive(frame(wire::window_update, 0, 0, hex("00080000")));
    std::array<std::string, 4> received;
    std::array<bool, 4> ended{};
    constexpr std::size_t length = 60000;
    for (int id : {1, 3, 5, 7})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& item = h2.engine.open_streams().at(id);
        item.split_body = std::make_shared<const std::string>(length, static_cast<char>('a' + id));
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *item.split_body});
    }
    const auto before = h2.engine.connection_send_window();
    wire::output_batch batch;
    batch.fit_data_to_write = batch.synchronous_write = true;
    batch.inline_limit = 2 * wire::write_budget;
    unsigned writes = 0;
    while (!h2.engine.open_streams().empty())
    {
        h2.engine.take_output(batch);
        ++writes;
        REQUIRE(writes <= 3);
        if (writes == 1)
        {
            CHECK(batch.size() > wire::write_budget);
            constexpr std::size_t record = 16384;
            const auto count = (batch.size() + record - 1) / record;
            CHECK(batch.size() + count * 22 <= 2 * wire::write_budget);
        }
        std::array<std::string_view, 64> parts;
        const auto prefix = batch.write_prefix(0, parts);
        REQUIRE(prefix.size == batch.size());
        std::string bytes;
        for (const auto part : prefix.parts)
        {
            bytes += part;
        }
        batch.finish_borrow(prefix.size);
        auto rest = std::string_view(bytes);
        while (!rest.empty())
        {
            const auto head = wire::read_frame_header(rest);
            if (!head)
            {
                FAIL("incomplete HTTP/2 frame header in bulk handoff");
                return;
            }
            rest.remove_prefix(wire::frame_header_size);
            REQUIRE(head->length <= rest.size());
            if (head->type == wire::data)
            {
                const auto index = static_cast<std::size_t>(head->stream_id) / 2;
                REQUIRE(index < received.size());
                REQUIRE_FALSE(ended[index]);
                received[index].append(rest.substr(0, head->length));
                ended[index] = (head->flags & wire::flag_end_stream) != 0;
            }
            rest.remove_prefix(head->length);
        }
    }
    for (std::size_t i = 0; i < received.size(); ++i)
    {
        CHECK(ended[i]);
        CHECK(received[i] == std::string(length, static_cast<char>('b' + 2 * i)));
    }
    CHECK(before - h2.engine.connection_send_window() == static_cast<std::int64_t>(length * received.size()));
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 groups complete short shared responses within the TLS handoff credit")
{
    std::size_t length = 4096;
    constexpr int streams = 24;
    wire::output_batch batch;
    batch.fit_data_to_write = batch.synchronous_write = true;
    batch.inline_limit = 2 * wire::write_budget;
    bool grow = false;
    bool owned = false;
    bool priority = false;
    bool blocked = false;
    limits bounds;
    SUBCASE("several shared files in one handoff")
    {
        grow = true;
    }
    SUBCASE("a stream waiting for credit stays pending")
    {
        grow = blocked = true;
    }
    SUBCASE("no inline TLS worker")
    {
        batch.synchronous_write = false;
    }
    SUBCASE("smaller TLS limit")
    {
        batch.inline_limit = wire::write_budget;
    }
    SUBCASE("bounded queue")
    {
        bounds.max_queued_output_bytes = wire::write_budget;
    }
    SUBCASE("explicit priorities")
    {
        priority = true;
    }
    SUBCASE("unshared replies")
    {
        owned = true;
    }
    SUBCASE("inline files stay within the ordinary budget")
    {
        length = 1024;
    }
    server h2(bounds);
    h2.receive(frame(wire::window_update, 0, 0, hex("00080000")));
    for (int id = 1; id < 2 * streams; id += 2)
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& item = h2.engine.open_streams().at(id);
        if (blocked && id == 1)
        {
            item.send_window = 0;
        }
        const auto fill = static_cast<char>(id);
        if (owned)
        {
            item.outgoing.assign(length, fill);
        }
        else
        {
            item.split_body = std::make_shared<const std::string>(length, fill);
        }
        const auto& body = owned ? item.outgoing : *item.split_body;
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = body});
    }
    if (priority)
    {
        h2.receive(frame(wire::priority_update, 0, 0, hex("00000003") + "u=0"));
    }
    const auto credit = h2.engine.connection_send_window();
    h2.engine.take_output(batch);
    CHECK(batch.write_limit == (grow ? wire::bulk_write_budget : wire::write_budget));
    CHECK(batch.size() <= batch.write_limit);
    CHECK((batch.size() > wire::write_budget) == grow);
    if (grow)
    {
        REQUIRE(h2.engine.open_streams().size() == (blocked ? 1U : 0U));
        CHECK(credit - h2.engine.connection_send_window() == (blocked ? streams - 1 : streams) * length);
        if (blocked)
        {
            REQUIRE(h2.engine.open_streams().contains(1));
            h2.receive(frame(wire::window_update, 0, 1, hex("00001000")));
        }
    }
    if (!h2.engine.open_streams().empty())
    {
        batch.finish_borrow(batch.size());
        h2.engine.take_output(batch);
    }
    CHECK(h2.engine.open_streams().empty());
    CHECK(credit - h2.engine.connection_send_window() == streams * length);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 checks bulk DATA credit before splitting a buffered frame at the first TLS budget")
{
    constexpr auto first = 60U * 1024;
    constexpr auto second = wire::default_frame_size;
    auto credit = second;
    bool grow = true;
    bool constrained = false;
    wire::output_batch batch;
    batch.fit_data_to_write = batch.synchronous_write = true;
    batch.inline_limit = 2 * wire::write_budget;
    SUBCASE("the second frame fits the larger handoff")
    {
    }
    SUBCASE("stream credit below a bulk frame")
    {
        credit = second / 2 - 1;
        grow = false;
    }
    SUBCASE("connection credit below a bulk frame")
    {
        constrained = true;
        grow = false;
    }
    SUBCASE("a smaller inline budget")
    {
        batch.inline_limit = wire::write_budget;
        grow = false;
    }
    server h2;
    if (!constrained)
    {
        h2.receive(frame(wire::window_update, 0, 0, hex("00080000")));
    }
    for (int id : {1, 3})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        auto& item = h2.engine.open_streams().at(id);
        item.send_window = id == 1 ? first : credit;
        item.split_body = std::make_shared<const std::string>(id == 1 ? first : second, 'x');
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *item.split_body});
    }
    const auto before = h2.engine.connection_send_window();
    h2.engine.take_output(batch);
    CHECK(batch.write_limit == (grow ? wire::bulk_write_budget : wire::write_budget));
    CHECK(batch.size() <= batch.write_limit);
    const auto sent = before - h2.engine.connection_send_window();
    if (grow)
    {
        CHECK(sent == first + second);
        CHECK(h2.engine.open_streams().empty());
        REQUIRE_FALSE(batch.bodies.empty());
        CHECK(batch.bodies.back().length == second);
    }
    else
    {
        CHECK(sent < static_cast<std::int64_t>(wire::write_budget));
        CHECK(h2.engine.open_streams().size() == 1);
    }
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 TLS pairs complete short bodies only in HPACK and DATA service order")
{
    server h2;
    wire::output_batch batch;
    batch.fit_data_to_write = true;
    h2.receive(frame(wire::headers, 5, 1, get_block) + frame(wire::headers, 5, 3, get_block));
    hpack reference;
    const auto submit = [&](int id, std::string text)
    {
        auto& item = h2.engine.open_streams().at(id);
        item.outgoing = std::move(text);
        const pace::http::header_map fields{
            {":status", "200"},
            {"content-length", std::to_string(item.outgoing.size())},
            {"date", "Fri, 01 Jan 2027 00:00:00 GMT"},
            {"content-type", "text/plain"}
        };
        h2.engine.submit_response(id, fields, {.buffered = item.outgoing});
        return frame(wire::headers, wire::flag_end_headers, id, reference.encode(fields));
    };
    const auto a = frame(wire::data, wire::flag_end_stream, 1, "a");
    const auto b = frame(wire::data, wire::flag_end_stream, 3, "bb");
    SUBCASE("a complete write preserves both encoded field sections and retires the streams")
    {
        const auto first = submit(1, "a");
        const auto second = submit(3, "bb");
        h2.engine.take_output(batch);
        CHECK(batch.bytes == first + a + second + b);
    }
    SUBCASE("out-of-order handlers preserve the original header sequence")
    {
        const auto second = submit(3, "bb");
        const auto first = submit(1, "a");
        h2.engine.take_output(batch);
        CHECK(batch.bytes == second + first + a + b);
    }
    SUBCASE("a priority update still takes effect before the first DATA")
    {
        const auto first = submit(1, "a");
        const auto second = submit(3, "bb");
        h2.receive(frame(wire::priority_update, 0, 0, hex("00000003") + "u=0"));
        h2.engine.take_output(batch);
        CHECK(batch.bytes == first + second + b + a);
    }
    SUBCASE("an incomplete second reply leaves the first untouched until ordinary scheduling")
    {
        const auto wire_bytes = [&]
        {
            std::array<std::string_view, 8> parts;
            std::string result;
            const auto count = batch.buffers(0, parts);
            for (const auto part : std::span(parts).first(count))
            {
                result += part;
            }
            return result;
        };
        h2.receive(frame(wire::settings, 0, 0, hex("000400000001")));
        (void)h2.send();
        const auto first = submit(1, "a");
        const auto second = submit(3, "bb");
        h2.engine.take_output(batch);
        CHECK(wire_bytes() == first + second + a + frame(wire::data, 0, 3, "b"));
        CHECK(h2.engine.credit_starved());
        CHECK(h2.engine.connection_send_window() == wire::initial_window - 2);
        h2.receive(frame(wire::window_update, 0, 3, hex("00000001")));
        h2.engine.take_output(batch);
        CHECK(wire_bytes() == frame(wire::data, wire::flag_end_stream, 3, "b"));
    }
    CHECK(h2.engine.connection_send_window() == wire::initial_window - 3);
    CHECK(h2.engine.sent_data_bytes() == 3);
    CHECK(h2.events.individual_closes == 2);
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("short HTTP/2 replies retain urgency and incremental rotation after a prior turn")
{
    struct batch_events : basic_events<false>
    {
        unsigned grouped = 0;

        void retire_buffered(wire::stream&) noexcept
        {
            ++grouped;
        }
    } events;

    wire::engine engine(true, limits{}, events);
    engine.receive(std::string(wire::client_preface) + frame(wire::settings, 0, 0));
    const auto send = [&]
    {
        std::string bytes;
        engine.take_output(bytes);
        return bytes;
    };
    (void)send();
    const auto priority = [&](int id, std::string_view value)
    {
        std::string payload;
        wire::append_uint(payload, id, 4);
        payload += value;
        engine.receive(frame(wire::priority_update, 0, 0, payload));
    };
    const auto submit = [&](int id)
    {
        auto& stream = engine.open_streams().at(id);
        stream.outgoing = std::to_string(id);
        engine.submit_response(id, {{":status", "200"}}, {.buffered = stream.outgoing});
    };
    const auto head = [](int id) { return frame(wire::headers, wire::flag_end_headers, id, hex("88")); };
    const auto body = [](int id) { return frame(wire::data, wire::flag_end_stream, id, std::to_string(id)); };
    engine.receive(frame(wire::headers, 5, 1, get_block) + frame(wire::headers, 5, 3, get_block));
    priority(1, "u=2, i");
    priority(3, "u=2, i");
    std::uint64_t prior = 0;
    SUBCASE("equal priorities keep out-of-order HEADERS and send DATA in turn")
    {
        engine.receive(frame(wire::headers, 5, 5, get_block));
        priority(5, "u=2, i");
        submit(5);
        submit(1);
        submit(3);
        wire::output_batch batch;
        batch.fit_data_to_write = true;
        engine.take_output(batch);
        CHECK(batch.bytes == head(5) + head(1) + head(3) + body(1) + body(3) + body(5));
        CHECK(events.grouped == 3);
    }
    SUBCASE("a previously served sibling means the next incremental gets the first turn")
    {
        submit(3);
        CHECK(send() == head(3) + body(3));
        engine.receive(frame(wire::headers, 5, 5, get_block));
        priority(5, "u=2, i");
        submit(1);
        submit(5);
        CHECK(send() == head(1) + head(5) + body(5) + body(1));
        CHECK(events.individual_closes == 3);
    }
    SUBCASE("a late nonincremental peer wins the tie before any short DATA is committed")
    {
        engine.receive(frame(wire::headers, 5, 5, get_block));
        submit(1);
        submit(3);
        submit(5);
        priority(5, "u=2");
        CHECK(send() == head(1) + head(3) + head(5) + body(5) + body(1) + body(3));
        CHECK(events.individual_closes == 3);
    }
    SUBCASE("a fairness turn inside the batch keeps the ordinary DATA scheduler")
    {
        engine.receive(frame(wire::headers, 5, 5, get_block));
        const std::string fill(wire::initial_window, 'a');
        engine.submit_response(5, {{":status", "200"}}, {.buffered = fill});
        (void)send();
        REQUIRE(engine.sent_data_bytes() == fill.size());
        prior = fill.size();
        engine.receive(frame(wire::window_update, 0, 0, hex("0000ffff")));
        engine.receive(frame(wire::headers, 5, 7, get_block));
        priority(7, "u=2, i");
        submit(1);
        submit(3);
        submit(7);
        CHECK(send() == head(1) + head(3) + head(7) + body(1) + body(3) + body(7));
        CHECK(events.individual_closes == 4);
    }
    SUBCASE("a blocked peer leaves all staged DATA for the normal scheduler")
    {
        engine.receive(frame(wire::headers, 5, 5, get_block));
        priority(5, "u=2, i");
        engine.receive(frame(wire::settings, 0, 0, hex("000400000000")));
        (void)send();
        engine.receive(frame(wire::window_update, 0, 1, hex("00000001")));
        engine.receive(frame(wire::window_update, 0, 5, hex("00000001")));
        submit(1);
        submit(3);
        submit(5);
        CHECK(send() == head(1) + head(3) + head(5) + body(1) + body(5));
        CHECK(engine.credit_starved());
        CHECK(events.grouped == 0);
        engine.receive(frame(wire::window_update, 0, 3, hex("00000001")));
        CHECK(send() == body(3));
        CHECK(events.individual_closes == 3);
    }
    CHECK(events.individual_closes + events.grouped == (prior ? 4 : 3));
    CHECK(engine.connection_send_window() == wire::initial_window - 3);
    CHECK(engine.sent_data_bytes() == prior + 3);
    CHECK(engine.open_streams().empty());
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
    h2.events.body = [&](std::int32_t id, std::size_t capacity)
    {
        CHECK(id == 3);
        const auto part = remaining.substr(0, capacity);
        remaining.remove_prefix(part.size());
        return wire::body_chunk{
            .bytes = part,
            .status = remaining.empty() ? wire::body_status::end : wire::body_status::more,
            .borrow_through_write = true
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
            h2.engine.open_streams().at(3).mark_data_finished();
            h2.events.body = [](std::int32_t, std::size_t capacity)
            {
                CHECK(capacity == 0);
                return wire::body_chunk{.status = wire::body_status::end};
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
    h2.events.body = [&](std::int32_t id, std::size_t capacity)
    {
        CHECK(capacity != 0);
        if (id == 1 && ++calls == 1)
        {
            return wire::body_chunk{"a", wire::body_status::pause};
        }
        return wire::body_chunk{id == 1 ? "b" : "x", wire::body_status::end};
    };
    h2.receive(frame(wire::headers, 5, 1, get_block) + frame(wire::headers, 5, 3, get_block));
    const auto batch = h2.send();
    CHECK(batch.ends_with(frame(wire::data, 0, 1, "a") + frame(wire::data, wire::flag_end_stream, 3, "x")));
    CHECK_FALSE(h2.engine.want_write());
    CHECK(h2.send().empty());
    CHECK(calls == 1);
    h2.engine.open_streams().at(1).resume_data();
    CHECK(h2.send() == frame(wire::data, wire::flag_end_stream, 1, "b"));
    CHECK(calls == 2);
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("HTTP/2 revisits a blocked DATA prefix after resets, stream credit and SETTINGS")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400000000")));
    const auto grant = [](std::int32_t id) { return frame(wire::window_update, 0, id, hex("00000002")); };
    const auto done = [](std::int32_t id) { return frame(wire::data, wire::flag_end_stream, id, "ok"); };
    std::string expected = frame(wire::settings, wire::flag_ack, 0);
    for (int id = 1; id <= 15; id += 2)
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = "ok"});
        expected += frame(wire::headers, wire::flag_end_headers, id, hex("88"));
    }
    h2.receive(grant(9) + grant(11) + grant(13) + grant(15));
    REQUIRE(h2.send() == expected + done(9) + done(11) + done(13) + done(15));
    CHECK(h2.engine.credit_starved());
    CHECK_FALSE(h2.engine.want_write());
    // The last blocked stream disappears. Credit for an earlier one
    // must be observed even if a later peer reset changed the list.
    h2.receive(frame(wire::rst_stream, 0, 7, hex("00000008")) + grant(3));
    CHECK(h2.engine.want_write());
    REQUIRE(h2.send() == done(3));
    CHECK(h2.engine.credit_starved());
    h2.receive(frame(wire::settings, 0, 0, hex("000400000002")));
    REQUIRE(h2.send() == frame(wire::settings, wire::flag_ack, 0) + done(1) + done(5));
    CHECK(h2.engine.open_streams().empty());
    CHECK_FALSE(h2.engine.credit_starved());
    CHECK(h2.engine.connection_send_window() == wire::initial_window - 14);
    CHECK(h2.engine.connection_error() == wire::no_error);
}

TEST_CASE("HTTP/2 adjacent priority winners retain turns, credit and fairness boundaries")
{
    server h2;
    h2.receive(frame(wire::window_update, 0, 0, hex("00040000")));
    const auto open = [&](std::int32_t id, std::string_view priority)
    {
        std::string update;
        wire::append_uint(update, static_cast<std::uint32_t>(id), 4);
        update += priority;
        h2.receive(frame(wire::headers, 5, id, get_block) + frame(wire::priority_update, 0, 0, update));
    };
    const auto submit = [&](std::int32_t id, std::size_t length)
    {
        auto& item = h2.engine.open_streams().at(id);
        item.split_body = std::make_shared<const std::string>(length, 'x');
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = *item.split_body});
    };
    const auto data_ids = [&]
    {
        std::vector<std::uint32_t> ids;
        for (const auto& parts : frames_of(h2.send()))
        {
            if (parts[0] == wire::data)
            {
                ids.push_back(parts[2]);
            }
        }
        return ids;
    };
    SUBCASE("a nonincremental peer drains before equal-urgency streams rotate")
    {
        open(1, "u=2, i");
        open(3, "u=2, i");
        open(5, "u=2, i");
        open(7, "u=2");
        submit(1, wire::default_frame_size + 1);
        submit(3, 256);
        submit(5, 256);
        submit(7, wire::default_frame_size + 1);
        CHECK(data_ids() == (std::vector<std::uint32_t>{7, 7, 1, 3, 5, 1}));
    }
    SUBCASE("a lower urgency stream gets its fair turn between adjacent replies")
    {
        open(1, "u=7");
        open(3, "u=1");
        submit(3, wire::initial_window);
        (void)h2.send();
        REQUIRE(h2.engine.sent_data_bytes() == wire::initial_window);
        open(5, "u=1");
        open(7, "u=1");
        submit(1, 256);
        submit(5, 256);
        submit(7, 256);
        CHECK(data_ids() == (std::vector<std::uint32_t>{5, 1, 7}));
    }
    SUBCASE("an exhausted window interrupts an otherwise contiguous run")
    {
        h2.receive(frame(wire::settings, 0, 0, hex("000400000100")));
        open(1, "u=1");
        open(3, "u=1");
        open(5, "u=1");
        submit(1, 128);
        submit(3, 257);
        submit(5, 256);
        CHECK(data_ids() == (std::vector<std::uint32_t>{1, 3, 5}));
        CHECK(h2.engine.credit_starved());
        h2.receive(frame(wire::window_update, 0, 3, hex("00000001")));
        CHECK(data_ids() == (std::vector<std::uint32_t>{3}));
    }
    CHECK(h2.engine.open_streams().empty());
    CHECK_FALSE(h2.engine.credit_starved());
}

TEST_CASE("HTTP/2 a delayed response cannot displace an older waiting body on a fair turn")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400040000")) + frame(wire::window_update, 0, 0, hex("00040000")));
    for (int id : {1, 3, 5})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
    }
    // Stream 3 has been waiting since the connection opened. The
    // priority update lets 5 use the first full service interval.
    const std::string body(wire::write_budget, 'a');
    h2.engine.submit_response(3, {{":status", "200"}}, {.buffered = "old"});
    h2.engine.submit_response(5, {{":status", "200"}}, {.buffered = body});
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000005") + "u=0"));
    (void)h2.send();
    REQUIRE(h2.engine.sent_data_bytes() == body.size());
    h2.engine.submit_response(1, {{":status", "200"}}, {.buffered = "late"});
    h2.receive(frame(wire::headers, 5, 7, get_block));
    h2.engine.submit_response(7, {{":status", "200"}}, {.buffered = "new"});
    h2.receive(frame(wire::priority_update, 0, 0, hex("00000007") + "u=0"));
    const auto sent = frames_of(h2.send());
    REQUIRE(sent.size() == 5);
    CHECK(sent[2][2] == 3);
    CHECK(sent[3][2] == 7);
    CHECK(sent[4][2] == 1);
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("HTTP/2 a fair DATA turn still reports a later stream without credit")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400000000")) + frame(wire::window_update, 0, 0, hex("00040000")));
    const std::string body(wire::write_budget, 'b');
    for (int id : {1, 3, 5})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        h2.engine.submit_response(id, {{":status", "200"}}, {.buffered = body});
        if (id != 5)
        {
            h2.receive(frame(wire::window_update, 0, id, hex("00010000")));
        }
    }
    (void)h2.send();
    CHECK_FALSE(h2.engine.credit_starved());
    REQUIRE(h2.engine.sent_data_bytes() == body.size());
    (void)h2.send();
    CHECK(h2.engine.credit_starved());
    CHECK(h2.engine.sent_data_bytes() == 2 * body.size());
    h2.receive(frame(wire::window_update, 0, 5, hex("00010000")));
    (void)h2.send();
    CHECK_FALSE(h2.engine.credit_starved());
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("HTTP/2 a deferred provider leaves the fair turn to the next waiting stream")
{
    server h2;
    h2.receive(frame(wire::settings, 0, 0, hex("000400040000")) + frame(wire::window_update, 0, 0, hex("00040000")));
    std::vector<std::int32_t> order;
    const std::string block(wire::default_frame_size, 'd');
    h2.events.body = [&](std::int32_t id, std::size_t capacity)
    {
        order.push_back(id);
        if (id == 3)
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        return wire::body_chunk{
            std::string_view(block).substr(0, capacity),
            id == 1 ? wire::body_status::more : wire::body_status::end
        };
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
    h2.events.body = [&](std::int32_t, std::size_t capacity)
    {
        if (!ready)
        {
            return wire::body_chunk{.status = wire::body_status::deferred};
        }
        CHECK(capacity != 0);
        return wire::body_chunk{"x", wire::body_status::end};
    };
    h2.receive(frame(wire::headers, 5, 1, get_block));
    const auto head = frames_of(h2.send());
    REQUIRE(head.size() == 1);
    CHECK(head[0][0] == wire::headers);
    CHECK(h2.send().empty());
    ready = true;
    CHECK(h2.send().empty());
    h2.engine.open_streams().at(1).resume_data();
    CHECK(h2.send() == frame(wire::data, wire::flag_end_stream, 1, "x"));
    CHECK(h2.engine.open_streams().empty());
}

TEST_CASE("an HTTP/2 body the handler ends with trailers sends them after its DATA")
{
    server h2;
    h2.events.respond = [](auto& engine, std::int32_t id)
    { engine.submit_response(id, {{":status", "200"}}, {.provided = true}); };
    h2.events.body = [&](std::int32_t id, std::size_t capacity)
    {
        CHECK(capacity != 0);
        h2.engine.open_streams().at(id).extension().trailers = {{"x-trailer", "end"}};
        return wire::body_chunk{"x", wire::body_status::trailers};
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

TEST_CASE("HTTP/2 frames a provider's short-lived view before reuse or stream retirement")
{
    server h2;
    for (auto id : {1, 3})
    {
        h2.receive(frame(wire::headers, 5, id, get_block));
        h2.engine.submit_response(id, {{":status", "200"}}, {.provided = true});
    }
    wire::output_batch batch;
    batch.synchronous_write = true;
    batch.fit_data_to_write = true;
    // Each slice is large enough for a gathered write. The provider only
    // promises framing lifetime, and reuses the storage for the next call.
    std::string storage(wire::default_frame_size, 'x');
    h2.events.body = [&](std::int32_t id, std::size_t capacity)
    {
        CHECK(capacity >= storage.size());
        std::ranges::fill(storage, id == 1 ? 'a' : 'b');
        return wire::body_chunk{storage, wire::body_status::end};
    };
    h2.engine.take_output(batch);
    std::ranges::fill(storage, 'c');
    CHECK(h2.engine.open_streams().empty());
    CHECK(batch.bodies.empty());
    CHECK(batch.bytes.ends_with(
        frame(wire::data, wire::flag_end_stream, 1, std::string(storage.size(), 'a'))
        + frame(wire::data, wire::flag_end_stream, 3, std::string(storage.size(), 'b'))
    ));
    CHECK(h2.engine.connection_send_window() == wire::initial_window - static_cast<std::int32_t>(2 * storage.size()));
}

TEST_CASE("HTTP/2 checks a provider view against the stream window before writing it")
{
    server h2;
    h2.receive(frame(wire::headers, 5, 1, get_block));
    h2.engine.open_streams().at(1).send_window = 2;
    h2.engine.submit_response(1, {{":status", "200"}}, {.provided = true});
    h2.events.body = [](std::int32_t, std::size_t capacity)
    {
        CHECK(capacity == 2);
        return wire::body_chunk{"abc", wire::body_status::end};
    };
    const auto bytes = h2.send();
    CHECK(h2.engine.connection_error() == wire::internal_error);
    const auto header = wire::read_frame_header(bytes);
    CHECK((header && header->type == wire::goaway));
    CHECK(h2.engine.connection_send_window() == wire::initial_window);
}
