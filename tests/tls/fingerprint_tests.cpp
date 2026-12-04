#include <pace/tls/fingerprint.hpp>
#include <pace/tls/session.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/handshake_fields.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>

#ifdef PACE_TEST_LIBSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
using namespace pace::tls;

std::string fixture(const char* name)
{
    std::ifstream in(pace::test::certificates() / name, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

config client_config()
{
    auto trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("ca.pem")).front());
    config result;
    result.trust = std::move(trust);
    return result;
}

// The certificate compression codecs this build decodes (the certificate_compression build option).
#ifdef PACE_TLS_CERTIFICATE_CODECS
const std::vector<std::uint16_t> compiled_codecs{PACE_TLS_CERTIFICATE_CODECS};
#else
const std::vector<std::uint16_t> compiled_codecs;
#endif

// Whether this build can send a template: it must decode every certificate compression codec offered.
bool decodable(const client_hello_template& layout)
{
    auto entry =
        std::ranges::find(layout.extensions, extension_type::compress_certificate, &client_hello_extension::type);
    return entry == layout.extensions.end()
           || std::ranges::all_of(entry->values, [](auto codec) { return wire::contains(compiled_codecs, codec); });
}

// A client sending `layout` with the presets' ALPN list, which applications set themselves.
config template_client(std::shared_ptr<const client_hello_template> layout)
{
    auto result = client_config();
    result.fingerprint = std::move(layout);
    result.alpn = {"h2", "http/1.1"};
    return result;
}

// A build without the codecs a preset offers refuses the preset and names the build option.
bool skip_undecodable(const std::shared_ptr<const client_hello_template>& layout)
{
    if (decodable(*layout))
    {
        return false;
    }
    CHECK_THROWS_WITH_AS(
        (void)session::client(template_client(layout), "localhost"),
        doctest::Contains("certificate_compression"),
        std::invalid_argument
    );
    return true;
}

// Chrome 155 without certificate compression, which every build can send.
client_hello_template portable_chrome()
{
    auto layout = *fingerprints::chrome_155();
    std::erase_if(
        layout.extensions,
        [](const auto& entry) { return entry.type == extension_type::compress_certificate; }
    );
    return layout;
}

std::shared_ptr<const credentials> server_identity()
{
    static const auto identity = []
    {
        auto key = fixture("localhost-key.pem");
        return std::make_shared<const credentials>(
            certificates_from_pem(fixture("localhost.pem")),
            bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
        );
    }();
    return identity;
}

config server_config()
{
    config result;
    result.identity = server_identity();
    return result;
}

std::uint16_t u16(bytes data, std::size_t at)
{
    return static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(data[at]) << 8) | std::to_integer<unsigned>(data[at + 1])
    );
}

bool grease_value(std::uint16_t value)
{
    return (value & 0x0f0f) == 0x0a0a && (value >> 8) == (value & 0xff);
}

struct hello_fields
{
    buffer random, session_id;
    std::vector<std::uint16_t> ciphers;
    std::vector<std::pair<std::uint16_t, buffer>> extensions;

    const buffer* find(std::uint16_t type) const
    {
        auto it = std::ranges::find(extensions, type, &std::pair<std::uint16_t, buffer>::first);
        return it == extensions.end() ? nullptr : &it->second;
    }

    std::vector<std::uint16_t> types() const
    {
        std::vector<std::uint16_t> result;
        for (const auto& entry : extensions)
        {
            result.push_back(grease_value(entry.first) ? 0x0a0a : entry.first);
        }
        return result;
    }
};

// A framed ClientHello handshake message.
hello_fields parse(bytes message)
{
    REQUIRE(message.size() > 4 + 2 + 32 + 1);
    REQUIRE(message[0] == std::byte{1});
    hello_fields hello;
    std::size_t at = 4 + 2;
    hello.random.assign(message.begin() + 6, message.begin() + 38);
    at += 32;
    hello.session_id.assign(
        message.begin() + static_cast<std::ptrdiff_t>(at + 1),
        message.begin() + static_cast<std::ptrdiff_t>(at + 1 + pace::test::octet(message[at]))
    );
    at += 1 + pace::test::octet(message[at]);
    const auto suites = u16(message, at);
    for (std::size_t i = 0; i < suites; i += 2)
    {
        hello.ciphers.push_back(u16(message, at + 2 + i));
    }
    at += 2 + suites;
    at += 1 + pace::test::octet(message[at]);
    const auto end = at + 2 + u16(message, at);
    REQUIRE(end == message.size());
    for (at += 2; at < end;)
    {
        const auto type = u16(message, at), size = u16(message, at + 2);
        hello.extensions.emplace_back(
            type,
            buffer(
                message.begin() + static_cast<std::ptrdiff_t>(at + 4),
                message.begin() + static_cast<std::ptrdiff_t>(at + 4 + size)
            )
        );
        at += 4 + size;
    }
    return hello;
}

std::vector<std::uint16_t> u16_list(const buffer& value, std::size_t prefix)
{
    std::vector<std::uint16_t> result;
    for (auto at = prefix; at + 1 < value.size(); at += 2)
    {
        result.push_back(u16(value, at));
    }
    return result;
}

std::string hex(std::uint16_t value)
{
    std::array<char, 5> text{};
    std::snprintf(text.data(), text.size(), "%04x", value);
    return text.data();
}

std::string truncated_sha256(const std::string& text)
{
    const auto hash = digest(hash::sha256, bytes(reinterpret_cast<const std::byte*>(text.data()), text.size()));
    std::string result;
    for (std::size_t i = 0; i < 6; ++i)
    {
        std::array<char, 3> pair{};
        std::snprintf(pair.data(), pair.size(), "%02x", hash[i]);
        result += pair.data();
    }
    return result;
}

std::string joined(const std::vector<std::uint16_t>& values)
{
    std::string result;
    for (auto value : values)
    {
        result += (result.empty() ? "" : ",") + hex(value);
    }
    return result;
}

