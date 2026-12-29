// How a PACE client handles server answers to what its ClientHello offered: delegated credentials (RFC 9345),
// extensions sent but not interpreted (trust anchor IDs), compressed certificates (RFC 8879) and TLS 1.2
// ServerKeyExchange signatures.
#include <pace/tls/fingerprint.hpp>
#include <pace/tls/session.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/authentication.hpp"
#include "tls/handshake_fields.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace
{
using namespace pace::crypto;

std::string read_fixture(const char* name)
{
    std::ifstream in(pace::test::certificates() / name, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
using namespace pace::tls;
using wire::alert_description;

using key_ptr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using certificate_ptr = std::unique_ptr<X509, decltype(&X509_free)>;

#ifdef PACE_TLS_CERTIFICATE_CODECS
const std::vector<std::uint16_t> compiled_codecs{PACE_TLS_CERTIFICATE_CODECS};
#else
const std::vector<std::uint16_t> compiled_codecs;
#endif

key_ptr generate_key(int type)
{
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(type, nullptr),
        EVP_PKEY_CTX_free
    );
    REQUIRE(context);
    REQUIRE(EVP_PKEY_keygen_init(context.get()) == 1);
    if (type == EVP_PKEY_EC)
    {
        REQUIRE(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) == 1);
    }
    else
    {
        REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), 2048) == 1);
    }
    EVP_PKEY* key = nullptr;
    REQUIRE(EVP_PKEY_keygen(context.get(), &key) == 1);
    return {key, EVP_PKEY_free};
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

buffer certificate_der(X509* certificate)
{
    return der(certificate, [](X509* value, std::uint8_t** out) { return i2d_X509(value, out); });
}

buffer private_der(EVP_PKEY* key)
{
    return der(key, [](EVP_PKEY* value, std::uint8_t** out) { return i2d_PrivateKey(value, out); });
}

buffer public_der(EVP_PKEY* key)
{
    return der(key, [](EVP_PKEY* value, std::uint8_t** out) { return i2d_PUBKEY(value, out); });
}

// ECDSA with SHA-256 or RSA PKCS #1 v1.5 with SHA-256, by key type.
buffer sign_sha256(EVP_PKEY* key, bytes message)
{
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    REQUIRE(EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, key) == 1);
    std::size_t size = 0;
    REQUIRE(
        EVP_DigestSign(
            context.get(),
            nullptr,
            &size,
            reinterpret_cast<const unsigned char*>(message.data()),
            message.size()
        )
        == 1
    );
    buffer result(size);
    REQUIRE(
        EVP_DigestSign(
            context.get(),
            reinterpret_cast<unsigned char*>(result.data()),
            &size,
            reinterpret_cast<const unsigned char*>(message.data()),
            message.size()
        )
        == 1
    );
    result.resize(size);
    return result;
}

struct leaf_options
{
    bool delegation_usage = true;
    bool key_usage = true;
};

// A name with one CN entry. OpenSSL 4 returns the names inside a certificate as const, so they are built apart.
std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> common_name(const char* value)
{
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
    REQUIRE(name);
    const auto* bytes = reinterpret_cast<const unsigned char*>(value);
    REQUIRE(X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, bytes, -1, -1, 0) == 1);
    return name;
}

// A localhost serverAuth leaf valid for 30 days from `not_before`, signed by a throwaway issuer key.
certificate_ptr make_leaf(EVP_PKEY* key, std::time_t not_before, leaf_options options)
{
    certificate_ptr result(X509_new(), X509_free);
    auto* leaf = result.get();
    REQUIRE(X509_set_version(leaf, 2) == 1);
    REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(leaf), 7) == 1);
    REQUIRE(X509_time_adj_ex(X509_getm_notBefore(leaf), 0, 0, &not_before));
    REQUIRE(X509_time_adj_ex(X509_getm_notAfter(leaf), 30, 0, &not_before));
    REQUIRE(X509_set_subject_name(leaf, common_name("localhost").get()) == 1);
    REQUIRE(X509_set_issuer_name(leaf, common_name("PACE delegation test issuer").get()) == 1);
    REQUIRE(X509_set_pubkey(leaf, key) == 1);

    auto* names = sk_GENERAL_NAME_new_null();
    auto* dns = GENERAL_NAME_new();
    auto* text = ASN1_IA5STRING_new();
    REQUIRE(ASN1_STRING_set(text, "localhost", 9) == 1);
    GENERAL_NAME_set0_value(dns, GEN_DNS, text);
    REQUIRE(sk_GENERAL_NAME_push(names, dns) > 0);
    REQUIRE(X509_add1_ext_i2d(leaf, NID_subject_alt_name, names, 0, X509V3_ADD_DEFAULT) == 1);
    GENERAL_NAMES_free(names);

    auto* purposes = sk_ASN1_OBJECT_new_null();
    REQUIRE(sk_ASN1_OBJECT_push(purposes, OBJ_nid2obj(NID_server_auth)) > 0);
    REQUIRE(X509_add1_ext_i2d(leaf, NID_ext_key_usage, purposes, 0, X509V3_ADD_DEFAULT) == 1);
    sk_ASN1_OBJECT_free(purposes); // OBJ_nid2obj returns static objects.

    if (options.key_usage)
    {
        auto* usage = ASN1_BIT_STRING_new();
        REQUIRE(ASN1_BIT_STRING_set_bit(usage, 0, 1) == 1); // digitalSignature
        REQUIRE(X509_add1_ext_i2d(leaf, NID_key_usage, usage, 1, X509V3_ADD_DEFAULT) == 1);
        ASN1_BIT_STRING_free(usage);
    }
    if (options.delegation_usage)
    {
        // RFC 9345 section 4.2: DelegationUsage, a non-critical extension whose value is NULL.
        const std::unique_ptr<ASN1_OBJECT, decltype(&ASN1_OBJECT_free)> oid(
            OBJ_txt2obj("1.3.6.1.4.1.44363.44", 1),
            ASN1_OBJECT_free
        );
        const std::unique_ptr<ASN1_OCTET_STRING, decltype(&ASN1_OCTET_STRING_free)> value(
            ASN1_OCTET_STRING_new(),
            ASN1_OCTET_STRING_free
        );
        constexpr std::array<unsigned char, 2> null_value{5, 0};
        REQUIRE(ASN1_OCTET_STRING_set(value.get(), null_value.data(), null_value.size()) == 1);
        auto* extension = X509_EXTENSION_create_by_OBJ(nullptr, oid.get(), 0, value.get());
        REQUIRE(extension);
        REQUIRE(X509_add_ext(leaf, extension, -1) == 1);
        X509_EXTENSION_free(extension);
    }
    const auto issuer_key = generate_key(EVP_PKEY_EC);
    REQUIRE(X509_sign(leaf, issuer_key.get(), EVP_sha256()) > 0);
    return result;
}

