#include <pace/runtime/operation.hpp>
#include <pace/websocket/stream.hpp>
#include "runtime/utf8.hpp"
#include "support/pace_test.hpp"
#include "support/relay_exchange.hpp"
#include "support/websocket_push.hpp"
#include "websocket/buffer_access.hpp"
#include "websocket/upgrade.hpp"

#include <array>
#include <chrono>
#include <filesystem>
#include <thread>
#if !defined(_WIN32)
#include <sys/socket.h>
#endif

using namespace std::chrono_literals;
namespace ws = pace::websocket;

namespace
{
// The payload of a WebSocket message as text, whether it arrived as text or binary.
[[maybe_unused]] std::string ws_text(const pace::websocket::message& value)
{
    if (const auto* text = std::get_if<std::string>(&value.payload))
    {
        return *text;
    }
    return std::string(pace::as_string_view(std::get<std::vector<std::byte>>(value.payload)));
}

using pace::test::require;

struct completion
{
    pace::io_context& io;
    unsigned count = 0;

    void finish()
    {
        if (++count == 2)
        {
            io.stop();
        }
    }
};

constexpr std::string_view request =
    "GET /chat HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: keep-alive, "
    "Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";

std::string frame(unsigned opcode, std::string_view payload, bool final = true, bool masked = true)
{
    std::string result;
    result += static_cast<char>((final ? 0x80 : 0) | opcode);
    const auto mask = masked ? 0x80 : 0;
    if (payload.size() < 126)
    {
        result += static_cast<char>(mask | payload.size());
    }
    else if (payload.size() < 65536)
    {
        result += static_cast<char>(mask | 126);
        result += static_cast<char>(payload.size() >> 8);
        result += static_cast<char>(payload.size());
    }
    else
    {
        result += static_cast<char>(mask | 127);
        for (int shift = 56; shift >= 0; shift -= 8)
        {
            result += static_cast<char>(static_cast<std::uint64_t>(payload.size()) >> shift);
        }
    }
    constexpr std::string_view key = "test";
    if (masked)
    {
        result += key;
    }
    const auto start = result.size();
    result += payload;
    if (masked)
    {
        for (std::size_t i = 0; i < payload.size(); ++i)
        {
            result[start + i] ^= key[i % 4];
        }
    }
    return result;
}

pace::task<std::string> read_head(pace::tcp::stream& socket, std::string& pending)
{
    for (;;)
    {
        const auto end = pending.find("\r\n\r\n");
        if (end != std::string::npos)
        {
            auto result = pending.substr(0, end + 4);
            pending.erase(0, end + 4);
            co_return result;
        }
        require(pending.size() < 16384, "raw HTTP head too large");
        std::array<char, 1024> bytes{};
        const auto count = co_await socket.read_some(pace::as_writable_bytes(bytes));
        require(count != 0, "raw peer ended before upgrade head");
        pending.append(bytes.data(), count);
    }
}

pace::task<std::string> take(pace::tcp::stream& socket, std::string& pending, std::size_t length)
{
    while (pending.size() < length)
    {
        std::array<char, 2048> bytes{};
        const auto count = co_await socket.read_some(pace::as_writable_bytes(bytes));
        require(count != 0, "raw WebSocket frame truncated");
        pending.append(bytes.data(), count);
    }
    auto result = pending.substr(0, length);
    pending.erase(0, length);
    co_return result;
}

pace::task<std::pair<unsigned, std::string>> read_frame(
    pace::tcp::stream& socket,
    std::string& pending,
    bool expected_mask
)
{
    const auto prefix = co_await take(socket, pending, 2);
    const auto first = static_cast<unsigned char>(prefix[0]), second = static_cast<unsigned char>(prefix[1]);
    require(bool(second & 0x80) == expected_mask, "outgoing frame mask direction");
    std::size_t size = second & 127;
    if (size >= 126)
    {
        const auto extended = co_await take(socket, pending, size == 126 ? 2 : 8);
        size = 0;
        for (unsigned char byte : extended)
        {
            size = (size << 8) | byte;
        }
    }
    require(size <= 1024 * 1024, "raw frame too large");
    std::string mask;
    if (expected_mask)
    {
        mask = co_await take(socket, pending, 4);
    }
    auto payload = co_await take(socket, pending, size);
    if (expected_mask)
    {
        for (std::size_t i = 0; i < payload.size(); ++i)
        {
            payload[i] ^= mask[i % 4];
        }
    }
    co_return std::pair<unsigned, std::string>{first, std::move(payload)};
}

std::string binary_payload()
{
    std::string result(96 * 1024 + 7, '\0');
    for (std::size_t i = 0; i < result.size(); ++i)
    {
        result[i] = static_cast<char>(i * 17 % 251);
    }
    return result;
}

template <class Transport>
pace::task<void> echo_batch(ws::basic_stream<Transport>& socket)
{
    std::array<ws::message, 2> slots;
    for (std::size_t remaining = slots.size(); remaining != 0;)
    {
        const auto count = co_await socket.receive_batch(std::span(slots).first(remaining));
        require(count && count <= remaining, "batch echo closed early");
        co_await socket.send_batch(std::span(slots).first(count));
        remaining -= count;
    }
}

template <class Transport>
pace::task<void> check_batch(ws::basic_stream<Transport>& socket)
{
    const std::array<ws::message, 2> sent{
        {{std::string("batch \xE2\x82\xAC")}, {std::vector<std::byte>(256, std::byte{0xa5})}}
    };
    co_await socket.send_batch(sent);
    for (const auto& expected : sent)
    {
        const auto reply = co_await socket.receive();
        require(reply && reply->payload == expected.payload, "mixed batch roundtrip");
    }
}

template <class Transport>
pace::task<void> echo_peer(Transport transport, completion& done)
{
    ws::basic_stream<Transport> socket(std::move(transport), ws::role::server);
    const auto incoming =
        co_await socket.accept({"chat"}, [](const ws::upgrade_request& value) { return value.target == "/chat"; });
    require(incoming.target == "/chat" && socket.selected_protocol() == "chat", "server upgrade metadata/subprotocol");
    for (unsigned i = 0; i < 3; ++i)
    {
        auto value = co_await socket.receive();
        require(value.has_value(), "echo peer closed early");
        co_await socket.send(std::move(*value));
    }
    co_await echo_batch(socket);
    co_await pace::test::push_while_reading(socket);
    require(!(co_await socket.receive()), "expected WebSocket closing handshake");
    require(socket.peer_close_code() == 1000 && socket.peer_close_reason() == "finished", "peer close status lost");
    done.finish();
}

template <class Transport>
pace::task<void> client_peer(Transport transport, completion& done)
{
    std::vector<std::string> protocols{"chat", "other"};
    auto socket = co_await ws::upgrade(std::move(transport), "localhost", "/chat", std::move(protocols));
    require(socket.selected_protocol() == "chat", "client subprotocol mismatch");
    co_await socket.ping(pace::as_bytes(std::string_view("p\0ng", 4)));
    const std::string unicode = "hello \xE2\x82\xAC \xF0\x9F\x8C\x8D";
    co_await socket.send_text(unicode, 1); // UTF-8 sequence split across fragments.
    const auto text = co_await socket.receive();
    require(
        text && text->type() == ws::message_type::text && ws_text(*text) == unicode,
        "fragmented UTF-8 echo mismatch"
    );
    const auto binary = binary_payload();
    co_await socket.send_binary(pace::as_bytes(binary), 30000);
    const auto response = co_await socket.receive();
    require(
        response && response->type() == ws::message_type::binary && ws_text(*response) == binary,
        "large binary echo mismatch"
    );
    co_await socket.send_text("");
    const auto empty = co_await socket.receive();
    require(empty && ws_text(*empty).empty(), "empty WebSocket message lost");
    co_await check_batch(socket);
    co_await pace::test::acknowledge_push(socket);
    require(co_await socket.close_gracefully(1000, "finished", 1s), "peer did not complete WebSocket close");
    require(socket.peer_close_code() == 1000, "client close response code");
    done.finish();
}

pace::task<void> plain_server(pace::tcp::listener& listener, completion& done)
{
    co_await echo_peer(co_await listener.accept(), done);
}

pace::task<void> plain_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream transport(io);
    co_await transport.connect(std::move(endpoint));
    co_await client_peer(std::move(transport), done);
}

void roundtrip()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(plain_server(listener, done));
    io.spawn(plain_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "plain WebSocket roundtrip incomplete");
}
#ifdef PACE_HAS_TLS
pace::task<void> secure_server(pace::tcp::listener& listener, const pace::tls::config& config, completion& done)
{
    auto transport = co_await pace::tls::accept(co_await listener.accept(), config);
    co_await echo_peer(std::move(transport), done);
}

pace::task<void> secure_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    const pace::tls::config& config,
    completion& done
)
{
    auto transport = co_await pace::tls::connect(std::move(endpoint), "localhost", {.context = &io, .tls = &config});
    co_await client_peer(std::move(transport), done);
}

void secure_roundtrip(const std::filesystem::path& fixtures)
{
    pace::tls::config server, client;
    pace::tls::use_certificate_chain(
        server,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    pace::tls::load_verify_file(client, (fixtures / "ca.pem").string());
    server.alpn = {"http/1.1"};
    client.alpn = {"http/1.1"};
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(secure_server(listener, server, done));
    io.spawn(secure_client(io, listener.local_endpoint(), client, done));
    io.run();
    require(done.count == 2, "secure WebSocket roundtrip incomplete");
}
#endif

pace::task<void> fragmented_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server);
    co_await socket.accept();
    auto text = co_await socket.receive();
    require(text && ws_text(*text) == "\xE2\x82\xAC", "control frame disrupted UTF-8 fragments");
    co_await socket.send(std::move(*text));
    require(!(co_await socket.receive()), "raw close not processed");
    done.finish();
}

pace::task<void> fragmented_raw_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    const std::string bytes = std::string(request) + frame(1, "\xE2", false) + frame(9, "ping") + frame(0, "\x82\xAC");
    co_await socket.write_all(pace::as_bytes(bytes)); // First frame coalesced with upgrade headers.
    std::string pending;
    const auto head = co_await read_head(socket, pending);
    require(
        head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") != std::string::npos,
        "RFC 6455 published SHA-1/base64 accept vector mismatch"
    );
    const auto pong = co_await read_frame(socket, pending, false);
    require(pong.first == 0x8a && pong.second == "ping", "ping must produce matching pong during fragmentation");
    const auto text = co_await read_frame(socket, pending, false);
    require(text.first == 0x81 && text.second == "\xE2\x82\xAC", "raw text echo mismatch");
    const auto closing = frame(8, std::string("\x03\xE8", 2));
    co_await socket.write_all(pace::as_bytes(closing));
    const auto close = co_await read_frame(socket, pending, false);
    require(close.first == 0x88 && close.second == std::string("\x03\xE8", 2), "close reply mismatch");
    socket.close();
    done.finish();
}

void control_interleaving()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(fragmented_server(listener, done));
    io.spawn(fragmented_raw_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "control interleaving incomplete");
}

// Sizes around the initial read-ahead, the sizes it grows to, and its upper bound (68 KiB with the header).
// 69618 is the largest payload whose frame (14-byte header) still fits the bound.
constexpr std::array<std::size_t, 22> boundary_sizes{0,     1,     125,    126,  2034,  2035,  2048,  4082,
                                                     4083,  4096,  8190,   8192, 8193,  65535, 65536, 69617,
                                                     69618, 69619, 100000, 3,    20000, 20472};

