#include <pace/crypto/certificates.hpp>
#include <pace/crypto/hpke.hpp>
#include <pace/crypto/key_exchange.hpp>
#include <pace/crypto/provider.hpp>
#include "support/pace_test.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

namespace
{
using namespace pace::crypto;

buffer hex(std::string_view input)
{
    buffer result;
    while (!input.empty())
    {
        if (input.size() < 2)
        {
            throw std::invalid_argument("odd length hex test vector");
        }
        unsigned value{};
        auto end = input.data() + 2;
        auto parsed = std::from_chars(input.data(), end, value, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
        {
            throw std::invalid_argument("invalid hex test vector");
        }
        result.push_back(static_cast<std::uint8_t>(value));
        input.remove_prefix(2);
    }
    return result;
}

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
            CHECK(std::ranges::all_of(packet, [](auto byte) { return byte == 0; }));
        }
        ++count;
    }
    CHECK(count > 0);
}

TEST_CASE("HKDF derives RFC 5869 and Wycheproof SHA-384 secrets")
{
    const auto prk = hkdf_extract(hash::sha256, hex("000102030405060708090a0b0c"), buffer(22, 0x0b));
    CHECK(prk == hex("077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5"));
    CHECK(
        hkdf_expand(hash::sha256, prk, hex("f0f1f2f3f4f5f6f7f8f9"), 42)
        == hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865")
    );
    const auto sha384 = hkdf_extract(hash::sha384, {}, hex("60ab7f45b0ad534683b3a6c020d4f775"));
    CHECK(hkdf_expand(hash::sha384, sha384, {}, 20) == hex("3f8b0e4a7b2bff01a26a18f1e07c0218897a324e"));
    CHECK_THROWS_AS(hkdf_expand(hash::sha256, prk, {}, 8161), std::length_error);
}

TEST_CASE("RFC 9001 initial key and AES and ChaCha header protection masks")
{
    using pace::tls::expand_label;
    auto initial = hkdf_extract(hash::sha256, hex("38762cf7f55934b34d179ae6a4c80cadccbb7f0a"), hex("8394c8f03e515708"));
    auto client = expand_label(hash::sha256, initial, "client in", {}, 32);
    auto hp = expand_label(hash::sha256, client, "quic hp", {}, 16);
    REQUIRE(hp == hex("9f50449e04a0e810283a1e9933adedd2"));
    auto sample = hex("d1b1c98dd7689fb8ec11d242b123dc9b");
    CHECK(std::ranges::equal(header_mask(cipher::aes_128_gcm, hp, std::span(sample).first<16>()), hex("437b9aec36")));
    hp = hex("25a282b9e82f06f21f488917a4fc8f1b73573685608597d0efcb076b0ab7a7a4");
    sample = hex("5e5cd55c41f69080575d7999c25a5bfb");
    CHECK(
        std::ranges::equal(header_mask(cipher::chacha20_poly1305, hp, std::span(sample).first<16>()), hex("aefefe7d03"))
    );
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
TEST_CASE("only a TLS 1.3 AES-GCM writer is bounded, and it asks for a rekey halfway")
{
    using namespace pace::tls;
    constexpr std::uint64_t limit = std::uint64_t{1} << 24;
    for (auto algorithm : {cipher::aes_128_gcm, cipher::chacha20_poly1305})
    {
        const buffer secret(32, 1);
        auto writer = record_protection::tls13(algorithm, direction::encrypt, secret);
        auto reader = record_protection::tls13(algorithm, direction::decrypt, secret);
        CHECK_FALSE(writer.needs_rekey());
        record_test_access::advance(writer, limit / 2);
        record_test_access::advance(reader, limit / 2);
        CHECK(writer.needs_rekey() == (algorithm == cipher::aes_128_gcm));
        record_test_access::advance(writer, limit / 2 - 1);
        record_test_access::advance(reader, limit / 2 - 1);
        auto record = writer.seal(content_type::application, buffer{1});
        // A receiver keeps reading past 2^24 records from a peer that never sends KeyUpdate.
        CHECK(reader.open(record).payload == buffer{1});
        if (algorithm == cipher::aes_128_gcm)
        {
            CHECK_THROWS_AS(writer.seal(content_type::application, buffer{1}), std::logic_error);
        }
    }
    auto tls12 = record_protection::tls12(cipher::aes_128_gcm, direction::encrypt, buffer(16, 2), buffer(4, 3));
    record_test_access::advance(tls12, limit);
    CHECK_FALSE(tls12.needs_rekey());
    CHECK_NOTHROW(tls12.seal(content_type::application, buffer{1}));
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
                        buffer(algorithm == cipher::aes_256_gcm ? 48 : 32, 1)
                    );
                }
                return record_protection::tls12(
                    algorithm,
                    mode,
                    buffer(key_size(algorithm), 2),
                    buffer(algorithm == cipher::chacha20_poly1305 ? 12 : 4, 3)
                );
            };
            auto writer = make_epoch(direction::encrypt);
            auto reader = make_epoch(direction::decrypt);
            for (const auto& message : {buffer{}, buffer{0x42, 0}, buffer(16384, 0x63)})
            {
                auto record = writer.seal(content_type::application, message, tls13 && message.empty() ? 17 : 0);
                auto result = reader.open(record);
                CHECK(result.type == content_type::application);
                CHECK(result.payload == message);
            }
            CHECK_THROWS_AS(writer.seal(content_type::application, buffer(16385)), std::invalid_argument);
            auto record = writer.seal(content_type::alert, hex("0100"));
            record.back() ^= 1;
            CHECK_THROWS_AS(reader.open(record), std::system_error);
            record.back() ^= 1;
            CHECK_THROWS_AS(reader.open(record), std::logic_error);
        }
    }
}
} // namespace

