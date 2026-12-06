// How PACE TLS bounds what an unauthenticated or misbehaving peer can make it hold, compute or accept: hello size
// limits, ECH after HelloRetryRequest, discarded early data and message consistency.
#include <pace/tls/session.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/certificate_compression.hpp"
#include "tls/handshake_fields.hpp"
#include "tls/record.hpp"
#include "tls/resumption.hpp"

#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <thread>

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
using namespace pace::tls;
using wire::alert_description;

std::string fixture(const char* name)
{
    std::ifstream in(pace::test::certificates() / name, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

config client_config()
{
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("ca.pem")).front());
    config result;
    result.trust = std::move(trust);
    return result;
}

config server_config()
{
    auto key = fixture("localhost-key.pem");
    config result;
    result.identity = std::make_shared<credentials>(
        certificates_from_pem(fixture("localhost.pem")),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
    return result;
}

// The alert a call fails with, or nothing when it succeeds.
template <class Call>
std::optional<alert_description> alert_of(Call call)
{
    try
    {
        call();
    }
    catch (const wire::protocol_error& error)
    {
        return error.description;
    }
    return std::nullopt;
}

// A ClientHello's parts, with its cipher suites and extensions in order.
struct parsed_hello
{
    buffer random;     // legacy_version and random.
    buffer session_id; // With its length.
    std::vector<std::uint16_t> suites;
    buffer compression; // With its length.
    std::vector<std::pair<std::uint16_t, buffer>> extensions;

    explicit parsed_hello(bytes message)
    {
        wire::reader frame(message);
        REQUIRE(frame.integer(1) == 1);
        wire::reader body(frame.vector(3));
        frame.end();
        random = wire::copy(body.take(2 + 32));
        wire::vector(session_id, 1, body.vector(1));
        wire::reader list(body.vector(2));
        while (!list.empty())
        {
            suites.push_back(static_cast<std::uint16_t>(list.integer(2)));
        }
        wire::vector(compression, 1, body.vector(1));
        wire::reader entries(body.vector(2));
        body.end();
        while (!entries.empty())
        {
            const auto type = static_cast<std::uint16_t>(entries.integer(2));
            extensions.emplace_back(type, wire::copy(entries.vector(2)));
        }
    }

    buffer* find(std::uint16_t type)
    {
        for (auto& [id, value] : extensions)
        {
            if (id == type)
            {
                return &value;
            }
        }
        return nullptr;
    }

    // Inserts before pre_shared_key, which must stay last.
    void insert(std::uint16_t type, buffer value)
    {
        auto at = extensions.end();
        if (!extensions.empty() && extensions.back().first == 41)
        {
            --at;
        }
        extensions.emplace(at, type, std::move(value));
    }

    [[nodiscard]] buffer message() const
    {
        buffer body = random;
        wire::append(body, session_id);
        buffer list;
        for (auto suite : suites)
        {
            wire::integer(list, 2, suite);
        }
        wire::vector(body, 2, list);
        wire::append(body, compression);
        list.clear();
        for (const auto& [type, value] : extensions)
        {
            wire::extension(list, type, value);
        }
        wire::vector(body, 2, list);
        return wire::framed(1, body);
    }
};

// Plaintext handshake records carrying `message`.
buffer plaintext_records(bytes message)
{
    buffer result;
    while (!message.empty())
    {
        const auto piece = message.first(std::min<std::size_t>(message.size(), 16384));
        wire::append(result, pace::test::bytes_of(22, 3, 1));
        wire::vector(result, 2, piece);
        message = message.subspan(piece.size());
    }
    return result;
}

// `hello` grown to exactly `size` bytes with unknown cipher suites and extensions, which a server ignores.
buffer padded_hello(bytes hello, std::size_t size)
{
    parsed_hello parsed(hello);
    auto need = size - hello.size();
    REQUIRE(need >= 8);
    const auto suites = std::min<std::size_t>((need - 8) / 2, 32767 - parsed.suites.size());
    parsed.suites.insert(parsed.suites.end(), suites, std::uint16_t{0xfefe});
    need -= 2 * suites;
    for (std::uint16_t type = 0x7a00; need > 0; ++type)
    {
        const auto take = need <= 60004 ? need : (need - 60004 >= 4 ? 60004 : need - 4);
        parsed.insert(type, buffer(take - 4));
        need -= take;
    }
    auto result = parsed.message();
    REQUIRE(result.size() == size);
    return result;
}
} // namespace