// Large frames grow the read-ahead; each run of small frames between them returns it to its initial size.
constexpr std::size_t resize_cycle_frames = 80;

std::size_t resize_cycle_size(std::size_t index)
{
    return index % 20 == 19 ? 30000 + index : 10 + index;
}

std::string boundary_payload(std::size_t size)
{
    std::string result(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
    {
        result[i] = static_cast<char>((i * 31 + size) % 251);
    }
    return result;
}

std::string text_payload(std::size_t size)
{
    std::string result(size, '\0');
    for (std::size_t i = 0; i < size; ++i)
    {
        result[i] = static_cast<char>(' ' + (i * 31 + size) % 95);
    }
    return result;
}

pace::task<void> buffered_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server, {.max_frame_bytes = 128 * 1024});
    co_await socket.accept();
    for (const auto size : boundary_sizes)
    {
        const auto value = co_await socket.receive();
        require(
            value && value->type() == ws::message_type::binary && ws_text(*value) == boundary_payload(size),
            "read-ahead lost bytes across frame/buffer boundaries"
        );
    }
    for (const auto size : boundary_sizes)
    {
        const auto value = co_await socket.receive();
        require(
            value && value->type() == ws::message_type::text && ws_text(*value) == text_payload(size),
            "read-ahead lost bytes of fragmented text arriving in pieces"
        );
    }
    for (std::size_t i = 0; i < resize_cycle_frames; ++i)
    {
        const auto value = co_await socket.receive();
        require(
            value && value->type() == ws::message_type::binary
                && ws_text(*value) == boundary_payload(resize_cycle_size(i)),
            "read-ahead lost bytes while growing and shrinking"
        );
    }
    co_await socket.send_text("validated");
    require(!(co_await socket.receive()), "buffered peer close missing");
    done.finish();
}

pace::task<void> buffered_raw_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    std::string wire;
    for (const auto size : boundary_sizes)
    {
        wire += frame(2, boundary_payload(size));
    }
    // Split the first masked frame's prefix/key across separate readiness events.
    for (std::size_t i = 0; i < 7; ++i)
    {
        co_await socket.write_all(pace::as_bytes(std::string_view(wire).substr(i, 1)));
        co_await io.sleep_for(1ms);
    }
    // Coalesce the remainder, crossing both read-ahead and direct-read thresholds.
    co_await socket.write_all(pace::as_bytes(std::string_view(wire).substr(7)));
    // The same sizes as two-frame text messages, in pieces that end inside headers and payloads.
    wire.clear();
    for (const auto size : boundary_sizes)
    {
        const auto payload = text_payload(size);
        const auto text = std::string_view(payload);
        wire += frame(1, text.substr(0, size / 2), false) + frame(0, text.substr(size / 2));
    }
    for (std::size_t offset = 0; offset < wire.size(); offset += 16001)
    {
        co_await socket.write_all(pace::as_bytes(std::string_view(wire).substr(offset, 16001)));
        co_await io.sleep_for(1ms);
    }
    // Runs of small frames between large ones, first coalesced, then one frame per write.
    wire.clear();
    for (std::size_t i = 0; i < resize_cycle_frames / 2; ++i)
    {
        wire += frame(2, boundary_payload(resize_cycle_size(i)));
    }
    co_await socket.write_all(pace::as_bytes(wire));
    for (std::size_t i = resize_cycle_frames / 2; i < resize_cycle_frames; ++i)
    {
        wire = frame(2, boundary_payload(resize_cycle_size(i)));
        co_await socket.write_all(pace::as_bytes(wire));
        co_await io.sleep_for(1ms);
    }
    const auto reply = co_await read_frame(socket, pending, false);
    require(reply.first == 0x81 && reply.second == "validated", "buffered validation missing");
    const auto closing = frame(8, std::string("\x03\xE8", 2));
    co_await socket.write_all(pace::as_bytes(closing));
    require((co_await read_frame(socket, pending, false)).first == 0x88, "buffered close reply missing");
    socket.close();
    done.finish();
}

void buffered_boundaries(pace::resource_profile selected)
{
    pace::io_context io(pace::io_backend::automatic, selected);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(buffered_server(listener, done));
    io.spawn(buffered_raw_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "buffered boundary exchange incomplete");
}

constexpr std::array<std::size_t, 9> sent_sizes{0, 125, 126, 1023, 1024, 1025, 65535, 65536, 200000};

// Two-, three- and four-byte characters in short text and across ASCII vector boundaries.
std::vector<std::string> utf8_texts()
{
    std::vector<std::string> result;
    for (const std::string_view symbol : {"\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80"})
    {
        for (std::size_t length = 4; length < 8; ++length)
        {
            for (std::size_t offset = 0; offset + symbol.size() <= length; ++offset)
            {
                auto text = std::string(length, 'a');
                text.replace(offset, symbol.size(), symbol);
                result.push_back(std::move(text));
            }
        }
        for (std::size_t offset = 0; offset <= 32; ++offset)
        {
            result.push_back(std::string(offset, 'a') + std::string(symbol) + std::string(40 - offset, 'z'));
        }
    }
    return result;
}

pace::task<void> sized_send_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server);
    co_await socket.accept();
    for (const auto& text : utf8_texts())
    {
        auto value = co_await socket.receive();
        require(
            value && value->type() == ws::message_type::text && ws_text(*value) == text,
            "valid UTF-8 text was changed or rejected"
        );
        co_await socket.send(std::move(*value));
    }
    for (const auto size : sent_sizes)
    {
        const auto payload = boundary_payload(size);
        co_await socket.send_binary(pace::as_bytes(payload));
    }
    co_await socket.send_text(text_payload(5000), 1500);
    require(!(co_await socket.receive()), "peer close missing after sized sends");
    done.finish();
}

pace::task<void> sized_send_raw_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    for (const auto& text : utf8_texts())
    {
        const auto wire = frame(1, text);
        co_await socket.write_all(pace::as_bytes(wire));
        const auto echoed = co_await read_frame(socket, pending, false);
        require(echoed.first == 0x81 && echoed.second == text, "UTF-8 text echo mismatch");
    }
    for (const auto size : sent_sizes)
    {
        std::string payload;
        for (bool first = true, final = false; !final; first = false)
        {
            const auto part = co_await read_frame(socket, pending, false);
            final = (part.first & 0x80) != 0;
            require((part.first & 0x7f) == (first ? 2U : 0U), "sent frame opcode mismatch");
            require(part.second.size() <= 64 * 1024, "sent frame exceeds max_frame_bytes");
            require(final || part.second.size() == 64 * 1024, "sent message fragmented early");
            payload += part.second;
        }
        require(payload == boundary_payload(size), "sent payload mismatch");
    }
    std::string text;
    for (const auto expected : {0x01U, 0x00U, 0x00U, 0x80U})
    {
        const auto part = co_await read_frame(socket, pending, false);
        require(part.first == expected, "explicit fragment header mismatch");
        require(part.second.size() == (expected == 0x80U ? 500U : 1500U), "explicit fragment size mismatch");
        text += part.second;
    }
    require(text == text_payload(5000), "explicitly fragmented text mismatch");
    const auto closing = frame(8, std::string("\x03\xE8", 2));
    co_await socket.write_all(pace::as_bytes(closing));
    require((co_await read_frame(socket, pending, false)).first == 0x88, "close reply missing after sized sends");
    socket.close();
    done.finish();
}

void sized_sends()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(sized_send_server(listener, done));
    io.spawn(sized_send_raw_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "sized send exchange incomplete");
}

// A message in many tiny fragments must be assembled in linear time: 1 MB in 16-byte frames is 62500 appends.
// The size is not a power of two, so storage that grew geometrically ends with spare capacity.
constexpr std::size_t tiny_fragment = 16;
constexpr std::size_t tiny_fragment_message = 1'000'000;

pace::task<void> tiny_fragment_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server, {.max_fragments = 70000});
    co_await socket.accept();
    const auto started = std::chrono::steady_clock::now();
    const auto binary = co_await socket.receive();
    require(
        binary && binary->type() == ws::message_type::binary
            && ws_text(*binary) == boundary_payload(tiny_fragment_message),
        "binary message in tiny fragments mismatch"
    );
    // Storage sized exactly for every fragment is reallocated, and the message copied, once per frame.
    require(
        std::get<std::vector<std::byte>>(binary->payload).capacity() > tiny_fragment_message,
        "fragment reassembly reallocates for every frame"
    );
    const auto text = co_await socket.receive();
    require(
        text && text->type() == ws::message_type::text && ws_text(*text) == text_payload(tiny_fragment_message),
        "text message in tiny fragments mismatch"
    );
    // Copying the assembled prefix for every fragment moves about 31 GB per message and takes far longer.
    require(std::chrono::steady_clock::now() - started < 20s, "fragment reassembly is not linear");
    require(!(co_await socket.receive()), "peer close missing after tiny fragments");
    done.finish();
}

pace::task<void> tiny_fragment_raw_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    for (const bool text : {false, true})
    {
        const auto payload = text ? text_payload(tiny_fragment_message) : boundary_payload(tiny_fragment_message);
        std::string wire;
        wire.reserve(payload.size() / tiny_fragment * (tiny_fragment + 6));
        for (std::size_t offset = 0; offset < payload.size(); offset += tiny_fragment)
        {
            wire += frame(
                offset == 0 ? (text ? 1 : 2) : 0,
                std::string_view(payload).substr(offset, tiny_fragment),
                offset + tiny_fragment == payload.size()
            );
        }
        co_await socket.write_all(pace::as_bytes(wire));
    }
    const auto closing = frame(8, std::string("\x03\xE8", 2));
    co_await socket.write_all(pace::as_bytes(closing));
    require((co_await read_frame(socket, pending, false)).first == 0x88, "close reply missing after tiny fragments");
    socket.close();
    done.finish();
}

void tiny_fragments()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(tiny_fragment_server(listener, done));
    io.spawn(tiny_fragment_raw_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "tiny fragment exchange incomplete");
}

// close() while a gathered header-and-payload write waits for a peer that does not read.
pace::task<void> stalled_send_server(pace::tcp::listener& listener, completion& done, bool batch)
{
    constexpr std::size_t size = std::size_t{32} * 1024 * 1024;
    ws::stream socket(
        co_await listener.accept(),
        ws::role::server,
        {.max_frame_bytes = size, .max_message_bytes = size}
    );
    co_await socket.accept();
    auto timer = socket.context().call_after(20ms, [&] { socket.close(); });
    bool failed = false;
    try
    {
        if (batch)
        {
            const std::vector<ws::message> messages(size / 1024, ws::message{std::string(1024, 'x')});
            co_await socket.send_batch(messages);
        }
        else
        {
            co_await socket.send({std::vector<std::byte>(size)});
        }
    }
    catch (const std::system_error&)
    {
        failed = true;
    }
    require(failed && !socket.is_open(), "a stalled gathered write survived close()");
    done.finish();
}

pace::task<void> stalled_send_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    co_await io.sleep_for(100ms);
    socket.close();
    done.finish();
}