// JA4 (FoxIO): t, version, SNI, cipher and extension counts and ALPN, then truncated SHA-256 of the sorted
// cipher suites and of the sorted extensions (without SNI and ALPN) followed by the signature algorithms.
// GREASE values are ignored throughout.
std::string ja4(const hello_fields& hello)
{
    auto real = [](const std::vector<std::uint16_t>& values)
    {
        std::vector<std::uint16_t> result;
        std::ranges::copy_if(values, std::back_inserter(result), [](auto value) { return !grease_value(value); });
        return result;
    };
    std::string version = "12";
    if (const auto* versions = hello.find(43))
    {
        const auto offered = real(u16_list(*versions, 1));
        const auto highest = *std::ranges::max_element(offered);
        version = highest == 0x0304 ? "13" : "12";
    }
    std::string alpn = "00";
    if (const auto* protocols = hello.find(16))
    {
        const auto first = pace::test::text(std::span(*protocols).subspan(3, pace::test::octet((*protocols)[2])));
        alpn = {first.front(), first.back()};
    }
    std::vector<std::uint16_t> types;
    for (const auto& [type, value] : hello.extensions)
    {
        types.push_back(type);
    }
    auto ciphers = real(hello.ciphers);
    auto extensions = real(types);
    std::array<char, 16> counts{};
    std::snprintf(counts.data(), counts.size(), "%02zu%02zu", ciphers.size(), extensions.size());
    std::ranges::sort(ciphers);
    std::erase_if(extensions, [](auto type) { return type == 0 || type == 16; });
    std::ranges::sort(extensions);
    auto tail = joined(extensions);
    if (const auto* signatures = hello.find(13))
    {
        tail += "_" + joined(real(u16_list(*signatures, 2)));
    }
    return std::string("t") + version + (hello.find(0) ? "d" : "i") + counts.data() + alpn + "_"
           + truncated_sha256(joined(ciphers)) + "_" + truncated_sha256(tail);
}

struct preset
{
    const char* name;
    std::shared_ptr<const client_hello_template> (*make)();
    const char* ja4;
};

const std::array presets{
    preset{"chrome_155", fingerprints::chrome_155, "t13d1517h2_8daaf6152771_cb7bf5808d99"},
    preset{"chrome_133", fingerprints::chrome_133, "t13d1516h2_8daaf6152771_d8a2da3f94cd"},
    preset{"chrome_131", fingerprints::chrome_131, "t13d1516h2_8daaf6152771_02713d6af862"},
    preset{"firefox_148", fingerprints::firefox_148, "t13d1715h2_5b57614c22b0_a54fffd0eb61"},
    preset{"safari_26_3", fingerprints::safari_26_3, "t13d2013h2_a09f3c656075_7f0f34a4126d"},
    preset{"safari_16_0", fingerprints::safari_16_0, "t13d2014h2_a09f3c656075_14788d8d241b"},
    preset{"ios_14", fingerprints::ios_14, "t13d2613h2_2802a3db6c62_845d286b0d67"},
    preset{"edge_106", fingerprints::edge_106, "t13d1516h2_8daaf6152771_e5627efa2ab1"},
};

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

// The ClientHello a server receives, captured by select_identity.
struct captured_hello
{
    buffer message;

    void attach(config& server)
    {
        server.select_identity = [this](std::string_view, bytes hello)
        {
            message.assign(hello.begin(), hello.end());
            return server_identity();
        };
    }
};

hello_fields capture(const client_hello_template& layout, buffer* message = nullptr)
{
    auto cc = template_client(std::make_shared<const client_hello_template>(layout));
    auto sc = server_config();
    captured_hello hello;
    hello.attach(sc);
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    REQUIRE(connect(client, server));
    if (message)
    {
        *message = hello.message;
    }
    return parse(hello.message);
}

std::vector<std::uint16_t> template_types(const client_hello_template& layout)
{
    std::vector<std::uint16_t> result;
    for (const auto& entry : layout.extensions)
    {
        result.push_back(static_cast<std::uint16_t>(entry.type));
    }
    return result;
}

std::span<const std::byte, 32> key32(const secret_buffer& key)
{
    REQUIRE(key.size() == 32);
    return std::span<const std::byte, 32>(key.data(), 32);
}

// REALITY-style client authentication: a token sealed into the session ID under a key from
// ECDH(client X25519 share, server static key), with the ClientHello (session ID zeroed) as AAD.
secret_buffer reality_key(const secret_buffer& shared, bytes random)
{
    auto prk = hkdf_extract(hash::sha256, random.first(20), shared);
    return hkdf_expand(hash::sha256, prk, bytes(reinterpret_cast<const std::byte*>("REALITY"), 7), 32);
}

void seal_token(
    client_hello_builder& hello,
    bytes server_public,
    const std::array<std::byte, 16>& token,
    named_group share = named_group::x25519
)
{
    const auto local = hello.ephemeral_private_key(share);
    const auto key = reality_key(x25519_shared(key32(local), server_public), hello.random());
    hello.resize_session_id(32);
    const auto aad = hello.serialized_without_session_id();
    buffer packet(token.begin(), token.end());
    packet.resize(32);
    aead sealer(cipher::aes_256_gcm, direction::encrypt, key);
    sealer.seal(hello.random().last<12>(), aad, packet);
    std::ranges::copy(packet, hello.mutable_session_id().begin());
}