TEST_CASE("TLS key shares use uncompressed EC points and ML-KEM followed by X25519")
{
    using namespace pace::crypto;
    for (auto curve : {group::x25519, group::p256, group::p384, group::x25519_mlkem768})
    {
        CAPTURE(static_cast<unsigned>(curve));
        key_exchange client(curve);
        auto offer = client.offer();
        auto server = key_exchange::accept(curve, offer);
        if (curve == group::x25519_mlkem768)
        {
            CHECK(offer.size() == 1216);
            CHECK(server.share.size() == 1120);
            CHECK(server.secret.size() == 64);
        }
        CHECK(client.finish(server.share) == server.secret);
        offer.pop_back();
        CHECK_THROWS(key_exchange::accept(curve, offer));
        server.share.pop_back();
        CHECK_THROWS(client.finish(server.share));
    }
    CHECK_THROWS(key_exchange::accept(group::x25519, buffer(32)));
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
    CHECK_THROWS(reader.open({}, ct));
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
    auto key_bytes = bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size());
    credentials server(chain, key_bytes);
    auto message = hex("abcd1234");
    auto sig = server.sign(signature::ecdsa_p256_sha256, message);
    CHECK(verify_signature(chain.front(), signature::ecdsa_p256_sha256, message, sig));
    credentials delegated(chain, [&server](signature scheme, bytes input) { return server.sign(scheme, input); });
    CHECK(verify_signature(
        chain.front(),
        signature::ecdsa_p256_sha256,
        message,
        delegated.sign(signature::ecdsa_p256_sha256, message)
    ));
    credentials broken(chain, [](signature, bytes) { return buffer{1}; });
    CHECK_THROWS(broken.sign(signature::ecdsa_p256_sha256, message));
    sig.back() ^= 1;
    CHECK_FALSE(verify_signature(chain.front(), signature::ecdsa_p256_sha256, message, sig));
    CHECK_FALSE(server.supports(signature::ecdsa_p384_sha384));
    CHECK_THROWS(credentials(certificates_from_pem(read("a.example.pem")), key_bytes));
    trust_store trust(false);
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
    invalid[1].push_back(0);
    CHECK_THROWS(trust.verify_server(invalid, "localhost"));
    CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
    invalid = chain;
    invalid.front().push_back(0);
    CHECK_THROWS(trust.verify_server(invalid, "localhost"));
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