TEST_CASE("TLS caps a ClientHello and a ServerHello at 128 KiB on the session and engine paths")
{
    // A session rejects an oversized hello as soon as its header arrives, before buffering the body.
    auto header = pace::test::bytes_of(22, 3, 1, 0, 8, 1, 2, 0, 1);
    header.resize(5 + 8);
    auto server = session::server(server_config());
    CHECK(alert_of([&] { (void)server.receive(header); }).has_value());
    auto client = session::client(client_config(), "localhost");
    (void)client.start();
    header[2] = std::byte{3}; // A client takes only TLS 1.2 record versions from the server.
    header[5] = std::byte{2};
    CHECK(alert_of([&] { (void)client.receive(header); }).has_value());

    // A well-formed ClientHello just over the cap fails on both paths; one at the cap is still served.
    auto small = client_config();
    small.groups = {named_group::x25519}; // Room for padding: a hello's suites and extensions take 64 KiB each.
    auto engine_client = handshake13::client(small, "localhost");
    const auto hello = engine_client.start().data;
    for (const std::size_t size : {std::size_t{128} * 1024 + 1, std::size_t{128} * 1024})
    {
        CAPTURE(size);
        const auto large = padded_hello(hello, size);
        auto engine = handshake13::server(server_config());
        auto tcp = session::server(server_config());
        if (size > std::size_t{128} * 1024)
        {
            CHECK(alert_of([&] { (void)engine.receive(encryption_level::initial, large); }).has_value());
            CHECK(alert_of([&] { (void)tcp.receive(plaintext_records(large)); }).has_value());
        }
        else
        {
            CHECK_FALSE(engine.receive(encryption_level::initial, large).empty());
            CHECK_FALSE(tcp.receive(plaintext_records(large)).outbound.empty());
        }
    }
}

TEST_CASE("a TLS server decrypts an ECH ClientHello once and still opens the second one after HRR")
{
    std::array<std::byte, 32> secret{};
    random_bytes(secret);
    const ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, secret)};
    auto cc = client_config();
    cc.ech_configs = ech_config_list(keys);
    for (bool retry : {false, true})
    {
        CAPTURE(retry);
        auto sc = server_config();
        sc.decryption_keys = keys;
        if (retry)
        {
            sc.groups = {named_group::p256}; // The client's first key shares are X25519 and the hybrid group.
        }
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        CHECK(client.connected());
        CHECK(server.connected());
        CHECK(client.ech_accepted());
    }
}

TEST_CASE("a server that rejected ECH accepts a re-encrypted ECH payload in the second ClientHello")
{
    // RFC 9849: the client encrypts the second ClientHelloOuter's payload afresh with an empty enc (section
    // 6.1.5), and a server that rejected ECH does not decrypt it (section 7.1.1).
    std::array<std::byte, 32> secret{};
    random_bytes(secret);
    auto cc = client_config();
    cc.ech_configs = ech_config_list({std::make_shared<ech_key>(1, "localhost", 64, secret)});
    random_bytes(secret);
    const ech_keys current{std::make_shared<ech_key>(2, "localhost", 64, secret)};
    auto attempt = [&](const ech_keys& keys, const std::function<void(parsed_hello&)>& edit)
    {
        auto sc = server_config();
        sc.decryption_keys = keys;
        sc.groups = {named_group::p256}; // The client's first key shares are X25519 and the hybrid group.
        auto client = handshake13::client(cc, "private.example");
        auto server = handshake13::server(sc);
        const auto first = client.start();
        const auto retry = server.receive(first.level, first.data);
        REQUIRE(retry.size() == 1);
        const auto second = client.receive(retry[0].level, retry[0].data);
        REQUIRE(second.size() == 1);
        parsed_hello hello(second[0].data);
        edit(hello);
        return alert_of(
            [&]
            {
                const auto reply = server.receive(second[0].level, hello.message());
                REQUIRE_FALSE(reply.empty());
                CHECK(reply.front().data.front() == std::byte{2});
            }
        );
    };
    auto reencrypt = [](parsed_hello& hello)
    {
        auto* ech = hello.find(0xfe0d);
        REQUIRE(ech != nullptr);
        wire::reader in(*ech);
        buffer value = wire::copy(in.take(1 + 2 + 2 + 1));
        (void)in.vector(2);
        auto payload = wire::copy(in.vector(2));
        in.end();
        random_bytes(payload);
        wire::vector(value, 2, buffer{});
        wire::vector(value, 2, payload);
        *ech = std::move(value);
    };
    // A stale configuration, or a server without ECH keys.
    for (const auto& keys : {current, ech_keys{}})
    {
        CAPTURE(keys.size());
        CHECK_FALSE(attempt(keys, [](parsed_hello&) {}).has_value());
        CHECK_FALSE(attempt(keys, reencrypt).has_value());
        // Everything else still has to match: the ECH type, its presence and the other extensions.
        CHECK(attempt(keys, [](parsed_hello& hello) { hello.find(0xfe0d)->assign(1, std::byte{1}); }).has_value());
        CHECK(
            attempt(
                keys,
                [](parsed_hello& hello) { std::erase_if(hello.extensions, [](auto& e) { return e.first == 0xfe0d; }); }
            )
            == alert_description::illegal_parameter
        );
        CHECK(
            attempt(keys, [](parsed_hello& hello) { hello.insert(0x7a00, buffer{}); })
            == alert_description::illegal_parameter
        );
    }
}