std::optional<std::array<std::byte, 16>> open_token(bytes message, std::span<const std::byte, 32> server_private)
{
    const auto parsed = parse_client_hello(message);
    const auto share = std::ranges::find(parsed.key_shares, std::uint16_t{29}, &client_hello_key_share::group);
    if (share == parsed.key_shares.end() || parsed.session_id.size() != 32)
    {
        return std::nullopt;
    }
    const bytes public_key(reinterpret_cast<const std::byte*>(share->key_exchange.data()), 32);
    const auto random = message.subspan(6, 32);
    const auto key = reality_key(x25519_shared(server_private, public_key), random);
    buffer aad(message.begin(), message.end());
    std::fill_n(aad.begin() + 39, 32, std::byte{0});
    buffer packet(message.begin() + 39, message.begin() + 71);
    aead opener(cipher::aes_256_gcm, direction::decrypt, key);
    if (!opener.open(std::span<const std::byte, 12>(random.last(12)), aad, packet))
    {
        return std::nullopt;
    }
    std::array<std::byte, 16> token{};
    std::copy_n(packet.begin(), token.size(), token.begin());
    return token;
}
} // namespace

TEST_CASE("browser fingerprints reproduce the reference JA4 and extension order")
{
    for (const auto& entry : presets)
    {
        CAPTURE(entry.name);
        const auto layout = entry.make();
        if (skip_undecodable(layout))
        {
            continue;
        }
        std::set<std::vector<std::uint16_t>> orders;
        for (int round = 0; round < 8; ++round)
        {
            const auto hello = capture(*layout);
            CHECK(ja4(hello) == entry.ja4);
            CHECK(hello.session_id.size() == 32);
            const auto wire = hello.types();
            auto expected = template_types(*layout);
            if (!hello.find(21))
            {
                std::erase(expected, std::uint16_t{21});
            }
            if (layout->shuffle_extensions)
            {
                REQUIRE(wire.size() == expected.size());
                CHECK(wire.front() == 0x0a0a);
                CHECK(wire.back() == 0x0a0a);
                CHECK(std::multiset(wire.begin(), wire.end()) == std::multiset(expected.begin(), expected.end()));
                orders.insert(wire);
            }
            else
            {
                CHECK(wire == expected);
            }
            // GREASE: one value per list, a group value shared by both group lists and distinct extensions.
            std::vector<std::uint16_t> grease_extensions;
            for (const auto& [type, value] : hello.extensions)
            {
                if (grease_value(type))
                {
                    grease_extensions.push_back(type);
                }
            }
            if (grease_extensions.size() == 2)
            {
                CHECK(grease_extensions[0] != grease_extensions[1]);
            }
            const auto groups = u16_list(*hello.find(10), 2);
            const auto* shares = hello.find(51);
            REQUIRE(shares);
            if (grease_value(groups.front()))
            {
                CHECK(u16(*shares, 2) == groups.front());
                CHECK(u16(*shares, 4) == 1);
            }
            if (layout->share_hybrid_x25519)
            {
                // Firefox sends the X25519 component of its hybrid share as the X25519 share.
                REQUIRE(u16(*shares, 2) == 0x11ec);
                REQUIRE(u16(*shares, 4) == 1216);
                REQUIRE(u16(*shares, 6 + 1216) == 0x001d);
                CHECK(
                    std::equal(shares->begin() + 6 + 1216 - 32, shares->begin() + 6 + 1216, shares->begin() + 10 + 1216)
                );
            }
        }
        if (layout->shuffle_extensions)
        {
            CHECK(orders.size() > 1);
        }
    }
}

TEST_CASE("Chrome 155 matches its captured ClientHello apart from random values")
{
    if (skip_undecodable(fingerprints::chrome_155()))
    {
        return;
    }
    const auto hello = capture(*fingerprints::chrome_155());
    CHECK(hello.ciphers.size() == 16);
    CHECK(*hello.find(0x002d) == pace::test::bytes_of(1, 1));
    CHECK(*hello.find(0x001b) == pace::test::bytes_of(2, 0, 2));
    CHECK(*hello.find(0x44cd) == pace::test::bytes_of(0, 3, 2, 'h', '2'));
    CHECK(*hello.find(0xff01) == pace::test::bytes_of(0));
    CHECK(*hello.find(0x0005) == pace::test::bytes_of(1, 0, 0, 0, 0));
    const auto& anchors = *hello.find(0xca34);
    CHECK(anchors.size() == 186);
    CHECK(u16(anchors, 0) == 184);
    const auto& ech = *hello.find(0xfe0d);
    REQUIRE(ech.size() > 8);
    CHECK(ech[0] == std::byte{0});
    CHECK(u16(ech, 1) == 1);
    CHECK(u16(ech, 3) == 1);
    CHECK(u16(ech, 6) == 32);
    const auto payload = u16(ech, 8 + 32);
    CHECK((payload == 144 || payload == 176 || payload == 208 || payload == 240));
    CHECK(hello.find(51)->size() == 1263);
    CHECK_FALSE(hello.find(21));
}

TEST_CASE("browser fingerprints complete TLS 1.3 and TLS 1.2 handshakes with a PACE server")
{
    for (const auto& entry : presets)
    {
        for (auto version : {protocol_version::tls13, protocol_version::tls12})
        {
            for (const auto* protocol : {"h2", "http/1.1"})
            {
                CAPTURE(entry.name);
                CAPTURE(protocol);
                CAPTURE(version == protocol_version::tls13);
                if (skip_undecodable(entry.make()))
                {
                    continue;
                }
                auto cc = template_client(entry.make());
                auto sc = server_config();
                sc.version = version;
                sc.alpn = {protocol};
                auto client = session::client(cc, "localhost");
                auto server = session::server(sc);
                REQUIRE(connect(client, server));
                CHECK(client.selected_protocol() == protocol);
                CHECK(client.peer_verified());
                exchange_records(client, server);
            }
        }
    }
}