void stalled_send_close(bool batch)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(stalled_send_server(listener, done, batch));
    io.spawn(stalled_send_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "stalled send exchange incomplete");
}

pace::task<void> invalid_frame_server(
    pace::tcp::listener& listener,
    completion& done,
    unsigned expected,
    ws::limits bounds,
    bool batch
)
{
    ws::stream socket(co_await listener.accept(), ws::role::server, bounds);
    co_await socket.accept();
    bool rejected = false;
    try
    {
        if (batch)
        {
            std::array<ws::message, 2> slots;
            if (const auto count = co_await socket.receive_batch(slots))
            {
                require(count == 1 && ws_text(slots[0]) == "ok", "invalid frame delivered as batch data");
                (void)co_await socket.receive_batch(slots);
            }
        }
        else
        {
            (void)co_await socket.receive();
        }
    }
    catch (const ws::protocol_error& error)
    {
        rejected = error.close_code() == expected;
    }
    require(rejected && !socket.is_open(), "invalid frame was accepted or wrong close code returned");
    done.finish();
}

pace::task<void> invalid_raw_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    completion& done,
    std::string wire
)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    co_await socket.write_all(pace::as_bytes(wire));
    // The endpoint reports protocol_error independently of peer TCP reset timing.
    try
    {
        std::array<char, 256> buffer{};
        while (co_await socket.read_some(pace::as_writable_bytes(buffer)))
        {
        }
    }
    catch (const std::system_error&)
    {
    }
    socket.close();
    done.finish();
}

void bad_frame(std::string wire, unsigned expected = 1002, ws::limits bounds = {}, bool batch = false)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(invalid_frame_server(listener, done, expected, bounds, batch));
    io.spawn(invalid_raw_client(io, listener.local_endpoint(), done, std::move(wire)));
    io.run();
    require(done.count == 2, "invalid-frame test incomplete");
}

pace::task<void> invalid_upgrade_server(pace::tcp::listener& listener, completion& done, bool deny)
{
    ws::stream socket(co_await listener.accept(), ws::role::server);
    bool rejected = false;
    try
    {
        (void)co_await socket.accept({}, [deny](const auto&) { return !deny; });
    }
    catch (const ws::protocol_error&)
    {
        rejected = true;
    }
    require(rejected && !socket.is_open(), "invalid upgrade accepted");
    done.finish();
}

pace::task<void> invalid_upgrade_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    completion& done,
    std::string wire,
    unsigned status
)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(wire));
    std::string pending;
    const auto response = co_await read_head(socket, pending);
    require(response.starts_with("HTTP/1.1 " + std::to_string(status) + " "), "upgrade rejection HTTP status");
    socket.close();
    done.finish();
}

void bad_upgrade(std::string wire, unsigned status = 400, bool deny = false)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(invalid_upgrade_server(listener, done, deny));
    io.spawn(invalid_upgrade_client(io, listener.local_endpoint(), done, std::move(wire), status));
    io.run();
    require(done.count == 2, "upgrade rejection incomplete");
}

pace::task<void> silent_close_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server);
    co_await socket.accept();
    co_await socket.context().sleep_for(20ms);
    socket.close();
    done.finish();
}

pace::task<void> timed_close_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream transport(io);
    co_await transport.connect(std::move(endpoint));
    ws::stream socket(std::move(transport), ws::role::client);
    co_await socket.handshake("localhost");
    require(
        !(co_await socket.close_gracefully(1000, "", 1ms)) && !socket.is_open(),
        "close timeout did not bound silent peer"
    );
    done.finish();
}

void bounded_close()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(silent_close_server(listener, done));
    io.spawn(timed_close_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "bounded close incomplete");
}

enum class receive_mode
{
    single,
    batch,
    batch_result
};

pace::task<void> overlap_and_cancel(ws::stream& socket, bool& rejected, receive_mode mode)
{
    try
    {
        if (mode == receive_mode::batch_result)
        {
            std::array<ws::message, 2> messages;
            (void)co_await socket.receive_batch(pace::as_result, messages);
        }
        else if (mode == receive_mode::batch)
        {
            std::array<ws::message, 2> messages;
            (void)co_await socket.receive_batch(messages);
        }
        else
        {
            (void)co_await socket.close_gracefully();
        }
    }
    catch (const std::logic_error&)
    {
        rejected = true;
    }
    require(rejected && socket.is_open(), "overlapping read altered the active receive");
    socket.close(); // Owner stays alive until the pending receive resumes.
}

pace::task<void> cancelled_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    completion& done,
    receive_mode mode
)
{
    pace::tcp::stream transport(io);
    co_await transport.connect(std::move(endpoint));
    ws::stream socket(std::move(transport), ws::role::client);
    co_await socket.handshake("localhost");
    bool rejected = false, cancelled = false;
    io.spawn(overlap_and_cancel(socket, rejected, mode));
    if (mode == receive_mode::batch_result)
    {
        std::array<ws::message, 2> slots;
        const auto received = co_await socket.receive_batch(pace::as_result, slots);
        cancelled = received.error() == std::errc::operation_canceled;
    }
    else
    {
        try
        {
            if (mode == receive_mode::batch)
            {
                std::array<ws::message, 2> slots;
                (void)co_await socket.receive_batch(slots);
            }
            else
            {
                (void)co_await socket.receive();
            }
        }
        catch (const std::system_error& error)
        {
            cancelled = error.code() == std::errc::operation_canceled;
        }
    }
    require(rejected && cancelled && !socket.is_open(), "pending WebSocket read did not cancel safely");
    done.finish();
}

void cancellation_and_overlap(receive_mode mode)
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(silent_close_server(listener, done));
    io.spawn(cancelled_client(io, listener.local_endpoint(), done, mode));
    io.run();
    require(done.count == 2, "cancellation/overlap incomplete");
}

pace::task<void> deadline_lifetime_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server);
    co_await socket.accept();
    require(!(co_await socket.receive()), "expected close in lifetime test");
    co_await socket.context().sleep_for(300ms); // Keep reactor alive after the client's deadline expires.
    done.finish();
}

pace::task<void> deadline_lifetime_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    {
        pace::tcp::stream transport(io);
        co_await transport.connect(std::move(endpoint));
        ws::stream original(std::move(transport), ws::role::client);
        ws::stream socket(std::move(original));
        require(!original.is_open(), "moved-from WebSocket retained transport");
        co_await socket.handshake("localhost");
        require(co_await socket.close_gracefully(1000, "", 100ms), "lifetime close did not complete");
    } // Pending cooperative deadline must not retain a pointer to the destroyed transport.
    co_await io.sleep_for(200ms);
    done.finish();
}

void close_deadline_lifetime()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(deadline_lifetime_server(listener, done));
    io.spawn(deadline_lifetime_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "close deadline lifetime incomplete");
}
} // namespace

static_assert(pace::byte_stream<ws::message_stream<pace::tcp::stream>>);

template <class T>
pace::task<void> adapter_relay(T incoming, T outgoing, pace::tcp::listener& listener)
{
    ws::basic_stream<T> ws_left(std::move(incoming), ws::role::server, {.max_frame_bytes = 4096});
    ws::basic_stream<T> ws_client(std::move(outgoing), ws::role::client, {.max_frame_bytes = 4096});
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(ws_client.handshake("localhost"));
            (void)co_await ws_left.accept();
        }
    );
    ws::message_stream left(std::move(ws_left));
    ws::message_stream client(std::move(ws_client));
    auto right = co_await pace::tcp::connect(listener.local_endpoint());
    auto server = co_await listener.accept();
    co_await pace::test::relay_exchange(left, right, client, server);
}

TEST_CASE("WebSocket message streams relay binary data in both directions across EOF")
{
    using profile = pace::resource_profile;
    for (auto selected : {profile::throughput, profile::low_memory, profile::balanced, profile::low_cpu})
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io(pace::io_backend::automatic, selected);
        auto relay = [&]() -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint());
            co_await adapter_relay(co_await listener.accept(), std::move(client), listener);
            io.stop();
        };
        io.spawn(relay());
        io.run();
    }
}

TEST_CASE("WebSocket adapter keeps fragment tails, skips empty binary messages and sends directional EOF")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            ws::stream peer(co_await pace::tcp::connect(listener.local_endpoint()), ws::role::client);
            ws::stream upgraded(co_await listener.accept(), ws::role::server);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(peer.handshake("localhost"));
                    (void)co_await upgraded.accept();
                }
            );
            ws::message_stream adapter(std::move(upgraded));
            co_await peer.ping(pace::as_bytes("probe"));
            co_await peer.send_binary({});
            co_await peer.send_text("hello", 2);
            co_await peer.send_text("");
            require((pace::as_string_view(co_await pace::read_exact(adapter, 2))) == "he", "first partial read");
            require((pace::as_string_view(co_await pace::read_exact(adapter, 3))) == "llo", "buffered suffix");
            std::array<std::byte, 1> byte{};
            require((co_await adapter.read_some(byte)) == 0, "directional EOF");
            co_await adapter.write_all({});
            co_await pace::write(adapter, "reply");
            co_await adapter.shutdown_write();
            co_await adapter.shutdown_write();
            const auto reply = co_await peer.receive();
            const auto fin = co_await peer.receive();
            require(
                reply && reply->type() == ws::message_type::binary && ws_text(*reply) == "reply",
                "reply after EOF"
            );
            require(fin && fin->type() == ws::message_type::text && ws_text(*fin).empty(), "wire EOF");
            require(!(co_await peer.receive()) && peer.peer_close_code() == 1000, "normal close after both EOFs");
        }
    );
}

#ifdef PACE_HAS_TLS
static_assert(pace::byte_stream<ws::message_stream<pace::tls::stream>>);

TEST_CASE("secure WebSocket message streams relay binary data in both directions across EOF")
{
    const auto certs = pace::test::certificates();
    pace::tls::config server, trust;
    pace::tls::use_certificate_chain(
        server,
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
            pace::tls::stream client(
                co_await pace::tcp::connect(listener.local_endpoint()),
                trust,
                pace::tls::role::client
            );
            pace::tls::stream left(co_await listener.accept(), server);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(client.handshake("localhost"));
                    co_await left.handshake();
                }
            );
            co_await adapter_relay(std::move(left), std::move(client), listener);
        }
    );
}
#endif

TEST_CASE("UTF-8 checks agree across block, tail and code point boundaries")
{
    using pace::detail::valid_utf8;
    for (std::size_t offset = 0; offset < 80; ++offset)
    {
        const std::string prefix(offset, 'a');
        for (const std::string_view symbol :
             {"\xc2\x80",
              "\xdf\xbf",
              "\xe0\xa0\x80",
              "\xed\x9f\xbf",
              "\xee\x80\x80",
              "\xef\xbf\xbf",
              "\xf0\x90\x80\x80",
              "\xf4\x8f\xbf\xbf"})
        {
            std::string text = prefix + std::string(symbol);
            require(valid_utf8(text), "valid final sequence rejected");
            text += std::string(64, 'b') + std::string(symbol);
            require(valid_utf8(text), "valid mixed sequence rejected");
            for (std::size_t i = 1; i < symbol.size(); ++i)
            {
                require(!valid_utf8(std::string_view(text).substr(0, offset + i)), "truncated UTF-8 accepted");
                const auto saved = text[offset + i];
                text[offset + i] = 'a';
                require(!valid_utf8(text), "missing continuation accepted");
                text[offset + i] = saved;
            }
        }
        for (const std::string_view invalid :
             {"\x80",
              "\xc0\x80",
              "\xc1\xbf",
              "\xe0\x9f\xbf",
              "\xed\xa0\x80",
              "\xf0\x8f\xbf\xbf",
              "\xf4\x90\x80\x80",
              "\xf5\x80\x80\x80",
              "\xff"})
        {
            const auto text = prefix + std::string(invalid) + std::string(64, 'b');
            require(!valid_utf8(text), "out-of-range UTF-8 accepted");
        }
    }
}

