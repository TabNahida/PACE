#include <pace/crypto/certificates.hpp>
#include <pace/crypto/ed25519.hpp>
#include <pace/crypto/hpke.hpp>
#include <pace/crypto/key_exchange.hpp>
#include <pace/crypto/mldsa.hpp>
#include <pace/crypto/primitives.hpp>
#include "crypto/hex.hpp"
#include "crypto/ike_vectors.hpp"
#include "crypto/provider_access.hpp"
#include "support/pace_test.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include <openssl/crypto.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;

using pace::test::hex;

TEST_CASE("Wycheproof AES-GCM and ChaCha20-Poly1305 with TLS nonce and tag sizes")
{
    std::ifstream cases(pace::test::test_root() / "crypto" / "aead_vectors.txt");
    REQUIRE(cases.good());
    std::string line;
    unsigned count{};
    while (std::getline(cases, line))
    {
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        std::istringstream row(line);
        std::string suite, id, verdict;
        REQUIRE(static_cast<bool>(row >> suite >> id >> verdict));
        INFO(suite << " tcId " << id << " " << verdict);
        auto field = [&]
        {
            std::string value;
            REQUIRE(static_cast<bool>(row >> value));
            return value == "-" ? buffer{} : hex(value);
        };
        auto key = field();
        auto iv = field();
        auto aad = field();
        auto message = field();
        auto expected = field();
        auto algorithm = suite == "chacha"  ? cipher::chacha20_poly1305
                         : key.size() == 16 ? cipher::aes_128_gcm
                                            : cipher::aes_256_gcm;
        REQUIRE(iv.size() == 12);
        const auto nonce = std::span(iv).first<12>();
        aead reader(algorithm, direction::decrypt, key);
        auto packet = expected;
        if (verdict == "valid")
        {
            aead writer(algorithm, direction::encrypt, key);
            auto sealed = message;
            sealed.resize(sealed.size() + 16);
            writer.seal(nonce, aad, sealed);
            CHECK(sealed == expected);
            REQUIRE(reader.open(nonce, aad, packet));
            packet.resize(packet.size() - 16);
            CHECK(packet == message);
        }
        else
        {
            CHECK_FALSE(reader.open(nonce, aad, packet));
            CHECK(std::ranges::all_of(packet, [](auto byte) { return byte == std::byte{0}; }));
        }
        ++count;
    }
    CHECK(count > 0);
}

TEST_CASE("HKDF derives RFC 5869 and Wycheproof SHA-384 secrets")
{
    const auto prk = hkdf_extract(hash::sha256, hex("000102030405060708090a0b0c"), buffer(22, std::byte{0x0b}));
    CHECK(std::ranges::equal(prk, hex("077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5")));
    CHECK(
        std::ranges::equal(
            hkdf_expand(hash::sha256, prk, hex("f0f1f2f3f4f5f6f7f8f9"), 42),
            hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865")
        )
    );
    const auto sha384 = hkdf_extract(hash::sha384, {}, hex("60ab7f45b0ad534683b3a6c020d4f775"));
    CHECK(
        std::ranges::equal(hkdf_expand(hash::sha384, sha384, {}, 20), hex("3f8b0e4a7b2bff01a26a18f1e07c0218897a324e"))
    );
    CHECK_THROWS_AS((void)hkdf_expand(hash::sha256, prk, {}, 8161), std::length_error);
}

TEST_CASE("RFC 9001 initial key and AES and ChaCha header protection masks")
{
    using pace::tls::expand_label;
    auto initial = hkdf_extract(hash::sha256, hex("38762cf7f55934b34d179ae6a4c80cadccbb7f0a"), hex("8394c8f03e515708"));
    auto client = expand_label(hash::sha256, initial, "client in", {}, 32);
    auto hp = expand_label(hash::sha256, client, "quic hp", {}, 16);
    REQUIRE(std::ranges::equal(hp, hex("9f50449e04a0e810283a1e9933adedd2")));
    auto sample = hex("d1b1c98dd7689fb8ec11d242b123dc9b");
    CHECK(std::ranges::equal(header_mask(cipher::aes_128_gcm, hp, std::span(sample).first<16>()), hex("437b9aec36")));
    const auto chacha_hp = hex("25a282b9e82f06f21f488917a4fc8f1b73573685608597d0efcb076b0ab7a7a4");
    sample = hex("5e5cd55c41f69080575d7999c25a5bfb");
    CHECK(
        std::ranges::equal(
            header_mask(cipher::chacha20_poly1305, chacha_hp, std::span(sample).first<16>()),
            hex("aefefe7d03")
        )
    );
    // A reused protector gives every packet the same mask as a fresh one, whatever came before.
    for (auto algorithm : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
    {
        const buffer key(key_size(algorithm), std::byte{0x5a});
        header_protection reused(algorithm, key);
        for (std::uint8_t i = 0; i < 4; ++i)
        {
            const buffer packet_sample(16, static_cast<std::byte>(i * 37 + 1));
            const auto view = std::span(packet_sample).first<16>();
            CHECK(reused.mask(view) == header_mask(algorithm, key, view));
        }
    }
}

} // namespace

namespace pace::tls
{
struct record_test_access
{
    static void advance(record_protection& epoch, std::uint64_t records)
    {
        epoch.sequence_ += records;
    }
};
} // namespace pace::tls