TEST_CASE("TLS record batches append in reserved storage and authenticate each record separately")
{
    const buffer secret(32, std::byte{7});
    auto writer = record_protection::tls13(cipher::aes_128_gcm, direction::encrypt, secret);
    auto reader = record_protection::tls13(cipher::aes_128_gcm, direction::decrypt, secret);
    buffer wire_bytes, plaintext;
    wire_bytes.reserve(128);
    plaintext.reserve(128);
    const auto* storage = wire_bytes.data();
    writer.append_sealed(wire_bytes, content_type::application, wire::text("one"), 4);
    const auto split = wire_bytes.size();
    writer.append_sealed(wire_bytes, content_type::application, {}, 7);
    CHECK(wire_bytes.data() == storage);
    REQUIRE(reader.append_opened(bytes(wire_bytes).first(split), plaintext) == content_type::application);
    REQUIRE(reader.append_opened(bytes(wire_bytes).subspan(split), plaintext) == content_type::application);
    CHECK(wire::chars(plaintext) == "one");
    auto damaged = writer.seal(content_type::application, wire::text("two"));
    damaged.back() ^= std::byte{1};
    CHECK_THROWS_AS(reader.append_opened(damaged, plaintext), wire::protocol_error);
    CHECK(wire::chars(plaintext) == "one");
}

TEST_CASE("TLS authenticates and trims padded records in their input storage")
{
    const buffer secret(32, std::byte{7});
    auto writer = record_protection::tls13(cipher::aes_128_gcm, direction::encrypt, secret);
    auto reader = record_protection::tls13(cipher::aes_128_gcm, direction::decrypt, secret);
    auto record = writer.seal(content_type::handshake, wire::text("message"), 17);
    const auto opened = reader.open_in_place(record);
    CHECK(opened.type == content_type::handshake);
    CHECK(opened.payload.data() == record.data() + 5);
    CHECK(wire::chars(opened.payload) == "message");
    record = writer.seal(content_type::application, {}, 4);
    CHECK(reader.open_in_place(record).payload.empty());
    record = writer.seal(content_type::application, wire::text("next"));
    record.back() ^= std::byte{1};
    CHECK_THROWS_AS(reader.open_in_place(record), wire::protocol_error);
    CHECK_THROWS_AS(reader.open_in_place(record), std::logic_error);
}