TEST_CASE("a fingerprint takes ALPN from the configuration and the record size limit from its own field")
{
    auto layout = portable_chrome();
    layout.extensions.insert(layout.extensions.end() - 2, {extension_type::record_size_limit, {}, {}, {}, 1024});
    const auto shared = std::make_shared<const client_hello_template>(layout);
    auto cc = client_config();
    cc.fingerprint = shared;
    // The template's ALPN list is not used silently: the application chooses its protocols.
    CHECK_THROWS_WITH_AS(
        (void)session::client(cc, "localhost"),
        doctest::Contains("config.alpn"),
        std::invalid_argument
    );
    cc.alpn = {"http/1.1"};
    cc.record_size_limit = 2048;
    CHECK_THROWS_AS((void)session::client(cc, "localhost"), std::invalid_argument);
    cc.record_size_limit = 0;
    {
        // record_size_limit uses its own field; `values` does not apply to it.
        auto misuse = layout;
        auto entry =
            std::ranges::find(misuse.extensions, extension_type::record_size_limit, &client_hello_extension::type);
        entry->values = {1024};
        entry->record_size_limit = 0;
        auto other = cc;
        other.fingerprint = std::make_shared<const client_hello_template>(misuse);
        other.record_size_limit = 1024;
        CHECK_THROWS_AS((void)session::client(other, "localhost"), std::invalid_argument);
    }
    auto sc = server_config();
    sc.alpn = {"h2", "http/1.1"};
    captured_hello hello;
    hello.attach(sc);
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    REQUIRE(connect(client, server));
    CHECK(client.selected_protocol() == "http/1.1");
    const auto sent = parse(hello.message);
    CHECK(*sent.find(16) == pace::test::bytes_of(0, 9, 8, 'h', 't', 't', 'p', '/', '1', '.', '1'));
    CHECK(*sent.find(28) == pace::test::bytes_of(4, 0));
    exchange_records(client, server);
}

TEST_CASE("fingerprint templates are validated against the configuration")
{
    const auto base = portable_chrome();
    auto rejects = [](client_hello_template layout, auto adjust)
    {
        auto cc = template_client(std::make_shared<const client_hello_template>(std::move(layout)));
        adjust(cc);
        CHECK_THROWS_AS((void)session::client(cc, "localhost"), std::invalid_argument);
    };
    auto unchanged = [](config&) {};
    auto without = [&](extension_type type)
    {
        auto layout = base;
        std::erase_if(layout.extensions, [type](const auto& entry) { return entry.type == type; });
        return layout;
    };
    auto with_values = [&](extension_type type, std::vector<std::uint16_t> values)
    {
        auto layout = base;
        std::ranges::find(layout.extensions, type, &client_hello_extension::type)->values = std::move(values);
        return layout;
    };
    for (auto type :
         {extension_type::key_share,
          extension_type::supported_versions,
          extension_type::supported_groups,
          extension_type::signature_algorithms,
          extension_type::server_name})
    {
        CAPTURE(static_cast<int>(type));
        rejects(without(type), unchanged);
    }
    rejects(with_values(extension_type::key_share, {0x0019}), unchanged);
    {
        auto layout = with_values(extension_type::supported_groups, {grease, 0x11ec, 0x001d});
        std::ranges::find(layout.extensions, extension_type::key_share, &client_hello_extension::type)->values = {
            0x0017
        };
        rejects(layout, unchanged); // A P-256 share outside supported_groups.
    }
    rejects(with_values(extension_type::key_share, {0x001d, 0x001d}), unchanged);
    rejects(with_values(extension_type::supported_versions, {0x0303}), unchanged);
    rejects(with_values(extension_type::supported_versions, {grease, 0x0304}), unchanged);
    rejects(with_values(extension_type::signature_algorithms, {0x0401, 0x0601}), unchanged);
    rejects(without(extension_type::extended_master_secret), unchanged);
    rejects(with_values(extension_type::psk_key_exchange_modes, {0}), unchanged);
    rejects(base, [](config& cc) { cc.alpn.clear(); });
    rejects(base, [](config& cc) { cc.record_size_limit = 4096; });
    rejects(base, [](config& cc) { cc.groups = {named_group::x25519, named_group::p256, named_group::p384}; });
    rejects(base, [](config& cc) { cc.groups = {named_group::x25519}; });
    rejects(base, [](config& cc) { cc.version = protocol_version::tls12; });
    rejects(without(extension_type::status_request), [](config& cc) { cc.request_ocsp = true; });
    {
        auto layout = base;
        layout.cipher_suites = {0xc02b, 0xc02f};
        rejects(layout, unchanged);
        layout.cipher_suites = {0x1301, 0xc02b};
        rejects(layout, [](config& cc) { cc.tls13_ciphers = {cipher::chacha20_poly1305}; });
    }
    {
        auto layout = base;
        layout.extensions.push_back({extension_type::server_name, {}, {}, {}});
        rejects(layout, unchanged);
    }
    {
        auto layout = base;
        layout.extensions.insert(layout.extensions.begin(), {extension_type::pre_shared_key, {}, {}, {}});
        rejects(layout, unchanged);
    }
    {
        auto layout = base;
        layout.extensions.push_back({static_cast<extension_type>(44), {}, {}, {}});
        rejects(layout, unchanged);
    }
    {
        auto layout = base;
        layout.extensions.push_back({extension_type::grease, {}, {}, {}});
        rejects(layout, unchanged); // A third GREASE extension.
    }
    {
        auto layout = base;
        layout.share_hybrid_x25519 = true;
        std::ranges::find(layout.extensions, extension_type::key_share, &client_hello_extension::type)->values = {
            0x11ec
        };
        rejects(layout, unchanged);
    }
    {
        // Without TLS 1.2 in supported_versions, only a TLS 1.3 configuration accepts the template.
        auto layout = with_values(extension_type::supported_versions, {grease, 0x0304});
        auto cc = template_client(std::make_shared<const client_hello_template>(layout));
        cc.version = protocol_version::tls13;
        auto client = session::client(cc, "localhost");
        auto server = session::server(server_config());
        CHECK(connect(client, server));
    }
    {
        std::array<std::byte, 32> sk{};
        random_bytes(sk);
        ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, sk)};
        rejects(
            without(extension_type::encrypted_client_hello),
            [&](config& cc) { cc.ech_configs = ech_config_list(keys); }
        );
    }
    // QUIC ClientHellos follow RFC 9001 and carry no session ID, so neither templates nor the hook apply.
    auto quic = client_config();
    quic.alpn = {"h3"};
    quic.fingerprint = std::make_shared<const client_hello_template>(base);
    CHECK_THROWS_AS((void)handshake13::client(quic, "localhost", buffer{}), std::invalid_argument);
    quic.fingerprint.reset();
    quic.finalize_client_hello = [](client_hello_builder&) {};
    CHECK_THROWS_AS((void)handshake13::client(quic, "localhost", buffer{}), std::invalid_argument);
}