TEST_CASE("WebSocket echo roundtrip over TCP with subprotocol, fragments and close")
{
    roundtrip();
}

TEST_CASE("WebSocket result batches distinguish a peer close from EOF and invalid input")
{
    for (const bool clean : {false, true})
    {
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        auto server = [&]() -> pace::task<void>
        {
            ws::stream socket(co_await listener.accept(), ws::role::server);
            co_await socket.accept();
            const auto empty = co_await socket.receive_batch(pace::as_result, {});
            require(empty.error() == std::errc::invalid_argument && socket.is_open(), "empty batch consumed data");
            std::array<ws::message, 2> slots;
            const auto first = co_await socket.receive_batch(pace::as_result, slots);
            require(first && first.value() == 1 && std::get<std::string>(slots[0].payload) == "ok", "lost data");
            co_await socket.send_batch(std::span(slots).first(1));
            const auto last = co_await socket.receive_batch(pace::as_result, slots);
            if (clean)
            {
                require(last && last.value() == 0 && socket.peer_close_code() == 1000, "lost peer close");
            }
            else
            {
                require(last.error() == std::errc::protocol_error, "unexpected EOF accepted as a close");
            }
            require(!socket.is_open(), "stopped stream remains open");
            done.finish();
        };
        auto client = [&]() -> pace::task<void>
        {
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            std::string pending;
            co_await socket.write_all(pace::as_bytes(std::string(request) + frame(1, "ok")));
            (void)co_await read_head(socket, pending);
            require((co_await read_frame(socket, pending, false)).second == "ok", "wrong echo");
            if (clean)
            {
                co_await socket.write_all(pace::as_bytes(frame(8, std::string("\x03\xe8", 2))));
            }
            else
            {
                co_await socket.shutdown_write();
            }
            const auto close = co_await read_frame(socket, pending, false);
            require(close.first == 0x88, "missing close frame");
            require(close.second == (clean ? "\x03\xe8" : "\x03\xea"), "wrong WebSocket close code");
            done.finish();
        };
        io.spawn(server());
        io.spawn(client());
        io.run();
        require(done.count == 2, "result batch test incomplete");
    }
}

TEST_CASE("WebSocket batches report truncated headers and payloads through both error APIs")
{
    const auto full = frame(2, std::string(8192, 'x'));
    for (const auto prefix : std::array<std::size_t, 4>{1, 7, 9, full.size() - 1})
    {
        for (const bool as_result : {false, true})
        {
            pace::io_context io;
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            completion done{io};
            auto server = [&]() -> pace::task<void>
            {
                ws::stream socket(co_await listener.accept(), ws::role::server);
                co_await socket.accept();
                std::array<ws::message, 2> slots;
                if (as_result)
                {
                    const auto read = co_await socket.receive_batch(pace::as_result, slots);
                    require(read.error() == std::errc::protocol_error, "truncation accepted as a peer close");
                }
                else
                {
                    bool failed = false;
                    try
                    {
                        (void)co_await socket.receive_batch(slots);
                    }
                    catch (const ws::protocol_error& error)
                    {
                        failed = error.close_code() == 1002 && error.code() == std::errc::protocol_error;
                    }
                    require(failed, "truncation did not throw the WebSocket protocol error");
                }
                require(!socket.is_open() && !socket.peer_close_code(), "EOF invented a peer close");
                done.finish();
            };
            auto client = [&]() -> pace::task<void>
            {
                auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                std::string pending;
                co_await socket.write_all(pace::as_bytes(request));
                (void)co_await read_head(socket, pending);
                co_await socket.write_all(pace::as_bytes(std::string_view(full).substr(0, prefix)));
                co_await socket.shutdown_write();
                const auto close = co_await read_frame(socket, pending, false);
                require(close.first == 0x88 && close.second == "\x03\xea", "truncation did not send Close 1002");
                done.finish();
            };
            io.spawn(server());
            io.spawn(client());
            io.run();
            require(done.count == 2, "truncated frame test incomplete");
        }
    }
}

TEST_CASE("WebSocket batches stop before control, fragmented and incomplete frames")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    auto server = [&]() -> pace::task<void>
    {
        ws::stream socket(co_await listener.accept(), ws::role::server);
        co_await socket.accept();
        bool rejected = false;
        try
        {
            (void)co_await socket.receive_batch({});
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected && socket.is_open(), "an empty destination must not consume a message");
        co_await socket.send_batch({});
        std::array<ws::message, 3> slots;
        while (const auto count = co_await socket.receive_batch(slots))
        {
            require(count <= slots.size(), "batch exceeded destination");
            co_await socket.send_batch(std::span(slots).first(count));
        }
        require(socket.peer_close_code() == 1000 && !(co_await socket.receive()), "batch lost the peer close");
        require(
            pace::as_string_view(std::get<std::vector<std::byte>>(slots.front().payload)) == "last",
            "a peer close during a fragment changed a slot that was not returned"
        );
        done.finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::tcp::stream socket(io);
        co_await socket.connect(listener.local_endpoint());
        std::string pending;
        const auto wire = std::string(request) + frame(1, "A") + frame(2, "") + frame(9, "ping") + frame(1, "B")
                          + frame(1, "part", false);
        co_await socket.write_all(pace::as_bytes(wire));
        (void)co_await read_head(socket, pending);
        auto expect = [&](unsigned opcode, std::string_view value) -> pace::task<void>
        {
            const auto response = co_await read_frame(socket, pending, false);
            require(response.first == opcode && response.second == value, "batched frame order or payload changed");
        };
        co_await expect(0x81, "A");
        co_await expect(0x82, "");
        co_await expect(0x8a, "ping");
        co_await expect(0x81, "B");
        // No more bytes arrive until the previous complete messages have been returned.
        co_await socket.write_all(pace::as_bytes(frame(0, "ial")));
        co_await expect(0x81, "partial");
        // Waiting for each echo forces reuse of slot zero, regardless of TCP read boundaries.
        // The final UTF-8 code point ends at either side of the extended-length threshold.
        const std::array<std::pair<unsigned, std::string>, 10> reuse{{
            {1, std::string(122, 'a') + "\xf0\x9f\x8c\x8d"},
            {1, std::string(122, 'b') + "\xe2\x82\xac"},
            {1, ""},
            {1, "y"},
            {2, "\xff"},
            {2, std::string(126, '\x80')},
            {2, std::string(125, '\0')},
            {2, ""},
            {2, std::string(1, '\0')},
            {1, "x"},
        }};
        for (const auto& [opcode, body] : reuse)
        {
            co_await socket.write_all(pace::as_bytes(frame(opcode, body)));
            const auto expected = frame(opcode, body, true, false);
            require(co_await take(socket, pending, expected.size()) == expected, "reused slot changed frame bytes");
        }
        // Alternate lengths across reused text and binary slots, varying the
        // mask on each text payload. A control frame terminates each run.
        for (const auto size : {0U,  1U,  2U,  3U,  4U,   5U,   6U,   7U,   8U,   15U,  16U,
                                31U, 32U, 63U, 64U, 124U, 125U, 126U, 127U, 255U, 256U, 1023U})
        {
            const std::string text(size, 'x');
            const std::string binary(size, '\xff');
            auto masked = frame(1, text);
            for (std::size_t i = size < 126 ? 2 : 4; i < masked.size(); ++i)
            {
                masked[i] = static_cast<char>(masked[i] ^ static_cast<char>(size));
            }
            const auto run = frame(1, "first") + masked + frame(2, binary) + frame(9, "end");
            co_await socket.write_all(pace::as_bytes(run));
            const auto expected = frame(1, "first", true, false) + frame(1, text, true, false)
                                  + frame(2, binary, true, false) + frame(10, "end", true, false);
            require(co_await take(socket, pending, expected.size()) == expected, "short frame batch changed bytes");
        }
        // Cross the contiguous/gathered write boundary in both directions.
        // Each lone send is followed by two frames ready for a single write.
        for (const auto size : {1023u, 1024u, 1025u})
        {
            const std::string binary(size, '\xf0');
            co_await socket.write_all(pace::as_bytes(frame(2, binary)));
            co_await expect(0x82, binary);
            co_await socket.write_all(pace::as_bytes(frame(1, "after") + frame(2, "")));
            co_await expect(0x81, "after");
            co_await expect(0x82, "");
        }
        const std::string payload(127, 'x');
        const auto next = frame(2, payload);
        for (auto cut : {1u, 2u, 3u, 5u, 8u, 9u, 134u})
        {
            co_await socket.write_all(pace::as_bytes(frame(1, "ready") + next.substr(0, cut)));
            co_await expect(0x81, "ready");
            co_await socket.write_all(pace::as_bytes(next.substr(cut)));
            co_await expect(0x82, payload);
        }
        const std::string closing("\x03\xe8", 2);
        co_await socket.write_all(pace::as_bytes(frame(2, "last") + frame(1, "unfinished", false) + frame(8, closing)));
        co_await expect(0x82, "last");
        co_await expect(0x88, closing);
        done.finish();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "batch boundary test incomplete");
}

TEST_CASE("WebSocket batches preserve types and order across masking, fragmentation and bounded writes")
{
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::low_memory);
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    std::vector<ws::message> sent;
    sent.push_back({std::string(125, 'a')});
    sent.push_back({std::vector<std::byte>(126, std::byte{0x80})});
    for (std::size_t i = 0; i < 80; ++i)
    {
        sent.push_back({std::to_string(i)});
        sent.push_back({std::vector<std::byte>(i * 3, static_cast<std::byte>(i))});
    }
    sent.push_back({std::string(65537, 'x')});
    sent.emplace_back();
    sent.emplace_back().payload.emplace<std::vector<std::byte>>();
    sent.push_back({std::string("z")});
    auto server = [&]() -> pace::task<void>
    {
        ws::stream socket(co_await listener.accept(), ws::role::server);
        co_await socket.accept();
        auto small = co_await socket.receive();
        require(small && ws_text(*small) == "12345678", "masked small frame");
        co_await socket.send_text("123456789012");
        require(ws::detail::buffer_access::output_capacity(socket) == 0, "small server frame allocated output");
        std::array<ws::message, 11> slots;
        std::size_t received = 0;
        while (const auto count = co_await socket.receive_batch(slots))
        {
            received += count;
            co_await socket.send_batch(std::span(slots).first(count), 128);
            require(ws::detail::buffer_access::output_capacity(socket) <= 2048, "server retained a large batch");
        }
        require(received == sent.size(), "switching between single and batch sends changed the message count");
        done.finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        pace::tcp::stream transport(io);
        co_await transport.connect(listener.local_endpoint());
        ws::stream socket(std::move(transport), ws::role::client);
        co_await socket.handshake("localhost");
        // The header and payload fit in 14 bytes, including the client's mask.
        co_await socket.send_text("12345678");
        require(ws::detail::buffer_access::output_capacity(socket) == 0, "small client frame allocated output");
        auto small = co_await socket.receive();
        require(small && ws_text(*small) == "123456789012", "unmasked small frame");
        // Send a single message on each side of the batch without waiting for echoes.
        co_await socket.send(sent.front());
        co_await socket.send_batch(std::span(sent).subspan(1, sent.size() - 2));
        require(ws::detail::buffer_access::output_capacity(socket) <= 2048, "client retained a large batch");
        co_await socket.send(sent.back());
        std::array<ws::message, 7> slots;
        std::size_t received = 0;
        while (received < sent.size())
        {
            const auto count = co_await socket.receive_batch(slots);
            require(count && count <= sent.size() - received, "batch lost or duplicated a message");
            for (const auto& slot : std::span(slots).first(count))
            {
                require(slot.payload == sent[received++].payload, "batch changed type, order or data");
            }
        }
        require(co_await socket.close_gracefully(), "batch close handshake");
        done.finish();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "batch exchange incomplete");
}