struct credential_options
{
    std::uint32_t valid_time = 0;
    std::uint16_t scheme = 0x0403; // dc_cert_verify_algorithm
    bool corrupt = false;
};

// An RFC 9345 DelegatedCredential for `credential_key`, signed by the leaf key with ecdsa_secp256r1_sha256.
buffer make_credential(X509* leaf, EVP_PKEY* leaf_key, EVP_PKEY* credential_key, credential_options options)
{
    buffer cred;
    wire::integer(cred, 4, options.valid_time);
    wire::integer(cred, 2, options.scheme);
    wire::vector(cred, 3, public_der(credential_key));
    buffer content(64, std::byte{0x20});
    wire::append(content, wire::text("TLS, server delegated credentials"));
    content.push_back(std::byte{0});
    wire::append(content, certificate_der(leaf));
    wire::append(content, cred);
    wire::integer(content, 2, 0x0403);
    auto proof = sign_sha256(leaf_key, content);
    if (options.corrupt)
    {
        proof[proof.size() / 2] ^= std::byte{1};
    }
    buffer result = cred;
    wire::integer(result, 2, 0x0403);
    wire::vector(result, 2, proof);
    return result;
}

using extension_list = std::vector<std::pair<std::uint16_t, buffer>>;

buffer with_extensions(bytes block, const extension_list& added)
{
    buffer list(block.begin(), block.end());
    for (const auto& [type, value] : added)
    {
        wire::extension(list, type, value);
    }
    buffer result;
    wire::vector(result, 2, list);
    return result;
}

// EncryptedExtensions with `added` appended.
buffer edit_encrypted_extensions(bytes message, const extension_list& added)
{
    wire::reader body(message.subspan(4));
    auto list = body.vector(2);
    body.end();
    return wire::framed(8, with_extensions(list, added));
}

// A Certificate message with `added` appended to the leaf entry's extensions.
buffer edit_certificate(bytes message, const extension_list& added)
{
    wire::reader body(message.subspan(4));
    auto context = body.vector(1);
    wire::reader entries(body.vector(3));
    body.end();
    buffer list;
    wire::vector(list, 3, entries.vector(3));
    wire::append(list, with_extensions(entries.vector(2), added));
    wire::append(list, entries.take(entries.remaining()));
    buffer result;
    wire::vector(result, 1, context);
    wire::vector(result, 3, list);
    return wire::framed(11, result);
}

// A PACE server's first flight, rewritten as a server that sends what a PACE server does not would send it:
// extensions added to EncryptedExtensions and the leaf CertificateEntry, the Certificate message replaced, and
// CertificateVerify and Finished recomputed over the rewritten transcript.
struct server_rewrite
{
    extension_list encrypted_extensions{};
    extension_list leaf_extensions{};
    std::optional<buffer> certificate{}; // Replaces the Certificate message.
    EVP_PKEY* verify_key = nullptr;      // Signs CertificateVerify with ecdsa_secp256r1_sha256.
};