TEST_CASE("a record epoch tests whether a record authenticates without consuming its sequence number")
{
    const buffer secret(32, std::byte{7});
    auto writer = record_protection::tls13(cipher::aes_128_gcm, direction::encrypt, secret);
    auto reader = record_protection::tls13(cipher::aes_128_gcm, direction::decrypt, secret);
    const auto first = writer.seal(content_type::application, pace::test::bytes_of(1));
    const auto second = writer.seal(content_type::application, pace::test::bytes_of(2));
    auto forged = first;
    forged.back() ^= std::byte{1};
    // Failures leave the epoch usable, and a success does not advance it.
    CHECK_FALSE(reader.authenticates(forged));
    CHECK_FALSE(reader.authenticates(second));
    CHECK(reader.authenticates(first));
    CHECK(reader.open(first).payload == pace::test::bytes_of(1));
    CHECK_FALSE(reader.authenticates(first));
    CHECK(reader.open(second).payload == pace::test::bytes_of(2));
}

TEST_CASE("a server skips thousands of small rejected early records and completes the handshake")
{
    auto cc = client_config();
    auto sc = server_config();
    cc.alpn = sc.alpn = {"http/1.1"};
    sc.tickets = std::make_shared<ticket_keys>();
    sc.max_early_data = cc.max_early_data = 16384;
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            auto reply = server.receive(flight);
            flight = client.receive(reply.outbound).outbound;
        }
        REQUIRE(cc.resume);
    }
    sc.max_early_data = 0; // The server now rejects early data and skips it by trial decryption.
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    auto flight = client.start();
    // One-byte records: 23 bytes each, within the 256 KiB the server skips.
    for (int i = 0; i < 11000; ++i)
    {
        wire::append(flight, client.write_early(pace::test::bytes_of(i)));
    }
    auto reply = server.receive(flight);
    CHECK(reply.early_data.empty());
    auto finished = client.receive(reply.outbound);
    REQUIRE(client.connected());
    CHECK_FALSE(client.early_data_accepted());
    (void)server.receive(finished.outbound);
    CHECK(server.connected());
    CHECK(server.resumed());
    CHECK(server.receive(client.write(pace::test::bytes_of(9))).application == pace::test::bytes_of(9));
}

#ifdef PACE_TLS_BROTLI
TEST_CASE("Brotli certificate decompression allocates within a budget set by the declared size")
{
    const auto der = certificates_from_pem(fixture("localhost-chain.pem"));
    auto decode = [](bytes compressed, std::size_t size)
    {
        buffer message;
        wire::integer(message, 2, wire::brotli_certificate);
        wire::integer(message, 3, size);
        wire::vector(message, 3, compressed);
        wire::reader in(message);
        return wire::decompress_certificate(in, std::array<std::uint16_t, 1>{wire::brotli_certificate});
    };
    // Certificate-like bodies at PACE's encoder settings and at the largest window and quality.
    for (const std::size_t size : {std::size_t{100}, std::size_t{4000}, std::size_t{70000}, wire::handshake_size_limit})
    {
        buffer body;
        while (body.size() < size)
        {
            wire::append(body, der[body.size() / 1000 % der.size()]);
            buffer noise(64);
            random_bytes(noise);
            wire::append(body, noise);
        }
        body.resize(size);
        for (const auto& [quality, window] :
             {std::pair{5, BROTLI_DEFAULT_WINDOW}, std::pair{11, BROTLI_MAX_WINDOW_BITS}})
        {
            CAPTURE(size);
            CAPTURE(quality);
            buffer compressed(BrotliEncoderMaxCompressedSize(size));
            auto compressed_size = compressed.size();
            REQUIRE(BrotliEncoderCompress(
                quality,
                window,
                BROTLI_MODE_GENERIC,
                size,
                reinterpret_cast<const std::uint8_t*>(body.data()),
                &compressed_size,
                reinterpret_cast<std::uint8_t*>(compressed.data())
            ));
            compressed.resize(compressed_size);
            CHECK(decode(compressed, size) == body);
            wire::brotli_budget budget(size);
            buffer output(size);
            CHECK(wire::brotli_decompress(compressed, output, budget));
            CHECK(budget.peak() <= budget.limit());
        }
    }
    // A 24-bit window and an uncompressed meta-block declaring 16 MiB: with a budget for that size, the decoder
    // allocates a 16 MiB ring buffer for this 104-byte stream before failing.
    auto stream = pace::test::bytes_of(0xcf, 0xff, 0xff, 0xff);
    stream.resize(stream.size() + 100, std::byte{'x'});
    buffer output(100);
    wire::brotli_budget unbounded(std::size_t{16} << 20);
    CHECK_FALSE(wire::brotli_decompress(stream, output, unbounded));
    CHECK(unbounded.peak() >= std::size_t{16} << 20);
    wire::brotli_budget budget(100);
    CHECK_FALSE(wire::brotli_decompress(stream, output, budget));
    CHECK(budget.peak() < std::size_t{1} << 20);
    CHECK(budget.limit() < std::size_t{4} << 20);
    CHECK(alert_of([&] { (void)decode(stream, 100); }) == alert_description::bad_certificate);
}
#endif