TEST_CASE("small WebSocket batches survive a short send buffer without replaying bytes")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    constexpr std::size_t total = 1024;
    const auto payload = [](std::size_t id)
    {
        auto text = std::to_string(id);
        text.resize(480 + id % 32, static_cast<char>('A' + id % 26));
        return text;
    };
    const auto server = [&]() -> pace::task<void>
    {
        auto transport = co_await listener.accept();
        const int size = 4096;
        require(
            ::setsockopt(
                transport.native_handle(),
                SOL_SOCKET,
                SO_SNDBUF,
                reinterpret_cast<const char*>(&size),
                sizeof(size)
            ) == 0,
            "set short send buffer"
        );
        ws::stream socket(std::move(transport), ws::role::server);
        co_await socket.accept();
        std::array<ws::message, 4> batch;
        for (std::size_t i = 0; i < total;)
        {
            for (auto& item : batch)
            {
                item.payload = payload(i++);
            }
            co_await socket.send_batch(batch);
        }
        require(!(co_await socket.receive()), "expected a close after the last batch");
        done.finish();
    };
    const auto client = [&]() -> pace::task<void>
    {
        auto socket = co_await ws::upgrade(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
        std::array<ws::message, 7> batch;
        std::size_t received = 0;
        while (received < total)
        {
            const auto count = co_await socket.receive_batch(batch);
            require(count && count <= total - received, "missing or extra messages");
            for (const auto& item : std::span(batch).first(count))
            {
                require(item.type() == ws::message_type::text && ws_text(item) == payload(received++), "corrupt batch");
            }
            co_await io.yield();
        }
        require(co_await socket.close_gracefully(), "batch close handshake");
        done.finish();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "short send buffer exchange incomplete");
}

TEST_CASE("busy WebSocket reads and writes give the reactor a turn between messages")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    const std::string bulk(std::size_t{512} * 1024, 'x');
    const ws::limits bounds{.max_frame_bytes = bulk.size(), .max_message_bytes = bulk.size()};
    bool reader_ran = false;
    bool writer_ran = false;
    auto server = [&]() -> pace::task<void>
    {
        ws::stream socket(co_await listener.accept(), ws::role::server, bounds);
        co_await socket.accept();
        const auto first = co_await socket.receive();
        require(first && ws_text(*first) == bulk, "large frame payload");
        io.post([&] { reader_ran = true; });
        std::array<ws::message, 2> slots;
        const auto n = co_await socket.receive_batch(slots);
        require(n == 1 && ws_text(slots[0]) == "after", "frame after bulk receive");
        require(reader_ran, "read-ahead starved another ready callback");
        require(!(co_await socket.receive()), "close after bulk receive");
        done.finish();
    };
    auto client = [&]() -> pace::task<void>
    {
        ws::stream socket(co_await pace::tcp::connect(listener.local_endpoint()), ws::role::client, bounds);
        co_await socket.handshake("localhost");
        co_await socket.send_text(bulk);
        io.post([&] { writer_ran = true; });
        co_await socket.send_text("after");
        require(writer_ran, "consecutive writes starved another ready callback");
        require(co_await socket.close_gracefully(), "close after bulk send");
        done.finish();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "bulk exchange incomplete");
}

TEST_CASE("WebSocket validates the entire outgoing batch before sending its first message")
{
    bool bounded = false;
    SUBCASE("an idle output buffer can hold the complete batch")
    {
        bounded = true;
    }
    SUBCASE("validation spans multiple reactor turns")
    {
    }
    for (const auto& invalid : {std::string("\xff"), std::string(5, 'a'), std::string(9, 'b')})
    {
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        bool ran = false;
        auto server = [&]() -> pace::task<void>
        {
            const ws::limits bounds{.max_frame_bytes = 4, .max_message_bytes = 8, .max_fragments = 2};
            ws::stream socket(co_await listener.accept(), ws::role::server, bounds);
            co_await socket.accept();
            std::vector<ws::message> values(bounded ? 3U : 8193U, ws::message{std::string("a")});
            if (bounded)
            {
                // Reuse the first write's storage. An invalid suffix or a
                // fallback to fragmentation must not publish the prefix.
                co_await socket.send_batch(values, 2);
            }
            else
            {
                io.post([&] { ran = true; });
            }
            values.back().payload = invalid;
            bool rejected = false;
            try
            {
                co_await socket.send_batch(values, 2);
            }
            catch (const std::invalid_argument&)
            {
                rejected = true;
            }
            require(bounded || ran, "batch validation starved another ready callback");
            require(rejected && !socket.is_open(), "invalid outgoing batch was not rejected");
            done.finish();
        };
        auto client = [&]() -> pace::task<void>
        {
            pace::tcp::stream socket(io);
            co_await socket.connect(listener.local_endpoint());
            co_await socket.write_all(pace::as_bytes(request));
            std::string pending;
            (void)co_await read_head(socket, pending);
            if (bounded)
            {
                const auto one = frame(1, "a", true, false);
                for (int i = 0; i < 3; ++i)
                {
                    require(co_await take(socket, pending, one.size()) == one, "first batch bytes changed");
                }
            }
            std::array<std::byte, 8> bytes{};
            require(pending.empty() && !(co_await socket.read_some(bytes)), "invalid batch wrote a valid prefix");
            done.finish();
        };
        io.spawn(server());
        io.spawn(client());
        io.run();
        require(done.count == 2, "batch validation incomplete");
    }
}

TEST_CASE("control frames interleave with fragmented text")
{
    control_interleaving();
}

// Sizes around the masking blocks, the adoption threshold and the read-ahead's growth steps.
constexpr std::array<std::size_t, 22> echo_sizes{0,   1,    3,    4,    5,    15,   16,    17,    63,    64,    65,
                                                 127, 4095, 4096, 4097, 8179, 8192, 16384, 20000, 20472, 65535, 65536};
// One frame larger than the socket buffers, so that a send takes it in parts.
constexpr std::size_t echo_large = std::size_t{1024} * 1024;

pace::task<void> echo_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(
        co_await listener.accept(),
        ws::role::server,
        {.max_frame_bytes = echo_large, .max_message_bytes = echo_large}
    );
    co_await socket.accept();
    while (auto value = co_await socket.receive())
    {
        co_await socket.send(std::move(*value));
    }
    done.finish();
}

pace::task<void> echo_client(pace::tcp::endpoint endpoint, completion& done)
{
    auto socket = co_await ws::upgrade(
        co_await pace::tcp::connect(std::move(endpoint)),
        "localhost",
        "/",
        {},
        {.max_frame_bytes = echo_large, .max_message_bytes = echo_large}
    );
    const auto expect = [](const std::optional<ws::message>& value, ws::message_type type, const std::string& payload)
    { return value && value->type() == type && ws_text(*value) == payload; };
    // One message at a time, so that each echo reuses the storage of the one before.
    for (int round = 0; round < 2; ++round)
    {
        for (const auto size : echo_sizes)
        {
            const auto bytes = boundary_payload(size);
            co_await socket.send_binary(pace::as_bytes(bytes));
            require(expect(co_await socket.receive(), ws::message_type::binary, bytes), "binary echo changed");
            const auto text = text_payload(size);
            co_await socket.send_text(text);
            require(expect(co_await socket.receive(), ws::message_type::text, text), "text echo changed");
        }
    }
    // Several messages in flight: frames that follow a large one arrive in the same read.
    for (std::size_t first = 0; first + 3 <= echo_sizes.size(); first += 3)
    {
        for (std::size_t i = first; i < first + 3; ++i)
        {
            co_await socket.send_binary(pace::as_bytes(boundary_payload(echo_sizes[i])));
        }
        for (std::size_t i = first; i < first + 3; ++i)
        {
            require(
                expect(co_await socket.receive(), ws::message_type::binary, boundary_payload(echo_sizes[i])),
                "pipelined echo changed"
            );
        }
    }
    // A fragmented message, then one frame of a mebibyte each way.
    const auto fragmented = boundary_payload(300000);
    co_await socket.send_binary(pace::as_bytes(fragmented), 65536);
    require(expect(co_await socket.receive(), ws::message_type::binary, fragmented), "fragmented echo changed");
    const auto large = boundary_payload(echo_large);
    co_await socket.send_binary(pace::as_bytes(large));
    require(expect(co_await socket.receive(), ws::message_type::binary, large), "large echo changed");
    require(co_await socket.close_gracefully(1000, {}, 1s), "echo close handshake incomplete");
    done.finish();
}

void echo_exchange()
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(echo_server(listener, done));
    io.spawn(echo_client(listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "echo exchange incomplete");
}

// A server keeps no recycled storage of a binary echo; the next one is whole in its read-ahead and followed by one
// byte of the frame after it, which must survive the read-ahead's replacement by that storage.
pace::task<void> adopted_server(pace::tcp::listener& listener, completion& done)
{
    ws::stream socket(co_await listener.accept(), ws::role::server);
    co_await socket.accept();
    while (auto value = co_await socket.receive())
    {
        co_await socket.send(std::move(*value));
    }
    done.finish();
}

pace::task<void> adopted_raw_client(pace::io_context& io, pace::tcp::endpoint endpoint, completion& done)
{
    pace::tcp::stream socket(io);
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    // Copied out of the initial read-ahead into storage of the read-ahead's size, which the echo leaves as a spare.
    const auto first = boundary_payload(6000);
    co_await socket.write_all(pace::as_bytes(frame(2, first)));
    auto echoed = co_await read_frame(socket, pending, false);
    require(echoed.first == 0x82 && echoed.second == first, "first binary echo changed");
    // Adopted, with the first byte of the next frame's header carried into the spare that replaces the read-ahead.
    const auto second = boundary_payload(6001);
    const auto next = frame(1, "after the adopted frame");
    co_await socket.write_all(pace::as_bytes(frame(2, second) + next.substr(0, 1)));
    echoed = co_await read_frame(socket, pending, false);
    require(echoed.first == 0x82 && echoed.second == second, "adopted binary echo changed");
    co_await io.sleep_for(5ms);
    co_await socket.write_all(pace::as_bytes(std::string_view(next).substr(1)));
    echoed = co_await read_frame(socket, pending, false);
    require(echoed.first == 0x81 && echoed.second == "after the adopted frame", "frame after the adopted one lost");
    co_await socket.write_all(pace::as_bytes(frame(8, std::string("\x03\xE8", 2))));
    require((co_await read_frame(socket, pending, false)).first == 0x88, "close reply missing after adoption");
    socket.close();
    done.finish();
}