namespace
{
TEST_CASE("TLS 1.3 AES-GCM writers rekey and TLS 1.2 reserves an alert record")
{
    using namespace pace::tls;
    constexpr std::uint64_t limit = std::uint64_t{1} << 24;
    for (auto algorithm : {cipher::aes_128_gcm, cipher::chacha20_poly1305})
    {
        const buffer secret(32, std::byte{1});
        auto writer = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto reader = record_protection::tls13(algorithm, direction::decrypt, secret);
        CHECK_FALSE(writer.needs_rekey());
        record_test_access::advance(writer, limit / 2);
        record_test_access::advance(reader, limit / 2);
        CHECK(writer.needs_rekey() == (algorithm == cipher::aes_128_gcm));
        record_test_access::advance(writer, limit / 2 - 1);
        record_test_access::advance(reader, limit / 2 - 1);
        auto record = writer.seal(content_type::application, pace::test::bytes_of(1));
        // A receiver keeps reading past 2^24 records from a peer that never sends KeyUpdate.
        CHECK(reader.open(record).payload == pace::test::bytes_of(1));
        if (algorithm == cipher::aes_128_gcm)
        {
            CHECK_THROWS_AS(writer.seal(content_type::application, pace::test::bytes_of(1)), std::logic_error);
        }
    }
    auto tls12 = record_protection::tls12(
        cipher::aes_128_gcm,
        direction::encrypt,
        buffer(16, std::byte{2}),
        buffer(4, std::byte{3})
    );
    record_test_access::advance(tls12, tls12_aes_gcm_record_limit - 2);
    CHECK_FALSE(tls12.needs_rekey());
    CHECK(tls12.can_write_before_close(1));
    CHECK_FALSE(tls12.can_write_before_close(2));
    CHECK_NOTHROW(tls12.seal(content_type::application, pace::test::bytes_of(1)));
    CHECK_THROWS_AS(tls12.seal(content_type::application, pace::test::bytes_of(1)), record_key_exhausted);
    CHECK_NOTHROW(tls12.seal(content_type::alert, pace::test::bytes_of(1, 0)));
    CHECK_THROWS_AS(tls12.seal(content_type::alert, pace::test::bytes_of(1, 0)), std::logic_error);
}

TEST_CASE("TLS 1.2 and 1.3 traffic epochs authenticate record boundaries, content and sequence")
{
    using namespace pace::tls;
    for (auto algorithm : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
    {
        for (bool tls13 : {false, true})
        {
            auto make_epoch = [&](direction mode)
            {
                if (tls13)
                {
                    return record_protection::tls13(
                        algorithm,
                        mode,
                        buffer(algorithm == cipher::aes_256_gcm ? 48 : 32, std::byte{1})
                    );
                }
                return record_protection::tls12(
                    algorithm,
                    mode,
                    buffer(key_size(algorithm), std::byte{2}),
                    buffer(algorithm == cipher::chacha20_poly1305 ? 12 : 4, std::byte{3})
                );
            };
            auto writer = make_epoch(direction::encrypt);
            auto reader = make_epoch(direction::decrypt);
            for (const auto& message : {buffer{}, pace::test::bytes_of(0x42, 0), buffer(16384, std::byte{0x63})})
            {
                auto record = writer.seal(content_type::application, message, tls13 && message.empty() ? 17 : 0);
                auto result = reader.open(record);
                CHECK(result.type == content_type::application);
                CHECK(result.payload == message);
            }
            CHECK_THROWS_AS(writer.seal(content_type::application, buffer(16385)), std::invalid_argument);
            auto record = writer.seal(content_type::alert, hex("0100"));
            record.back() ^= std::byte{1};
            CHECK_THROWS_AS(reader.open(record), std::system_error);
            record.back() ^= std::byte{1};
            CHECK_THROWS_AS(reader.open(record), std::logic_error);
        }
    }
}
} // namespace

TEST_CASE("TLS key shares use uncompressed EC points and ML-KEM followed by X25519")
{
    using namespace pace::crypto;
    for (auto curve : {named_group::x25519, named_group::p256, named_group::p384, named_group::x25519_mlkem768})
    {
        CAPTURE(static_cast<unsigned>(curve));
        key_exchange client(curve);
        auto offer = client.offer();
        auto server = key_exchange::accept(curve, offer);
        if (curve == named_group::x25519_mlkem768)
        {
            CHECK(offer.size() == 1216);
            CHECK(server.share.size() == 1120);
            CHECK(server.secret.size() == 64);
        }
        CHECK(client.finish(server.share) == server.secret);
        offer.pop_back();
        CHECK_THROWS((void)key_exchange::accept(curve, offer));
        server.share.pop_back();
        CHECK_THROWS((void)client.finish(server.share));
    }
    CHECK_THROWS((void)key_exchange::accept(named_group::x25519, buffer(32)));
}

// Applications reach a TLS client's ephemeral keys only through tls::client_hello_builder.
template <typename Exchange>
constexpr bool exposes_private_key = requires(const Exchange& exchange) { exchange.private_key(); };
static_assert(!exposes_private_key<pace::crypto::key_exchange>);

TEST_CASE("a TLS key share exports the classical private key that produced its offer")
{
    using namespace pace::crypto;
    for (auto curve : {named_group::x25519, named_group::x25519_mlkem768, named_group::p256, named_group::p384})
    {
        CAPTURE(static_cast<unsigned>(curve));
        key_exchange client(curve);
        const auto offer = client.offer();
        const auto local = provider_access::ephemeral_private_key(client);
        if (curve == named_group::x25519 || curve == named_group::x25519_mlkem768)
        {
            REQUIRE(local.size() == 32);
            const auto derived = x25519_public(std::span<const std::byte, 32>(local.data(), 32));
            CHECK(std::equal(derived.begin(), derived.end(), offer.end() - 32));
            continue;
        }
        CHECK(local.size() == (curve == named_group::p256 ? 32 : 48));
        const auto server = key_exchange::accept(curve, offer);
        CHECK(detail::ecdh_with_private_key(curve, local, server.share) == server.secret);
    }
}

TEST_CASE("HPKE base recipient opens the first two RFC 9180 A.1.1 messages")
{
    using namespace pace::crypto;
    auto info = hex("4f6465206f6e2061204772656369616e2055726e");
    auto sk = hex("4612c550263fc8ad58375df3f557aac531d26850903e55a9f23f21d8534e8ac8");
    auto enc = hex("37fda3567bdbd628e88668c3c8d7e97d1d1253b6d4ea6d44c150f741f1bf4431");
    auto reader = hpke::recipient(cipher::aes_128_gcm, std::span(sk).first<32>(), enc, info);
    auto expected = hex("4265617574792069732074727574682c20747275746820626561757479");
    auto ct = hex("f938558b5d72f1a23810b4be2ab4f84331acc02fc97babc53a52ae8218a355a96d8770ac83d07bea87e13c512a");
    CHECK_FALSE(reader.open({}, ct)); // A failed open consumes no sequence number.
    CHECK(reader.open(hex("436f756e742d30"), ct) == expected);
    CHECK(
        reader.open(
            hex("436f756e742d31"),
            hex("af2d7e9ac9ae7e270f46ba1f975be53c09f8d875bdc8535458c2494e8a6eab251c03d0c22a56b8ca42c2063b84")
        )
        == expected
    );
    for (auto suite : {cipher::aes_128_gcm, cipher::chacha20_poly1305})
    {
        auto private_key = std::span(sk).first<32>();
        auto sender = hpke::sender(suite, x25519_public(private_key), info);
        auto receiver = hpke::recipient(suite, private_key, sender.encapsulated_key(), info);
        CHECK(receiver.open(info, sender.seal(info, expected)) == expected);
        CHECK(receiver.export_secret(info, 32) == sender.export_secret(info, 32));
    }
}

TEST_CASE("fresh P-256 WebRTC identities have matching self-signed certificates across providers")
{
    auto first = credentials::self_signed_p256();
    auto other = credentials::self_signed_p256();
    REQUIRE(first->chain().size() == 1);
    REQUIRE(other->chain().size() == 1);
    const auto& der = first->chain().front();
    REQUIRE_FALSE(der.empty());
    const auto* begin = reinterpret_cast<const unsigned char*>(der.data());
    const auto* cursor = begin;
    std::unique_ptr<X509, decltype(&X509_free)> leaf(
        d2i_X509(nullptr, &cursor, static_cast<long>(der.size())),
        X509_free
    );
    REQUIRE(leaf);
    REQUIRE(cursor == begin + der.size());
    CHECK(X509_NAME_entry_count(X509_get_subject_name(leaf.get())) == 1);
    CHECK(X509_NAME_cmp(X509_get_subject_name(leaf.get()), X509_get_issuer_name(leaf.get())) == 0);
    auto* key = X509_get0_pubkey(leaf.get());
    REQUIRE(key);
    CHECK(X509_verify(leaf.get(), key) == 1);
    const auto scheme = signature_scheme::ecdsa_p256_sha256;
    const auto message = hex("12345678");
    const auto proof = first->sign(scheme, message);
    CHECK(verify_signature(der, scheme, message, proof));
    CHECK_FALSE(verify_signature(other->chain().front(), scheme, message, proof));
}

TEST_CASE("X.509 inspection returns owned names, validity, serial and purposes without verifying the certificate")
{
    auto load = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return certificates_from_pem(std::string(std::istreambuf_iterator<char>(input), {}));
    };
    const auto chain = load("localhost-chain.pem");
    REQUIRE(chain.size() == 2);
    const auto leaf = inspect_certificate(chain.front());
    const auto root = inspect_certificate(chain.back());
    CHECK(leaf.serial_number == hex("4cd2c0acafb0e73af4389a9cfe8c554a7626ff23"));
    CHECK(leaf.subject == "CN=localhost");
    CHECK(leaf.issuer == root.subject);
    CHECK_FALSE(leaf.subject_der.empty());
    CHECK(leaf.issuer_der == root.subject_der);
    CHECK(root.subject_der == root.issuer_der);
    CHECK(leaf.dns_names == std::vector<std::string>{"localhost"});
    CHECK(leaf.ip_addresses == std::vector<buffer>{hex("7f000001")});
    CHECK(leaf.uris.empty());
    CHECK(leaf.email_addresses.empty());
    CHECK_FALSE(leaf.is_ca);
    CHECK(root.is_ca);
    CHECK(root.dns_names.empty());
    CHECK(root.extended_key_usages.empty());
    CHECK(leaf.extended_key_usages == std::vector<std::string>{"1.3.6.1.5.5.7.3.1"});
    const auto client = inspect_certificate(load("client-ecdsa.pem").front());
    CHECK(client.extended_key_usages == std::vector<std::string>{"1.3.6.1.5.5.7.3.2"});
    const auto ipv6 = inspect_certificate(load("a.example.pem").front());
    CHECK(ipv6.ip_addresses == std::vector<buffer>{hex("00000000000000000000000000000001")});
    using namespace std::chrono;
    CHECK(leaf.not_before == sys_days{year{2020} / 1 / 1});
    CHECK(leaf.not_after == sys_days{year{2040} / 1 / 1});
    CHECK(inspect_certificate(load("expired.pem").front()).not_after < leaf.not_after);
    auto trailing = chain.front();
    trailing.push_back(std::byte{0});
    CHECK_THROWS_AS((void)inspect_certificate({}), std::invalid_argument);
    CHECK_THROWS_AS((void)inspect_certificate(trailing), std::invalid_argument);
}

