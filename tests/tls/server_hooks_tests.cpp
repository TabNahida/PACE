// A TLS 1.3 server's finalize_server_hello hook (ServerHello templates, forced CertificateVerify schemes, record
// layout and padding of the first flight, as a REALITY-style server needs them) and the client options that accept
// such a server: unoffered_signature_schemes and verify_validity_period.
#include <pace/net/tcp.hpp>
#include <pace/tls/fingerprint.hpp>
#include <pace/tls/server_hello.hpp>
#include <pace/tls/session.hpp>
#include <pace/tls/stream.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/handshake_fields.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace
{
using namespace pace::crypto;
using namespace pace::tls;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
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

// The "borrowed site": a P-256 localhost server.
config site_config()
{
    auto key = fixture("localhost-key.pem");
    config result;
    result.identity = std::make_shared<const credentials>(
        certificates_from_pem(fixture("localhost.pem")),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
    return result;
}

template <typename T, typename Encode>
buffer der(T* value, Encode encode)
{
    const int size = encode(value, nullptr);
    REQUIRE(size > 0);
    buffer result(static_cast<std::size_t>(size));
    auto* out = reinterpret_cast<std::uint8_t*>(result.data());
    REQUIRE(encode(value, &out) == size);
    return result;
}

struct ed25519_identity
{
    buffer certificate;
    std::shared_ptr<const credentials> identity;
};

// A self-signed Ed25519 localhost certificate. With `zero_time`, notBefore and notAfter are both 0001-01-01, Go's
// zero time, as in a REALITY server's certificate; otherwise it is valid from an hour ago for 30 days.
ed25519_identity make_ed25519(bool zero_time, bool client = false)
{
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr),
        EVP_PKEY_CTX_free
    );
    REQUIRE(context);
    REQUIRE(EVP_PKEY_keygen_init(context.get()) == 1);
    EVP_PKEY* generated = nullptr;
    REQUIRE(EVP_PKEY_keygen(context.get(), &generated) == 1);
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(generated, EVP_PKEY_free);

    const std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
    auto* leaf = certificate.get();
    REQUIRE(X509_set_version(leaf, 2) == 1);
    REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(leaf), 17) == 1);
    if (zero_time)
    {
        REQUIRE(ASN1_TIME_set_string(X509_getm_notBefore(leaf), "00010101000000Z") == 1);
        REQUIRE(ASN1_TIME_set_string(X509_getm_notAfter(leaf), "00010101000000Z") == 1);
    }
    else
    {
        std::time_t not_before = std::time(nullptr) - 3600;
        REQUIRE(X509_time_adj_ex(X509_getm_notBefore(leaf), 0, 0, &not_before));
        REQUIRE(X509_time_adj_ex(X509_getm_notAfter(leaf), 30, 0, &not_before));
    }
    const std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
    REQUIRE(name);
    const auto* common_name = reinterpret_cast<const unsigned char*>("PACE REALITY-style test");
    REQUIRE(X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, common_name, -1, -1, 0) == 1);
    REQUIRE(X509_set_subject_name(leaf, name.get()) == 1);
    REQUIRE(X509_set_issuer_name(leaf, name.get()) == 1);
    REQUIRE(X509_set_pubkey(leaf, key.get()) == 1);
    auto* names = sk_GENERAL_NAME_new_null();
    auto* dns = GENERAL_NAME_new();
    auto* text = ASN1_IA5STRING_new();
    REQUIRE(ASN1_STRING_set(text, "localhost", 9) == 1);
    GENERAL_NAME_set0_value(dns, GEN_DNS, text);
    REQUIRE(sk_GENERAL_NAME_push(names, dns) > 0);
    REQUIRE(X509_add1_ext_i2d(leaf, NID_subject_alt_name, names, 0, X509V3_ADD_DEFAULT) == 1);
    GENERAL_NAMES_free(names);
    auto* purposes = sk_ASN1_OBJECT_new_null();
    REQUIRE(sk_ASN1_OBJECT_push(purposes, OBJ_nid2obj(client ? NID_client_auth : NID_server_auth)) > 0);
    REQUIRE(X509_add1_ext_i2d(leaf, NID_ext_key_usage, purposes, 0, X509V3_ADD_DEFAULT) == 1);
    sk_ASN1_OBJECT_free(purposes);
    REQUIRE(X509_sign(leaf, key.get(), nullptr) > 0);

    ed25519_identity result;
    result.certificate = der(leaf, [](X509* value, std::uint8_t** out) { return i2d_X509(value, out); });
    const auto private_key =
        der(key.get(), [](EVP_PKEY* value, std::uint8_t** out) { return i2d_PrivateKey(value, out); });
    result.identity = std::make_shared<const credentials>(certificate_chain{result.certificate}, private_key);
    return result;
}

std::array<std::byte, 32> pin_of(bytes certificate)
{
    const auto hash = digest(hash::sha256, certificate);
    std::array<std::byte, 32> result{};
    std::ranges::copy(hash, result.begin());
    return result;
}

// Chrome 155 without certificate compression, which every build can send. Its signature_algorithms lacks Ed25519.
std::shared_ptr<const client_hello_template> chrome()
{
    auto layout = *fingerprints::chrome_155();
    std::erase_if(
        layout.extensions,
        [](const auto& entry) { return entry.type == extension_type::compress_certificate; }
    );
    return std::make_shared<const client_hello_template>(std::move(layout));
}

struct record
{
    std::uint8_t type = 0;
    buffer bytes; // The whole record, header included.

