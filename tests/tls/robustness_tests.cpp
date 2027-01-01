// How PACE TLS bounds what an unauthenticated or misbehaving peer can make it hold, compute or accept: hello size
// limits, ECH after HelloRetryRequest, discarded early data and message consistency.
#include <pace/tls/fingerprint.hpp>
#include <pace/tls/session.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/certificate_compression.hpp"
#include "tls/ech_client.hpp"
#include "tls/handshake12.hpp"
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
    catch (const alert_error& error)
    {
        return error.description();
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

TEST_CASE("TLS refuses any message but the peer's hello as soon as its type arrives, before buffering the body")
{
    // A Certificate header that claims almost 2 MiB, within the limit for authenticated peers, and a few body bytes.
    const auto certificate = pace::test::bytes_of(11, 0x1f, 0xff, 0xf0, 0, 0, 0, 0);
    const auto record = [](std::uint8_t minor, bytes fragment)
    {
        auto result = pace::test::bytes_of(22, 3, minor);
        wire::vector(result, 2, fragment);
        return result;
    };
    // The type byte alone is enough, before the length completes the header.
    for (const auto& fragment : {certificate, buffer(certificate.begin(), certificate.begin() + 1)})
    {
        CAPTURE(fragment.size());
        for (const auto version : {protocol_version::automatic, protocol_version::tls12, protocol_version::tls13})
        {
            CAPTURE(static_cast<int>(version));
            auto sc = server_config();
            sc.version = version;
            auto server = session::server(sc);
            CHECK(
                alert_of([&] { (void)server.receive(record(1, fragment)); }) == alert_description::unexpected_message
            );
            auto cc = client_config();
            cc.version = version;
            auto client = session::client(cc, "localhost");
            (void)client.start();
            CHECK(
                alert_of([&] { (void)client.receive(record(3, fragment)); }) == alert_description::unexpected_message
            );
        }
    }
    // After a HelloRetryRequest, each side again waits for a hello.
    auto sc = server_config();
    sc.groups = {named_group::p256};
    auto cc = client_config();
    cc.groups = {named_group::x25519, named_group::p256}; // A share for X25519 only.
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    const auto first = client.start();
    const auto retry = server.receive(first).outbound;
    REQUIRE(server.hello_retried());
    CHECK(alert_of([&] { (void)server.receive(record(3, certificate)); }) == alert_description::unexpected_message);
    REQUIRE_FALSE(client.receive(retry).outbound.empty());
    REQUIRE(client.hello_retried());
    CHECK(alert_of([&] { (void)client.receive(record(3, certificate)); }) == alert_description::unexpected_message);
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

TEST_CASE("TLS 1.3 consumes complete contiguous records in a reused output buffer")
{
    for (const auto algorithm : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
    {
        const buffer secret(algorithm == cipher::aes_256_gcm ? 48U : 32U, std::byte{7});
        auto writer = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto reference = record_protection::tls13(algorithm, direction::encrypt, secret);
        record_output storage(50000, std::byte{0xaa});
        storage.resize(3);
        const std::string body = std::string(8192, 'x') + std::string(8192, '\0') + std::string(16388, 'y');
        record_source source{wire::text(body)};
        auto expected = std::string_view(body);
        for (const auto size : {8191U, 8192U, 16384U, 5U})
        {
            const auto start = storage.size();
            writer.append_sealed(storage, content_type::application, source, size, 0);
            const auto record = reference.seal(content_type::application, wire::text(expected.substr(0, size)));
            CHECK(std::ranges::equal(bytes(storage).subspan(start), record));
            expected.remove_prefix(size);
            CHECK(wire::chars(source.head) == expected);
            CHECK(storage.front() == std::byte{0xaa});
        }
        CHECK(source.head.empty());
    }
}

TEST_CASE("TLS 1.3 seals unaligned HTTP frame boundaries from reusable fragments")
{
    const std::string file = std::string(8087, 'x') + std::string(8300, '\0');
    const std::string frame(9, 'h');
    for (const auto algorithm : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
    {
        const buffer secret(algorithm == cipher::aes_256_gcm ? 48U : 32U, std::byte{5});
        auto writer = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto reference = record_protection::tls13(algorithm, direction::encrypt, secret);
        record_output output;
        for (std::size_t prefix = 0; prefix < 32; ++prefix)
        {
            // The end of one file and the next DATA frame need not be
            // aligned. The remaining bytes must survive for the next record.
            const auto start = std::string_view(file).substr(0, prefix);
            const std::array<std::string_view, 4> parts{{{}, frame, {}, file}};
            record_source source{wire::text(start), parts};
            auto all = std::string(start);
            all.append(frame);
            all.append(file);
            for (const auto length : {8192U, 8193U})
            {
                output.clear();
                writer.append_sealed(output, content_type::application, source, length, 0);
                const auto plain = std::string_view(all).substr(length == 8192 ? 0 : 8192, length);
                const auto contiguous = reference.seal(content_type::application, wire::text(plain));
                CHECK(std::ranges::equal(output, contiguous));
            }
            CHECK(wire::chars(source.head) == std::string_view(file).substr(16385 - prefix - frame.size()));
            CHECK(source.tail.empty());
        }
    }
}

TEST_CASE("TLS 1.3 gathered and contiguous records agree across split and fallback boundaries")
{
    for (const auto algorithm : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
    {
        const buffer secret(algorithm == cipher::aes_256_gcm ? 48U : 32U, std::byte{7});
        auto writer = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto reference = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto reader = record_protection::tls13(algorithm, direction::decrypt, secret);
        auto gathered = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto padded = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto ordinary = record_protection::tls13(algorithm, direction::encrypt, secret);
        record_output reused(16500, std::byte{0xab});
        const std::string body = std::string(8000, 'a') + std::string(9000, '\0');
        for (const auto length : {8191U, 8192U, 16384U})
        {
            for (const auto fragments : {2U, 5U, 6U})
            {
                std::vector<std::string_view> tail(fragments - 2, "data");
                std::string expected("head");
                for (const auto piece : tail)
                {
                    expected += piece;
                }
                const auto consumed = length - expected.size();
                expected.append(body, 0, consumed);
                tail.emplace_back();
                tail.emplace_back(body);
                record_source source{wire::text("head"), tail};
                buffer output(7, std::byte{1});
                writer.append_sealed(output, content_type::application, source, length, 0);
                const auto record = bytes(output).subspan(7);
                const auto contiguous = reference.seal(content_type::application, wire::text(expected));
                CHECK(std::ranges::equal(record, contiguous));

                // Reuse the same storage across direct and in-place records.
                record_source split{wire::text("head"), tail};
                reused.resize(7);
                gathered.append_sealed(reused, content_type::application, split, length, 0);
                CHECK(std::ranges::equal(bytes(reused).subspan(7), contiguous));
                CHECK(reused.front() == std::byte{0xab});
                CHECK(wire::chars(split.head) == std::string_view(body).substr(consumed));
                CHECK(split.tail.empty());
                if (length < 16384)
                {
                    record_source with_padding{wire::text("head"), tail};
                    reused.resize(7);
                    padded.append_sealed(reused, content_type::application, with_padding, length, 17);
                    const auto other = ordinary.seal(content_type::application, wire::text(expected), 17);
                    CHECK(std::ranges::equal(bytes(reused).subspan(7), other));
                }

                const auto opened = reader.open(record);
                CHECK(wire::chars(opened.payload) == expected);
                CHECK(wire::chars(source.head) == std::string_view(body).substr(consumed));
                CHECK(source.tail.empty());
            }
        }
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

    // RFC 8446 section 4.1.2: the second ClientHello may drop only PSKs incompatible with the retry's cipher suite,
    // and may not offer different ones.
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
    CHECK(retry([](parsed_hello& hello) { hello.extensions.pop_back(); }) == alert_description::missing_extension);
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

TEST_CASE("a server that asks for client certificates must say how to verify them")
{
    // Without a policy a client falls back to the system roots. A server must not: they would admit any
    // certificate a public CA issued.
    const auto pin = spki_sha256(certificates_from_pem(fixture("client-ecdsa.pem")).front());
    const std::vector<std::function<void(config&)>> policies{
        [](config& c) { c.trust = std::make_shared<trust_store>(trust_roots::none); },
        [&](config& c) { c.spki_pin = pin; },
        [&](config& c) { c.certificate_pin = pin; },
        [](config& c) { c.verify_peer = [](const certificate_chain&) { return true; }; },
        [](config& c) { c.insecure_skip_verify = true; },
    };
    for (const auto version : {protocol_version::automatic, protocol_version::tls12, protocol_version::tls13})
    {
        for (const auto mode : {client_authentication::request, client_authentication::require})
        {
            CAPTURE(static_cast<int>(version));
            CAPTURE(static_cast<int>(mode));
            auto sc = server_config();
            sc.version = version;
            CHECK_NOTHROW((void)session::server(sc)); // No client authentication, no policy needed.
            sc.client_auth = mode;
            CHECK_THROWS_AS((void)session::server(sc), std::invalid_argument);
            if (version != protocol_version::tls12)
            {
                CHECK_THROWS_AS((void)handshake13::server(sc), std::invalid_argument);
                // QUIC servers too.
                CHECK_THROWS_AS((void)handshake13::server(sc, pace::test::bytes_of(1, 0)), std::invalid_argument);
            }
            else
            {
                CHECK_THROWS_AS(handshake12(sc, false, {}), std::invalid_argument);
            }
            // A virtual host is checked when the listener's session is created, not when a client names it.
            auto listener = server_config();
            listener.version = version;
            add_server_name(listener, "a.example", sc);
            CHECK_THROWS_AS((void)session::server(listener), std::invalid_argument);
            if (version != protocol_version::tls12)
            {
                CHECK_THROWS_AS((void)handshake13::server(listener), std::invalid_argument);
            }
            for (const auto& policy : policies)
            {
                auto valid = sc;
                policy(valid);
                CHECK_NOTHROW((void)session::server(valid));
                auto hosts = server_config();
                hosts.version = version;
                add_server_name(hosts, "a.example", valid);
                CHECK_NOTHROW((void)session::server(hosts));
            }
        }
    }
}

namespace
{
// Handshake messages, each with its header, from the plaintext handshake records at the front of `records`,
// and the records after them.
struct plaintext_flight
{
    std::vector<buffer> messages;
    buffer rest;

    explicit plaintext_flight(bytes records)
    {
        buffer stream;
        while (records.size() >= 5 && records[0] == std::byte{22})
        {
            const auto size = (pace::test::octet(records[3]) << 8) | pace::test::octet(records[4]);
            REQUIRE(records.size() >= 5 + size);
            wire::append(stream, records.subspan(5, size));
            records = records.subspan(5 + size);
        }
        rest = wire::copy(records);
        for (bytes left = stream; !left.empty();)
        {
            REQUIRE(left.size() >= 4);
            const auto size =
                4
                + ((pace::test::octet(left[1]) << 16) | (pace::test::octet(left[2]) << 8) | pace::test::octet(left[3]));
            REQUIRE(left.size() >= size);
            messages.push_back(wire::copy(left.first(size)));
            left = left.subspan(size);
        }
    }

    // The messages as TLS 1.2 plaintext records, without those of type `dropped`.
    [[nodiscard]] buffer records(int dropped = -1) const
    {
        buffer result;
        for (const auto& message : messages)
        {
            if (pace::test::octet(message[0]) != static_cast<unsigned>(dropped))
            {
                wire::append(result, pace::test::bytes_of(22, 3, 3));
                wire::vector(result, 2, message);
            }
        }
        return result;
    }

    [[nodiscard]] buffer* find(unsigned type)
    {
        for (auto& message : messages)
        {
            if (pace::test::octet(message[0]) == type)
            {
                return &message;
            }
        }
        return nullptr;
    }
};

// A TLS 1.2 client and server that completed the handshake, and write epochs for forged records in both
// directions, derived from the client's key log (RFC 5246 section 6.3).
struct connected_pair12
{
    session client, server;
    std::optional<record_protection> from_client, from_server;

    explicit connected_pair12(config cc = client_config(), config sc = server_config())
        : client(start(cc, sc))
        , server(session::server(sc))
    {
        const auto hello = client.start();
        const auto answer = server.receive(hello).outbound;
        // ServerHello: header, version, random, session ID, cipher suite.
        const plaintext_flight server_flight(answer);
        wire::reader in(server_flight.messages.at(0));
        (void)in.take(4 + 2);
        const auto server_random = wire::copy(in.take(32));
        (void)in.vector(1);
        const auto suite = in.integer(2);
        auto flight = client.receive(answer).outbound;
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        const bool chacha = suite == 0xcca8 || suite == 0xcca9;
        const bool aes256 = suite == 0xc02c || suite == 0xc030;
        const auto algorithm =
            chacha ? cipher::chacha20_poly1305 : (aes256 ? cipher::aes_256_gcm : cipher::aes_128_gcm);
        const std::size_t key = algorithm == cipher::aes_128_gcm ? 16 : 32;
        const std::size_t iv = chacha ? 12 : 4;
        auto seed = server_random;
        wire::append(seed, client_random_);
        const auto block =
            tls12_prf(aes256 ? hash::sha384 : hash::sha256, master_, "key expansion", seed, 2 * (key + iv));
        const bytes keys = block;
        from_client.emplace(
            record_protection::tls12(algorithm, direction::encrypt, keys.first(key), keys.subspan(2 * key, iv))
        );
        from_server.emplace(
            record_protection::tls12(algorithm, direction::encrypt, keys.subspan(key, key), keys.last(iv))
        );
        // Each side already sent its Finished at sequence number 0.
        (void)from_client->seal(content_type::handshake, pace::test::bytes_of(0));
        (void)from_server->seal(content_type::handshake, pace::test::bytes_of(0));
    }

private:
    buffer client_random_, master_;

    session start(config& cc, config& sc)
    {
        cc.version = sc.version = protocol_version::tls12;
        cc.key_log = [this](std::string_view line)
        {
            if (line.starts_with("CLIENT_RANDOM "))
            {
                const auto space = line.rfind(' ');
                client_random_ = pace::test::hex(line.substr(14, space - 14));
                master_ = pace::test::hex(line.substr(space + 1));
            }
        };
        return session::client(cc, "localhost");
    }
};
} // namespace

TEST_CASE("a TLS server buffers a large handshake message only for a client certificate it asked for")
{
    // Certificate headers that claim almost 2 MiB, or 200 KiB, followed by a few body bytes.
    const auto huge = pace::test::bytes_of(11, 0x1f, 0xff, 0xf0, 0, 0, 0, 0);
    const auto large = pace::test::bytes_of(11, 0x03, 0x20, 0x00, 0, 0, 0, 0);
    const auto plaintext = [](bytes fragment)
    {
        auto result = pace::test::bytes_of(22, 3, 3);
        wire::vector(result, 2, fragment);
        return result;
    };
    const auto encrypted = [](bytes secret, bytes fragment)
    {
        auto inner = wire::copy(fragment);
        inner.push_back(std::byte{22});
        return raw_record(secret, 0, inner);
    };
    const auto asking = [](config sc)
    {
        sc.client_auth = client_authentication::request;
        sc.trust = client_config().trust;
        return sc;
    };
    // TLS 1.2, after a valid ClientHello: the cap applies at the header, unless the server asked for a certificate.
    for (const auto version : {protocol_version::tls12, protocol_version::automatic})
    {
        CAPTURE(static_cast<int>(version));
        auto cc = client_config();
        cc.version = protocol_version::tls12;
        auto sc = server_config();
        sc.version = version;
        for (const bool asked : {false, true})
        {
            CAPTURE(asked);
            auto client = session::client(cc, "localhost");
            auto server = session::server(asked ? asking(sc) : sc);
            auto input = client.start();
            wire::append(input, plaintext(asked ? large : huge));
            const auto alert = alert_of([&] { (void)server.receive(input); });
            CHECK(alert == (asked ? std::nullopt : std::optional{alert_description::decode_error}));
        }
    }
    // TLS 1.3, under the client's handshake keys.
    for (const auto version : {protocol_version::tls13, protocol_version::automatic})
    {
        CAPTURE(static_cast<int>(version));
        for (const bool asked : {false, true})
        {
            CAPTURE(asked);
            auto cc = client_config();
            auto sc = server_config();
            sc.version = version;
            cc.tls13_ciphers = sc.tls13_ciphers = {cipher::aes_128_gcm};
            buffer secret;
            cc.key_log = [&](std::string_view line)
            {
                if (line.starts_with("CLIENT_HANDSHAKE_TRAFFIC_SECRET "))
                {
                    secret = pace::test::hex(line.substr(line.rfind(' ') + 1));
                }
            };
            auto client = session::client(cc, "localhost");
            auto server = session::server(asked ? asking(sc) : sc);
            (void)client.receive(server.receive(client.start()).outbound);
            REQUIRE_FALSE(secret.empty());
            const auto alert = alert_of([&] { (void)server.receive(encrypted(secret, asked ? large : huge)); });
            CHECK(alert == (asked ? std::nullopt : std::optional{alert_description::decode_error}));
        }
    }
    // After the handshake, without a post-handshake CertificateRequest.
    {
        connected_pair pair;
        CHECK(
            alert_of([&] { (void)pair.server.receive(encrypted(pair.client_secret, huge)); })
            == alert_description::decode_error
        );
        connected_pair12 pair12;
        CHECK(
            alert_of([&] { (void)pair12.server.receive(pair12.from_client->seal(content_type::handshake, huge)); })
            == alert_description::decode_error
        );
    }
}

TEST_CASE("a TLS 1.2 client accepts a server that acknowledged status_request and sends no CertificateStatus")
{
    // RFC 6066 section 8: the server "MAY" send CertificateStatus after it returned the extension.
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("ocsp-ca.pem")).front());
    const auto key = fixture("localhost-key.pem");
    const auto staple_file = fixture("ocsp-good.der");
    for (const bool request_ocsp : {true, false})
    {
        for (const bool omit : {false, true})
        {
            CAPTURE(request_ocsp);
            CAPTURE(omit);
            config cc;
            cc.trust = trust;
            cc.request_ocsp = request_ocsp;
            cc.version = protocol_version::tls12;
            config sc;
            sc.identity = std::make_shared<credentials>(
                certificates_from_pem(fixture("ocsp-localhost-chain.pem")),
                wire::text(key)
            );
            sc.ocsp_staple = wire::copy(wire::text(staple_file));
            sc.version = protocol_version::tls12;
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            plaintext_flight flight(server.receive(client.start()).outbound);
            // The server acknowledges and staples only when the client asked.
            REQUIRE((flight.find(22) != nullptr) == request_ocsp);
            if (!request_ocsp && omit)
            {
                continue;
            }
            // Without its CertificateStatus the flight still verifies: a missing staple is soft-fail.
            session_output reply;
            const auto alert = alert_of([&] { reply = client.receive(flight.records(omit ? 22 : -1)); });
            CHECK_FALSE(alert.has_value());
            CHECK_FALSE(reply.outbound.empty()); // ClientKeyExchange, ChangeCipherSpec and Finished.
        }
    }
    // The ServerKeyExchange is still required after the certificate, with or without a status.
    config cc;
    cc.trust = trust;
    cc.request_ocsp = true;
    cc.version = protocol_version::tls12;
    config sc;
    sc.identity =
        std::make_shared<credentials>(certificates_from_pem(fixture("ocsp-localhost-chain.pem")), wire::text(key));
    sc.ocsp_staple = wire::copy(wire::text(staple_file));
    sc.version = protocol_version::tls12;
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    plaintext_flight flight(server.receive(client.start()).outbound);
    std::erase_if(flight.messages, [](const buffer& m) { return m[0] == std::byte{22} || m[0] == std::byte{12}; });
    CHECK(alert_of([&] { (void)client.receive(flight.records()); }) == alert_description::unexpected_message);
}

TEST_CASE("TLS 1.2 ServerHellos carry the downgrade sentinel, and a client that allows TLS 1.3 rejects it")
{
    const auto sentinel = wire::text("DOWNGRD");
    auto server_random = [](plaintext_flight& flight) { return std::span(*flight.find(2)).subspan(4 + 2, 32); };
    // RFC 8446 section 4.1.3: a server that could negotiate TLS 1.3 marks the TLS 1.2 ServerHello it sends.
    for (const auto version : {protocol_version::automatic, protocol_version::tls12})
    {
        auto cc = client_config();
        cc.version = protocol_version::tls12;
        auto sc = server_config();
        sc.version = version;
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        plaintext_flight flight(server.receive(client.start()).outbound);
        const auto suffix = server_random(flight).last(8);
        const bool marked = std::ranges::equal(suffix.first(7), sentinel) && suffix.back() == std::byte{1};
        CHECK(marked == (version == protocol_version::automatic));
        // A client that offered only TLS 1.2 was not downgraded.
        CHECK_FALSE(alert_of([&] { (void)client.receive(flight.records()); }).has_value());
    }
    // An attacker removes supported_versions from the ClientHello of a client that allows TLS 1.3. The server
    // answers with TLS 1.2 and the sentinel, which the Finished messages would also protect.
    {
        auto client = session::client(client_config(), "localhost");
        auto server = session::server(server_config());
        plaintext_flight offer(client.start());
        parsed_hello hello(offer.messages.at(0));
        REQUIRE(std::erase_if(hello.extensions, [](const auto& e) { return e.first == 43; }) == 1);
        offer.messages[0] = hello.message();
        const auto answer = server.receive(offer.records()).outbound;
        CHECK(alert_of([&] { (void)client.receive(answer); }) == alert_description::illegal_parameter);
    }
    // Both sentinel values, from a server that itself only speaks TLS 1.2.
    for (const int last : {0, 1, 2})
    {
        CAPTURE(last);
        auto sc = server_config();
        sc.version = protocol_version::tls12;
        auto client = session::client(client_config(), "localhost");
        auto server = session::server(sc);
        plaintext_flight flight(server.receive(client.start()).outbound);
        auto suffix = server_random(flight).last(8);
        std::ranges::copy(sentinel, suffix.begin());
        suffix.back() = static_cast<std::byte>(last);
        const auto alert = alert_of([&] { (void)client.receive(flight.records()); });
        // With another last byte the random is no sentinel; the edit then fails the ServerKeyExchange signature.
        CHECK(alert == (last == 2 ? alert_description::decrypt_error : alert_description::illegal_parameter));
    }
}

TEST_CASE("a TLS 1.2 server rejects a client certificate without CertificateVerify, and an early ChangeCipherSpec")
{
    const auto ccs = pace::test::bytes_of(20, 3, 3, 0, 1, 1);
    auto cc = client_config();
    auto sc = server_config();
    cc.version = sc.version = protocol_version::tls12;
    const auto key = fixture("client-ecdsa-key.pem");
    const auto chain = certificates_from_pem(fixture("client-ecdsa.pem") + fixture("client-ca.pem"));
    cc.identity = std::make_shared<credentials>(chain, wire::text(key));
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(chain.back());
    sc.trust = std::move(trust);
    sc.client_auth = client_authentication::require;
    for (const bool drop_verify : {false, true})
    {
        CAPTURE(drop_verify);
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        const auto answer = server.receive(client.start()).outbound;
        plaintext_flight flight(client.receive(answer).outbound);
        // Certificate, ClientKeyExchange and CertificateVerify, then ChangeCipherSpec and Finished.
        REQUIRE(flight.messages.size() == 3);
        REQUIRE(flight.find(15) != nullptr);
        REQUIRE(std::ranges::equal(bytes(flight.rest).first(ccs.size()), ccs));
        if (!drop_verify)
        {
            (void)server.receive(flight.records());
            (void)server.receive(flight.rest);
            CHECK(server.connected());
            CHECK(server.peer_certificates() == chain);
            continue;
        }
        // The certificate is not proven: the server must not move on to the client's Finished.
        (void)server.receive(flight.records(15));
        CHECK(alert_of([&] { (void)server.receive(flight.rest); }) == alert_description::unexpected_message);
        CHECK_FALSE(server.connected());
    }
    // ChangeCipherSpec before the key exchange (CVE-2014-0224), on either side.
    {
        auto plain = server_config();
        plain.version = protocol_version::tls12;
        auto client = session::client(cc, "localhost");
        auto server = session::server(plain);
        const auto answer = server.receive(client.start()).outbound;
        CHECK(alert_of([&] { (void)server.receive(ccs); }) == alert_description::unexpected_message);
        plaintext_flight flight(answer);
        const auto hello = pace::test::octet(flight.messages.at(0)[0]);
        std::erase_if(flight.messages, [&](const buffer& m) { return pace::test::octet(m[0]) != hello; });
        (void)client.receive(flight.records());
        CHECK(alert_of([&] { (void)client.receive(ccs); }) == alert_description::unexpected_message);
    }
}

TEST_CASE("TLS rejects a HelloRequest or a ClientHello after the handshake")
{
    const auto hello_request = wire::framed(0, {});
    // TLS 1.2 renegotiation, which PACE does not implement in either role: no_renegotiation (RFC 5246 7.2.2).
    {
        auto offer = session::client(client_config(), "localhost");
        const auto client_hello = plaintext_flight(offer.start()).messages.at(0);
        connected_pair12 pair;
        const auto ping = pace::test::bytes_of(1, 2, 3);
        CHECK(pair.server.receive(pair.from_client->seal(content_type::application, ping)).application == ping);
        CHECK(
            alert_of([&] { (void)pair.server.receive(pair.from_client->seal(content_type::handshake, client_hello)); })
            == alert_description::no_renegotiation
        );
        CHECK(
            alert_of([&] { (void)pair.client.receive(pair.from_server->seal(content_type::handshake, hello_request)); })
            == alert_description::no_renegotiation
        );
    }
    // TLS 1.3 has neither message after the handshake (RFC 8446 section 4.6).
    {
        buffer server_secret;
        auto sc = server_config();
        sc.key_log = [&](std::string_view line)
        {
            if (line.starts_with("SERVER_TRAFFIC_SECRET_0 "))
            {
                server_secret = pace::test::hex(line.substr(line.rfind(' ') + 1));
            }
        };
        auto offer = session::client(client_config(), "localhost");
        auto client_hello = plaintext_flight(offer.start()).messages.at(0);
        connected_pair pair(client_config(), sc);
        REQUIRE_FALSE(server_secret.empty());
        client_hello.push_back(std::byte{22});
        auto request = hello_request;
        request.push_back(std::byte{22});
        CHECK(
            alert_of([&] { (void)pair.server.receive(raw_record(pair.client_secret, 0, client_hello)); })
            == alert_description::unexpected_message
        );
        CHECK(
            alert_of([&] { (void)pair.client.receive(raw_record(server_secret, 0, request)); })
            == alert_description::unexpected_message
        );
    }
}

TEST_CASE("accept_early_data gets the ticket's digest and the wall-clock end of its replay window")
{
    using std::chrono::system_clock;
    auto cc = client_config();
    auto sc = server_config();
    cc.alpn = sc.alpn = {"http/1.1"};
    sc.tickets = std::make_shared<ticket_keys>(std::chrono::hours(1));
    sc.max_early_data = cc.max_early_data = 1024;
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    std::vector<std::pair<buffer, system_clock::time_point>> calls;
    bool accept = false;
    sc.accept_early_data = [&](bytes id, system_clock::time_point until)
    {
        calls.emplace_back(wire::copy(id), until);
        return accept;
    };
    const auto early = pace::test::bytes_of(1, 2, 3);
    buffer flight;
    for (const bool accepted : {false, true})
    {
        CAPTURE(accepted);
        cc.resume.reset();
        {
            connected_pair seed(cc, sc);
            (void)seed.client.receive(seed.server.write(pace::test::bytes_of(1)));
        }
        REQUIRE(cc.resume);
        accept = accepted;
        auto client = session::client(cc, "localhost");
        flight = client.start();
        // The first identity of the ClientHello's pre_shared_key extension is the ticket.
        parsed_hello hello(plaintext_flight(flight).messages.at(0));
        REQUIRE(hello.find(41) != nullptr);
        wire::reader offer(*hello.find(41));
        wire::reader identities(offer.vector(2));
        const auto ticket = identities.vector(2);
        wire::append(flight, client.write_early(early));
        const auto before = system_clock::now();
        auto server = session::server(sc);
        const auto output = server.receive(flight);
        // A refusal costs only the early data: the handshake continues.
        CHECK_FALSE(output.outbound.empty());
        CHECK(server.early_data_accepted() == accepted);
        CHECK(output.early_data == (accepted ? early : buffer{}));
        REQUIRE(calls.size() == (accepted ? 2 : 1));
        CHECK(calls.back().first == digest(hash::sha256, ticket));
        // Not the ticket's expiry an hour from now: a replay fails the age check within 20 s (RFC 8446 section 8.3).
        CHECK(calls.back().second > before);
        CHECK(calls.back().second <= system_clock::now() + std::chrono::seconds(20));
    }
    CHECK(calls[0].first != calls[1].first);
    // The ring itself refuses a replay of the accepted ClientHello, without asking the hook again.
    auto replayed = session::server(sc);
    (void)replayed.receive(flight);
    CHECK_FALSE(replayed.early_data_accepted());
    CHECK(calls.size() == 2);
}

TEST_CASE("a ticket key seals far more than 2^24 tickets, so a busy ring's tickets open for their lifetime")
{
    using access = pace::tls::detail::ticket_keys_access;
    ticket_keys keys(std::chrono::hours(1));
    const auto contents = pace::test::bytes_of(1, 2, 3);
    const auto first = access::seal(keys, contents);
    // The first four bytes of a ticket name its key.
    auto same_key = [&](bytes ticket) { return std::ranges::equal(ticket.first(4), bytes(first).first(4)); };
    // Two rotations retire a key, so a key that 2^24 seals used up cost a busy server its tickets early.
    for (int i = 0; i < 4; ++i)
    {
        access::skip_seals(keys, std::uint64_t{1} << 24);
        CHECK(same_key(access::seal(keys, contents)));
    }
    CHECK(access::open(keys, first) == contents);
    // The count that does rotate keeps AES-GCM within its confidentiality bound for PACE's tickets.
    access::skip_seals(keys, (std::uint64_t{1} << 36) - (std::uint64_t{1} << 26) - 6);
    CHECK(same_key(access::seal(keys, contents)));
    CHECK_FALSE(same_key(access::seal(keys, contents)));
    CHECK(access::open(keys, first) == contents);
    keys.rotate();
    CHECK_FALSE(access::open(keys, first));
}

namespace
{
// A ClientHelloOuter for `keys.front()` whose ClientHelloInner carries `inner` and whose own extensions are `outer`
// followed by the ECH extension. `plain` supplies every other field of both hellos.
buffer sealed_hello(
    const ech_keys& keys,
    const parsed_hello& plain,
    std::vector<std::pair<std::uint16_t, buffer>> inner,
    std::vector<std::pair<std::uint16_t, buffer>> outer
)
{
    auto parameters = select_ech(ech_config_list(keys));
    REQUIRE(parameters);
    ech_client sealer(std::move(*parameters));
    auto inner_hello = plain;
    inner_hello.extensions = std::move(inner);
    auto layout = [&](bytes value, bytes)
    {
        auto outer_hello = plain;
        outer_hello.extensions = outer;
        outer_hello.extensions.emplace_back(0xfe0d, wire::copy(value));
        const auto message = outer_hello.message();
        return buffer(message.begin() + 4, message.end());
    };
    return wire::framed(1, sealer.seal(bytes(inner_hello.message()).subspan(4), 15, layout));
}
} // namespace

TEST_CASE("an ECH server rebuilds a ClientHelloInner that refers to the outer hello's extensions")
{
    // RFC 9849 section 5.1: ech_outer_extensions (0xfd00) stands for extensions copied from ClientHelloOuter, in
    // its order. PACE's own client never sends it, so the hellos are built here, for a known key.
    std::array<std::byte, 32> secret{};
    secret[0] = std::byte{1};
    const ech_keys keys{std::make_shared<ech_key>(7, "public.example", 0, secret)};
    auto cc = client_config();
    cc.groups = {named_group::x25519};
    auto source = handshake13::client(cc, "private.example");
    const parsed_hello plain(source.start().data);
    // The inner hello keeps its server name and replaces these four, wherever the first of them was.
    const std::array<std::uint16_t, 4> shared{10, 13, 43, 51};
    using extension_list = std::vector<std::pair<std::uint16_t, buffer>>;
    extension_list outer{{0, pace::test::bytes_of(0, 17, 0, 0, 14)}};
    wire::append(outer.back().second, wire::text("public.example"));
    extension_list inner;
    extension_list rebuilt;
    buffer references;
    for (const auto& [type, value] : plain.extensions)
    {
        if (type == 0xfe0d)
        {
            continue; // The GREASE ECH extension of a hello without ECH.
        }
        if (!wire::contains(shared, type))
        {
            inner.emplace_back(type, value);
            continue;
        }
        if (references.empty())
        {
            inner.emplace_back(0xfd00, buffer{});
        }
        wire::integer(references, 2, type);
        outer.emplace_back(type, value);
    }
    REQUIRE(references.size() == 2 * shared.size());
    inner.emplace_back(0xfe0d, pace::test::bytes_of(1));
    for (const auto& [type, value] : inner)
    {
        if (type == 0xfd00)
        {
            rebuilt.insert(rebuilt.end(), outer.begin() + 1, outer.end());
        }
        else
        {
            rebuilt.emplace_back(type, value);
        }
    }
    auto with_references = [&](bytes list)
    {
        auto result = inner;
        auto& value = std::ranges::find(result, 0xfd00, &std::pair<std::uint16_t, buffer>::first)->second;
        value.clear();
        wire::vector(value, 1, list);
        return result;
    };
    const auto hello = sealed_hello(keys, plain, with_references(references), outer);
    auto expected = plain;
    expected.extensions = rebuilt;
    {
        ech_frontend frontend(keys);
        const auto opened = frontend.open(hello);
        REQUIRE(opened);
        CHECK(*opened == expected.message());
    }
    // A server handshake continues with the rebuilt hello: it selects credentials for the inner name.
    {
        auto sc = server_config();
        sc.decryption_keys = keys;
        std::string selected;
        buffer seen;
        sc.select_identity = [&, identity = sc.identity](std::string_view name, bytes message)
        {
            selected = name;
            seen = wire::copy(message);
            return identity;
        };
        auto server = handshake13::server(sc);
        const auto flight = server.receive(encryption_level::initial, hello);
        REQUIRE_FALSE(flight.empty());
        CHECK(flight.front().data.front() == std::byte{2});
        CHECK_FALSE(server.hello_retried());
        CHECK(selected == "private.example");
        CHECK(seen == expected.message());
    }
    // What a reference list may not do. Each hello decrypts; the reconstruction rejects it.
    // RFC 9849 sections 5.1 and 7.1 make a bad reference list or inner hello illegal_parameter; a list that does
    // not parse is decode_error.
    auto rejected = [&](const extension_list& inner_list, const extension_list& outer_list)
    {
        ech_frontend frontend(keys);
        const auto sealed = sealed_hello(keys, plain, inner_list, outer_list);
        return alert_of([&] { (void)frontend.open(sealed); });
    };
    constexpr auto illegal = alert_description::illegal_parameter;
    CHECK_FALSE(rejected(with_references(references), outer).has_value());
    CHECK(rejected(with_references({}), outer) == alert_description::decode_error); // An empty list.
    buffer reversed;
    for (std::size_t i = references.size(); i > 0; i -= 2)
    {
        wire::append(reversed, bytes(references).subspan(i - 2, 2));
    }
    CHECK(rejected(with_references(reversed), outer) == illegal); // Not in the outer hello's order.
    auto twice = references;
    wire::append(twice, bytes(references).last(2));
    CHECK(rejected(with_references(twice), outer) == illegal);                            // The same extension twice.
    CHECK(rejected(with_references(pace::test::bytes_of(0xfe, 0x0d)), outer) == illegal); // The ECH extension.
    CHECK(rejected(with_references(pace::test::bytes_of(0xfd, 0x00)), outer) == illegal); // Itself.
    CHECK(rejected(with_references(pace::test::bytes_of(0x7a, 0x7a)), outer) == illegal); // Not in the outer hello.
    auto odd = references;
    odd.pop_back();
    CHECK(rejected(with_references(odd), outer) == alert_description::decode_error); // Half a reference.
    // An extension both present in the inner hello and copied from the outer one.
    auto duplicated = with_references(references);
    duplicated.insert(duplicated.begin(), outer.at(1));
    CHECK(rejected(duplicated, outer) == illegal);
    // An inner hello without the inner ECH extension.
    auto untagged = with_references(references);
    std::erase_if(untagged, [](const auto& entry) { return entry.first == 0xfe0d; });
    CHECK(rejected(untagged, outer) == illegal);
    // Without supported_versions the rebuilt hello does not offer TLS 1.3.
    auto old = outer;
    std::erase_if(old, [](const auto& e) { return e.first == 43; });
    buffer fewer;
    for (const auto& [type, value] : old)
    {
        if (type != 0)
        {
            wire::integer(fewer, 2, type);
        }
    }
    CHECK(rejected(with_references(fewer), old) == illegal);
}

namespace
{
// A ServerHello or HelloRetryRequest split into its fields, to forge variants of a real one.
struct parsed_server_hello
{
    buffer head; // legacy_version, random, session ID, cipher suite and compression method.
    std::vector<std::pair<std::uint16_t, buffer>> extensions;

    explicit parsed_server_hello(bytes message)
    {
        wire::reader frame(message);
        REQUIRE(frame.integer(1) == 2);
        wire::reader body(frame.vector(3));
        frame.end();
        const auto start = body.remaining();
        body.take(2 + 32);
        body.vector(1);
        body.take(3);
        head = wire::copy(message.subspan(4, start - body.remaining()));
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
        auto it = std::ranges::find(extensions, type, &std::pair<std::uint16_t, buffer>::first);
        return it == extensions.end() ? nullptr : &it->second;
    }

    [[nodiscard]] buffer message() const
    {
        buffer body = head;
        buffer list;
        for (const auto& [type, value] : extensions)
        {
            wire::extension(list, type, value);
        }
        wire::vector(body, 2, list);
        return wire::framed(2, body);
    }
};

// An EncryptedExtensions message with `edit` applied to its extension list.
buffer edited_extensions(bytes message, const std::function<void(std::vector<std::pair<std::uint16_t, buffer>>&)>& edit)
{
    wire::reader frame(message);
    REQUIRE(frame.integer(1) == 8);
    wire::reader body(frame.vector(3));
    wire::reader entries(body.vector(2));
    std::vector<std::pair<std::uint16_t, buffer>> list;
    while (!entries.empty())
    {
        const auto type = static_cast<std::uint16_t>(entries.integer(2));
        list.emplace_back(type, wire::copy(entries.vector(2)));
    }
    edit(list);
    buffer encoded;
    for (const auto& [type, value] : list)
    {
        wire::extension(encoded, type, value);
    }
    buffer rebuilt;
    wire::vector(rebuilt, 2, encoded);
    return wire::framed(8, rebuilt);
}

// The alert a client fails with when its server's first flight is edited by `edit`.
std::optional<alert_description> client_alert(
    config cc,
    config sc,
    const std::function<void(std::vector<handshake_message>&)>& edit
)
{
    auto client = handshake13::client(std::move(cc), "localhost");
    auto server = handshake13::server(std::move(sc));
    const auto hello = client.start();
    auto flight = server.receive(hello.level, hello.data);
    edit(flight);
    return alert_of(
        [&]
        {
            for (const auto& message : flight)
            {
                (void)client.receive(message.level, message.data);
            }
        }
    );
}
} // namespace

TEST_CASE("TLS 1.3 answers forged hellos, retries and key shares with the alerts RFC 8446 names")
{
    auto cc = client_config();
    cc.groups = {named_group::x25519};
    auto sc = server_config();
    // Section 4.2.8.2: a share that is not a valid point (here the all-zero X25519 point) is illegal_parameter, at
    // the server and at the client.
    SUBCASE("invalid key shares")
    {
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        parsed_hello hello(client.start().data);
        auto& shares = *hello.find(51);
        // The X25519 share is last, after a GREASE one.
        REQUIRE(pace::test::octet(shares[shares.size() - 33]) == 32);
        std::fill(shares.end() - 32, shares.end(), std::byte{0});
        const auto alert = alert_of([&] { (void)server.receive(encryption_level::initial, hello.message()); });
        REQUIRE(alert.has_value());
        CHECK(static_cast<int>(*alert) == static_cast<int>(alert_description::illegal_parameter));
    }
    SUBCASE("invalid server key share")
    {
        CHECK(
            client_alert(
                cc,
                sc,
                [](auto& flight)
                {
                    parsed_server_hello hello(flight.at(0).data);
                    auto& share = *hello.find(51);
                    std::fill(share.begin() + 4, share.end(), std::byte{0});
                    flight.at(0).data = hello.message();
                }
            )
            == alert_description::illegal_parameter
        );
    }
    // Section 4.2.1: a ServerHello without supported_versions selects TLS 1.2 or older, which a TLS 1.3 client did
    // not offer, and a TLS 1.3-only server answers a client that offers no TLS 1.3 with protocol_version.
    SUBCASE("versions")
    {
        CHECK(
            client_alert(
                cc,
                sc,
                [](auto& flight)
                {
                    parsed_server_hello hello(flight.at(0).data);
                    std::erase_if(hello.extensions, [](const auto& entry) { return entry.first == 43; });
                    flight.at(0).data = hello.message();
                }
            )
            == alert_description::protocol_version
        );
        {
            auto client = handshake13::client(cc, "localhost");
            auto server = handshake13::server(sc);
            parsed_hello hello(client.start().data);
            *hello.find(43) = pace::test::bytes_of(2, 3, 3);
            CHECK(
                alert_of([&] { (void)server.receive(encryption_level::initial, hello.message()); })
                == alert_description::protocol_version
            );
        }
    }
    // Section 4.1.4: a second HelloRetryRequest is unexpected_message, and one that would not change the
    // ClientHello is illegal_parameter.
    SUBCASE("retries")
    {
        auto retrying = sc;
        retrying.groups = {named_group::p256};
        auto offering = cc;
        offering.groups = {named_group::x25519, named_group::p256}; // A share for X25519 only.
        auto client = handshake13::client(offering, "localhost");
        auto server = handshake13::server(retrying);
        const auto first = client.start();
        const auto retry = server.receive(first.level, first.data);
        REQUIRE(retry.size() == 1);
        parsed_server_hello empty(retry[0].data);
        std::erase_if(empty.extensions, [](const auto& entry) { return entry.first != 43; });
        auto fresh = handshake13::client(offering, "localhost");
        (void)fresh.start();
        CHECK(
            alert_of([&] { (void)fresh.receive(encryption_level::initial, empty.message()); })
            == alert_description::illegal_parameter
        );
        (void)client.receive(retry[0].level, retry[0].data);
        CHECK(
            alert_of([&] { (void)client.receive(retry[0].level, retry[0].data); })
            == alert_description::unexpected_message
        );
    }
    // Section 5.1: a handshake message that changes keys must end its record.
    SUBCASE("key change inside a record")
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = server.receive(client.start()).outbound;
        plaintext_flight hello(flight);
        REQUIRE(hello.messages.size() == 1);
        auto packed = hello.messages[0];
        wire::append(packed, wire::framed(8, pace::test::bytes_of(0, 0)));
        buffer record = pace::test::bytes_of(22, 3, 3);
        wire::vector(record, 2, packed);
        CHECK(alert_of([&] { (void)client.receive(record); }) == alert_description::unexpected_message);
    }
}

TEST_CASE("a TLS 1.3 client checks EncryptedExtensions with the RFC alerts")
{
    auto cc = client_config();
    cc.alpn = {"http/1.1"};
    auto sc = server_config();
    sc.alpn = {"http/1.1"};
    auto edit = [](std::function<void(std::vector<std::pair<std::uint16_t, buffer>>&)> change)
    {
        return [change](std::vector<handshake_message>& flight)
        {
            auto& extensions = flight.at(1);
            REQUIRE(pace::test::octet(extensions.data[0]) == 8);
            extensions.data = edited_extensions(extensions.data, change);
        };
    };
    CHECK_FALSE(client_alert(cc, sc, edit([](auto&) {})).has_value());
    // RFC 7301 section 3.2 offers one protocol back; one the client did not offer is illegal_parameter.
    CHECK(
        client_alert(
            cc,
            sc,
            edit(
                [](auto& list)
                {
                    for (auto& [type, value] : list)
                    {
                        if (type == 16)
                        {
                            value = pace::test::bytes_of(0, 3, 2, 'h', '2');
                        }
                    }
                }
            )
        )
        == alert_description::illegal_parameter
    );
    // An extension the client never sent is unsupported_extension, even server_name (RFC 8446 section 4.2).
    auto anonymous = cc;
    anonymous.server_name = "";
    CHECK(
        client_alert(anonymous, sc, edit([](auto& list) { list.emplace_back(0, buffer{}); }))
        == alert_description::unsupported_extension
    );
    // A repeated extension makes the block malformed before either copy is interpreted.
    CHECK(
        client_alert(
            cc,
            sc,
            edit(
                [](auto& list)
                {
                    list.emplace_back(0x7a7a, buffer{});
                    list.emplace_back(0x7a7a, buffer{});
                }
            )
        )
        == alert_description::decode_error
    );
    // A handshake message under the wrong keys is unexpected_message.
    {
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        const auto hello = client.start();
        const auto flight = server.receive(hello.level, hello.data);
        (void)client.receive(flight.at(0).level, flight.at(0).data);
        CHECK(
            alert_of([&] { (void)client.receive(encryption_level::initial, flight.at(1).data); })
            == alert_description::unexpected_message
        );
    }
}

TEST_CASE("a template client that sent no ECH extension rejects one in HelloRetryRequest and EncryptedExtensions")
{
    auto layout = *fingerprints::chrome_155();
    std::erase_if(
        layout.extensions,
        [](const auto& entry)
        {
            return entry.type == extension_type::compress_certificate
                   || entry.type == extension_type::encrypted_client_hello;
        }
    );
    auto without_ech = client_config();
    without_ech.fingerprint = std::make_shared<const client_hello_template>(layout);
    without_ech.alpn = {"h2", "http/1.1"};
    // Clients that send ECH GREASE: by default and from a template with an ECH entry.
    auto grease = client_config();
    grease.alpn = without_ech.alpn;
    auto grease_template = without_ech;
    layout = *fingerprints::chrome_155();
    std::erase_if(
        layout.extensions,
        [](const auto& entry) { return entry.type == extension_type::compress_certificate; }
    );
    grease_template.fingerprint = std::make_shared<const client_hello_template>(layout);
    auto sc = server_config();
    sc.alpn = without_ech.alpn;

    std::array<std::byte, 32> secret{};
    random_bytes(secret);
    const auto retry_configs = ech_config_list(ech_keys{std::make_shared<ech_key>(7, "public.example", 64, secret)});
    const auto add_retry_configs = [&](std::vector<handshake_message>& flight)
    {
        REQUIRE(pace::test::octet(flight.at(1).data[0]) == 8);
        flight.at(1).data =
            edited_extensions(flight.at(1).data, [&](auto& list) { list.emplace_back(0xfe0d, retry_configs); });
    };
    CHECK(client_alert(without_ech, sc, add_retry_configs) == alert_description::unsupported_extension);
    // A client that sent GREASE takes retry_configs (RFC 9849 section 6.2); the edit then fails Finished.
    CHECK(client_alert(grease, sc, add_retry_configs) == alert_description::decrypt_error);
    CHECK(client_alert(grease_template, sc, add_retry_configs) == alert_description::decrypt_error);

    auto retrying = sc;
    retrying.groups = {named_group::p256};
    const auto add_confirmation = [](std::vector<handshake_message>& flight)
    {
        REQUIRE(flight.size() == 1);
        parsed_server_hello retry(flight[0].data);
        REQUIRE(retry.find(44)); // A HelloRetryRequest, with its cookie.
        retry.extensions.emplace_back(0xfe0d, buffer(8));
        flight[0].data = retry.message();
    };
    CHECK(client_alert(without_ech, retrying, add_confirmation) == alert_description::unsupported_extension);
    CHECK_FALSE(client_alert(grease, retrying, add_confirmation).has_value());
    CHECK_FALSE(client_alert(grease_template, retrying, add_confirmation).has_value());
}

TEST_CASE("a TLS 1.3 server checks pre_shared_key and early_data with the RFC 8446 alerts")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    sc.alpn = cc.alpn = {"http/1.1"};
    sc.max_early_data = cc.max_early_data = 1024;
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    {
        connected_pair seed(cc, sc);
        (void)seed.client.receive(seed.server.write(pace::test::bytes_of(1)));
    }
    REQUIRE(cc.resume);
    auto server_alert = [&](const std::function<void(parsed_hello&)>& edit)
    {
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        parsed_hello hello(client.start().data);
        REQUIRE(hello.find(41) != nullptr);
        edit(hello);
        return alert_of([&] { (void)server.receive(encryption_level::initial, hello.message()); });
    };
    CHECK_FALSE(server_alert([](parsed_hello&) {}).has_value());
    // Section 4.2.11: pre_shared_key must be last, else illegal_parameter.
    CHECK(
        server_alert([](parsed_hello& hello)
                     { std::rotate(hello.extensions.begin(), hello.extensions.end() - 1, hello.extensions.end()); })
        == alert_description::illegal_parameter
    );
    // One binder per identity: a well-formed list of another length is illegal_parameter, an empty one malformed.
    auto binders = [](parsed_hello& hello, bool extra)
    {
        auto& value = *hello.find(41);
        wire::reader ext(value);
        const auto identities = wire::copy(ext.vector(2));
        auto list = wire::copy(ext.vector(2));
        if (extra)
        {
            const auto first = wire::copy(bytes(list).first(1 + pace::test::octet(list[0])));
            wire::append(list, first);
        }
        else
        {
            list.clear();
        }
        value.clear();
        wire::vector(value, 2, identities);
        wire::vector(value, 2, list);
    };
    CHECK(server_alert([&](parsed_hello& hello) { binders(hello, true); }) == alert_description::illegal_parameter);
    CHECK(server_alert([&](parsed_hello& hello) { binders(hello, false); }) == alert_description::decode_error);
    // Section 4.2.10: early_data without a PSK cannot be accepted; the server ignores it and skips the data.
    {
        auto fresh = cc;
        fresh.resume.reset();
        auto client = session::client(fresh, "localhost");
        auto server = session::server(sc);
        plaintext_flight flight(client.start());
        parsed_hello hello(flight.messages.at(0));
        REQUIRE(hello.find(41) == nullptr);
        hello.insert(42, {});
        flight.messages.at(0) = hello.message();
        const auto answer = server.receive(flight.records());
        CHECK_FALSE(answer.outbound.empty());
        CHECK_FALSE(server.early_data_accepted());
    }
}

TEST_CASE("a TLS 1.3 client rejects early data accepted under another cipher suite")
{
    // RFC 8446 section 4.2.10: 0-RTT keeps the ticket's cipher suite. AES-128-GCM and ChaCha20-Poly1305 share
    // SHA-256, so a forged ServerHello can resume with the other one.
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    sc.alpn = cc.alpn = {"http/1.1"};
    sc.max_early_data = cc.max_early_data = 1024;
    cc.tls13_ciphers = {cipher::aes_128_gcm, cipher::chacha20_poly1305};
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    {
        connected_pair seed(cc, sc);
        (void)seed.client.receive(seed.server.write(pace::test::bytes_of(1)));
    }
    REQUIRE(cc.resume);
    REQUIRE(cc.resume->max_early_data());
    auto client = handshake13::client(cc, "localhost");
    auto server = handshake13::server(sc);
    const auto hello = client.start();
    REQUIRE(client.early_data_offered());
    auto flight = server.receive(hello.level, hello.data);
    REQUIRE(server.early_data_accepted());
    parsed_server_hello forged(flight.at(0).data);
    const auto suite = forged.head.size() - 3;
    REQUIRE(pace::test::octet(forged.head[suite + 1]) == 0x01);
    forged.head[suite + 1] = std::byte{0x03};
    (void)client.receive(flight.at(0).level, forged.message());
    CHECK(
        alert_of([&] { (void)client.receive(flight.at(1).level, flight.at(1).data); })
        == alert_description::illegal_parameter
    );
}

TEST_CASE("a TLS 1.3 server checks ClientHello fields and record sizes with the RFC 8446 alerts")
{
    auto server_alert = [](const std::function<void(parsed_hello&)>& edit)
    {
        auto client = handshake13::client(client_config(), "localhost");
        auto server = handshake13::server(server_config());
        parsed_hello hello(client.start().data);
        edit(hello);
        return alert_of([&] { (void)server.receive(encryption_level::initial, hello.message()); });
    };
    // Section 4.1.2: only the null compression method; appendix D.5: no SSL 3.0 legacy_version.
    CHECK(
        server_alert([](parsed_hello& hello) { hello.compression = pace::test::bytes_of(1, 1); })
        == alert_description::illegal_parameter
    );
    CHECK(
        server_alert([](parsed_hello& hello) { hello.random[1] = std::byte{0}; }) == alert_description::protocol_version
    );
    // Section 9.2: supported_groups and key_share come together.
    CHECK(
        server_alert([](parsed_hello& hello)
                     { std::erase_if(hello.extensions, [](const auto& entry) { return entry.first == 51; }); })
        == alert_description::missing_extension
    );
    // Section 4.4.4: a Finished of another length is malformed, not a failed check.
    {
        auto client = handshake13::client(client_config(), "localhost");
        auto server = handshake13::server(server_config());
        const auto hello = client.start();
        std::vector<handshake_message> answer;
        for (const auto& message : server.receive(hello.level, hello.data))
        {
            for (auto& reply : client.receive(message.level, message.data))
            {
                answer.push_back(std::move(reply));
            }
        }
        REQUIRE(answer.size() == 1);
        auto finished = answer[0].data;
        finished.pop_back();
        finished[3] = static_cast<std::byte>(pace::test::octet(finished[3]) - 1);
        CHECK(alert_of([&] { (void)server.receive(answer[0].level, finished); }) == alert_description::decode_error);
    }
    // Section 5.4: plaintext over 2^14 + 1 octets is record_overflow, whatever the tag.
    {
        connected_pair pair;
        buffer inner(16386, std::byte{'a'});
        inner.back() = std::byte{23};
        const auto record = raw_record(pair.client_secret, 0, inner);
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::record_overflow);
    }
    // Section 5: application data before any keys is unexpected_message, and a compatibility ChangeCipherSpec is
    // dropped whatever its legacy record version (section 5.1).
    {
        auto client = session::client(client_config(), "localhost");
        auto server = session::server(server_config());
        auto records = client.start();
        wire::append(records, pace::test::bytes_of(20, 3, 1, 0, 1, 1));
        const auto answer = server.receive(records);
        CHECK_FALSE(answer.outbound.empty());
        // A ClientHello cut after its first record header and two bytes, then empty application data.
        auto fresh = session::server(server_config());
        buffer partial = pace::test::bytes_of(22, 3, 1, 0, 2, 1, 0);
        wire::append(partial, pace::test::bytes_of(23, 3, 1, 0, 0));
        CHECK(alert_of([&] { (void)fresh.receive(partial); }) == alert_description::unexpected_message);
    }
}

TEST_CASE("a TLS 1.3 server stops skipping rejected early data at the second ClientHello")
{
    // RFC 8446 section 4.2.10: after a HelloRetryRequest the server skips the first flight's early data. A
    // protected record after the second ClientHello is not early data and must authenticate.
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    sc.alpn = cc.alpn = {"http/1.1"};
    sc.max_early_data = cc.max_early_data = 1024;
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    {
        connected_pair seed(cc, sc);
        (void)seed.client.receive(seed.server.write(pace::test::bytes_of(1)));
    }
    REQUIRE(cc.resume);
    cc.groups = {named_group::x25519, named_group::p256};
    sc.groups = {named_group::p256};
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    auto first = client.start();
    wire::append(first, client.write_early(pace::test::bytes_of(1, 2, 3)));
    const auto retry = server.receive(first);
    REQUIRE(server.hello_retried());
    const auto second = client.receive(retry.outbound).outbound;
    REQUIRE_FALSE(second.empty());
    CHECK_FALSE(server.receive(second).outbound.empty());
    buffer garbage = pace::test::bytes_of(23, 3, 3, 0, 48);
    garbage.resize(5 + 48, std::byte{0x5a});
    CHECK(alert_of([&] { (void)server.receive(garbage); }) == alert_description::bad_record_mac);
}

TEST_CASE("TLS servers acknowledge SNI and TLS 1.2 rejects an unknown alert level")
{
    // RFC 6066 section 3: an empty server_name extension, in EncryptedExtensions for TLS 1.3 and in the ServerHello
    // of a full TLS 1.2 handshake.
    {
        auto client = handshake13::client(client_config(), "localhost");
        auto server = handshake13::server(server_config());
        const auto hello = client.start();
        const auto flight = server.receive(hello.level, hello.data);
        bool acknowledged = false;
        (void)edited_extensions(
            flight.at(1).data,
            [&](auto& list)
            {
                acknowledged =
                    std::ranges::any_of(list, [](const auto& e) { return e.first == 0 && e.second.empty(); });
            }
        );
        CHECK(acknowledged);
    }
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = protocol_version::tls12;
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        const plaintext_flight answer(server.receive(client.start()).outbound);
        parsed_server_hello hello(answer.messages.at(0));
        const auto* ack = hello.find(0);
        REQUIRE(ack != nullptr);
        CHECK(ack->empty());
    }
    // TLS 1.2 alert levels are warning (1) and fatal (2).
    {
        connected_pair12 pair;
        CHECK(
            alert_of(
                [&]
                {
                    (void)pair.server.receive(
                        pair.from_client->seal(content_type::alert, pace::test::bytes_of(0x42, 0))
                    );
                }
            )
            == alert_description::illegal_parameter
        );
    }
}