TEST_CASE("X.509 inspection keeps year one and distinguishes SAN types without C string truncation")
{
    const auto identity = credentials::self_signed_p256();
    const auto& source = identity->chain().front();
    const auto* cursor = reinterpret_cast<const unsigned char*>(source.data());
    const std::unique_ptr<X509, decltype(&X509_free)> cert(
        d2i_X509(nullptr, &cursor, static_cast<long>(source.size())),
        X509_free
    );
    REQUIRE(cert);
    REQUIRE(ASN1_TIME_set_string(X509_getm_notBefore(cert.get()), "00010101000000Z") == 1);
    REQUIRE(ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 128) == 1);
    const std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subject(X509_NAME_new(), X509_NAME_free);
    REQUIRE(subject);
    constexpr unsigned char common_name[] = "one\0two";
    REQUIRE(X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC, common_name, 7, -1, 0) == 1);
    REQUIRE(X509_set_subject_name(cert.get(), subject.get()) == 1);
    const auto inspect = [&](std::string_view email, unsigned long mode = X509V3_ADD_REPLACE)
    {
        const std::unique_ptr<GENERAL_NAMES, decltype(&GENERAL_NAMES_free)> names(
            sk_GENERAL_NAME_new_null(),
            GENERAL_NAMES_free
        );
        REQUIRE(names);
        auto add = [&](int kind, std::string_view value)
        {
            auto* entry = GENERAL_NAME_new();
            REQUIRE(entry);
            REQUIRE(sk_GENERAL_NAME_push(names.get(), entry) > 0);
            auto* text = ASN1_IA5STRING_new();
            REQUIRE(text);
            GENERAL_NAME_set0_value(entry, kind, text);
            REQUIRE(ASN1_STRING_set(text, value.data(), static_cast<int>(value.size())) == 1);
        };
        if (!email.empty())
        {
            add(GEN_URI, "spiffe://example.org/service");
            add(GEN_EMAIL, email);
        }
        REQUIRE(X509_add1_ext_i2d(cert.get(), NID_subject_alt_name, names.get(), 0, mode) == 1);
        // Only the metadata matters here. Re-encode the changed fields without signing again.
        REQUIRE(i2d_re_X509_tbs(cert.get(), nullptr) > 0);
        const auto size = i2d_X509(cert.get(), nullptr);
        REQUIRE(size > 0);
        buffer encoded(static_cast<std::size_t>(size));
        auto* output = reinterpret_cast<unsigned char*>(encoded.data());
        REQUIRE(i2d_X509(cert.get(), &output) == size);
        return inspect_certificate(encoded);
    };
    const auto result = inspect("node@example.org");
    CHECK(result.serial_number == hex("80"));
    CHECK(result.subject == R"(CN=one\00two)");
    CHECK(result.not_before == std::chrono::sys_days{std::chrono::year{1} / 1 / 1});
    CHECK(result.uris == std::vector<std::string>{"spiffe://example.org/service"});
    CHECK(result.email_addresses == std::vector<std::string>{"node@example.org"});
    CHECK(result.dns_names.empty());
    CHECK_THROWS_AS((void)inspect({}), std::invalid_argument);
    CHECK_THROWS_AS((void)inspect(std::string_view("node\0@example.org", 17)), std::invalid_argument);
    CHECK_THROWS_AS((void)inspect("node\xff@example.org"), std::invalid_argument);
    const std::unique_ptr<EXTENDED_KEY_USAGE, decltype(&EXTENDED_KEY_USAGE_free)> empty(
        sk_ASN1_OBJECT_new_null(),
        EXTENDED_KEY_USAGE_free
    );
    REQUIRE(empty);
    REQUIRE(X509_add1_ext_i2d(cert.get(), NID_ext_key_usage, empty.get(), 0, X509V3_ADD_REPLACE) == 1);
    CHECK_THROWS_AS((void)inspect("node@example.org"), std::invalid_argument);
    REQUIRE(X509_add1_ext_i2d(cert.get(), NID_ext_key_usage, nullptr, 0, X509V3_ADD_DELETE) == 1);
    CHECK(inspect("node@example.org").email_addresses == result.email_addresses);
    CHECK_THROWS_AS((void)inspect("node@example.org", X509V3_ADD_APPEND), std::invalid_argument);
}