    [[nodiscard]] std::span<const std::byte> payload() const
    {
        return std::span(bytes).subspan(5);
    }
};

std::vector<record> records_of(bytes stream)
{
    std::vector<record> result;
    while (!stream.empty())
    {
        REQUIRE(stream.size() >= 5);
        const auto size = 5 + (std::size_t{pace::test::octet(stream[3])} << 8) + pace::test::octet(stream[4]);
        REQUIRE(stream.size() >= size);
        result.push_back(
            {static_cast<std::uint8_t>(pace::test::octet(stream[0])),
             buffer(stream.begin(), stream.begin() + static_cast<std::ptrdiff_t>(size))}
        );
        stream = stream.subspan(size);
    }
    return result;
}

std::vector<std::size_t> sizes_of(const std::vector<record>& records)
{
    std::vector<std::size_t> result;
    for (const auto& entry : records)
    {
        result.push_back(entry.bytes.size());
    }
    return result;
}

bool connect(session& client, session& server)
{
    auto flight = client.start();
    for (int i = 0; i < 6 && !flight.empty(); ++i)
    {
        flight = client.receive(server.receive(flight).outbound).outbound;
    }
    return client.connected() && server.connected();
}

void exchange_records(session& client, session& server)
{
    const auto ping = pace::test::bytes_of(1, 2, 3);
    CHECK(server.receive(client.write(ping)).application == ping);
    CHECK(client.receive(server.write(ping)).application == ping);
}

std::optional<alert_description> alert_of(const std::function<void()>& call)
{
    try
    {
        call();
    }
    catch (const alert_error& error)
    {
        return error.description();
    }
    return std::nullopt;
}

// The fields of a ServerHello handshake message that the tests change.
struct hello_parts
{
    std::uint16_t version = 0x0303;
    buffer random = buffer(32, std::byte{0x5a});
    buffer session_id;
    std::uint16_t suite = 0x1301;
    std::uint8_t compression = 0;
    std::vector<std::pair<std::uint16_t, buffer>> extensions;

    [[nodiscard]] buffer serialize() const
    {
        buffer body;
        wire::integer(body, 2, version);
        wire::append(body, random);
        wire::vector(body, 1, session_id);
        wire::integer(body, 2, suite);
        body.push_back(std::byte{compression});
        buffer block;
        for (const auto& [type, value] : extensions)
        {
            wire::extension(block, type, value);
        }
        wire::vector(body, 2, block);
        return wire::framed(2, body);
    }
};

hello_parts parse_hello(bytes message)
{
    REQUIRE(message.size() > 4);
    wire::reader frame(message.subspan(4));
    hello_parts result;
    result.version = static_cast<std::uint16_t>(frame.integer(2));
    const auto random = frame.take(32);
    result.random.assign(random.begin(), random.end());
    const auto id = frame.vector(1);
    result.session_id.assign(id.begin(), id.end());
    result.suite = static_cast<std::uint16_t>(frame.integer(2));
    result.compression = static_cast<std::uint8_t>(frame.integer(1));
    wire::reader block(frame.vector(2));
    while (!block.empty())
    {
        const auto type = static_cast<std::uint16_t>(block.integer(2));
        const auto value = block.vector(2);
        result.extensions.emplace_back(type, buffer(value.begin(), value.end()));
    }
    return result;
}

buffer key_share_entry(named_group group, std::size_t size)
{
    buffer result;
    wire::integer(result, 2, static_cast<std::uint16_t>(group));
    wire::vector(result, 2, buffer(size, std::byte{0x11}));
    return result;
}

buffer* find_extension(hello_parts& hello, std::uint16_t type)
{
    auto entry = std::ranges::find(hello.extensions, type, &std::pair<std::uint16_t, buffer>::first);
    return entry == hello.extensions.end() ? nullptr : &entry->second;
}

// What a "borrowed site" answers to a ClientHello: its ServerHello and the wire sizes of its encrypted records.
struct site_answer
{
    buffer server_hello;
    std::vector<std::size_t> encrypted;
};

site_answer ask_site(const config& site, bytes client_hello)
{
    auto server = session::server(site);
    const auto flight = records_of(server.receive(client_hello).outbound);
    REQUIRE(flight.size() >= 3);
    CHECK(flight[0].type == 22);
    CHECK(flight[1].type == 20);
    site_answer result;
    const auto hello = flight[0].payload();
    result.server_hello.assign(hello.begin(), hello.end());
    for (std::size_t i = 2; i < flight.size(); ++i)
    {
        CHECK(flight[i].type == 23);
        result.encrypted.push_back(flight[i].bytes.size());
    }
    return result;
}

config reality_client(bytes certificate)
{
    config result;
    result.fingerprint = chrome();
    result.alpn = {"h2", "http/1.1"};
    result.server_name = "localhost";
    result.allow_empty_peer_name = true;
    const buffer expected(certificate.begin(), certificate.end());
    result.verify_peer = [expected](const certificate_chain& chain) { return chain.front() == expected; };
    result.verify_validity_period = false;
    result.unoffered_signature_schemes = {signature_scheme::ed25519};
    return result;
}
} // namespace