// Runs the client through a rewritten server flight. Throws what the client throws.
void run(handshake13& client, config server_settings, const server_rewrite& rewrite)
{
    server_settings.tls13_ciphers = {cipher::aes_128_gcm};
    auto hello = client.start();
    auto server = handshake13::server(std::move(server_settings));
    auto flight = server.receive(hello.level, hello.data);
    REQUIRE(flight.size() == 5);
    const auto extensions = edit_encrypted_extensions(flight[1].data, rewrite.encrypted_extensions);
    const auto certificate =
        rewrite.certificate ? *rewrite.certificate : edit_certificate(flight[2].data, rewrite.leaf_extensions);
    buffer transcript = hello.data;
    for (const buffer* message : {&std::as_const(flight[0].data), &extensions, &certificate})
    {
        wire::append(transcript, *message);
    }
    buffer content(64, std::byte{0x20});
    wire::append(content, wire::text("TLS 1.3, server CertificateVerify"));
    content.push_back(std::byte{0});
    wire::append(content, digest(hash::sha256, transcript));
    buffer verify_body;
    wire::integer(verify_body, 2, 0x0403);
    wire::vector(verify_body, 2, sign_sha256(rewrite.verify_key, content));
    const auto verify = wire::framed(15, verify_body);
    wire::append(transcript, verify);
    const auto key = expand_label(
        hash::sha256,
        server.traffic_secret(encryption_level::handshake, direction::encrypt),
        "finished",
        {},
        32
    );
    const auto finished = wire::framed(20, hmac(hash::sha256, key, digest(hash::sha256, transcript)));
    (void)client.receive(flight[0].level, flight[0].data);
    for (const auto* message : {&extensions, &certificate, &verify, &finished})
    {
        (void)client.receive(encryption_level::handshake, *message);
    }
}

// The alert a call fails with, or nothing when it succeeds.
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
    catch (const wire::protocol_error& error)
    {
        return error.description;
    }
    return std::nullopt;
}

// Chrome 133 without certificate compression, so that every build can send it, plus `added` before ECH.
std::shared_ptr<const client_hello_template> chrome_template(std::vector<client_hello_extension> added = {})
{
    auto layout = *fingerprints::chrome_133();
    std::erase_if(
        layout.extensions,
        [](const auto& entry) { return entry.type == extension_type::compress_certificate; }
    );
    auto ech =
        std::ranges::find(layout.extensions, extension_type::encrypted_client_hello, &client_hello_extension::type);
    layout.extensions.insert(ech, added.begin(), added.end());
    return std::make_shared<const client_hello_template>(std::move(layout));
}

config client_settings(std::shared_ptr<const client_hello_template> layout)
{
    config result;
    result.fingerprint = std::move(layout);
    result.alpn = {"h2", "http/1.1"};
    // The generated leaves have no trusted issuer; the name and key strength are still checked.
    result.verify_peer = [](const certificate_chain&) { return true; };
    return result;
}

struct server_pki
{
    key_ptr key = generate_key(EVP_PKEY_EC);
    std::time_t not_before = std::time(nullptr) - 3600;
    certificate_ptr leaf;

    explicit server_pki(leaf_options options = {})
        : leaf(make_leaf(key.get(), not_before, options))
    {
    }

    config settings() const
    {
        config result;
        result.identity =
            std::make_shared<const credentials>(certificate_chain{certificate_der(leaf.get())}, private_der(key.get()));
        return result;
    }
};

client_hello_extension delegation(std::vector<std::uint16_t> schemes)
{
    return {extension_type::delegated_credentials, std::move(schemes), {}, {}, 0};
}
} // namespace

TEST_CASE("a client verifies a delegated credential and the CertificateVerify signed with its key")
{
    const server_pki pki;
    const auto credential_key = generate_key(EVP_PKEY_EC);
    const auto layout = chrome_template({delegation({0x0403})});
    auto attempt = [&](credential_options options, EVP_PKEY* verify_key, const config& client = {})
    {
        auto settings = client.fingerprint ? client : client_settings(layout);
        auto handshake = handshake13::client(settings, "localhost");
        server_rewrite rewrite;
        rewrite.leaf_extensions = {{34, make_credential(pki.leaf.get(), pki.key.get(), credential_key.get(), options)}};
        rewrite.verify_key = verify_key;
        const auto alert = alert_of([&] { run(handshake, pki.settings(), rewrite); });
        if (!alert)
        {
            CHECK(handshake.connected());
        }
        return alert;
    };
    // valid_time counts from the certificate's notBefore, an hour ago.
    const std::uint32_t day = 86400;
    CHECK_FALSE(attempt({.valid_time = 3600 + day}, credential_key.get()).has_value());
    // The leaf key no longer signs the handshake.
    CHECK(attempt({.valid_time = 3600 + day}, pki.key.get()) == alert_description::decrypt_error);
    // Expired, valid for more than 7 days, a bad signature and a scheme the client did not offer.
    CHECK(attempt({.valid_time = 3600 - 60}, credential_key.get()) == alert_description::illegal_parameter);
    CHECK(attempt({.valid_time = 3600 + 8 * day}, credential_key.get()) == alert_description::illegal_parameter);
    CHECK(
        attempt({.valid_time = 3600 + day, .corrupt = true}, credential_key.get())
        == alert_description::illegal_parameter
    );
    CHECK(
        attempt({.valid_time = 3600 + day, .scheme = 0x0503}, credential_key.get())
        == alert_description::illegal_parameter
    );
    // A client that did not offer delegated_credentials (RFC 9345 section 4.1.1).
    CHECK(
        attempt({.valid_time = 3600 + day}, credential_key.get(), client_settings(chrome_template()))
        == alert_description::unexpected_message
    );
}

TEST_CASE("a delegated credential needs a leaf with DelegationUsage and digitalSignature")
{
    for (auto options : {leaf_options{.delegation_usage = false}, leaf_options{.key_usage = false}})
    {
        const server_pki pki(options);
        const auto credential_key = generate_key(EVP_PKEY_EC);
        auto handshake = handshake13::client(client_settings(chrome_template({delegation({0x0403})})), "localhost");
        server_rewrite rewrite;
        rewrite.leaf_extensions = {
            {34, make_credential(pki.leaf.get(), pki.key.get(), credential_key.get(), {.valid_time = 7200})}
        };
        rewrite.verify_key = credential_key.get();
        CHECK(alert_of([&] { run(handshake, pki.settings(), rewrite); }) == alert_description::illegal_parameter);
    }
}