TEST_CASE("a REALITY-style session ID authenticates the client to the server's select_identity")
{
    std::array<std::byte, 32> server_private{};
    random_bytes(server_private);
    const auto server_public = x25519_public(server_private);
    std::array<std::byte, 16> token{};
    random_bytes(token);
    for (const auto& entry : presets)
    {
        CAPTURE(entry.name);
        if (skip_undecodable(entry.make()))
        {
            continue;
        }
        auto cc = template_client(entry.make());
        unsigned calls = 0;
        cc.finalize_client_hello = [&](client_hello_builder& hello)
        {
            ++calls;
            CHECK_FALSE(hello.hello_retried());
            // The private keys belong to the offered shares, including the hybrid share's X25519 component.
            for (auto g : hello.key_share_groups())
            {
                const auto share = hello.key_share(g);
                const auto local = hello.ephemeral_private_key(g);
                if (g == named_group::x25519 || g == named_group::x25519_mlkem768)
                {
                    const auto derived = x25519_public(key32(local));
                    CHECK(std::equal(derived.begin(), derived.end(), share.end() - 32));
                }
                else
                {
                    CHECK(local.size() == 32);
                }
            }
            const auto before = parse(hello.serialized_without_session_id());
            CHECK(before.session_id == buffer(32));
            seal_token(hello, server_public, token);
        };
        auto sc = server_config();
        std::optional<std::array<std::byte, 16>> recovered;
        buffer wire;
        sc.select_identity = [&](std::string_view, bytes message)
        {
            wire.assign(message.begin(), message.end());
            recovered = open_token(message, server_private);
            return recovered ? server_identity() : nullptr;
        };
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        REQUIRE(connect(client, server));
        CHECK(calls == 1);
        REQUIRE(recovered.has_value());
        CHECK(*recovered == token);
        exchange_records(client, server);

        // Any change to the authenticated ClientHello, or another server key, fails the check.
        for (std::size_t offset : {std::size_t{40}, std::size_t{20}, wire.size() - 1})
        {
            auto tampered = wire;
            tampered[offset] ^= std::byte{1};
            CHECK_FALSE(open_token(tampered, server_private).has_value());
        }
        std::array<std::byte, 32> other{};
        random_bytes(other);
        CHECK_FALSE(open_token(wire, other).has_value());
    }
}

TEST_CASE("a server rejects a ClientHello whose REALITY-style token fails to open")
{
    std::array<std::byte, 32> server_private{};
    random_bytes(server_private);
    std::array<std::byte, 32> wrong_private{};
    random_bytes(wrong_private);
    const auto wrong_public = x25519_public(wrong_private);
    auto cc = template_client(std::make_shared<const client_hello_template>(portable_chrome()));
    cc.finalize_client_hello = [&](client_hello_builder& hello) { seal_token(hello, wrong_public, {}); };
    auto sc = server_config();
    sc.select_identity = [&](std::string_view, bytes message)
    { return open_token(message, server_private) ? server_identity() : nullptr; };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    CHECK_THROWS((void)server.receive(client.start()));
}

TEST_CASE("the ClientHello hook runs again after HelloRetryRequest with the first random and session ID fixed")
{
    std::array<std::byte, 32> server_private{};
    random_bytes(server_private);
    const auto server_public = x25519_public(server_private);
    std::array<std::byte, 16> token{};
    random_bytes(token);
    // Offer only the hybrid share; a server without the hybrid group asks for X25519.
    auto layout = portable_chrome();
    std::ranges::find(layout.extensions, extension_type::key_share, &client_hello_extension::type)->values = {
        grease,
        0x11ec
    };
    auto cc = template_client(std::make_shared<const client_hello_template>(layout));
    std::vector<std::vector<named_group>> calls;
    buffer first_random, first_session_id;
    cc.finalize_client_hello = [&](client_hello_builder& hello)
    {
        calls.push_back(hello.key_share_groups());
        CHECK(hello.hello_retried() == (calls.size() == 2));
        if (hello.hello_retried())
        {
            // The token is bound to the first ClientHello: RFC 8446 keeps its random and session ID.
            CHECK(std::ranges::equal(hello.random(), first_random));
            CHECK(std::ranges::equal(hello.session_id(), first_session_id));
            CHECK_THROWS_AS((void)hello.mutable_random(), std::logic_error);
            CHECK_THROWS_AS((void)hello.mutable_session_id(), std::logic_error);
            CHECK_THROWS_AS(hello.resize_session_id(32), std::logic_error);
            // The new share is available; the hybrid share of the first ClientHello is gone.
            const auto share = hello.key_share(named_group::x25519);
            const auto derived = x25519_public(key32(hello.ephemeral_private_key(named_group::x25519)));
            CHECK(std::ranges::equal(derived, share));
            CHECK_THROWS_AS((void)hello.ephemeral_private_key(named_group::x25519_mlkem768), std::invalid_argument);
            const auto aad = parse(hello.serialized_without_session_id());
            CHECK(u16(*aad.find(51), 0) == 2 + 2 + 32);
            CHECK(aad.find(44)); // The cookie is present before the hook runs.
            return;
        }
        // The first ClientHello has only the hybrid share; its X25519 component carries the token.
        seal_token(hello, server_public, token, named_group::x25519_mlkem768);
        first_random.assign(hello.random().begin(), hello.random().end());
        first_session_id.assign(hello.session_id().begin(), hello.session_id().end());
    };
    auto sc = server_config();
    sc.groups = {named_group::x25519, named_group::p256, named_group::p384};
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    REQUIRE(connect(client, server));
    REQUIRE(calls.size() == 2);
    CHECK(calls[0] == std::vector{named_group::x25519_mlkem768});
    CHECK(calls[1] == std::vector{named_group::x25519});
    CHECK(client.hello_retried());
    exchange_records(client, server);

    // A hook that changes the session ID anyway fails the handshake with internal_error.
    cc.finalize_client_hello = [](client_hello_builder& hello)
    {
        if (hello.hello_retried())
        {
            auto fixed = hello.session_id();
            const_cast<std::byte&>(fixed.front()) ^= std::byte{1};
        }
    };
    auto changed = session::client(cc, "localhost");
    auto retrying = session::server(sc);
    auto retry = retrying.receive(changed.start()).outbound;
    CHECK_THROWS_AS((void)changed.receive(retry), std::logic_error);
    CHECK(changed.take_pending_alert() == pace::test::bytes_of(21, 3, 3, 0, 2, 2, 80));
}