TEST_CASE("a REALITY-style server sends the site's ServerHello and record sizes and signs with Ed25519")
{
    const auto reality = make_ed25519(true);
    // The site chooses X25519 and AES-256-GCM, which the REALITY server does not prefer, so the template changes
    // both the group and the cipher suite (and with it the transcript hash).
    auto site = site_config();
    site.groups = {named_group::x25519};
    site.tls13_ciphers = {cipher::aes_256_gcm};

    for (bool coalesced : {true, false})
    {
        CAPTURE(coalesced);
        auto cc = reality_client(reality.certificate);
        auto client = session::client(cc, "");
        const auto client_hello = client.start();
        const auto answer = ask_site(site, client_hello);
        REQUIRE(answer.encrypted.size() == 1); // The site coalesces EE, Certificate, CertificateVerify and Finished.

        config sc;
        sc.identity = reality.identity;
        unsigned calls = 0;
        std::vector<std::size_t> layout_sizes;
        sc.finalize_server_hello = [&](server_hello_builder& hello)
        {
            ++calls;
            CHECK_FALSE(hello.hello_retried());
            CHECK_FALSE(hello.resumed());
            hello.use_template(answer.server_hello);
            hello.force_signature_scheme(signature_scheme::ed25519);
            const auto messages = hello.flight();
            REQUIRE(messages.size() == 4);
            CHECK(messages[0].type == 8);
            CHECK(messages[1].type == 11);
            CHECK(messages[2].type == 15);
            CHECK(messages[2].size == 4 + 4 + 64);
            CHECK(messages[3].type == 20);
            CHECK(messages[3].size == 4 + 48); // SHA-384 after the template's AES-256-GCM.
            if (coalesced)
            {
                hello.set_flight_layout({{4, answer.encrypted[0]}});
                layout_sizes = {answer.encrypted[0]};
            }
            else
            {
                std::vector<flight_record> layout;
                for (const auto& message : messages)
                {
                    layout.push_back({1, message.size + server_hello_builder::record_overhead + 100});
                    layout_sizes.push_back(layout.back().wire_size);
                }
                hello.set_flight_layout(layout);
            }
            hello.add_padding_records({150}, {300, 420});
        };
        auto server = session::server(sc);
        const auto flight = records_of(server.receive(client_hello).outbound);
        CHECK(calls == 1);

        // The ServerHello is the site's, byte for byte, except for the key share.
        REQUIRE(flight.size() == 2 + layout_sizes.size() + 1);
        const auto sent = flight[0].payload();
        REQUIRE(sent.size() == answer.server_hello.size());
        auto site_fields = parse_hello(answer.server_hello);
        auto sent_fields = parse_hello(sent);
        CHECK(sent_fields.random == site_fields.random);
        CHECK(sent_fields.session_id == site_fields.session_id);
        CHECK(sent_fields.suite == 0x1302);
        REQUIRE(sent_fields.extensions.size() == site_fields.extensions.size());
        for (std::size_t i = 0; i < sent_fields.extensions.size(); ++i)
        {
            CHECK(sent_fields.extensions[i].first == site_fields.extensions[i].first);
            if (sent_fields.extensions[i].first == 51)
            {
                CHECK(sent_fields.extensions[i].second.size() == 2 + 2 + 32);
                CHECK(sent_fields.extensions[i].second != site_fields.extensions[i].second);
            }
            else
            {
                CHECK(sent_fields.extensions[i].second == site_fields.extensions[i].second);
            }
        }
        CHECK(flight[1].type == 20);
        // The encrypted records have the requested sizes, followed by the padding record.
        for (std::size_t i = 0; i < layout_sizes.size(); ++i)
        {
            CHECK(flight[2 + i].type == 23);
            CHECK(flight[2 + i].bytes.size() == layout_sizes[i]);
        }
        CHECK(flight.back().bytes.size() == 150);

        // A browser template without Ed25519 accepts it only through unoffered_signature_schemes.
        buffer all;
        for (const auto& entry : flight)
        {
            all.insert(all.end(), entry.bytes.begin(), entry.bytes.end());
        }
        auto answer_flight = client.receive(all);
        REQUIRE(client.connected());
        CHECK(answer_flight.application.empty());
        CHECK(client.peer_certificates().front() == reality.certificate);
        const auto after = records_of(server.receive(answer_flight.outbound).outbound);
        REQUIRE(server.connected());
        CHECK(sizes_of(after) == std::vector<std::size_t>{300, 420});
        buffer tail;
        for (const auto& entry : after)
        {
            tail.insert(tail.end(), entry.bytes.begin(), entry.bytes.end());
        }
        const auto padding = client.receive(tail);
        CHECK(padding.application_record);
        CHECK(padding.application.empty());
        exchange_records(client, server);
        // KeyUpdate and close_notify work as usual.
        CHECK(server.receive(client.key_update(true)).application.empty());
        exchange_records(client, server);
        (void)server.receive(client.close_notify());
        CHECK(server.peer_closed());
    }
}