TEST_CASE("X.509 chain, host, IP, signature, key matching and OCSP validation")
{
    using namespace pace::crypto;
    auto read = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    auto chain = certificates_from_pem(read("localhost-chain.pem"));
    auto key = read("localhost-key.pem");
    auto key_bytes = bytes(reinterpret_cast<const std::byte*>(key.data()), key.size());
    credentials server(chain, key_bytes);
    auto message = hex("abcd1234");
    auto sig = server.sign(signature_scheme::ecdsa_p256_sha256, message);
    CHECK(verify_signature(chain.front(), signature_scheme::ecdsa_p256_sha256, message, sig));
    credentials delegated(
        chain,
        [&server](signature_scheme scheme, bytes input) { return server.sign(scheme, input); }
    );
    CHECK(verify_signature(
        chain.front(),
        signature_scheme::ecdsa_p256_sha256,
        message,
        delegated.sign(signature_scheme::ecdsa_p256_sha256, message)
    ));
    credentials broken(chain, [](signature_scheme, bytes) { return pace::test::bytes_of(1); });
    CHECK_THROWS((void)broken.sign(signature_scheme::ecdsa_p256_sha256, message));
    sig.back() ^= std::byte{1};
    CHECK_FALSE(verify_signature(chain.front(), signature_scheme::ecdsa_p256_sha256, message, sig));
    CHECK_FALSE(server.supports(signature_scheme::ecdsa_p384_sha384));
    CHECK_THROWS(credentials(certificates_from_pem(read("a.example.pem")), key_bytes));
    trust_store trust(trust_roots::none);
    CHECK_THROWS(trust.verify_server(chain, "localhost"));
    auto extended = trust.with_roots(certificates_from_pem(read("ca.pem")));
    CHECK_NOTHROW(extended->verify_server(chain, "localhost"));
    CHECK_THROWS(trust.verify_server(chain, "localhost"));
    trust.add_root(certificates_from_pem(read("ca.pem")).front());
    CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
    CHECK_NOTHROW(trust.verify_server(chain, "127.0.0.1"));
    CHECK_THROWS(trust.verify_server(chain, "127.0.0.2"));
    CHECK_THROWS(trust.verify_server(chain, "other.example"));
    CHECK_THROWS(trust.verify_server(certificates_from_pem(read("expired.pem")), "localhost"));
    // Warm the decoded leaf, then change only the staple, intermediate or DER suffix.
    CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
    CHECK_THROWS(trust.verify_server(chain, "localhost", hex("3000")));
    CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
    auto invalid = chain;
    invalid[1].push_back(std::byte{0});
    CHECK_THROWS(trust.verify_server(invalid, "localhost"));
    CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
    invalid = chain;
    invalid.front().push_back(std::byte{0});
    CHECK_THROWS(trust.verify_server(invalid, "localhost"));
}