TEST_CASE("finalize_client_hello requires TLS 1.3 over TCP")
{
    auto cc = client_config();
    cc.finalize_client_hello = [](client_hello_builder&) {};
    cc.version = protocol_version::tls12;
    CHECK_THROWS_AS((void)session::client(cc, "localhost"), std::invalid_argument);
    cc.version = protocol_version::automatic;
    CHECK_NOTHROW((void)session::client(cc, "localhost"));
}

TEST_CASE("the ClientHello hook works without a template and sees the encrypted inner hello with ECH")
{
    std::array<std::byte, 32> server_private{};
    random_bytes(server_private);
    const auto server_public = x25519_public(server_private);
    std::array<std::byte, 16> token{};
    random_bytes(token);
    std::array<std::byte, 32> ech_private{};
    random_bytes(ech_private);
    ech_keys keys{std::make_shared<ech_key>(9, "public.example", 64, ech_private)};
    for (bool use_template : {false, true})
    {
        for (bool use_ech : {false, true})
        {
            CAPTURE(use_template);
            CAPTURE(use_ech);
            auto cc = client_config();
            if (use_template)
            {
                cc = template_client(std::make_shared<const client_hello_template>(portable_chrome()));
            }
            if (use_ech)
            {
                cc.ech_configs = ech_config_list(keys);
            }
            std::string hook_name;
            cc.finalize_client_hello = [&](client_hello_builder& hello)
            {
                const auto inner = parse(hello.serialized_without_session_id());
                const auto& sni = *inner.find(0);
                hook_name = pace::test::text(std::span(sni).subspan(5));
                seal_token(hello, server_public, token);
            };
            auto sc = server_config();
            sc.decryption_keys = keys;
            std::optional<std::array<std::byte, 16>> recovered;
            sc.select_identity = [&](std::string_view, bytes message)
            {
                recovered = open_token(message, server_private);
                return recovered ? server_identity() : nullptr;
            };
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            auto flight = client.start();
            // The record header precedes the wire ClientHello.
            const auto outer = parse(bytes(flight).subspan(5));
            const auto& outer_sni = *outer.find(0);
            CHECK(pace::test::text(std::span(outer_sni).subspan(5)) == (use_ech ? "public.example" : "localhost"));
            if (use_template)
            {
                // The public ClientHello follows the template too, including its ALPN and ALPS.
                CHECK(outer.find(16));
                CHECK(outer.find(0x44cd));
                CHECK(grease_value(outer.extensions.front().first));
                CHECK(grease_value(outer.extensions.back().first));
            }
            for (int i = 0; i < 6 && !flight.empty(); ++i)
            {
                flight = client.receive(server.receive(flight).outbound).outbound;
            }
            REQUIRE(client.connected());
            CHECK(client.ech_accepted() == use_ech);
            CHECK(hook_name == "localhost");
            REQUIRE(recovered.has_value());
            CHECK(*recovered == token);
            exchange_records(client, server);
        }
    }
}

namespace
{
std::optional<wire::alert_description> alert_of(const std::function<void()>& call)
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

constexpr auto retry_random = pace::test::octets(
    0xcf,
    0x21,
    0xad,
    0x74,
    0xe5,
    0x9a,
    0x61,
    0x11,
    0xbe,
    0x1d,
    0x8c,
    0x02,
    0x1e,
    0x65,
    0xb8,
    0x91,
    0xc2,
    0xa2,
    0x11,
    0x16,
    0x7a,
    0xbb,
    0x8c,
    0x5e,
    0x07,
    0x9e,
    0x09,
    0xe2,
    0xc8,
    0xa8,
    0x33,
    0x9c
);

// A TLS 1.3 ServerHello or HelloRetryRequest answering `client_hello` with `suite` and `named_group`.
buffer server_hello(bytes client_hello, std::uint16_t suite, std::uint16_t named_group, bool retry)
{
    const auto parsed = parse(client_hello);
    auto body = pace::test::bytes_of(3, 3);
    if (retry)
    {
        wire::append(body, retry_random);
    }
    else
    {
        body.resize(body.size() + 32, std::byte{7});
    }
    wire::vector(body, 1, parsed.session_id);
    wire::integer(body, 2, suite);
    body.push_back(std::byte{0});
    buffer extensions;
    wire::extension(extensions, 43, pace::test::bytes_of(3, 4));
    buffer share;
    wire::integer(share, 2, named_group);
    if (!retry)
    {
        wire::vector(share, 2, buffer(32, std::byte{9}));
    }
    wire::extension(extensions, 51, share);
    wire::vector(body, 2, extensions);
    return wire::framed(2, body);
}

client_hello_template with_extension(client_hello_template layout, client_hello_extension entry)
{
    layout.extensions.insert(layout.extensions.end() - 2, std::move(entry));
    return layout;
}
} // namespace