TEST_CASE("a PACE client refuses an unoffered scheme or a zero-time certificate unless it opts in")
{
    const auto reality = make_ed25519(true);
    auto run = [&](config cc)
    {
        auto client = session::client(std::move(cc), "");
        config sc;
        sc.identity = reality.identity;
        sc.finalize_server_hello = [](server_hello_builder& hello)
        { hello.force_signature_scheme(signature_scheme::ed25519); };
        auto server = session::server(sc);
        return alert_of(
            [&]
            {
                auto flight = client.start();
                (void)client.receive(server.receive(flight).outbound);
            }
        );
    };
    CHECK(run(reality_client(reality.certificate)) == std::nullopt);
    auto unoffered = reality_client(reality.certificate);
    unoffered.unoffered_signature_schemes.clear();
    CHECK(run(unoffered) == alert_description::illegal_parameter);
    auto validity = reality_client(reality.certificate);
    validity.verify_validity_period = true;
    CHECK(run(validity) == alert_description::bad_certificate);

    // Without the hook a server refuses a client that does not offer its scheme, as before.
    auto cc = reality_client(reality.certificate);
    auto client = session::client(cc, "");
    config sc;
    sc.identity = reality.identity;
    auto server = session::server(sc);
    CHECK(alert_of([&] { (void)server.receive(client.start()); }) == alert_description::handshake_failure);

    // A hook that does not force a scheme leaves the server refusing that client.
    sc.finalize_server_hello = [](server_hello_builder&) {};
    auto unforced_client = session::client(cc, "");
    auto unforced = session::server(sc);
    CHECK(alert_of([&] { (void)unforced.receive(unforced_client.start()); }) == alert_description::handshake_failure);

    // Only schemes TLS 1.3 CertificateVerify can use may be accepted unoffered.
    cc.unoffered_signature_schemes = {signature_scheme::rsa_pkcs1_sha256};
    CHECK_THROWS_AS((void)session::client(cc, ""), std::invalid_argument);
    auto tls12 = client_config();
    tls12.version = protocol_version::tls12;
    tls12.unoffered_signature_schemes = {signature_scheme::rsa_pkcs1_sha256};
    CHECK_THROWS_AS((void)session::client(tls12, "localhost"), std::invalid_argument);
}

TEST_CASE("a finalize_server_hello hook that changes nothing sends the same records")
{
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    config plain;
    plain.identity = identity.identity;
    auto hooked = plain;
    buffer seen;
    std::vector<flight_message> messages;
    std::size_t limit = 0;
    hooked.finalize_server_hello = [&](server_hello_builder& hello)
    {
        seen.assign(hello.message().begin(), hello.message().end());
        messages = hello.flight();
        limit = hello.max_record_size();
    };
    std::vector<std::vector<std::size_t>> layouts;
    for (const auto* settings : {&plain, &hooked})
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(*settings);
        const auto hello = client.start();
        const auto out = server.receive(hello).outbound;
        const auto flight = records_of(out);
        layouts.push_back(sizes_of(flight));
        if (settings == &hooked)
        {
            // message() is the ServerHello on the wire, and flight() the messages of the coalesced record.
            CHECK(std::ranges::equal(flight[0].payload(), seen));
            REQUIRE(messages.size() == 4);
            std::size_t total = server_hello_builder::record_overhead;
            for (const auto& message : messages)
            {
                total += message.size;
            }
            CHECK(flight[2].bytes.size() == total);
            CHECK(limit == 16406);
        }
        auto finished = client.receive(out).outbound;
        (void)server.receive(finished);
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        exchange_records(client, server);
    }
    CHECK(layouts[0] == layouts[1]);

    // Using the ServerHello itself as the template keeps the handshake and its sizes.
    hooked.finalize_server_hello = [](server_hello_builder& hello)
    {
        const buffer own(hello.message().begin(), hello.message().end());
        hello.use_template(own);
        CHECK(std::ranges::equal(hello.message(), own));
    };
    auto client = session::client(cc, "localhost");
    auto server = session::server(hooked);
    REQUIRE(connect(client, server));
    exchange_records(client, server);
}

TEST_CASE("a ServerHello template must be one this server can run with the ClientHello")
{
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    cc.groups = {named_group::x25519_mlkem768, named_group::x25519, named_group::p256};
    config sc;
    sc.identity = identity.identity;
    sc.groups = {named_group::x25519_mlkem768, named_group::x25519};
    sc.tls13_ciphers = {cipher::aes_128_gcm, cipher::chacha20_poly1305};
    unsigned checked = 0;
    buffer custom_random;
    sc.finalize_server_hello = [&](server_hello_builder& hello)
    {
        const buffer own(hello.message().begin(), hello.message().end());
        const auto base = parse_hello(own);
        auto rejects = [&](const hello_parts& changed)
        {
            CHECK_THROWS_AS(hello.use_template(changed.serialize()), std::invalid_argument);
            CHECK(std::ranges::equal(hello.message(), own));
            ++checked;
        };
        auto changed = base;
        changed.version = 0x0304;
        rejects(changed);
        changed = base;
        *find_extension(changed, 43) = pace::test::bytes_of(3, 3);
        rejects(changed);
        changed = base;
        std::erase_if(changed.extensions, [](const auto& entry) { return entry.first == 43; });
        rejects(changed);
        changed = base;
        changed.suite = 0x1302; // Offered by the client, but not configured on this server.
        rejects(changed);
        changed = base;
        changed.suite = 0x1304; // Not implemented.
        rejects(changed);
        changed = base;
        changed.session_id.push_back(std::byte{1});
        rejects(changed);
        changed = base;
        changed.compression = 1;
        rejects(changed);
        changed = base;
        *find_extension(changed, 51) = key_share_entry(named_group::x25519, 31);
        rejects(changed);
        changed = base;
        *find_extension(changed, 51) = key_share_entry(named_group::p256, 65); // No client share for P-256.
        rejects(changed);
        changed = base;
        *find_extension(changed, 51) = key_share_entry(named_group::p384, 97); // Neither offered nor configured.
        rejects(changed);
        changed = base;
        std::erase_if(changed.extensions, [](const auto& entry) { return entry.first == 51; });
        rejects(changed);
        changed = base;
        changed.extensions.emplace_back(41, pace::test::bytes_of(0, 0)); // A PSK the server did not accept.
        rejects(changed);
        changed = base;
        changed.extensions.emplace_back(44, pace::test::bytes_of(0, 1, 9)); // A cookie belongs in a retry only.
        rejects(changed);
        changed = base;
        changed.extensions.emplace_back(0, buffer{}); // An extension that belongs in EncryptedExtensions.
        rejects(changed);
        changed = base;
        changed.extensions.push_back(changed.extensions.front()); // A duplicate.
        rejects(changed);
        changed = base;
        std::ranges::transform(
            std::array<unsigned, 32>{0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c,
                                     0x02, 0x1e, 0x65, 0xb8, 0x91, 0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb,
                                     0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c},
            changed.random.begin(),
            [](unsigned value) { return static_cast<std::byte>(value); }
        );
        rejects(changed); // The HelloRetryRequest random.
        auto truncated = base.serialize();
        truncated.pop_back();
        CHECK_THROWS_AS(hello.use_template(truncated), std::invalid_argument);
        auto client_hello = truncated;
        client_hello[0] = std::byte{1};
        CHECK_THROWS_AS(hello.use_template(client_hello), std::invalid_argument);

        // A valid template with its own random and extension order is sent, with this server's key share.
        changed = base;
        std::ranges::reverse(changed.extensions);
        changed.suite = 0x1303;
        custom_random.assign(changed.random.begin(), changed.random.end());
        *find_extension(changed, 51) = key_share_entry(named_group::x25519, 32);
        hello.use_template(changed.serialize());
        const auto used = parse_hello(hello.message());
        CHECK(used.random == custom_random);
        CHECK(used.suite == 0x1303);
        CHECK(used.extensions.front().first == changed.extensions.front().first);
        CHECK(*find_extension(changed, 51) != used.extensions[0].second);
    };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    const auto hello = client.start();
    const auto out = server.receive(hello).outbound;
    CHECK(checked == 16);
    const auto sent = parse_hello(records_of(out)[0].payload());
    CHECK(sent.random == custom_random);
    auto finished = client.receive(out).outbound;
    (void)server.receive(finished);
    REQUIRE(client.connected());
    REQUIRE(server.connected());
    for (const auto* side : {&client, &server})
    {
        const auto result = side->negotiated().value_or(negotiated_parameters{});
        CHECK(result.group == named_group::x25519);
        CHECK(result.cipher_suite == 0x1303);
    }
    CHECK(client.selected_protocol().empty());
    exchange_records(client, server);
}

