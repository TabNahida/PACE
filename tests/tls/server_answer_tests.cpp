// How a PACE client handles server answers to what its ClientHello offered: delegated credentials (RFC 9345),
// extensions sent but not interpreted (trust anchor IDs), compressed certificates (RFC 8879) and TLS 1.2
// ServerKeyExchange signatures.
#include <pace/tls/fingerprint.hpp>
#include <pace/tls/session.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/handshake_fields.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <functional>
#include <memory>
#include <optional>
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

// A localhost serverAuth leaf valid for 30 days from `not_before`, signed by a throwaway issuer key.
certificate_ptr make_leaf(EVP_PKEY* key, std::time_t not_before, leaf_options options)
{
    certificate_ptr result(X509_new(), X509_free);
    auto* leaf = result.get();
    REQUIRE(X509_set_version(leaf, 2) == 1);
    REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(leaf), 7) == 1);
    REQUIRE(X509_time_adj_ex(X509_getm_notBefore(leaf), 0, 0, &not_before));
    REQUIRE(X509_time_adj_ex(X509_getm_notAfter(leaf), 30, 0, &not_before));
    const auto* subject = reinterpret_cast<const unsigned char*>("localhost");
    const auto* issuer = reinterpret_cast<const unsigned char*>("PACE delegation test issuer");
    REQUIRE(X509_NAME_add_entry_by_txt(X509_get_subject_name(leaf), "CN", MBSTRING_ASC, subject, -1, -1, 0) == 1);
    REQUIRE(X509_NAME_add_entry_by_txt(X509_get_issuer_name(leaf), "CN", MBSTRING_ASC, issuer, -1, -1, 0) == 1);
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