TEST_CASE("caller certificates that do not parse or whose key does not decode throw std::invalid_argument")
{
    using namespace pace::crypto;
    auto read = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto chain = certificates_from_pem(read("localhost-chain.pem"));
    // An empty block, and a block whose Base64 is not a certificate, are bad arguments, not provider failures.
    CHECK_THROWS_AS(
        (void)certificates_from_pem("-----BEGIN CERTIFICATE-----\n-----END CERTIFICATE-----\n"),
        std::invalid_argument
    );
    CHECK_THROWS_AS(
        (void)certificates_from_pem("-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n"),
        std::invalid_argument
    );
    CHECK_THROWS_AS(
        (void)certificates_from_pem(read("localhost.pem") + "-----BEGIN CERTIFICATE-----\n-----END CERTIFICATE-----\n"),
        std::invalid_argument
    );
    const auto garbage = pace::test::bytes_of(0x30, 0x03, 0x02, 0x01, 0x00);
    CHECK_THROWS_AS((void)matches_identity(garbage, "localhost"), std::invalid_argument);
    CHECK_THROWS_AS((void)spki_sha256(garbage), std::invalid_argument);
    const auto message = pace::test::bytes_of(1, 2, 3);
    const std::array<std::byte, 64> signature{};
    CHECK_THROWS_AS(
        (void)verify_signature(garbage, signature_scheme::ecdsa_p256_sha256, message, signature),
        std::invalid_argument
    );
    trust_store trust(trust_roots::none);
    CHECK_THROWS_AS(trust.add_root(garbage), std::invalid_argument);
    CHECK_THROWS_AS(
        credentials(certificate_chain{garbage}, [](signature_scheme, bytes) { return buffer{}; }),
        std::invalid_argument
    );

    // The leaf with its P-256 point moved off the curve: the certificate parses, but its public key does not.
    auto broken = chain.front();
    constexpr std::array<std::byte, 4> point{std::byte{0x03}, std::byte{0x42}, std::byte{0x00}, std::byte{0x04}};
    const auto found = std::ranges::search(broken, point);
    REQUIRE_FALSE(found.empty());
    *(found.begin() + 4 + 63) ^= std::byte{1};
    // Each call either rejects the certificate as a bad argument or, where the provider tolerates the key, answers.
    auto argument_or_value = [](auto&& call)
    {
        try
        {
            (void)call();
        }
        catch (const std::invalid_argument&)
        {
        }
    };
    CHECK_NOTHROW(argument_or_value([&] { return matches_identity(broken, "localhost"); }));
    CHECK_NOTHROW(argument_or_value([&] { return spki_sha256(broken); }));
    CHECK_THROWS_AS(
        (void)verify_signature(broken, signature_scheme::ecdsa_p256_sha256, message, signature),
        std::invalid_argument
    );
    CHECK_THROWS_AS(
        credentials(certificate_chain{broken}, [](signature_scheme, bytes) { return buffer{}; }),
        std::invalid_argument
    );
    // A peer that presents such a leaf fails verification instead of raising a provider error.
    try
    {
        const auto leaf = detail::parse_leaf(certificate_chain{broken});
        CHECK_FALSE(
            detail::verify_handshake_signature(
                leaf.get(),
                signature_scheme::ecdsa_p256_sha256,
                message,
                signature,
                false
            )
        );
    }
    catch (const std::system_error& error)
    {
        CHECK(error.code() == std::errc::protocol_error);
    }
}