TEST_CASE("TLS bounds ignored ChangeCipherSpec records, empty records and KeyUpdates in a row")
{
    const auto ccs = pace::test::bytes_of(20, 3, 3, 0, 1, 1);
    auto repeated = [](bytes record, std::size_t count)
    {
        buffer result;
        for (std::size_t i = 0; i < count; ++i)
        {
            wire::append(result, record);
        }
        return result;
    };
    // Compatibility ChangeCipherSpec records after the ClientHello (RFC 8446 section 5).
    for (const std::size_t count : {std::size_t{32}, std::size_t{33}})
    {
        auto client = session::client(client_config(), "localhost");
        auto server = session::server(server_config());
        (void)server.receive(client.start());
        const auto alert = alert_of([&] { (void)server.receive(repeated(ccs, count)); });
        CHECK(alert == (count > 32 ? std::optional{alert_description::unexpected_message} : std::nullopt));
    }

    // Connected sessions, with the client's application traffic secret from its key log.
    auto cc = client_config();
    auto sc = server_config();
    cc.tls13_ciphers = sc.tls13_ciphers = {cipher::aes_128_gcm};
    buffer client_secret;
    cc.key_log = [&](std::string_view line)
    {
        constexpr std::string_view label = "CLIENT_TRAFFIC_SECRET_0 ";
        if (line.starts_with(label))
        {
            client_secret = pace::test::hex(line.substr(line.rfind(' ') + 1));
        }
    };
    auto connected = [&]
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        REQUIRE(server.connected());
        return std::pair{std::move(client), std::move(server)};
    };
    {
        auto [client, server] = connected();
        auto writer = record_protection::tls13(cipher::aes_128_gcm, direction::encrypt, client_secret);
        // Empty application records may be sent (RFC 8446 section 5.1), 32 in a row; data resets the count.
        for (int i = 0; i < 32; ++i)
        {
            CHECK(server.receive(writer.seal(content_type::application, {})).application.empty());
        }
        CHECK(server.receive(writer.seal(content_type::application, pace::test::bytes_of(1))).application.size() == 1);
        for (int i = 0; i < 32; ++i)
        {
            (void)server.receive(writer.seal(content_type::application, {}));
        }
        CHECK(
            alert_of([&] { (void)server.receive(writer.seal(content_type::application, {})); })
            == alert_description::unexpected_message
        );
    }
    {
        auto [client, server] = connected();
        // 32 unsolicited KeyUpdates in a row; application data resets the count, as does a requested update.
        for (int i = 0; i < 32; ++i)
        {
            (void)server.receive(client.key_update(false));
        }
        CHECK(server.receive(client.write(pace::test::bytes_of(1))).application.size() == 1);
        for (int i = 0; i < 32; ++i)
        {
            (void)server.receive(client.key_update(false));
        }
        (void)client.receive(server.key_update(true));
        auto answer = client.key_update(false); // Only the answer to the server's request.
        for (int i = 0; i < 31; ++i)
        {
            wire::append(answer, client.key_update(false));
        }
        (void)server.receive(answer);
        CHECK(
            alert_of([&] { (void)server.receive(client.key_update(false)); }) == alert_description::unexpected_message
        );
    }
}