TEST_CASE("a client ignores answers to extensions it sent without interpreting them")
{
    const server_pki pki;
    const client_hello_extension anchors{extension_type::trust_anchors, {}, {}, pace::test::bytes_of(0, 3, 2, 1, 2), 0};
    // draft-ietf-tls-trust-anchor-ids: the server lists its anchors in EncryptedExtensions and marks the
    // matching chain with an empty extension in the leaf entry.
    {
        auto handshake = handshake13::client(client_settings(chrome_template({anchors})), "localhost");
        server_rewrite rewrite;
        rewrite.encrypted_extensions = {{0xca34, pace::test::bytes_of(0, 3, 2, 1, 2)}};
        rewrite.leaf_extensions = {{0xca34, buffer{}}};
        rewrite.verify_key = pki.key.get();
        CHECK_FALSE(alert_of([&] { run(handshake, pki.settings(), rewrite); }).has_value());
        CHECK(handshake.connected());
    }
    // Without the offer, or for an extension PACE interprets, the answers stay errors.
    auto alert = [&](std::shared_ptr<const client_hello_template> layout, server_rewrite rewrite)
    {
        auto handshake = handshake13::client(client_settings(std::move(layout)), "localhost");
        rewrite.verify_key = pki.key.get();
        return alert_of([&] { run(handshake, pki.settings(), rewrite); });
    };
    CHECK(
        alert(chrome_template(), {.encrypted_extensions = {{0xca34, pace::test::bytes_of(0, 0)}}})
        == alert_description::unsupported_extension
    );
    CHECK(alert(chrome_template(), {.leaf_extensions = {{0xca34, {}}}}) == alert_description::unsupported_extension);
    CHECK(
        alert(chrome_template({anchors}), {.encrypted_extensions = {{18, buffer{}}}})
        == alert_description::unsupported_extension
    );
}

TEST_CASE("a client rejects a CompressedCertificate it did not solicit")
{
    const server_pki pki;
    auto alert = [&](std::shared_ptr<const client_hello_template> layout, std::uint16_t codec)
    {
        auto handshake = handshake13::client(client_settings(std::move(layout)), "localhost");
        buffer body;
        wire::integer(body, 2, codec);
        wire::integer(body, 3, 100);
        wire::vector(body, 3, pace::test::bytes_of(1, 2, 3, 4));
        server_rewrite rewrite{.certificate = wire::framed(25, body), .verify_key = pki.key.get()};
        return alert_of([&] { run(handshake, pki.settings(), rewrite); });
    };
    // No compress_certificate extension: the message itself is unexpected.
    CHECK(alert(chrome_template(), 1) == alert_description::unexpected_message);
    if (compiled_codecs.empty())
    {
        return;
    }
    const auto offered = compiled_codecs.front();
    const auto other = static_cast<std::uint16_t>(offered == 1 ? 2 : 1);
    const auto layout = chrome_template({{extension_type::compress_certificate, {offered}, {}, {}, 0}});
    CHECK(alert(layout, other) == alert_description::illegal_parameter);
    // An offered algorithm that does not decode.
    CHECK(alert(layout, offered) == alert_description::bad_certificate);
}

TEST_CASE("a server compresses its certificate with its first configured codec that the client offers")
{
    for (auto codec : compiled_codecs)
    {
        CAPTURE(codec);
        // The client offers every compiled codec, this one first; the server keeps its own order.
        std::vector<std::uint16_t> offered{codec};
        std::ranges::copy_if(compiled_codecs, std::back_inserter(offered), [&](auto c) { return c != codec; });
        for (const auto& list : {std::vector<std::uint16_t>{codec}, offered})
        {
            const server_pki pki;
            auto settings = client_settings(chrome_template({{extension_type::compress_certificate, list, {}, {}, 0}}));
            auto client = handshake13::client(settings, "localhost");
            auto hello = client.start();
            auto server_settings = pki.settings();
            auto server = handshake13::server(server_settings);
            auto flight = server.receive(hello.level, hello.data);
            REQUIRE(flight.size() == 5);
            REQUIRE(flight[2].data[0] == std::byte{25});
            const auto expected = list.size() == 1 ? codec : compiled_codecs.front();
            CHECK(((pace::test::octet(flight[2].data[4]) << 8) | pace::test::octet(flight[2].data[5])) == expected);
            for (const auto& message : flight)
            {
                (void)client.receive(message.level, message.data);
            }
            CHECK(client.connected());
        }
    }
}