TEST_CASE("a template must offer only certificate compression codecs that the build decodes")
{
    for (std::uint16_t codec : {1, 2, 3})
    {
        CAPTURE(codec);
        auto cc = template_client(
            std::make_shared<const client_hello_template>(
                with_extension(portable_chrome(), {extension_type::compress_certificate, {codec}, {}, {}, 0})
            )
        );
        if (wire::contains(compiled_codecs, codec))
        {
            CHECK_NOTHROW((void)session::client(cc, "localhost"));
        }
        else
        {
            CHECK_THROWS_WITH_AS(
                (void)session::client(cc, "localhost"),
                doctest::Contains("certificate_compression"),
                std::invalid_argument
            );
        }
    }
    auto cc = template_client(
        std::make_shared<const client_hello_template>(
            with_extension(portable_chrome(), {extension_type::compress_certificate, {4}, {}, {}, 0})
        )
    );
    CHECK_THROWS_AS((void)session::client(cc, "localhost"), std::invalid_argument);
}

TEST_CASE("PACE's own ClientHello offers the compiled certificate compression codecs in preference order")
{
    auto client = session::client(client_config(), "localhost");
    const auto record = client.start();
    const auto hello = parse(bytes(record).subspan(5));
    if (compiled_codecs.empty())
    {
        CHECK_FALSE(hello.find(27));
        return;
    }
    auto expected = pace::test::bytes_of(2 * compiled_codecs.size());
    for (auto codec : compiled_codecs)
    {
        wire::integer(expected, 2, codec);
    }
    REQUIRE(hello.find(27));
    CHECK(*hello.find(27) == expected);
}

TEST_CASE("a template offers a PSK only with psk_dhe_ke")
{
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    captured_hello hello;
    hello.attach(sc);
    auto cc = template_client(std::make_shared<const client_hello_template>(portable_chrome()));
    std::shared_ptr<const session_ticket> ticket;
    cc.on_ticket = [&](std::shared_ptr<const session_ticket> value) { ticket = std::move(value); };
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        REQUIRE(connect(client, server));
        exchange_records(client, server);
    }
    REQUIRE(ticket);
    cc.resume = ticket;
    auto offers_psk = [&](client_hello_template layout)
    {
        cc.fingerprint = std::make_shared<const client_hello_template>(std::move(layout));
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        REQUIRE(connect(client, server));
        return parse(hello.message).find(41) != nullptr;
    };
    CHECK(offers_psk(portable_chrome()));
    auto without_modes = portable_chrome();
    std::erase_if(
        without_modes.extensions,
        [](const auto& entry) { return entry.type == extension_type::psk_key_exchange_modes; }
    );
    CHECK_FALSE(offers_psk(without_modes));
    auto ke_only = portable_chrome();
    std::ranges::find(ke_only.extensions, extension_type::psk_key_exchange_modes, &client_hello_extension::type)
        ->values = {0};
    cc.fingerprint = std::make_shared<const client_hello_template>(ke_only);
    CHECK_THROWS_AS((void)session::client(cc, "localhost"), std::invalid_argument);
}

TEST_CASE("a client answers a server's choice of an offered but unsupported group or suite with handshake_failure")
{
    // P-521 (0x0019) and TLS_AES_128_CCM_SHA256 (0x1304) are offered but not implemented.
    auto layout = portable_chrome();
    auto groups = std::ranges::find(layout.extensions, extension_type::supported_groups, &client_hello_extension::type);
    groups->values.push_back(0x0019);
    layout.cipher_suites.push_back(0x1304);
    const auto cc = template_client(std::make_shared<const client_hello_template>(layout));
    auto answer = [&](std::uint16_t suite, std::uint16_t named_group, bool retry)
    {
        auto client = handshake13::client(cc, "localhost");
        const auto hello = client.start();
        const auto reply = server_hello(hello.data, suite, named_group, retry);
        return alert_of([&] { (void)client.receive(encryption_level::initial, reply); });
    };
    CHECK(answer(0x1301, 0x0019, true) == wire::alert_description::handshake_failure);
    CHECK(answer(0x1301, 0x001e, true) == wire::alert_description::illegal_parameter); // X448 was not offered.
    CHECK(answer(0x1301, 0x001d, true) == wire::alert_description::illegal_parameter); // It already has a share.
    CHECK(answer(0x1304, 0x001d, false) == wire::alert_description::handshake_failure);
    // A TLS 1.2 suite in a TLS 1.3 ServerHello, though the template offers it for TLS 1.2.
    CHECK(answer(0xc02b, 0x001d, false) == wire::alert_description::illegal_parameter);
    CHECK(answer(0x1305, 0x001d, false) == wire::alert_description::illegal_parameter);
}

#ifdef PACE_TEST_LIBSSL
namespace
{
struct libssl_server
{
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx{SSL_CTX_new(TLS_method()), SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};