namespace
{
// A TLS 1.3 AES-128-GCM record with the outer type `outer` and the TLSInnerPlaintext `inner`, at sequence `sequence`
// of the epoch for `secret`.
buffer raw_record(bytes secret, std::uint64_t sequence, bytes inner, std::uint8_t outer = 23)
{
    const auto key = expand_label(hash::sha256, secret, "key", {}, 16);
    const auto iv = expand_label(hash::sha256, secret, "iv", {}, 12);
    std::array<std::byte, 12> nonce{};
    std::ranges::copy(iv, nonce.begin());
    for (std::size_t i = 0; i < 8; ++i)
    {
        nonce[11 - i] ^= static_cast<std::byte>(sequence >> (8 * i));
    }
    auto record = pace::test::bytes_of(outer, 3, 3);
    wire::integer(record, 2, inner.size() + 16);
    const auto header = record;
    wire::append(record, inner);
    record.resize(record.size() + 16);
    aead(cipher::aes_128_gcm, direction::encrypt, key).seal(nonce, header, std::span(record).subspan(5));
    return record;
}

// A connected pair over AES-128-GCM, and the client's application traffic secret from its key log.
struct connected_pair
{
    buffer client_secret;
    session client, server;

    explicit connected_pair(config cc = client_config(), config sc = server_config())
        : client(start(cc, sc))
        , server(session::server(sc))
    {
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        REQUIRE(server.connected());
    }

private:
    session start(config& cc, config& sc)
    {
        cc.tls13_ciphers = sc.tls13_ciphers = {cipher::aes_128_gcm};
        cc.key_log = [this](std::string_view line)
        {
            if (line.starts_with("CLIENT_TRAFFIC_SECRET_0 "))
            {
                client_secret = pace::test::hex(line.substr(line.rfind(' ') + 1));
            }
        };
        return session::client(cc, "localhost");
    }
};
} // namespace

TEST_CASE("TLS answers malformed protected records, hellos and certificates with the RFC 8446 alerts")
{
    // RFC 8446 sections 5.1, 5.2 and 5.4: an authenticated record without a non-zero octet, with an unknown inner
    // type or an empty handshake, and a protected record with another outer type, are unexpected_message.
    for (const auto& [inner, outer] : {
             std::pair{pace::test::bytes_of(0, 0, 0), 23},
             std::pair{pace::test::bytes_of(1, 99), 23},
             std::pair{pace::test::bytes_of(22), 23},
             std::pair{pace::test::bytes_of(1, 23), 22},
         })
    {
        CAPTURE(outer);
        connected_pair pair;
        const auto record = raw_record(pair.client_secret, 0, inner, static_cast<std::uint8_t>(outer));
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::unexpected_message);
    }
    {
        connected_pair pair;
        auto record = raw_record(pair.client_secret, 0, pace::test::bytes_of(1, 23));
        record.back() ^= std::byte{1};
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::bad_record_mac);
    }

    // A TLS 1.3 ServerHello without key_share is missing_extension, not a failed key agreement.
    {
        auto client = handshake13::client(client_config(), "localhost");
        auto server = handshake13::server(server_config());
        const auto hello = client.start();
        auto flight = server.receive(hello.level, hello.data);
        wire::reader frame(flight[0].data);
        REQUIRE(frame.integer(1) == 2);
        wire::reader body(frame.vector(3));
        buffer edited = wire::copy(body.take(2 + 32));
        wire::vector(edited, 1, body.vector(1));
        wire::append(edited, body.take(3));
        wire::reader extensions(body.vector(2));
        buffer list;
        while (!extensions.empty())
        {
            const auto type = static_cast<std::uint16_t>(extensions.integer(2));
            const auto value = extensions.vector(2);
            if (type != 51)
            {
                wire::extension(list, type, value);
            }
        }
        wire::vector(edited, 2, list);
        CHECK(
            alert_of([&] { (void)client.receive(encryption_level::initial, wire::framed(2, edited)); })
            == alert_description::missing_extension
        );
    }

    // A client Certificate with a certificate_request_context the server did not send is illegal_parameter.
    {
        auto sc = server_config();
        sc.client_auth = client_authentication::request;
        sc.trust = client_config().trust;
        auto client = handshake13::client(client_config(), "localhost");
        auto server = handshake13::server(sc);
        const auto hello = client.start();
        std::vector<handshake_message> answer;
        for (const auto& message : server.receive(hello.level, hello.data))
        {
            for (auto& reply : client.receive(message.level, message.data))
            {
                answer.push_back(std::move(reply));
            }
        }
        REQUIRE_FALSE(answer.empty());
        REQUIRE(answer.front().data.front() == std::byte{11});
        wire::reader frame(answer.front().data);
        (void)frame.integer(1);
        wire::reader body(frame.vector(3));
        REQUIRE(body.vector(1).empty());
        buffer edited;
        wire::vector(edited, 1, pace::test::bytes_of(7));
        wire::append(edited, body.take(body.remaining()));
        CHECK(
            alert_of([&] { (void)server.receive(encryption_level::handshake, wire::framed(11, edited)); })
            == alert_description::illegal_parameter
        );
    }

    // Early data beyond the accepted limit is unexpected_message (RFC 8446 section 4.2.10).
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.alpn = sc.alpn = {"http/1.1"};
        sc.tickets = std::make_shared<ticket_keys>();
        sc.max_early_data = cc.max_early_data = 1024;
        cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
        {
            connected_pair seed(cc, sc);
            (void)seed.client.receive(seed.server.write(pace::test::bytes_of(1)));
        }
        REQUIRE(cc.resume);
        sc.max_early_data = 16; // The server now accepts 16 bytes; the ticket still allows 1024.
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = client.start();
        wire::append(flight, client.write_early(buffer(100)));
        CHECK(alert_of([&] { (void)server.receive(flight); }) == alert_description::unexpected_message);
    }
}