TEST_CASE("platform trust roots load and SSL_CERT_FILE overrides the search")
{
    using namespace pace::crypto;
#if defined(__APPLE__) || defined(_WIN32)
    // The platform store is never empty on a supported desktop or CI image.
    CHECK_NOTHROW(trust_store{});
#else
    const auto bundle = (pace::test::certificates() / "ca.pem").string();
    const char* saved = std::getenv("SSL_CERT_FILE");
    const std::string previous = saved ? saved : "";
    REQUIRE(::setenv("SSL_CERT_FILE", bundle.c_str(), 1) == 0);
    std::ifstream input(pace::test::certificates() / "localhost-chain.pem", std::ios::binary);
    const auto chain = certificates_from_pem(std::string(std::istreambuf_iterator<char>(input), {}));
    trust_store overridden;
    CHECK_NOTHROW(overridden.verify_server(chain, "localhost"));
    CHECK_NOTHROW(overridden.with_roots({})->verify_server(chain, "localhost"));
    REQUIRE(::setenv("SSL_CERT_FILE", "/nonexistent/pace-roots.pem", 1) == 0);
    CHECK_THROWS_AS(trust_store{}, std::runtime_error);
    if (saved)
    {
        ::setenv("SSL_CERT_FILE", previous.c_str(), 1);
    }
    else
    {
        ::unsetenv("SSL_CERT_FILE");
    }
#endif
}

TEST_CASE("Android CA store drops the roots the user disabled and adds the user's roots")
{
    namespace fs = std::filesystem;
    using namespace pace::crypto;
    auto read = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };

    struct scratch
    {
        fs::path path;

        scratch()
        {
            std::random_device random;
            do
            {
                path = fs::temp_directory_path() / ("pace-cacerts-" + std::to_string(random()));
            } while (!fs::create_directory(path));
        }

        ~scratch()
        {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    } root;

    auto write = [](const fs::path& file, const std::string& text)
    {
        fs::create_directories(file.parent_path());
        std::ofstream output(file, std::ios::binary);
        output << text;
        REQUIRE(output.good());
    };
    // Android names each file by subject hash; older releases put the text form of the certificate around it.
    write(root.path / "system" / "1a2b3c4d.0", "Certificate:\n    Data:\n        Version: 3 (0x2)\n" + read("ca.pem"));
    write(root.path / "system" / "5e6f7a8b.0", read("sni-ca.pem") + "Certificate:\n    Signature Algorithm\n");
    write(root.path / "system" / "README", "not a certificate\n");
    write(root.path / "removed" / "5e6f7a8b.0", read("sni-ca.pem"));
    write(root.path / "added" / "9c0d1e2f.0", read("client-ca.pem"));
    auto encoded = [](const std::vector<detail::parsed_certificate>& roots)
    {
        certificate_chain result;
        for (const auto& certificate : roots)
        {
            const int size = i2d_X509(certificate.get(), nullptr);
            REQUIRE(size > 0);
            buffer der(static_cast<std::size_t>(size));
            auto* out = reinterpret_cast<unsigned char*>(der.data());
            REQUIRE(i2d_X509(certificate.get(), &out) == size);
            result.push_back(std::move(der));
        }
        std::ranges::sort(result);
        return result;
    };
    auto expected = [&](std::initializer_list<const char*> names)
    {
        certificate_chain result;
        for (const char* name : names)
        {
            result.push_back(certificates_from_pem(read(name)).front());
        }
        std::ranges::sort(result);
        return result;
    };
    CHECK(
        encoded(detail::android_roots(root.path / "system", root.path / "added", root.path / "removed"))
        == expected({"ca.pem", "client-ca.pem"})
    );
    // Without user changes the system roots stand as installed.
    CHECK(
        encoded(detail::android_roots(root.path / "system", root.path / "missing", root.path / "missing"))
        == expected({"ca.pem", "sni-ca.pem"})
    );
}

#ifdef __APPLE__
TEST_CASE("Platform trust evaluation anchors chains its added roots do not, and PACE still checks them")
{
    using namespace pace::crypto;
    auto read = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    auto bytes_of = [&](const char* name) { return pace::test::owned(read(name)); };
    const auto chain = certificates_from_pem(read("localhost-chain.pem"));
    // The test CA is no platform anchor, so the Security framework rejects the chain.
    const auto platform = provider_access::platform_trust_store();
    try
    {
        platform->verify_server(chain, "localhost");
        FAIL("a private CA passed platform trust evaluation");
    }
    catch (const detail::certificate_rejected& error)
    {
        CHECK(std::string_view(error.what()).starts_with("certificate rejected by platform trust evaluation"));
    }
    // Roots added to the store are verified by PACE without consulting the platform.
    const auto extended = platform->with_roots(certificates_from_pem(read("ca.pem")));
    CHECK_NOTHROW(extended->verify_server(chain, "localhost"));
    CHECK_NOTHROW(extended->verify_server(chain, "127.0.0.1"));
    CHECK_THROWS(extended->verify_server(chain, "other.example"));
    CHECK_THROWS_AS(
        extended->verify_server(certificates_from_pem(read("a.example.pem")), "a.example"),
        detail::certificate_rejected
    );

    // A chain the platform anchors: PACE checks the name, the path's key strength and the OCSP staple.
    const auto platform_chain = certificates_from_pem(read("platform-localhost-chain.pem"));
    const auto anchored = provider_access::platform_trust_store(certificates_from_pem(read("platform-ca.pem")));
    CHECK_NOTHROW(anchored->verify_server(platform_chain, "localhost"));
    CHECK_NOTHROW(anchored->verify_server(platform_chain, "127.0.0.1"));
    CHECK_NOTHROW(anchored->verify_server(platform_chain, "localhost", bytes_of("platform-ocsp-good.der")));
    // The leaf alone: the platform supplies the anchor, which PACE uses as the staple's issuer.
    CHECK_NOTHROW(anchored->verify_server(
        certificate_chain{platform_chain.front()},
        "localhost",
        bytes_of("platform-ocsp-good.der")
    ));
    CHECK_THROWS(anchored->verify_server(platform_chain, "other.example"));
    CHECK_THROWS(anchored->verify_server(platform_chain, "127.0.0.2"));
    CHECK_THROWS(anchored->verify_server(platform_chain, "localhost", bytes_of("ocsp-good.der")));
    CHECK_THROWS(anchored->verify_server(chain, "localhost"));
}
#endif