TEST_CASE("force_signature_scheme accepts only schemes of the credentials that TLS 1.3 can use")
{
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    config sc;
    sc.identity = identity.identity;
    sc.finalize_server_hello = [](server_hello_builder& hello)
    {
        CHECK_THROWS_AS(hello.force_signature_scheme(signature_scheme::rsa_pkcs1_sha256), std::invalid_argument);
        CHECK_THROWS_AS(hello.force_signature_scheme(signature_scheme::ecdsa_p256_sha256), std::invalid_argument);
        hello.force_signature_scheme(signature_scheme::ed25519);
    };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    REQUIRE(connect(client, server));

    // P-256 credentials sign ecdsa_p256_sha256 when the client offers only RSA-PSS and the client accepts it.
    auto site = site_config();
    site.finalize_server_hello = [](server_hello_builder& hello)
    {
        CHECK_THROWS_AS(hello.force_signature_scheme(signature_scheme::ed25519), std::invalid_argument);
        hello.force_signature_scheme(signature_scheme::ecdsa_p256_sha256);
    };
    auto layout = *chrome();
    std::ranges::find(layout.extensions, extension_type::signature_algorithms, &client_hello_extension::type)
        ->values = {0x0804, 0x0805};
    auto rsa_only = client_config();
    rsa_only.fingerprint = std::make_shared<const client_hello_template>(layout);
    rsa_only.alpn = {"h2", "http/1.1"};
    rsa_only.unoffered_signature_schemes = {signature_scheme::ecdsa_p256_sha256};
    auto picky = session::client(rsa_only, "localhost");
    auto forced = session::server(site);
    REQUIRE(connect(picky, forced));
    exchange_records(picky, forced);
}