TEST_CASE("a server requires psk_key_exchange_modes with a PSK and the first hello's PSKs after HRR")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    {
        connected_pair seed(cc, sc);
        (void)seed.client.receive(seed.server.write(pace::test::bytes_of(1)));
    }
    REQUIRE(cc.resume);

    // RFC 8446 section 4.2.9: pre_shared_key without psk_key_exchange_modes aborts the handshake.
    {
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        parsed_hello hello(client.start().data);
        REQUIRE(hello.find(41) != nullptr);
        std::erase_if(hello.extensions, [](const auto& entry) { return entry.first == 45; });
        CHECK(
            alert_of([&] { (void)server.receive(encryption_level::initial, hello.message()); })
            == alert_description::missing_extension
        );
    }

    // RFC 8446 section 4.1.2: the second ClientHello may drop PSKs, but not offer different ones.
    auto retry = [&](const std::function<void(parsed_hello&)>& edit)
    {
        auto retried = sc;
        retried.groups = {named_group::p256}; // The client's first key shares are X25519 and the hybrid group.
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(retried);
        const auto first = client.start();
        const auto hrr = server.receive(first.level, first.data);
        REQUIRE(hrr.size() == 1);
        const auto second = client.receive(hrr[0].level, hrr[0].data);
        REQUIRE(second.size() == 1);
        parsed_hello hello(second[0].data);
        REQUIRE(hello.find(41) != nullptr);
        edit(hello);
        return alert_of([&] { (void)server.receive(second[0].level, hello.message()); });
    };
    CHECK_FALSE(retry([](parsed_hello&) {}).has_value());
    CHECK_FALSE(retry([](parsed_hello& hello) { hello.extensions.pop_back(); }).has_value());
    CHECK(
        retry(
            [](parsed_hello& hello)
            {
                // The first byte of the first identity, after the identities and identity lengths.
                (*hello.find(41))[4] ^= std::byte{1};
            }
        )
        == alert_description::illegal_parameter
    );
}

TEST_CASE("a TLS 1.3 server packs its encrypted handshake flight within the peer's record limit")
{
    for (std::uint16_t limit : {16385, 64})
    {
        auto cc = client_config();
        cc.version = protocol_version::tls13;
        cc.record_size_limit = limit;
        auto client = session::client(cc, "localhost");
        auto server = session::server(server_config());
        const auto flight = server.receive(client.start()).outbound;
        wire::reader records(flight);
        std::size_t encrypted = 0;
        while (!records.empty())
        {
            const auto type = records.integer(1);
            records.take(2);
            const auto payload = records.vector(2);
            if (type == 23)
            {
                CHECK(payload.size() <= limit + 16u);
                ++encrypted;
            }
        }
        CHECK((limit == 64 ? encrypted > 1 : encrypted == 1));
        (void)server.receive(client.receive(flight).outbound);
        CHECK(client.connected());
        CHECK(server.connected());
    }
}