TEST_CASE("an adopted frame hands the bytes after it to the recycled read-ahead")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    io.spawn(adopted_server(listener, done));
    io.spawn(adopted_raw_client(io, listener.local_endpoint(), done));
    io.run();
    require(done.count == 2, "adoption exchange incomplete");
}

// Fragments arrive faster than the server reads them, so its reads need no readiness wait; the deadline must still
// end the receive.
pace::task<void> flooding_client(pace::tcp::endpoint endpoint)
{
    pace::tcp::stream socket(pace::this_context());
    co_await socket.connect(std::move(endpoint));
    co_await socket.write_all(pace::as_bytes(request));
    std::string pending;
    (void)co_await read_head(socket, pending);
    co_await socket.write_all(pace::as_bytes(frame(2, std::string(1024, 'a'), false)));
    std::string burst;
    // Empty continuations keep the socket busy without hitting the message byte limit before the
    // deadline on fast loopback connections. Build roughly the same 64 KiB burst once.
    const auto continuation = frame(0, {}, false);
    while (burst.size() < 64 * 1024)
    {
        burst += continuation;
    }
    try
    {
        for (;;)
        {
            co_await socket.write_all(pace::as_bytes(burst));
        }
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the server closes the connection
    {
    }
    pace::this_context().stop();
}

pace::task<void> deadline_server(pace::tcp::listener& listener, std::error_code& outcome)
{
    ws::stream socket(
        co_await listener.accept(),
        ws::role::server,
        {.max_frame_bytes = 1024, .max_message_bytes = 1024, .max_fragments = 1u << 27}
    );
    co_await socket.accept();
    try
    {
        (void)co_await pace::with_deadline(pace::deadline::after(50ms), socket.receive());
    }
    catch (const ws::protocol_error& error)
    {
        outcome = std::make_error_code(std::errc::protocol_error);
    }
    catch (const std::system_error& error)
    {
        outcome = error.code();
    }
    socket.close();
    listener.context().stop();
}

TEST_CASE("a deadline ends a receive while fragments keep arriving")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    std::error_code outcome;
    io.spawn(deadline_server(listener, outcome));
    std::thread writer(
        [endpoint = listener.local_endpoint()]
        {
            pace::io_context client;
            client.spawn(flooding_client(endpoint));
            client.run();
        }
    );
    io.run();
    writer.join();
    require(
        outcome == std::errc::timed_out || outcome == std::errc::operation_canceled,
        "receive outlived its deadline while data kept arriving"
    );
}

TEST_CASE("echoed messages of every size keep their bytes while their storage is reused")
{
    echo_exchange();
}

TEST_CASE("read-ahead preserves bytes across frame and buffer boundaries")
{
    using profile = pace::resource_profile;
    for (auto selected : {profile::throughput, profile::low_memory, profile::balanced, profile::low_cpu})
    {
        CAPTURE(pace::to_string(selected));
        buffered_boundaries(selected);
    }
}

TEST_CASE("WebSocket resource profiles bound read-ahead and storage retained after a large binary echo")
{
    using profile = pace::resource_profile;

    struct scenario
    {
        profile selected;
        std::size_t initial, shrink_after;
    };

    for (const auto [selected, initial, shrink_after] :
         {scenario{profile::throughput, 8192, 16},
          scenario{profile::low_memory, 2048, 1},
          scenario{profile::balanced, 4096, 4},
          scenario{profile::low_cpu, 8192, 16}})
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io(pace::io_backend::automatic, selected);
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        const bool bounded = selected == profile::low_memory;
        // Only adaptive profiles grow the read-ahead. A frame one byte above the cutoff (allowing for a
        // 14-byte header) delays their shrink until exactly shrink_after data frames at the cutoff.
        std::vector<std::size_t> sizes{65536, initial - 13};
        sizes.insert(sizes.end(), shrink_after, initial - 14);
        auto server = [&]() -> pace::task<void>
        {
            ws::stream socket(co_await listener.accept(), ws::role::server);
            co_await socket.accept();
            for (std::size_t i = 0; i < sizes.size(); ++i)
            {
                auto value = co_await socket.receive();
                require(value && ws_text(*value) == boundary_payload(sizes[i]), "profile changed masked frame");
                if (i == 0)
                {
                    const auto input = ws::detail::buffer_access::input_capacity(socket);
                    require(bounded ? input == initial : input >= sizes.front(), "unexpected server read-ahead");
                }
                const auto capacity = std::get<std::vector<std::byte>>(value->payload).capacity();
                const bool released = bounded ? i > 0 : i + 1 == sizes.size();
                require(
                    released ? capacity <= initial : capacity >= sizes.front(),
                    "wrong frame retired the recycled payload"
                );
                co_await socket.send(std::move(*value));
                if (bounded)
                {
                    require(ws::detail::buffer_access::output_capacity(socket) <= initial, "server kept a large frame");
                }
            }
            require(!(co_await socket.receive()), "missing profile close");
            done.finish();
        };
        auto client = [&]() -> pace::task<void>
        {
            auto socket = co_await ws::upgrade(co_await pace::tcp::connect(listener.local_endpoint()), "localhost");
            for (std::size_t i = 0; i < sizes.size(); ++i)
            {
                const auto data = boundary_payload(sizes[i]);
                co_await socket.pong(); // Control traffic must not count towards the shrink threshold.
                co_await socket.send_binary(pace::as_bytes(data), bounded && i == 0 ? 8191 : 0);
                const bool trim = bounded || (selected == profile::balanced && i + 1 == sizes.size());
                const auto capacity = ws::detail::buffer_access::output_capacity(socket);
                require(
                    trim ? capacity <= initial : capacity >= sizes.front(),
                    "wrong frame retired the masked send buffer"
                );
                const auto echo = co_await socket.receive();
                require(echo && ws_text(*echo) == data, "profile changed echoed frame");
                if (i == 0)
                {
                    const auto input = ws::detail::buffer_access::input_capacity(socket);
                    require(bounded ? input == initial : input >= sizes.front(), "unexpected client read-ahead");
                }
            }
            require(co_await socket.close_gracefully(1000, {}, 1s), "profile close handshake incomplete");
            done.finish();
        };
        io.spawn(server());
        io.spawn(client());
        io.run();
        require(done.count == 2, "profile echo incomplete");
    }
}

TEST_CASE("server frames of every size class arrive intact and multi-byte text passes validation")
{
    sized_sends();
}

TEST_CASE("messages in many tiny fragments are reassembled in linear time")
{
    tiny_fragments();
}

TEST_CASE("close during a stalled gathered write fails the send")
{
    stalled_send_close(false);
    stalled_send_close(true);
}

TEST_CASE("close timeout bounds a silent peer")
{
    bounded_close();
}

TEST_CASE("WebSocket control replies wait for complete data frames and preempt the next fragment")
{
    for (bool interrupt : {false, true})
    {
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        completion done{io};
        constexpr std::size_t chunk = 16384;
        constexpr std::size_t bytes = std::size_t{4} * 1024 * 1024;
        const std::string closing("\x03\xe8", 2);
        const auto server = [&]() -> pace::task<void>
        {
            auto transport = co_await listener.accept();
            const int small = 32768;
            require(
                ::setsockopt(
                    transport.native_handle(),
                    SOL_SOCKET,
                    SO_SNDBUF,
                    reinterpret_cast<const char*>(&small),
                    sizeof(small)
                ) == 0,
                "set WebSocket send buffer"
            );
            ws::stream socket(std::move(transport), ws::role::server, {.max_message_bytes = bytes});
            co_await socket.accept();
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto writer = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            bool stopped = false;
                            try
                            {
                                co_await socket.send_text(std::string(bytes, 'x'), chunk);
                            }
                            catch (const std::system_error& error)
                            {
                                stopped = error.code() == std::errc::broken_pipe;
                                if (!stopped)
                                {
                                    throw;
                                }
                            }
                            require(stopped == interrupt, "peer close must interrupt unsent fragments");
                        }
                    );
                    const auto value = co_await socket.receive();
                    require(value && ws_text(*value) == "probe", "no data while writer blocked");
                    bool rejected = false;
                    try
                    {
                        co_await socket.ping();
                    }
                    catch (const std::logic_error&)
                    {
                        rejected = true;
                    }
                    require(rejected && socket.is_open(), "second write disturbed a pending send");
                    require(!(co_await socket.receive()), "close missing during duplex send");
                    co_await std::move(writer);
                }
            );
            done.finish();
        };
        const auto client = [&]() -> pace::task<void>
        {
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            co_await socket.write_all(pace::as_bytes(request));
            std::string pending;
            (void)co_await read_head(socket, pending);
            auto first = co_await read_frame(socket, pending, false);
            const std::string expected(chunk, 'x');
            require(first.first == 1 && first.second == expected, "bad first fragment");
            const auto controls = frame(1, "probe") + (interrupt ? frame(8, closing) : frame(9, "token"));
            co_await socket.write_all(pace::as_bytes(controls));
            std::size_t received = chunk;
            bool pong = false;
            for (;;)
            {
                const auto [type, payload] = co_await read_frame(socket, pending, false);
                if (type == 0x88)
                {
                    require(
                        payload == closing && (interrupt ? received < bytes : received == bytes),
                        "wrong close boundary"
                    );
                    break;
                }
                if (type == 0x8a)
                {
                    require(!interrupt && !pong && payload == "token" && received < bytes, "pong was late or corrupt");
                    pong = true;
                    continue;
                }
                received += payload.size();
                require(
                    payload == expected && received <= bytes && type == (received == bytes ? 0x80u : 0u),
                    "corrupt continuation"
                );
                if (received == bytes)
                {
                    require(pong, "expected a pong before final fragment");
                    co_await socket.write_all(pace::as_bytes(frame(8, closing)));
                }
            }
            socket.close();
            done.finish();
        };
        io.spawn(server());
        io.spawn(client());
        io.run();
        require(done.count == 2, "unfinished duplex control exchange");
    }
}

TEST_CASE("send_close can run alongside a pending WebSocket receive")
{
    pace::io_context io;
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    completion done{io};
    const auto server = [&]() -> pace::task<void>
    {
        ws::stream socket(co_await listener.accept(), ws::role::server);
        co_await socket.accept();
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                auto sender = group.spawn(socket.send_close(1000, "done"));
                require(!(co_await socket.receive()), "pending receive missed the reply to send_close");
                co_await std::move(sender);
                require(socket.peer_close_reason() == "done", "close reason missing");
            }
        );
        done.finish();
    };
    const auto client = [&]() -> pace::task<void>
    {
        ws::stream socket(co_await pace::tcp::connect(listener.local_endpoint()), ws::role::client);
        co_await socket.handshake("localhost");
        require(
            !(co_await socket.receive()) && socket.peer_close_reason() == "done",
            "peer did not receive send_close"
        );
        done.finish();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    require(done.count == 2, "duplex closing handshake incomplete");
}

TEST_CASE("pending receive cancels safely and conflicting reads are rejected")
{
    cancellation_and_overlap(receive_mode::single);
    cancellation_and_overlap(receive_mode::batch);
    cancellation_and_overlap(receive_mode::batch_result);
}