    libssl_server(bool tls12, const char* ciphers = nullptr)
    {
        REQUIRE(ctx);
        const int version = tls12 ? TLS1_2_VERSION : TLS1_3_VERSION;
        REQUIRE(SSL_CTX_set_min_proto_version(ctx.get(), version) == 1);
        REQUIRE(SSL_CTX_set_max_proto_version(ctx.get(), version) == 1);
        if (ciphers)
        {
            REQUIRE(SSL_CTX_set_cipher_list(ctx.get(), ciphers) == 1);
        }
        const auto dir = pace::test::certificates();
        REQUIRE(SSL_CTX_use_certificate_chain_file(ctx.get(), (dir / "localhost.pem").string().c_str()) == 1);
        REQUIRE(
            SSL_CTX_use_PrivateKey_file(ctx.get(), (dir / "localhost-key.pem").string().c_str(), SSL_FILETYPE_PEM) == 1
        );
        SSL_CTX_set_alpn_select_cb(
            ctx.get(),
            [](SSL*, const unsigned char** out, unsigned char* out_size, const unsigned char* in, unsigned size, void*)
            {
                for (unsigned i = 0; i < size; i += 1 + in[i])
                {
                    if (in[i] == 2 && i + 2 < size && in[i + 1] == 'h' && in[i + 2] == '2')
                    {
                        *out = in + i + 1;
                        *out_size = 2;
                        return SSL_TLSEXT_ERR_OK;
                    }
                }
                return SSL_TLSEXT_ERR_NOACK;
            },
            nullptr
        );
        ssl.reset(SSL_new(ctx.get()));
        REQUIRE(ssl);
        SSL_set_bio(ssl.get(), BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
        SSL_set_accept_state(ssl.get());
    }

    void put(bytes data)
    {
        if (!data.empty())
        {
            REQUIRE(
                BIO_write(SSL_get_rbio(ssl.get()), data.data(), static_cast<int>(data.size()))
                == static_cast<int>(data.size())
            );
        }
    }

    buffer take()
    {
        auto* bio = SSL_get_wbio(ssl.get());
        buffer result(BIO_ctrl_pending(bio));
        if (!result.empty())
        {
            REQUIRE(BIO_read(bio, result.data(), static_cast<int>(result.size())) == static_cast<int>(result.size()));
        }
        return result;
    }

    // Run the handshake; returns false when the native client failed.
    bool handshake(session& client)
    {
        put(client.start());
        for (unsigned i = 0; i < 12 && !(client.connected() && SSL_is_init_finished(ssl.get())); ++i)
        {
            (void)SSL_do_handshake(ssl.get());
            auto input = take();
            if (input.empty())
            {
                continue;
            }
            try
            {
                put(client.receive(input).outbound);
            }
            catch (const std::system_error&)
            {
                return false;
            }
        }
        return client.connected() && SSL_is_init_finished(ssl.get());
    }
};
} // namespace

TEST_CASE("browser fingerprints interoperate with libssl TLS 1.3 and TLS 1.2 servers")
{
    for (const auto& entry : presets)
    {
        for (bool tls12 : {false, true})
        {
            CAPTURE(entry.name);
            CAPTURE(tls12);
            if (skip_undecodable(entry.make()))
            {
                continue;
            }
            auto cc = template_client(entry.make());
            libssl_server server(
                tls12,
                tls12 ? "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-CHACHA20-POLY1305" : nullptr
            );
            auto client = session::client(cc, "localhost");
            INFO(std::string(ERR_error_string(ERR_peek_last_error(), nullptr)));
            REQUIRE(server.handshake(client));
            CHECK(client.selected_protocol() == "h2");
            const auto ping = pace::test::bytes_of(4, 5, 6);
            server.put(client.write(ping));
            std::array<std::byte, 8> got{};
            CHECK(SSL_read(server.ssl.get(), got.data(), got.size()) == 3);
        }
    }
}

TEST_CASE("a fingerprint fails with handshake_failure when the server picks an offered suite PACE lacks")
{
    // Safari offers ECDHE-ECDSA-AES128-SHA (0xc009), which PACE does not implement.
    if (skip_undecodable(fingerprints::safari()))
    {
        return;
    }
    auto cc = template_client(fingerprints::safari());
    libssl_server server(true, "ECDHE-ECDSA-AES128-SHA");
    auto client = session::client(cc, "localhost");
    CHECK_FALSE(server.handshake(client));
    CHECK(client.take_pending_alert() == pace::test::bytes_of(21, 3, 3, 0, 2, 2, 40));
}

#ifdef OPENSSL_IS_AWSLC
TEST_CASE("a Chrome fingerprint negotiates ALPS with a BoringSSL-family server and sends its settings")
{
    for (auto make : {fingerprints::chrome_131, fingerprints::chrome_133, fingerprints::chrome_155})
    {
        if (skip_undecodable(make()))
        {
            continue;
        }
        auto layout = *make();
        auto alps = std::ranges::find_if(
            layout.extensions,
            [](const auto& entry)
            {
                return entry.type == extension_type::application_settings
                       || entry.type == extension_type::application_settings_old;
            }
        );
        REQUIRE(alps != layout.extensions.end());
        alps->data = pace::test::bytes_of(0, 0, 4, 0, 1, 0, 0);
        auto cc = template_client(std::make_shared<const client_hello_template>(layout));
        libssl_server server(false);
        static constexpr std::uint8_t server_settings[] = {0, 3, 0, 0, 0, 100};
        REQUIRE(
            SSL_add_application_settings(
                server.ssl.get(),
                reinterpret_cast<const std::uint8_t*>("h2"),
                2,
                server_settings,
                sizeof(server_settings)
            )
            == 1
        );
        SSL_set_alps_use_new_codepoint(server.ssl.get(), alps->type == extension_type::application_settings ? 1 : 0);
        auto client = session::client(cc, "localhost");
        REQUIRE(server.handshake(client));
        CHECK(SSL_has_application_settings(server.ssl.get()) == 1);
        const std::uint8_t* settings = nullptr;
        std::size_t size = 0;
        SSL_get0_peer_application_settings(server.ssl.get(), &settings, &size);
        const auto* peer_settings = reinterpret_cast<const std::byte*>(settings);
        CHECK(buffer(peer_settings, peer_settings + size) == alps->data);
        const auto ping = pace::test::bytes_of(7);
        server.put(client.write(ping));
        std::array<std::byte, 4> got{};
        CHECK(SSL_read(server.ssl.get(), got.data(), got.size()) == 1);
    }
}
#endif
#endif