TEST_CASE("a client offers RSA PKCS #1 signatures only with TLS 1.2 and accepts only offered schemes")
{
    // The signature_algorithms list of a client's first ClientHello record.
    auto offered = [](const config& settings)
    {
        auto client = session::client(settings, "localhost");
        const auto record = client.start();
        wire::reader hello(bytes(record).subspan(5 + 4));
        (void)hello.take(2 + 32);
        (void)hello.vector(1);
        (void)hello.vector(2);
        (void)hello.vector(1);
        wire::reader extensions(hello.vector(2));
        std::vector<std::uint16_t> result;
        while (!extensions.empty())
        {
            const auto type = extensions.integer(2);
            wire::reader value(extensions.vector(2));
            if (type == 13)
            {
                wire::reader list(value.vector(2));
                while (!list.empty())
                {
                    result.push_back(static_cast<std::uint16_t>(list.integer(2)));
                }
            }
        }
        return result;
    };
    config automatic;
    automatic.verify_peer = [](const certificate_chain&) { return true; };
    // RFC 8446 section 4.2.3 allows rsa_pkcs1_sha256 and rsa_pkcs1_sha384 for TLS 1.2 servers.
    const auto both = offered(automatic);
    CHECK(std::ranges::count(both, 0x0401) == 1);
    CHECK(std::ranges::count(both, 0x0501) == 1);
    auto tls13 = automatic;
    tls13.version = protocol_version::tls13;
    const auto only13 = offered(tls13);
    CHECK(std::ranges::count(only13, 0x0401) == 0);
    CHECK(std::ranges::count(only13, 0x0501) == 0);
    // A TLS 1.2 server that sees a ClientHello allowing only rsa_pkcs1_sha256 (0x0401) signs with that scheme; the
    // client accepts the signature only if its own ClientHello offered the scheme (RFC 5246 section 7.4.1.4.1).
    const auto key = generate_key(EVP_PKEY_RSA);
    const auto leaf = make_leaf(key.get(), std::time(nullptr) - 3600, {.delegation_usage = false});
    config server_settings;
    server_settings.identity =
        std::make_shared<const credentials>(certificate_chain{certificate_der(leaf.get())}, private_der(key.get()));
    server_settings.version = protocol_version::tls12;
    auto answer = [&](const config& client_settings)
    {
        auto client = session::client(client_settings, "localhost");
        auto server = session::server(server_settings);
        const auto record = client.start();
        wire::reader hello(bytes(record).subspan(5 + 4));
        buffer body;
        wire::append(body, hello.take(2 + 32));
        wire::vector(body, 1, hello.vector(1));
        wire::vector(body, 2, hello.vector(2));
        wire::vector(body, 1, hello.vector(1));
        wire::reader extensions(hello.vector(2));
        hello.end();
        buffer list;
        while (!extensions.empty())
        {
            const auto type = static_cast<std::uint16_t>(extensions.integer(2));
            const auto value = extensions.vector(2);
            wire::extension(list, type, type == 13 ? bytes(pace::test::bytes_of(0, 2, 4, 1)) : value);
        }
        wire::vector(body, 2, list);
        auto edited = pace::test::bytes_of(22, record[1], record[2]);
        wire::vector(edited, 2, wire::framed(1, body));
        const auto reply = server.receive(edited);
        return alert_of([&] { (void)client.receive(reply.outbound); });
    };
    CHECK_FALSE(answer(automatic).has_value());
    // A template without rsa_pkcs1 schemes does not accept them.
    auto layout = *chrome_template();
    auto& schemes =
        std::ranges::find(layout.extensions, extension_type::signature_algorithms, &client_hello_extension::type)
            ->values;
    std::erase_if(schemes, [](std::uint16_t scheme) { return (scheme & 0xff) == 1; });
    CHECK(
        answer(client_settings(std::make_shared<const client_hello_template>(std::move(layout))))
        == alert_description::illegal_parameter
    );
}

TEST_CASE("pins and verify_peer require a leaf within its validity period")
{
    const auto now = std::time(nullptr);
    // make_leaf certificates are valid for 30 days from their notBefore.
    for (const auto& [not_before, valid] :
         {std::pair{now - 3600, true}, std::pair{now - 31 * 86400, false}, std::pair{now + 86400, false}})
    {
        CAPTURE(valid);
        const auto key = generate_key(EVP_PKEY_EC);
        const auto leaf = make_leaf(key.get(), not_before, {.delegation_usage = false});
        config server_settings;
        server_settings.identity =
            std::make_shared<const credentials>(certificate_chain{certificate_der(leaf.get())}, private_der(key.get()));
        config pinned;
        pinned.spki_pin = spki_sha256(certificate_der(leaf.get()));
        config callback;
        callback.verify_peer = [](const certificate_chain&) { return true; };
        for (const auto* client_settings : {&pinned, &callback})
        {
            auto client = handshake13::client(*client_settings, "localhost");
            auto server = handshake13::server(server_settings);
            const auto hello = client.start();
            const auto alert = alert_of(
                [&]
                {
                    for (const auto& message : server.receive(hello.level, hello.data))
                    {
                        (void)client.receive(message.level, message.data);
                    }
                }
            );
            CHECK(alert == (valid ? std::nullopt : std::optional{alert_description::bad_certificate}));
            CHECK(client.connected() == valid);
        }
    }
}