TEST_CASE("the flight layout pads each record to its wire size and validates the layout")
{
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    cc.record_size_limit = 2000;
    config sc;
    sc.identity = identity.identity;
    std::vector<flight_record> layout;
    std::vector<std::size_t> after_finished;
    sc.finalize_server_hello = [&](server_hello_builder& hello)
    {
        const auto messages = hello.flight();
        REQUIRE(messages.size() == 4);
        CHECK(hello.max_record_size() == 2000 + 21);
        const auto overhead = server_hello_builder::record_overhead;
        // Invalid layouts change nothing.
        CHECK_THROWS_AS(hello.set_flight_layout({{0, 0}, {4, 0}}), std::invalid_argument);
        CHECK_THROWS_AS(hello.set_flight_layout({{3, 0}}), std::invalid_argument);
        CHECK_THROWS_AS(hello.set_flight_layout({{4, 0}, {1, 0}}), std::invalid_argument);
        CHECK_THROWS_AS(hello.set_flight_layout({{4, 2022}}), std::invalid_argument);
        CHECK_THROWS_AS(hello.set_flight_layout({{1, messages[0].size + overhead - 1}, {3, 0}}), std::invalid_argument);
        CHECK_THROWS_AS(hello.add_padding_records({21}, {}), std::invalid_argument);
        CHECK_THROWS_AS(hello.add_padding_records({}, {2022}), std::invalid_argument);
        CHECK_NOTHROW(hello.set_flight_layout({{1, messages[0].size + overhead}, {3, 0}}));
        CHECK_NOTHROW(hello.add_padding_records({22, 2021}, {}));
        hello.set_flight_layout(layout);
        hello.add_padding_records(after_finished, {});
    };
    auto run = [&](std::vector<flight_record> chosen, std::vector<std::size_t> padding)
    {
        layout = std::move(chosen);
        after_finished = std::move(padding);
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        const auto out = server.receive(client.start()).outbound;
        auto finished = client.receive(out);
        REQUIRE(client.connected());
        (void)server.receive(finished.outbound);
        REQUIRE(server.connected());
        exchange_records(client, server);
        auto sizes = sizes_of(records_of(out));
        sizes.erase(sizes.begin(), sizes.begin() + 2); // ServerHello and ChangeCipherSpec.
        return sizes;
    };
    CHECK(run({{1, 100}, {1, 800}, {1, 300}, {1, 2021}}, {}) == std::vector<std::size_t>{100, 800, 300, 2021});
    CHECK(run({{4, 1500}}, {64, 1000}) == std::vector<std::size_t>{1500, 64, 1000});
    CHECK(run({{2, 1200}, {2, 0}}, {}).front() == 1200);
    // An empty layout keeps PACE's packing.
    CHECK(run({}, {30}).size() == 2);

    // A layout set before a template that lengthens Finished no longer fits: the handshake fails.
    sc.finalize_server_hello = [](server_hello_builder& hello)
    {
        std::vector<flight_record> exact;
        for (const auto& message : hello.flight())
        {
            exact.push_back({1, message.size + server_hello_builder::record_overhead});
        }
        hello.set_flight_layout(exact);
        auto changed = parse_hello(hello.message());
        changed.suite = 0x1302;
        hello.use_template(changed.serialize());
    };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    CHECK_THROWS_AS((void)server.receive(client.start()), std::invalid_argument);
    CHECK(server.take_pending_alert() == pace::test::bytes_of(21, 3, 3, 0, 2, 2, 80));
}

TEST_CASE("client authentication in the flight and after it works with a laid-out flight")
{
    const auto server_identity = make_ed25519(false);
    const auto client_identity = make_ed25519(true, true);
    config sc;
    sc.identity = server_identity.identity;
    sc.client_auth = client_authentication::request;
    sc.post_handshake_auth = true;
    sc.certificate_pin = pin_of(client_identity.certificate);
    sc.verify_validity_period = false;
    sc.finalize_server_hello = [](server_hello_builder& hello)
    {
        const auto messages = hello.flight();
        REQUIRE(messages.size() == 5);
        CHECK(messages[1].type == 13);
        hello.set_flight_layout({{2, 600}, {3, 900}});
        hello.add_padding_records({40}, {50});
    };
    config cc;
    cc.identity = client_identity.identity;
    cc.certificate_pin = pin_of(server_identity.certificate);
    cc.post_handshake_auth = true;
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    const auto out = server.receive(client.start()).outbound;
    CHECK(sizes_of(records_of(out)) == std::vector<std::size_t>{records_of(out)[0].bytes.size(), 6, 600, 900, 40});
    auto finished = client.receive(out).outbound;
    const auto after = server.receive(finished).outbound;
    REQUIRE(server.connected());
    CHECK(sizes_of(records_of(after)) == std::vector<std::size_t>{50});
    (void)client.receive(after);
    CHECK(server.peer_verified());
    CHECK(server.peer_certificates().front() == client_identity.certificate);

    REQUIRE(server.post_handshake_auth_available());
    const auto request = server.request_client_certificate();
    const auto answer = client.receive(request).outbound;
    (void)server.receive(answer);
    CHECK_FALSE(server.client_certificate_pending());
    CHECK(server.peer_verified());
    exchange_records(client, server);
}

TEST_CASE("a ServerHello template after HelloRetryRequest keeps the retry's suite and group")
{
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    config sc;
    sc.identity = identity.identity;
    sc.groups = {named_group::p256};
    unsigned calls = 0;
    buffer custom_random(32, std::byte{0x42});
    sc.finalize_server_hello = [&](server_hello_builder& hello)
    {
        ++calls;
        CHECK(hello.hello_retried());
        auto changed = parse_hello(hello.message());
        changed.suite = changed.suite == 0x1301 ? 0x1303 : 0x1301;
        CHECK_THROWS_AS(hello.use_template(changed.serialize()), std::invalid_argument);
        changed = parse_hello(hello.message());
        *find_extension(changed, 51) = key_share_entry(named_group::x25519, 32);
        CHECK_THROWS_AS(hello.use_template(changed.serialize()), std::invalid_argument);
        changed = parse_hello(hello.message());
        changed.random = custom_random;
        hello.use_template(changed.serialize());
        hello.set_flight_layout({{4, 1200}});
    };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    const auto retry = server.receive(client.start()).outbound;
    CHECK(calls == 0);
    const auto second = client.receive(retry).outbound;
    const auto out = server.receive(second).outbound;
    CHECK(calls == 1);
    const auto flight = records_of(out);
    CHECK(parse_hello(flight[0].payload()).random == custom_random);
    CHECK(flight[1].bytes.size() == 1200); // The ChangeCipherSpec went with the HelloRetryRequest.
    auto finished = client.receive(out).outbound;
    (void)server.receive(finished);
    REQUIRE(client.connected());
    REQUIRE(server.connected());
    CHECK(client.hello_retried());
    CHECK(client.negotiated().value_or(negotiated_parameters{}).group == named_group::p256);
    CHECK(server.negotiated().value_or(negotiated_parameters{}).group == named_group::p256);
    exchange_records(client, server);
}