TEST_CASE("close deadline does not outlive its transport")
{
    close_deadline_lifetime();
}

TEST_CASE("invalid frames fail with the expected close code")
{
    struct invalid_frame
    {
        std::string name;
        std::string wire;
        unsigned expected = 1002;
        ws::limits bounds{};
    };

    auto reserved = frame(1, "reserved");
    reserved[0] |= 0x40;
    const std::vector<invalid_frame> cases{
        {"unmasked client frame", frame(1, "unmasked", true, false)},
        {"reserved bit", std::move(reserved)},
        {"reserved opcode", frame(3, "reserved opcode")},
        {"orphan continuation", frame(0, "orphan continuation")},
        {"new data frame inside a fragmented message", frame(1, "start", false) + frame(1, "new")},
        {"fragmented ping", frame(9, "fragmented ping", false)},
        {"oversized control frame", frame(9, std::string(126, 'x'))},
        {"incomplete four-byte text", frame(1, std::string(61, 'a') + "\xf0\x90\x80"), 1007},
        {"split surrogate", frame(1, std::string(63, 'a') + "\xed", false) + frame(0, "\xa0\x80"), 1007},
        {"one-byte close payload", frame(8, "x")},
        {"forbidden close code 1005", frame(8, std::string("\x03\xED", 2))},
        {"overlong UTF-8", frame(1, std::string("\xC0\xAF", 2)), 1007},
        {"UTF-8 surrogate", frame(1, std::string("\xED\xA0\x80", 3)), 1007},
        {"invalid UTF-8 close reason", frame(8, std::string("\x03\xE8\xFF", 3)), 1007},
        // Nonminimal length; no allocation/body read.
        {"nonminimal 16-bit length", std::string("\x81\xFE\0\1", 4)},
        {"complete nonminimal text", std::string("\x81\xFE\0\1", 4) + frame(1, "x").substr(2)},
        {"invalid final byte in extended text", frame(1, std::string(125, 'a') + "\x80"), 1007},
        {"64-bit length with the high bit set", std::string("\x81\xFF\x80\0\0\0\0\0\0\0", 10)},
        {"short text over max_frame_bytes", frame(1, "12345"), 1009, {.max_frame_bytes = 4}},
        {"frame over max_frame_bytes",
         frame(2, std::string(129, 'x')),
         1009,
         {.max_frame_bytes = 128, .max_message_bytes = 128}},
        {"message over max_message_bytes",
         frame(2, std::string(100, 'x'), false) + frame(0, std::string(100, 'x')),
         1009,
         {.max_frame_bytes = 128, .max_message_bytes = 128}},
        {"too many fragments", frame(1, "", false) + frame(0, "", false) + frame(0, ""), 1009, {.max_fragments = 2}},
        {"too many control frames", frame(10, "") + frame(10, "") + frame(10, ""), 1008, {.max_control_frames = 2}},
    };
    for (const auto& test : cases)
    {
        CAPTURE(test.name);
        bad_frame(test.wire, test.expected, test.bounds);
        bad_frame(frame(1, "ok") + test.wire, test.expected, test.bounds, true);
    }
    for (const std::size_t length : {4U, 5U, 6U, 7U, 16U, 32U, 33U})
    {
        CAPTURE(length);
        for (const auto offset : {std::size_t{0}, length / 2, length - 1})
        {
            auto text = std::string(length, 'b');
            text[offset] = '\x80';
            bad_frame(frame(1, text), 1007);
        }
    }
    // Verify invalid bytes on both sides of a word boundary.
    for (const std::size_t offset : {0U, 7U, 8U, 9U, 15U, 16U, 23U})
    {
        CAPTURE(offset);
        std::string text(24, 'a');
        text[offset] = '\xFF';
        bad_frame(frame(1, text), 1007);
    }
    for (const std::size_t prefix : {0U, 7U, 8U, 14U, 15U})
    {
        CAPTURE(prefix);
        bad_frame(frame(1, std::string(prefix, 'a') + "\xE2\x82"), 1007);
    }
}

TEST_CASE("WebSocket upgrade accepts only canonical keys encoding exactly sixteen bytes")
{
    std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    REQUIRE(ws::valid_key(key));
    CHECK(ws::accept_key(key) == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    for (auto& letter : key)
    {
        const auto saved = letter;
        for (unsigned byte = 0; byte < 256; ++byte)
        {
            letter = static_cast<char>(byte);
            const auto decoded = pace::base64::decode(key);
            REQUIRE(ws::valid_key(key) == (decoded && decoded->size() == 16));
        }
        letter = saved;
    }
    CHECK_FALSE(ws::valid_key(std::string_view(key).substr(0, 22)));
}

TEST_CASE("invalid upgrade requests fail with the expected HTTP status")
{
    {
        INFO("invalid token following a valid Connection token");
        auto trailing = std::string(request);
        trailing.insert(trailing.find("\r\nSec-WebSocket-Version:"), ", not a token");
        bad_upgrade(std::move(trailing));
    }
    {
        INFO("unsupported WebSocket version");
        auto wrong_version = std::string(request);
        wrong_version.replace(wrong_version.find("Version: 13"), 11, "Version: 12");
        bad_upgrade(std::move(wrong_version), 426);
    }
    {
        INFO("duplicate Sec-WebSocket-Key");
        auto duplicate = std::string(request);
        duplicate.insert(duplicate.size() - 2, "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n");
        bad_upgrade(std::move(duplicate));
    }
    {
        INFO("malformed Sec-WebSocket-Key");
        auto bad_key = std::string(request);
        bad_key.replace(bad_key.find("dGhlIHNhbXBsZSBub25jZQ=="), 24, "invalid");
        bad_upgrade(std::move(bad_key));
    }
    {
        INFO("upgrade denied by the application");
        bad_upgrade(std::string(request), 403, true);
    }
    for (const std::string_view host :
         {"", "Host: localhost\r\nHost: localhost\r\n", "Host: local/host\r\n", "Host: localhost:8o\r\n"})
    {
        INFO("missing, duplicate or invalid Host: " << host);
        auto changed = std::string(request);
        changed.replace(changed.find("Host: localhost\r\n"), 17, host);
        bad_upgrade(std::move(changed));
    }
}

#ifdef PACE_HAS_HTTP1
#include <pace/http1/protocol.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/websocket/tunneled.hpp>

namespace
{
// Sends raw bytes on a new connection and returns what the server sends until it closes, or with `head_only` until
// the end of the response head.
pace::task<std::string> raw_reply(pace::tcp::endpoint endpoint, std::string wire, bool head_only = false)
{
    auto stream = co_await pace::tcp::connect(endpoint);
    co_await stream.write_all(pace::as_bytes(wire));
    std::string reply;
    std::array<std::byte, 4096> buffer{};
    while (!head_only || reply.find("\r\n\r\n") == std::string::npos)
    {
        const auto count = co_await stream.read_some(buffer);
        if (count == 0)
        {
            break;
        }
        reply.append(pace::as_string_view(std::span(buffer).first(count)));
    }
    co_return reply;
}
} // namespace

TEST_CASE("HTTP Upgrade replays complete and partial WebSocket frames before reading the socket")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.get(
                "/chat",
                ws::accept_handler(
                    [](ws::tunneled_stream& stream) -> pace::task<void>
                    {
                        std::array<ws::message, 8> batch;
                        while (const auto count = co_await stream.receive_batch(batch))
                        {
                            co_await stream.send_batch(std::span(batch).first(count));
                        }
                    }
                )
            );
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes));
                    auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                    std::string pending;
                    const std::string payload(65536, '\x9e');
                    const auto packet = frame(2, payload);
                    // Finish the 64-bit length only after both early messages have been echoed.
                    const auto wire =
                        std::string(request) + frame(1, "early") + frame(1, "second") + packet.substr(0, 5);
                    co_await socket.write_all(pace::as_bytes(wire));
                    const auto head = co_await read_head(socket, pending);
                    require(head.starts_with("HTTP/1.1 101"), "upgrade status");
                    const auto expect = [&](unsigned opcode, std::string_view body) -> pace::task<void>
                    {
                        const auto received = co_await read_frame(socket, pending, false);
                        require(received.first == opcode && received.second == body, "upgraded frame order or data");
                    };
                    co_await expect(0x81, "early");
                    co_await expect(0x81, "second");
                    const auto rest = packet.substr(5) + frame(9, "after") + frame(1, "last") + frame(8, "");
                    co_await socket.write_all(pace::as_bytes(rest));
                    co_await expect(0x82, payload);
                    co_await expect(0x8a, "after");
                    co_await expect(0x81, "last");
                    co_await expect(0x88, "");
                    socket.close();
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("an upgraded WebSocket uses the controlling token of each batch read")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            auto& io = pace::this_context();
            for (const bool nested : {false, true})
            {
                auto peer = co_await pace::tcp::connect(listener.local_endpoint());
                auto raw = co_await listener.accept();
                pace::cancellation_source parent;
                pace::cancellation_source child;
                std::error_code observed;
                auto echo = ws::accept_handler(
                    [&](ws::tunneled_stream& stream) -> pace::task<void>
                    {
                        std::array<ws::message, 2> slots;
                        const auto first = co_await stream.receive_batch(slots);
                        require(first == 1 && std::get<std::string>(slots[0].payload) == "one", "first read");
                        co_await stream.send_batch(std::span(slots).first(first));

                        auto cancel = io.call_after(5ms, [&] { (nested ? child : parent).request_timeout(); });
                        auto guard = io.call_after(1s, [&] { peer.close(); });
                        auto read = stream.receive_batch(pace::as_result, slots);
                        if (nested)
                        {
                            read = pace::task_access::bind(std::move(read), child.token());
                        }
                        const auto last = co_await std::move(read);
                        observed = last.error();
                        require(!stream.is_open(), "cancelled read left the connection open");
                    }
                );
                pace::http::request incoming;
                incoming.method = "GET";
                incoming.version = "HTTP/1.1";
                incoming.target = "/chat";
                incoming.headers = {
                    {"Host", "localhost"},
                    {"Upgrade", "websocket"},
                    {"Connection", "Upgrade"},
                    {"Sec-WebSocket-Version", "13"},
                    {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="}
                };
                const auto* run = pace::http::detail::select_stream(echo, incoming);
                require(run != nullptr, "missing streaming handler");
                pace::http::header_map trailers;
                auto reader = pace::http::detail::body_access::reader(nullptr, trailers);
                auto writer = pace::http::detail::body_access::writer(
                    nullptr,
                    nullptr,
                    [&](std::optional<pace::http::response> head,
                        pace::http::tunnel_ownership) -> pace::task<pace::http::tunnel>
                    {
                        require(head && head->status == 101, "upgrade refused");
                        co_return pace::http::tunnel::borrow(raw);
                    }
                );
                co_await peer.write_all(pace::as_bytes(frame(1, "one")));
                try
                {
                    co_await pace::task_access::bind((*run)(std::move(incoming), reader, writer), parent.token());
                }
                catch (const std::system_error& error)
                {
                    require(!nested && error.code() == std::errc::timed_out, "wrong session timeout");
                }
                require(observed == std::errc::timed_out, "the active receive ignored its own cancellation");
                require(nested != parent.token().cancelled(), "wrong parent cancellation");
                require(!raw.is_open(), "upgrade left the socket open");
            }
        }
    );
}