namespace
{
struct identity_options
{
    const char* common_name = "PACE identity test";
    std::vector<std::string> dns{};
    bool loopback_address = false; // An iPAddress subjectAltName for 127.0.0.1.
    bool client = false;           // clientAuth instead of serverAuth.
};

// A self-signed serverAuth certificate, valid from an hour ago, that a trust_store can anchor directly.
certificate_ptr make_identity(EVP_PKEY* key, const identity_options& options)
{
    certificate_ptr result(X509_new(), X509_free);
    auto* leaf = result.get();
    std::time_t not_before = std::time(nullptr) - 3600;
    REQUIRE(X509_set_version(leaf, 2) == 1);
    REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(leaf), 11) == 1);
    REQUIRE(X509_time_adj_ex(X509_getm_notBefore(leaf), 0, 0, &not_before));
    REQUIRE(X509_time_adj_ex(X509_getm_notAfter(leaf), 30, 0, &not_before));
    const auto subject = common_name(options.common_name);
    REQUIRE(X509_set_subject_name(leaf, subject.get()) == 1);
    REQUIRE(X509_set_issuer_name(leaf, subject.get()) == 1);
    REQUIRE(X509_set_pubkey(leaf, key) == 1);
    if (!options.dns.empty() || options.loopback_address)
    {
        auto* names = sk_GENERAL_NAME_new_null();
        for (const auto& name : options.dns)
        {
            auto* entry = GENERAL_NAME_new();
            auto* text = ASN1_IA5STRING_new();
            REQUIRE(ASN1_STRING_set(text, name.data(), static_cast<int>(name.size())) == 1);
            GENERAL_NAME_set0_value(entry, GEN_DNS, text);
            REQUIRE(sk_GENERAL_NAME_push(names, entry) > 0);
        }
        if (options.loopback_address)
        {
            auto* entry = GENERAL_NAME_new();
            auto* address = ASN1_OCTET_STRING_new();
            constexpr std::array<unsigned char, 4> loopback{127, 0, 0, 1};
            REQUIRE(ASN1_OCTET_STRING_set(address, loopback.data(), loopback.size()) == 1);
            GENERAL_NAME_set0_value(entry, GEN_IPADD, address);
            REQUIRE(sk_GENERAL_NAME_push(names, entry) > 0);
        }
        REQUIRE(X509_add1_ext_i2d(leaf, NID_subject_alt_name, names, 0, X509V3_ADD_DEFAULT) == 1);
        GENERAL_NAMES_free(names);
    }
    auto* purposes = sk_ASN1_OBJECT_new_null();
    const int purpose = options.client ? NID_client_auth : NID_server_auth;
    REQUIRE(sk_ASN1_OBJECT_push(purposes, OBJ_nid2obj(purpose)) > 0);
    REQUIRE(X509_add1_ext_i2d(leaf, NID_ext_key_usage, purposes, 0, X509V3_ADD_DEFAULT) == 1);
    sk_ASN1_OBJECT_free(purposes); // OBJ_nid2obj returns static objects.
    REQUIRE(X509_sign(leaf, key, EVP_sha256()) > 0);
    return result;
}

// What each way of checking a server's name says about `name`: matches_identity, CA verification against a store
// that anchors the certificate, and a client whose verify_peer callback replaces the chain check.
struct identity_check
{
    key_ptr key = generate_key(EVP_PKEY_EC);
    certificate_ptr certificate;
    buffer encoded;
    trust_store trust{trust_roots::none};

    explicit identity_check(const identity_options& options)
        : certificate(make_identity(key.get(), options))
        , encoded(certificate_der(certificate.get()))
    {
        trust.add_root(encoded);
    }

    [[nodiscard]] bool matches(std::string_view name) const
    {
        const bool matched = matches_identity(encoded, name);
        bool verified = true;
        try
        {
            trust.verify_server({encoded}, name);
        }
        catch (const std::invalid_argument&)
        {
            verified = false;
        }
        catch (const std::system_error&)
        {
            verified = false;
        }
        CHECK(verified == matched);
        return matched;
    }
};
} // namespace

TEST_CASE("a server name matches subjectAltName entries only, never the subject's common name")
{
    // RFC 9525 section 6.3. OpenSSL and AWS-LC fall back to the common name of a certificate without DNS names
    // unless told not to.
    {
        const identity_check anchored({.common_name = "cn.example"});
        // The certificate itself is trusted: only its name fails.
        CHECK_FALSE(anchored.matches("cn.example"));
        CHECK_FALSE(anchored.matches("CN.EXAMPLE"));
    }
    {
        const identity_check anchored({.common_name = "cn.example", .dns = {"san.example"}});
        CHECK(anchored.matches("san.example"));
        CHECK(anchored.matches("SAN.Example"));
        CHECK_FALSE(anchored.matches("cn.example"));
    }
    {
        // An address needs an iPAddress entry; a common name or a dNSName that spells it does not count.
        const identity_check by_name({.common_name = "127.0.0.1", .dns = {"127.0.0.1"}});
        CHECK_FALSE(by_name.matches("127.0.0.1"));
        const identity_check by_address({.common_name = "cn.example", .loopback_address = true});
        CHECK(by_address.matches("127.0.0.1"));
        CHECK_FALSE(by_address.matches("127.0.0.2"));
        CHECK_FALSE(by_address.matches("cn.example"));
    }
    // A client that replaces the chain check with a callback or a pin still checks the name the same way.
    for (const bool named : {false, true})
    {
        CAPTURE(named);
        const auto key = generate_key(EVP_PKEY_EC);
        const auto leaf = make_identity(
            key.get(),
            {.common_name = "cn.example",
             .dns = named ? std::vector<std::string>{"cn.example"} : std::vector<std::string>{}}
        );
        config server_settings;
        server_settings.identity =
            std::make_shared<const credentials>(certificate_chain{certificate_der(leaf.get())}, private_der(key.get()));
        config client_side;
        client_side.verify_peer = [](const certificate_chain&) { return true; };
        auto client = handshake13::client(client_side, "cn.example");
        auto server = handshake13::server(server_settings);
        const auto hello = client.start();
        const auto alert = alert_of(
            [&]
            {
                for (const auto& message : server.receive(hello.level, hello.data))
                {
                    (void)client.receive(message.level, message.data);
                }
            }
        );
        CHECK(alert == (named ? std::nullopt : std::optional{alert_description::bad_certificate}));
        CHECK(client.connected() == named);
    }
}