TEST_CASE("resumption and early data work with a hook, and a template must accept the selected PSK")
{
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    cc.alpn = {"http/1.1"};
    std::shared_ptr<const session_ticket> ticket;
    cc.on_ticket = [&](auto next) { ticket = std::move(next); };
    config sc;
    sc.identity = identity.identity;
    sc.alpn = {"http/1.1"};
    sc.tickets = std::make_shared<ticket_keys>();
    sc.max_early_data = 256;
    bool drop_psk = false;
    sc.finalize_server_hello = [&](server_hello_builder& hello)
    {
        const auto messages = hello.flight();
        CHECK(messages.size() == (hello.resumed() ? 2U : 4U));
        hello.force_signature_scheme(signature_scheme::ed25519); // No effect when resumed.
        auto changed = parse_hello(hello.message());
        changed.random = buffer(32, std::byte{7});
        if (hello.resumed())
        {
            CHECK(find_extension(changed, 41));
            auto suite_changed = changed;
            suite_changed.suite = suite_changed.suite == 0x1301 ? 0x1303 : 0x1301;
            CHECK_THROWS_AS(hello.use_template(suite_changed.serialize()), std::invalid_argument);
            if (drop_psk)
            {
                std::erase_if(changed.extensions, [](const auto& entry) { return entry.first == 41; });
            }
        }
        hello.use_template(changed.serialize());
        hello.set_flight_layout({{1, 400}, {messages.size() - 1, 0}});
        hello.add_padding_records({80}, {90});
    };
    const auto request = pace::test::bytes_of(0x41, 0x42, 0x43);
    auto exchange = [&](bool resume, bool early)
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto hello = client.start();
        if (early)
        {
            auto data = client.write_early(request);
            hello.insert(hello.end(), data.begin(), data.end());
        }
        auto first = server.receive(hello);
        CHECK(first.early_data == (early ? request : buffer{}));
        CHECK(sizes_of(records_of(first.outbound))[2] == 400);
        CHECK(sizes_of(records_of(first.outbound)).back() == 80);
        auto finished = client.receive(first.outbound);
        REQUIRE(client.connected());
        if (early)
        {
            // 0.5-RTT data after the padding record.
            const auto half = server.write_early_response(request);
            CHECK(client.receive(half).application == request);
        }
        auto tickets = server.receive(finished.outbound);
        REQUIRE(server.connected());
        CHECK(sizes_of(records_of(tickets.outbound)).back() == 90);
        (void)client.receive(tickets.outbound);
        CHECK(client.resumed() == resume);
        CHECK(server.early_data_accepted() == early);
        exchange_records(client, server);
    };
    exchange(false, false);
    REQUIRE(ticket);
    cc.resume = ticket;
    cc.max_early_data = 256;
    exchange(true, true);

    drop_psk = true;
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    CHECK_THROWS_AS((void)server.receive(client.start()), std::invalid_argument);
}

TEST_CASE("an accepted ECH confirmation is written into a template's random")
{
    std::array<std::byte, 32> sk{};
    random_bytes(sk);
    ech_keys keys{std::make_shared<ech_key>(42, "public.example", 64, sk)};
    const auto identity = make_ed25519(false);
    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    cc.ech_configs = ech_config_list(keys);
    config sc;
    sc.identity = identity.identity;
    sc.decryption_keys = keys;
    const buffer custom_random(32, std::byte{0x33});
    sc.finalize_server_hello = [&](server_hello_builder& hello)
    {
        auto changed = parse_hello(hello.message());
        changed.random = custom_random;
        hello.use_template(changed.serialize());
    };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    const auto out = server.receive(client.start()).outbound;
    const auto random = parse_hello(records_of(out)[0].payload()).random;
    CHECK(std::equal(random.begin(), random.begin() + 24, custom_random.begin()));
    CHECK_FALSE(std::equal(random.begin() + 24, random.end(), custom_random.begin() + 24));
    auto finished = client.receive(out).outbound;
    (void)server.receive(finished);
    REQUIRE(client.connected());
    CHECK(client.ech_accepted());
    CHECK(server.ech_accepted());
}

TEST_CASE("finalize_server_hello is TCP TLS 1.3 only and its exceptions fail the handshake")
{
    const auto identity = make_ed25519(false);
    config sc;
    sc.identity = identity.identity;
    sc.alpn = {"h3"};
    sc.finalize_server_hello = [](server_hello_builder&) { throw std::runtime_error("refused"); };
    CHECK_THROWS_WITH_AS((void)handshake13::server(sc, buffer{}), doctest::Contains("QUIC"), std::invalid_argument);
    config router;
    router.alpn = {"h3"};
    add_server_name(router, "localhost", sc);
    CHECK_THROWS_WITH_AS((void)handshake13::server(router, buffer{}), doctest::Contains("QUIC"), std::invalid_argument);

    auto cc = client_config();
    cc.certificate_pin = pin_of(identity.certificate);
    cc.alpn = {"h3"};
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    CHECK_THROWS_AS((void)server.receive(client.start()), std::runtime_error);
    CHECK(server.take_pending_alert() == pace::test::bytes_of(21, 3, 3, 0, 2, 2, 80));

    // A TLS 1.2 handshake does not call it.
    auto site = site_config();
    unsigned calls = 0;
    site.finalize_server_hello = [&](server_hello_builder&) { ++calls; };
    auto tls12 = client_config();
    tls12.version = protocol_version::tls12;
    auto old_client = session::client(tls12, "localhost");
    auto old_server = session::server(site);
    REQUIRE(connect(old_client, old_server));
    CHECK(calls == 0);
}