TEST_CASE("ticket decryption recovers after a bad tag on either retained generation")
{
    using access = pace::tls::detail::ticket_keys_access;
    ticket_keys keys;
    const auto contents = pace::test::bytes_of(1, 2, 3);
    const auto first = access::seal(keys, contents);
    keys.rotate();
    const auto second = access::seal(keys, contents);
    for (const auto& ticket : {first, second})
    {
        auto corrupted = ticket;
        corrupted.back() ^= std::byte{1};
        CHECK_FALSE(access::open(keys, corrupted));
        CHECK(access::open(keys, ticket) == contents);
    }
    keys.rotate();
    CHECK_FALSE(access::open(keys, first));
    CHECK(access::open(keys, second) == contents);
}

TEST_CASE("the 0-RTT single-use set remembers a ticket only while its ClientHello can be replayed")
{
    using std::chrono::milliseconds;
    // A replay repeats the claimed age and fails the +-10 s age check once the real age passes claimed + 10 s.
    CHECK(early_data_replay_horizon(5000, 5000) == milliseconds(10000));
    CHECK(early_data_replay_horizon(5000, 15000) == milliseconds(20000));
    CHECK(early_data_replay_horizon(15000, 5001) == milliseconds(1));
    CHECK(early_data_replay_horizon(15000, 5000) == milliseconds(0));
    CHECK(early_data_replay_horizon(5000, 15001) == milliseconds(0));

    // A full set refuses early data, which is safe, and accepts it again once an entry passes its horizon.
    ticket_keys keys;
    const auto later = std::chrono::steady_clock::now() + std::chrono::hours(1);
    buffer id(8);
    std::uint32_t stored = 0;
    for (std::uint32_t i = 0; i < 65535; ++i)
    {
        wire::integer(id, 4, i);
        stored += pace::tls::detail::ticket_keys_access::use_once(keys, id, later) ? 1 : 0;
        id.resize(8);
    }
    REQUIRE(stored == 65535);
    const auto soon = std::chrono::steady_clock::now() + milliseconds(100);
    REQUIRE(pace::tls::detail::ticket_keys_access::use_once(keys, pace::test::bytes_of(9), soon));
    const auto fresh = pace::test::bytes_of(1, 2, 3);
    CHECK_FALSE(pace::tls::detail::ticket_keys_access::use_once(keys, fresh, later));
    std::this_thread::sleep_until(soon + milliseconds(10));
    CHECK(pace::tls::detail::ticket_keys_access::use_once(keys, fresh, later));
    CHECK_FALSE(pace::tls::detail::ticket_keys_access::use_once(keys, fresh, later));
}

#ifdef PACE_TLS_CERTIFICATE_CODECS
TEST_CASE("a server compresses each Certificate body once and reuses the result")
{
    auto handshake = [](const config& sc)
    {
        auto client = handshake13::client(client_config(), "localhost");
        auto server = handshake13::server(sc);
        const auto hello = client.start();
        const auto flight = server.receive(hello.level, hello.data);
        REQUIRE(flight.size() == 5);
        CHECK(flight[2].data.front() == std::byte{25});
        for (const auto& message : flight)
        {
            (void)client.receive(message.level, message.data);
        }
        CHECK(client.connected());
        return flight[2].data;
    };
    const auto sc = server_config();
    const auto first = handshake(sc);
    const auto count = wire::certificate_compression_count();
    for (int i = 0; i < 3; ++i)
    {
        CHECK(handshake(sc) == first);
    }
    CHECK(wire::certificate_compression_count() == count);
    // Another identity is another body.
    auto other = server_config();
    const auto pem = fixture("localhost-chain.pem");
    const auto key = fixture("localhost-key.pem");
    other.identity = std::make_shared<credentials>(certificates_from_pem(pem), wire::text(key));
    CHECK(handshake(other) != first);
    CHECK(wire::certificate_compression_count() <= count + 1);
}
#endif

TEST_CASE("request_ocsp is soft-fail: a server without a staple is accepted")
{
    for (const auto version : {protocol_version::tls13, protocol_version::tls12})
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.request_ocsp = true;
        cc.version = sc.version = version;
        connected_pair pair(cc, sc);
        CHECK(pair.client.connected());
        CHECK(pair.client.peer_verified());
    }
}