TEST_CASE("a peer name names one host: a leading dot or an empty name matches no certificate")
{
    const identity_check anchored({.dns = {"www.example.com", "*.wild.example"}});
    CHECK(anchored.matches("www.example.com"));
    // OpenSSL and AWS-LC read a reference name with a leading dot as "any subdomain of it".
    for (const std::string_view name :
         {".example.com", ".com", ".www.example.com", ".wild.example", ".a.wild.example", ".", ""})
    {
        CAPTURE(name);
        CHECK_FALSE(matches_identity(anchored.encoded, name));
        CHECK_THROWS_AS(anchored.trust.verify_server({anchored.encoded}, name), std::invalid_argument);
    }
    CHECK_FALSE(matches_identity(anchored.encoded, std::string_view("www.example.com\0.evil.example", 29)));
    // A client refuses such a peer name when it is created, under any verification policy.
    for (const auto version : {protocol_version::automatic, protocol_version::tls12, protocol_version::tls13})
    {
        config ca;
        ca.version = version;
        ca.trust = std::make_shared<trust_store>(trust_roots::none);
        auto pinned = ca;
        pinned.spki_pin = spki_sha256(anchored.encoded);
        auto unverified = ca;
        unverified.insecure_skip_verify = true;
        for (const auto* settings : {&ca, &pinned, &unverified})
        {
            CHECK_THROWS_AS((void)session::client(*settings, ".example.com"), std::invalid_argument);
            CHECK_NOTHROW((void)session::client(*settings, "www.example.com"));
        }
    }
}

TEST_CASE("a single-character label names a host with every provider")
{
    // OpenSSL 4 refuses such a name in the verification parameters but matches it on the certificate.
    const identity_check single({.dns = {"a"}});
    CHECK(single.matches("a"));
    CHECK_FALSE(single.matches("b"));
    const identity_check nested({.dns = {"a.b.example"}});
    CHECK(nested.matches("a.b.example"));
    CHECK_FALSE(nested.matches("b.b.example"));
}

TEST_CASE("a reference name with a wildcard names no certificate, even one with the same pattern")
{
    const identity_check literal({.dns = {"*.example.com"}});
    CHECK_FALSE(literal.matches("*.example.com"));
}

TEST_CASE("the validity check rejects a certificate time that is not in RFC 5280 form")
{
    // The check that a pin or verify_peer callback relies on when it replaces chain verification.
    const auto key = generate_key(EVP_PKEY_EC);
    const auto good = make_identity(key.get(), {.dns = {"localhost"}});
    CHECK_NOTHROW(pace::crypto::provider_access::verify_current(good.get()));
    for (const char* malformed : {"ZZZZZZZZZZZZZ", "200101000000+0100"})
    {
        CAPTURE(malformed);
        const auto bad = make_identity(key.get(), {.dns = {"localhost"}});
        const auto length = static_cast<int>(std::string_view(malformed).size());
        REQUIRE(ASN1_STRING_set(X509_getm_notBefore(bad.get()), malformed, length) == 1);
        CHECK_THROWS(pace::crypto::provider_access::verify_current(bad.get()));
    }
}

TEST_CASE("a wildcard stands for exactly one whole leftmost label")
{
    {
        const identity_check anchored({.dns = {"*.example.com"}});
        CHECK(anchored.matches("a.example.com"));
        CHECK(anchored.matches("A.Example.COM"));
        CHECK_FALSE(anchored.matches("example.com"));
        CHECK_FALSE(anchored.matches("a.b.example.com"));
        CHECK_FALSE(anchored.matches("a.example.org"));
        CHECK_FALSE(anchored.matches("*.example.com.evil.example"));
    }
    // Partial labels, a wildcard outside the leftmost label and a wildcard for a top-level domain match nothing.
    for (const auto& [pattern, name] : {
             std::pair{"w*.example.com", "www.example.com"},
             std::pair{"*w.example.com", "www.example.com"},
             std::pair{"w*w.example.com", "www.example.com"},
             std::pair{"www.*.example.com", "www.a.example.com"},
             std::pair{"*.*.example.com", "a.b.example.com"},
             std::pair{"*.com", "example.com"},
             std::pair{"*", "localhost"},
             std::pair{"*.", "example."},
         })
    {
        CAPTURE(pattern);
        const identity_check anchored({.dns = {pattern}});
        CHECK_FALSE(anchored.matches(name));
    }
    // An exact name still matches next to them, and a wildcard never covers an address.
    const identity_check mixed({.dns = {"*.example.com", "exact.example.net", "*.0.0.1"}});
    CHECK(mixed.matches("exact.example.net"));
    CHECK(mixed.matches("b.example.com"));
    CHECK_FALSE(mixed.matches("127.0.0.1"));
}