TEST_CASE("accept_handler serves the HTTP/1.1 Upgrade on a GET route of an HTTP/1 server")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            std::string seen_origin;
            std::uint16_t limit_code = 0;
            routes.get(
                "/chat",
                ws::accept_handler(
                    [&](ws::tunneled_stream& stream) -> pace::task<void>
                    {
                        try
                        {
                            while (auto message = co_await stream.receive())
                            {
                                co_await stream.send(std::move(*message));
                            }
                        }
                        catch (const ws::protocol_error& error)
                        {
                            limit_code = error.close_code();
                            throw;
                        }
                    },
                    {"chat"},
                    [&](const ws::upgrade_request& offered)
                    {
                        seen_origin = offered.origin;
                        return offered.target == "/chat?room=1" && offered.host == "localhost"
                               && offered.origin != "https://evil.example";
                    },
                    {.max_frame_bytes = 4096, .max_message_bytes = 4096}
                )
            );
            routes.get("/plain", [] { return pace::http::text("plain"); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(10s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(pace::http1::serve(listener, routes));
                    const auto endpoint = listener.local_endpoint();
                    auto socket = co_await ws::upgrade(
                        co_await pace::tcp::connect(endpoint),
                        "localhost",
                        "/chat?room=1",
                        {"other", "chat"}
                    );
                    require(socket.selected_protocol() == "chat", "client selected subprotocol");
                    co_await socket.send_text("hello", 2);
                    auto reply = co_await socket.receive();
                    require(reply && ws_text(*reply) == "hello", "fragmented text echo");
                    const std::array<std::byte, 3> bytes{std::byte{0}, std::byte{0xff}, std::byte{7}};
                    co_await socket.send_binary(bytes);
                    reply = co_await socket.receive();
                    require(reply && reply->type() == ws::message_type::binary, "binary echo");
                    // The route's limits apply: a message over max_message_bytes closes with 1009.
                    co_await socket.send_text(std::string(5000, 'x'));
                    try
                    {
                        // The server's close frame may or may not arrive before its connection resets.
                        (void)co_await socket.receive();
                    }
                    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the server's view is checked
                    {
                    }
                    for (unsigned wait = 0; wait < 200 && limit_code == 0; ++wait)
                    {
                        co_await pace::sleep_for(5ms);
                    }
                    require(limit_code == 1009, "route limits");

                    socket = co_await ws::upgrade(co_await pace::tcp::connect(endpoint), "localhost", "/chat?room=1");
                    co_await socket.send_text("again");
                    reply = co_await socket.receive();
                    require(
                        reply && ws_text(*reply) == "again" && socket.selected_protocol().empty(),
                        "second session"
                    );
                    require(co_await socket.close_gracefully(1000, {}, 1s), "closing handshake");

                    const auto upgrade = [](std::string_view extra, std::string_view key = "dGhlIHNhbXBsZSBub25jZQ==")
                    {
                        return "GET /chat?room=1 HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                               "Connection: Upgrade\r\nSec-WebSocket-Key: "
                               + std::string(key) + "\r\n" + std::string(extra) + "\r\n";
                    };
                    const auto status = [](const std::string& reply)
                    { return reply.substr(0, std::min<std::size_t>(reply.find("\r\n"), reply.size())); };
                    auto answer = co_await raw_reply(endpoint, upgrade("Sec-WebSocket-Version: 13\r\n"), true);
                    require(
                        answer.starts_with("HTTP/1.1 101 Switching Protocols\r\n")
                            && answer.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n")
                                   != std::string::npos,
                        "RFC 6455 accept key"
                    );
                    answer = co_await raw_reply(endpoint, upgrade("Sec-WebSocket-Version: 13\r\n", "invalid"));
                    require(status(answer) == "HTTP/1.1 400 Bad Request", "invalid key: " + status(answer));
                    answer = co_await raw_reply(
                        endpoint,
                        "GET /chat HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Version: 13\r\n\r\n"
                    );
                    require(status(answer) == "HTTP/1.1 400 Bad Request", "missing key: " + status(answer));
                    answer = co_await raw_reply(endpoint, upgrade("Sec-WebSocket-Version: 8\r\n"));
                    require(
                        status(answer).starts_with("HTTP/1.1 426 ")
                            && answer.find("Sec-WebSocket-Version: 13\r\n") != std::string::npos
                            && answer.find("Upgrade: websocket\r\n") != std::string::npos
                            && answer.find("Connection: upgrade, close\r\n") != std::string::npos,
                        "wrong version: " + answer
                    );
                    answer = co_await raw_reply(
                        endpoint,
                        upgrade("Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n")
                    );
                    require(status(answer) == "HTTP/1.1 400 Bad Request", "duplicate key: " + status(answer));
                    answer = co_await raw_reply(
                        endpoint,
                        upgrade("Sec-WebSocket-Version: 13\r\nOrigin: https://evil.example\r\n")
                    );
                    require(
                        status(answer) == "HTTP/1.1 403 Forbidden" && seen_origin == "https://evil.example",
                        "Origin policy: " + status(answer)
                    );
                    answer = co_await raw_reply(
                        endpoint,
                        "GET /chat HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
                    );
                    require(status(answer) == "HTTP/1.1 400 Bad Request", "GET without Upgrade: " + status(answer));
                    answer = co_await raw_reply(
                        endpoint,
                        "GET /chat HTTP/1.0\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
                    );
                    require(status(answer).ends_with(" 400 Bad Request"), "HTTP/1.0: " + status(answer));
                    // A route that is not a WebSocket answers an Upgrade request normally and closes (the 1.0 rule).
                    answer =
                        co_await raw_reply(endpoint, "GET /plain" + upgrade("Sec-WebSocket-Version: 13\r\n").substr(9));
                    require(
                        answer.starts_with("HTTP/1.1 200 OK\r\n")
                            && answer.find("Connection: close\r\n") != std::string::npos && answer.ends_with("plain"),
                        "non-WebSocket route: " + answer
                    );
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_TLS
TEST_CASE("WebSocket echo roundtrip over TLS")
{
    secure_roundtrip(pace::test::certificates());
}
#endif

#ifdef PACE_HAS_HTTP2
#include <pace/http/router.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/websocket/http2.hpp>

TEST_CASE("WebSocket extended CONNECT shares one HTTP/2 connection with ordinary requests")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::http::router routes;
            routes.add(
                "CONNECT",
                "/chat",
                ws::accept_handler(
                    [](ws::tunneled_stream& stream) -> pace::task<void>
                    {
                        require(stream.selected_protocol() == "chat", "server selected subprotocol");
                        const std::string payload(128 * 1024, 'w');
                        for (unsigned i = 0; i < 33; ++i)
                        {
                            const auto message = co_await stream.receive();
                            require(message && ws_text(*message) == payload, "WebSocket stream payload");
                            co_await stream.send_text(payload);
                        }
                        co_await echo_batch(stream);
                        co_await pace::test::push_while_reading(stream);
                        const auto end = co_await stream.receive();
                        require(!end, "server WebSocket close");
                    },
                    {"chat"},
                    [](const ws::upgrade_request& offered) { return offered.host == "localhost"; }
                )
            );
            routes.get("/", [] { return pace::http::text("ok"); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(5s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), routes); }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    auto chat = group.spawn(
                        ws::connect(
                            connection,
                            "/chat",
                            [](ws::tunneled_stream& stream) -> pace::task<void>
                            {
                                require(stream.selected_protocol() == "chat", "client selected subprotocol");
                                const std::string payload(128 * 1024, 'w');
                                for (unsigned i = 0; i < 33; ++i)
                                {
                                    co_await stream.send_text(payload);
                                    const auto reply = co_await stream.receive();
                                    require(reply && ws_text(*reply) == payload, "WebSocket reply");
                                }
                                co_await check_batch(stream);
                                co_await pace::test::acknowledge_push(stream);
                                require(co_await stream.close_gracefully(1000, {}, 1s), "client WebSocket close");
                            },
                            {"other", "chat"}
                        )
                    );
                    auto request = pace::http::detail::get_request();
                    request.target = "/";
                    const auto reply = co_await connection.request(std::move(request));
                    require(reply.body == "ok", "WebSocket affected a concurrent request");
                    co_await std::move(chat);
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}

TEST_CASE("an HTTP/2 WebSocket close timeout cancels the tunnel and leaves its connection usable")
{
    pace::run(
        []() -> pace::task<void>
        {
            auto listener = pace::tcp::listen({"127.0.0.1", 0});
            pace::channel<bool> reset(pace::this_context(), 1);
            pace::http::router routes;
            routes.add(
                "CONNECT",
                "/timeout",
                [&](pace::http::request,
                    pace::http::body_reader& reader,
                    pace::http::body_writer& writer) -> pace::task<void>
                {
                    co_await writer.start({});
                    try
                    {
                        for (;;)
                        {
                            if ((co_await reader.read()).empty())
                            {
                                (void)reset.try_send(false);
                                co_return;
                            }
                        }
                    }
                    catch (const std::system_error& error)
                    {
                        (void)reset.try_send(error.code() == std::errc::operation_canceled);
                        throw;
                    }
                }
            );
            routes.get("/", [] { return pace::http::text("ok"); });
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(3s)},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    auto server = group.spawn(
                        [&]() -> pace::task<void>
                        { co_await pace::http2::serve_connection(co_await listener.accept(), routes); }
                    );
                    pace::http2::connection connection(
                        co_await pace::tcp::connect(listener.local_endpoint()),
                        "localhost"
                    );
                    co_await ws::connect(
                        connection,
                        "/timeout",
                        [](ws::tunneled_stream& socket) -> pace::task<void>
                        { require(!(co_await socket.close_gracefully(1000, {}, 20ms)), "expected Close timeout"); }
                    );
                    require((co_await reset.receive()).value_or(false), "tunnel ended without a reset");
                    const auto response =
                        co_await connection.request(pace::http::request{.method = "GET", .target = "/"});
                    require(response.body == "ok", "WebSocket timeout closed the HTTP/2 session");
                    co_await connection.close_gracefully();
                    co_await std::move(server);
                }
            );
        }
    );
}
#endif

#include <pace/websocket/tunneled.hpp>

// The HTTP exchange is the opening handshake of a tunneled WebSocket, so it has no HTTP/1 handshake members.
template <class Stream>
concept http1_handshake = requires(Stream& stream) {
    stream.handshake("localhost");
    stream.accept();
};
static_assert(!http1_handshake<pace::websocket::tunneled_stream>);
static_assert(http1_handshake<pace::websocket::stream>);

TEST_CASE("WebSocket messages carry text as a string and binary as bytes")
{
    pace::websocket::message text{std::string("text")};
    pace::websocket::message binary{std::vector<std::byte>{std::byte{0}, std::byte{0xff}}};
    CHECK(text.type() == pace::websocket::message_type::text);
    CHECK(binary.type() == pace::websocket::message_type::binary);
    CHECK(std::get<std::vector<std::byte>>(binary.payload).size() == 2);
    const pace::websocket::protocol_error too_big(1009, "too big");
    CHECK(too_big.code() == std::errc::message_size);
    const pace::websocket::protocol_error invalid(1002, "invalid");
    CHECK(invalid.code() == std::errc::protocol_error);
}