TEST_CASE("Wycheproof X25519, ECDH, signatures, HMAC, HKDF and ML-DSA-65")
{
    using namespace pace::crypto;
    std::ifstream cases(pace::test::test_root() / "crypto" / "wycheproof_vectors.txt");
    REQUIRE(cases.good());
    std::map<std::string, unsigned> counts;
    buffer spki;
    buffer mldsa_seed;
    buffer mldsa_public_key;
    std::string line;
    while (std::getline(cases, line))
    {
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        std::istringstream row(line);
        std::string kind;
        REQUIRE(static_cast<bool>(row >> kind));
        auto field = [&]
        {
            std::string value;
            REQUIRE(static_cast<bool>(row >> value));
            return value == "-" ? buffer{} : hex(value);
        };
        if (kind == "spki")
        {
            spki = field();
            continue;
        }
        if (kind == "mldsa65seed")
        {
            mldsa_seed = field();
            const auto public_hash = field();
            REQUIRE(mldsa_seed.size() == 32);
            mldsa_public_key = mldsa65_public(bytes(mldsa_seed).first<32>());
            CHECK(digest(hash::sha256, mldsa_public_key) == public_hash);
            continue;
        }
        if (kind == "mldsa65public")
        {
            mldsa_public_key = field();
            continue;
        }
        std::string id, verdict;
        REQUIRE(static_cast<bool>(row >> id >> verdict));
        INFO(kind << " tcId " << id << " " << verdict);
        const bool valid = verdict == "valid";
        if (kind == "x25519")
        {
            auto secret = field();
            auto peer = field();
            auto shared = field();
            REQUIRE(secret.size() == 32);
            if (valid)
            {
                CHECK(std::ranges::equal(x25519_shared(std::span(secret).first<32>(), peer), shared));
            }
            else
            {
                CHECK_THROWS((void)x25519_shared(std::span(secret).first<32>(), peer));
            }
        }
        else if (kind == "ecdh256" || kind == "ecdh384")
        {
            auto secret = field();
            auto peer = field();
            auto shared = field();
            const auto curve = kind == "ecdh256" ? named_group::p256 : named_group::p384;
            const auto ike_curve = kind == "ecdh256" ? ike_group::ecp256 : ike_group::ecp384;
            const auto ike_point = bytes(peer).subspan(1);
            if (valid)
            {
                CHECK(std::ranges::equal(ike_vectors::ecp(ike_curve, secret, ike_point), shared));
                CHECK(std::ranges::equal(detail::ecdh_with_private_key(curve, secret, peer), shared));
            }
            else
            {
                CHECK_THROWS(detail::ecdh_with_private_key(curve, secret, peer));
                CHECK_THROWS(ike_vectors::ecp(ike_curve, secret, ike_point));
            }
        }
        else if (kind == "ed25519raw")
        {
            auto public_key = field();
            auto message = field();
            auto proof = field();
            REQUIRE(public_key.size() == 32);
            CHECK_FALSE(ed25519_verify(bytes(public_key).first<32>(), message, proof));
        }
        else if (kind == "hmac256" || kind == "hmac384")
        {
            auto key = field();
            auto message = field();
            auto tag = field();
            const auto algorithm = kind == "hmac256" ? hash::sha256 : hash::sha384;
            CHECK(verify_hmac(algorithm, key, message, tag, tag.size()) == valid);
        }
        else if (kind == "hkdf256" || kind == "hkdf384")
        {
            auto input = field();
            auto salt = field();
            auto info = field();
            std::size_t size{};
            REQUIRE(static_cast<bool>(row >> size));
            auto expected = field();
            const auto algorithm = kind == "hkdf256" ? hash::sha256 : hash::sha384;
            if (valid)
            {
                CHECK(
                    std::ranges::equal(
                        hkdf_expand(algorithm, hkdf_extract(algorithm, salt, input), info, size),
                        expected
                    )
                );
            }
            else
            {
                CHECK_THROWS((void)hkdf_expand(algorithm, hkdf_extract(algorithm, salt, input), info, size));
            }
        }
        else if (kind == "mldsa65sign")
        {
            const auto message = field();
            const auto context = field();
            const auto signature_hash = field();
            const auto seed = bytes(mldsa_seed).first<32>();
            if (valid)
            {
#if defined(OPENSSL_IS_AWSLC) && !defined(PACE_MLDSA_BOTAN)
                // AWS-LC signs only hedged: check that a hedged signature verifies instead of the expected one.
                const auto signature = mldsa65_sign(seed, message, context);
                static_cast<void>(signature_hash);
#else
                const auto signature = mldsa65_sign(seed, message, context, mldsa_signing::deterministic);
                CHECK(digest(hash::sha256, signature) == signature_hash);
#endif
                CHECK(mldsa65_verify(mldsa_public_key, message, signature, context));
            }
            else
            {
                CHECK_THROWS_AS((void)mldsa65_sign(seed, message, context), std::length_error);
                CHECK_THROWS_AS(
                    (void)mldsa65_sign(seed, message, context, mldsa_signing::deterministic),
                    std::length_error
                );
            }
        }
        else if (kind == "mldsa65verify")
        {
            const auto message = field();
            const auto context = field();
            const auto signature = field();
            CHECK(mldsa65_verify(mldsa_public_key, message, signature, context) == valid);
        }
        else
        {
            auto message = field();
            auto proof = field();
            const auto scheme = kind == "ecdsa256"   ? signature_scheme::ecdsa_p256_sha256
                                : kind == "ecdsa384" ? signature_scheme::ecdsa_p384_sha384
                                : kind == "ed25519"  ? signature_scheme::ed25519
                                : kind == "pss2048"  ? signature_scheme::rsa_pss_rsae_sha256
                                : kind == "pkcs2048" ? signature_scheme::rsa_pkcs1_sha256
                                                     : throw std::invalid_argument("unknown Wycheproof kind " + kind);
            CHECK(detail::verify_spki_signature(spki, scheme, message, proof) == valid);
            if (scheme == signature_scheme::ed25519)
            {
                REQUIRE(spki.size() == 44);
                CHECK(ed25519_verify(bytes(spki).last<32>(), message, proof) == valid);
            }
        }
        ++counts[kind];
    }
    CHECK(counts["ed25519raw"] == 30);
    CHECK(counts["mldsa65sign"] == 84);
    CHECK(counts["mldsa65verify"] == 46);
    for (const char* kind :
         {"x25519",
          "ecdh256",
          "ecdh384",
          "ecdsa256",
          "ecdsa384",
          "ed25519",
          "ed25519raw",
          "pss2048",
          "pkcs2048",
          "hmac256",
          "hmac384",
          "hkdf256",
          "hkdf384",
          "mldsa65sign",
          "mldsa65verify"})
    {
        CAPTURE(kind);
        CHECK(counts[kind] > 0);
    }
}