TEST_CASE("verify_validity_period = false accepts a zero-time certificate under a pin or callback only")
{
    const auto reality = make_ed25519(true);
    config sc;
    sc.identity = reality.identity;
    sc.tickets = std::make_shared<ticket_keys>();
    auto attempt = [&](const config& cc, const std::string& name)
    {
        auto client = session::client(cc, name);
        auto server = session::server(sc);
        return alert_of([&] { (void)connect(client, server); });
    };
    std::vector<config> policies(3);
    policies[0].certificate_pin = pin_of(reality.certificate);
    policies[1].spki_pin = spki_sha256(reality.certificate);
    const buffer expected = reality.certificate;
    policies[2].verify_peer = [expected](const certificate_chain& chain) { return chain.front() == expected; };
    for (auto cc : policies)
    {
        CHECK(attempt(cc, "localhost") == alert_description::bad_certificate);
        cc.verify_validity_period = false;
        CHECK(attempt(cc, "localhost") == std::nullopt);
        // Only the validity period is skipped: the name is still checked.
        CHECK(attempt(cc, "other.example") == alert_description::bad_certificate);
    }

    // CA chain verification always checks validity, on clients and on servers that verify client certificates.
    auto ca = client_config();
    ca.verify_validity_period = false;
    CHECK_THROWS_AS((void)session::client(ca, "localhost"), std::invalid_argument);
    config insecure;
    insecure.insecure_skip_verify = true;
    insecure.verify_validity_period = false;
    CHECK_NOTHROW((void)session::client(insecure, "localhost"));
    auto requesting = site_config();
    requesting.client_auth = client_authentication::require;
    requesting.trust = client_config().trust;
    requesting.verify_validity_period = false;
    CHECK_THROWS_AS((void)session::server(requesting), std::invalid_argument);

    // Resumption under a pin is not bounded by the certificate's validity, and a configuration that checks validity
    // does not reuse the ticket's verification.
    auto cc = policies[0];
    cc.verify_validity_period = false;
    std::shared_ptr<const session_ticket> ticket;
    cc.on_ticket = [&](auto next) { ticket = std::move(next); };
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        REQUIRE(connect(client, server));
        exchange_records(client, server);
    }
    REQUIRE(ticket);
    cc.resume = ticket;
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        REQUIRE(connect(client, server));
        CHECK(client.resumed());
    }
    cc.verify_validity_period = true;
    CHECK(attempt(cc, "localhost") == alert_description::bad_certificate);

    // A server verifying a client certificate with a pin follows the same option.
    const auto client_identity = make_ed25519(true, true);
    const auto server_identity = make_ed25519(false);
    config authenticating;
    authenticating.identity = server_identity.identity;
    authenticating.client_auth = client_authentication::require;
    authenticating.certificate_pin = pin_of(client_identity.certificate);
    config presenting;
    presenting.identity = client_identity.identity;
    presenting.certificate_pin = pin_of(server_identity.certificate);
    for (bool validity : {true, false})
    {
        authenticating.verify_validity_period = validity;
        auto client = session::client(presenting, "localhost");
        auto server = session::server(authenticating);
        const auto alert = alert_of([&] { (void)connect(client, server); });
        CHECK(alert == (validity ? std::optional{alert_description::bad_certificate} : std::nullopt));
    }
}

TEST_CASE("a REALITY-style stream server borrows the site's answer from on_client_hello")
{
    const auto reality = make_ed25519(true);
    auto site = site_config();
    pace::io_context io;
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    site_answer answer;
    config listening;
    listening.identity = site.identity; // Clients that do not authenticate would get the site's own handshake.
    listening.on_client_hello = [&](const client_hello& hello)
    {
        // Forward the ClientHello to the site, as a REALITY server does, and answer with its ServerHello.
        auto records = pace::test::bytes_of(22, 3, 1);
        wire::integer(records, 2, hello.raw_message.size());
        records.insert(records.end(), hello.raw_message.begin(), hello.raw_message.end());
        answer = ask_site(site, records);
        config selected;
        selected.identity = reality.identity;
        selected.finalize_server_hello = [&](server_hello_builder& builder)
        {
            builder.use_template(answer.server_hello);
            builder.force_signature_scheme(signature_scheme::ed25519);
            builder.set_flight_layout({{builder.flight().size(), answer.encrypted.front()}});
            builder.add_padding_records({}, {200});
        };
        return client_hello_action::select(selected);
    };
    const std::string message = "through the borrowed handshake";
    auto server = [&]() -> pace::task<void>
    {
        pace::tls::stream secure(co_await listener.accept(), listening);
        co_await secure.handshake();
        auto received = co_await pace::read_exact(secure, message.size());
        co_await pace::write(secure, received);
        co_await secure.shutdown_write();
    };
    auto client = [&]() -> pace::task<void>
    {
        auto tcp = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
        pace::tls::stream secure(std::move(tcp), reality_client(reality.certificate), {}, role::client);
        co_await secure.handshake("");
        co_await pace::write(secure, message);
        auto echoed = co_await pace::read_exact(secure, message.size());
        pace::test::require(pace::as_string_view(echoed) == message, "REALITY-style echo");
        std::array<std::byte, 1> last{};
        pace::test::require((co_await secure.read_some(last)) == 0, "REALITY-style close_notify");
        pace::test::require(secure.peer_certificates().front() == reality.certificate, "REALITY-style certificate");
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
    CHECK(answer.encrypted.size() == 1);
}