TEST_CASE("a delegated credential must not name an rsa_pss_rsae scheme for its key")
{
    // RFC 9345 section 4: the credential's RSA key may not be an rsaEncryption key, which rules these schemes out
    // even when a client's delegated_credentials extension lists them.
    const server_pki pki;
    const auto rsa = generate_key(EVP_PKEY_RSA);
    const std::array supported{
        signature_scheme::ecdsa_p256_sha256,
        signature_scheme::rsa_pss_rsae_sha256,
        signature_scheme::rsa_pss_rsae_sha384
    };
    const std::array<std::uint16_t, 4> offered{0x0403, 0x0804, 0x0805, 0x0806};
    auto verify = [&](std::uint16_t scheme, EVP_PKEY* key)
    {
        const auto credential =
            make_credential(pki.leaf.get(), pki.key.get(), key, {.valid_time = 3600 + 86400, .scheme = scheme});
        return alert_of(
            [&]
            {
                (void)verify_delegated_credential(
                    credential,
                    pki.leaf.get(),
                    certificate_der(pki.leaf.get()),
                    offered,
                    offered,
                    supported,
                    std::chrono::system_clock::now()
                );
            }
        );
    };
    const auto ec = generate_key(EVP_PKEY_EC);
    CHECK_FALSE(verify(0x0403, ec.get()).has_value());
    for (const std::uint16_t scheme : {0x0804, 0x0805, 0x0806})
    {
        CAPTURE(scheme);
        CHECK(verify(scheme, rsa.get()) == alert_description::illegal_parameter);
    }
}

TEST_CASE("load_verify_file on a configuration without a trust store trusts only the file's certificates")
{
    const auto certs = pace::test::certificates();
    // The CA of a server's clients must not come with the system roots, which issue certificates to anyone.
    {
        config loaded;
        load_verify_file(loaded, certs / "client-ca.pem");
        REQUIRE(loaded.trust);
        CHECK_FALSE(provider_access::uses_system_roots(*loaded.trust));
        std::ifstream in(certs / "client-ca.pem", std::ios::binary);
        const std::string pem{std::istreambuf_iterator<char>(in), {}};
        config from_memory;
        load_verify_pem(from_memory, pem);
        REQUIRE(from_memory.trust);
        CHECK_FALSE(provider_access::uses_system_roots(*from_memory.trust));
        // Loading extends a store the configuration already has, whatever it holds.
        load_verify_file(loaded, certs / "ca.pem");
        CHECK_FALSE(provider_access::uses_system_roots(*loaded.trust));
        CHECK_NOTHROW(loaded.trust->verify_server(certificates_from_pem(read_fixture("localhost.pem")), "localhost"));
    }
    // A client certificate from another root, as any public CA's would be, against a server that loaded its own.
    const auto outside_key = generate_key(EVP_PKEY_EC);
    const auto outside = make_identity(outside_key.get(), {.common_name = "Some public root", .client = true});
    const auto outside_identity = std::make_shared<const credentials>(
        certificate_chain{certificate_der(outside.get())},
        private_der(outside_key.get())
    );
    const auto issued_identity =
        credentials::from_pem_files(certs / "client-ecdsa.pem", certs / "client-ecdsa-key.pem");
    const server_pki pki;
    auto connects = [&](const config& server_settings, std::shared_ptr<const credentials> identity)
    {
        config client_side;
        client_side.verify_peer = [](const certificate_chain&) { return true; };
        client_side.identity = std::move(identity);
        auto client = session::client(client_side, "localhost");
        auto server = session::server(server_settings);
        try
        {
            auto flight = client.start();
            for (int i = 0; i < 6 && !flight.empty(); ++i)
            {
                flight = client.receive(server.receive(flight).outbound).outbound;
            }
        }
        catch (const std::system_error&)
        {
            return false;
        }
        return server.connected() && server.peer_verified();
    };
    for (const auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        CAPTURE(static_cast<int>(version));
        auto sc = pki.settings();
        sc.version = version;
        sc.client_auth = client_authentication::require;
        load_verify_file(sc, certs / "client-ca.pem");
        CHECK(connects(sc, issued_identity));
        CHECK_FALSE(connects(sc, outside_identity));
        // The same certificate is accepted once its root is trusted: only the trust store kept it out.
        auto trusting = sc;
        auto roots = std::make_shared<trust_store>(trust_roots::none);
        roots->add_root(certificate_der(outside.get()));
        trusting.trust = std::move(roots);
        CHECK(connects(trusting, outside_identity));
    }
}

TEST_CASE("the system roots are added to a private CA only when the configuration asks for them")
{
    const auto certs = pace::test::certificates();
    config extended;
    try
    {
        extended.trust = trust_store::system_default();
    }
    catch (const std::system_error&)
    {
        return; // No platform roots on this machine.
    }
    load_verify_file(extended, certs / "ca.pem");
    CHECK(provider_access::uses_system_roots(*extended.trust));
    CHECK_NOTHROW(extended.trust->verify_server(certificates_from_pem(read_fixture("localhost.pem")), "localhost"));
    const auto direct = trust_store::system_default()->with_roots_from_pem_file(certs / "ca.pem");
    CHECK(provider_access::uses_system_roots(*direct));
}