TEST_CASE("SHA-2 digests and the TLS 1.2 PRF match published vectors")
{
    using namespace pace::crypto;
    const auto abc = pace::test::bytes_of('a', 'b', 'c');
    CHECK(digest(hash::sha256, abc) == hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(
        digest(hash::sha384, abc)
        == hex("cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7")
    );
    // The P_SHA256 and P_SHA384 vectors posted to the TLS working group list (2008), also derived independently.
    CHECK(
        std::ranges::equal(
            tls12_prf(
                hash::sha256,
                hex("9bbe436ba940f017b17652849a71db35"),
                "test label",
                hex("a0ba9f936cda311827a6f796ffd5198c"),
                100
            ),
            hex("e3f229ba727be17b8d122620557cd453c2aab21d07c3d495329b52d4e61edb5a6b301791e90d35c9c9a46b4e14baf9af0fa022"
                "f7"
                "077def17abfd3797c0564bab4fbc91666e9def9b97fce34f796789baa48082d122ee42c5a72e5a5110fff70187347b66")
        )
    );
    CHECK(
        std::ranges::equal(
            tls12_prf(
                hash::sha384,
                hex("b80b733d6ceefcdc71566ea48e5567df"),
                "test label",
                hex("cd665cf6a8447dd6ff8b27555edb7465"),
                148
            ),
            hex("7b0c18e9ced410ed1804f2cfa34a336a1c14dffb4900bb5fd7942107e81c83cde9ca0faa60be9fe34f82b1233c9146a0e534cb"
                "40"
                "0fed2700884f9dc236f80edd8bfa961144c9e8d792eca722a7b32fc3d416d473ebc2c5fd4abfdad05d9184259b5bf8cd4d90fa"
                "0d"
                "31e2dec479e4f1a26066f2eea9a69236a3e52655c9e9aee691c8f3a26854308d5eaa3be85e0990703d73e56f")
        )
    );
}

TEST_CASE("OCSP staples accept a good status and reject revoked or unrelated responses")
{
    using namespace pace::crypto;
    auto read = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    auto bytes_of = [&](const char* name) { return pace::test::owned(read(name)); };
    auto chain = certificates_from_pem(read("ocsp-localhost-chain.pem"));
    REQUIRE(chain.size() == 2);
    trust_store trust(trust_roots::none);
    trust.add_root(certificates_from_pem(read("ocsp-ca.pem")).front());
    CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
    CHECK_NOTHROW(trust.verify_server(chain, "localhost", bytes_of("ocsp-good.der")));
    CHECK_THROWS(trust.verify_server(chain, "localhost", bytes_of("ocsp-revoked.der")));
    CHECK_THROWS(trust.verify_server(chain, "localhost", bytes_of("ocsp-other.der")));
}

TEST_CASE("an encrypted PEM private key loads with its password only")
{
    using namespace pace::crypto;
    auto read = [](const char* name)
    {
        std::ifstream input(pace::test::certificates() / name, std::ios::binary);
        REQUIRE(input.good());
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    auto chain = certificates_from_pem(read("localhost-chain.pem"));
    const auto key = read("localhost-key-encrypted.pem");
    const buffer encrypted = pace::test::owned(key);
    credentials unlocked(chain, encrypted, "pace-test-password");
    CHECK(unlocked.supports(signature_scheme::ecdsa_p256_sha256));
    const auto message = pace::test::bytes_of(1, 2, 3);
    CHECK(verify_signature(
        chain.front(),
        signature_scheme::ecdsa_p256_sha256,
        message,
        unlocked.sign(signature_scheme::ecdsa_p256_sha256, message)
    ));
    CHECK_THROWS(credentials(chain, encrypted, "wrong password"));
    CHECK_THROWS(credentials(chain, encrypted));
}
