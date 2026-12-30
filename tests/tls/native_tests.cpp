#include <pace/net/tcp.hpp>
#ifdef PACE_HAS_QUIC
#include <pace/quic/connection.hpp>
#endif
#include <pace/tls/ech_split.hpp>
#include <pace/tls/session.hpp>
#include <pace/tls/stream.hpp>
#include "crypto/hex.hpp"
#ifdef PACE_ENABLE_PROFILING
#include "runtime/profiling.hpp"
#endif
#include "support/pace_test.hpp"
#include "support/tls_duplex.hpp"
#include "tls/authentication.hpp"
#include "tls/ech_client.hpp"
#include "tls/protocol_driver.hpp"
#include "tls/record.hpp"
#include "tls/ticket_state.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>

#ifndef _WIN32
#ifdef PACE_ENABLE_PROFILING
#include <sys/ioctl.h>
#endif
#include <sys/socket.h>
#include <unistd.h>
#endif

#ifdef PACE_TEST_LIBSSL
#include <openssl/err.h>
#include <openssl/ssl.h>
#ifdef OPENSSL_IS_AWSLC
#include <openssl/hpke.h>
#endif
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

std::shared_ptr<const credentials> client_credentials(std::string_view kind)
{
    const auto name = "client-" + std::string(kind);
    const auto key = fixture((name + "-key.pem").c_str());
    const auto pem = fixture((name + ".pem").c_str()) + fixture("client-ca.pem");
    return std::make_shared<credentials>(
        certificates_from_pem(pem),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
}

session_output connect_sessions(session& client, session& server)
{
    auto client_flight = client.start();
    session_output output;
    for (int i = 0; i < 5 && !client_flight.empty(); ++i)
    {
        output = server.receive(client_flight);
        client_flight = client.receive(output.outbound).outbound;
    }
    return output;
}

template <class T>
T move_connected(T& source)
{
    auto moved = std::move(source);
    // Checking a moved-from object is part of the accessor's contract.
    CHECK_FALSE(source.negotiated()); // NOLINT(bugprone-use-after-move)
    return moved;
}

negotiated_parameters negotiated_of(const auto& connection)
{
    const auto parameters = connection.negotiated();
    if (!parameters)
    {
        throw std::runtime_error("completed TLS handshake did not report negotiated parameters");
    }
    return *parameters;
}

TEST_CASE("TLS reports the actual suite, group and peer signature of a completed handshake")
{
    CHECK(cipher_suite_name(0x1301) == "TLS_AES_128_GCM_SHA256");
    CHECK(cipher_suite_name(0x1302) == "TLS_AES_256_GCM_SHA384");
    CHECK(cipher_suite_name(0x1303) == "TLS_CHACHA20_POLY1305_SHA256");
    CHECK(cipher_suite_name(0xc02b) == "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256");
    CHECK(cipher_suite_name(0xc02c) == "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384");
    CHECK(cipher_suite_name(0xc02f) == "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256");
    CHECK(cipher_suite_name(0xc030) == "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384");
    CHECK(cipher_suite_name(0xcca8) == "TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256");
    CHECK(cipher_suite_name(0xcca9) == "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256");
    CHECK(cipher_suite_name(0xffff).empty());

    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config();
        auto sc = server_config();
        sc.version = version;
        sc.tls13_ciphers = {cipher::aes_256_gcm};
        sc.groups = {version == protocol_version::tls12 ? named_group::x25519 : named_group::x25519_mlkem768};
        sc.tickets = std::make_shared<ticket_keys>();
        cc.on_ticket = [&](auto ticket) { cc.resume = std::move(ticket); };
        for (bool resume : {false, true})
        {
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            CHECK_FALSE(client.negotiated());
            CHECK_FALSE(server.negotiated());
            connect_sessions(client, server);
            REQUIRE(cc.resume);
            REQUIRE(client.resumed() == resume);
            REQUIRE(server.resumed() == resume);
            auto moved = move_connected(client);
            const auto result = negotiated_of(moved);
            const auto remote = negotiated_of(server);
            CHECK(result.version == version);
            CHECK(remote.version == version);
            CHECK(result.cipher_suite == (version == protocol_version::tls12 ? 0xc02b : 0x1302));
            CHECK(remote.cipher_suite == result.cipher_suite);
            if (resume && version == protocol_version::tls12)
            {
                CHECK_FALSE(result.group);
            }
            else
            {
                CHECK(result.group == sc.groups.front());
            }
            CHECK(remote.group == result.group);
            CHECK_FALSE(remote.peer_signature);
            if (resume)
            {
                CHECK_FALSE(result.peer_signature);
            }
            else
            {
                CHECK(result.peer_signature == signature_scheme::ecdsa_p256_sha256);
            }
            (void)server.receive(moved.close_notify());
            (void)moved.receive(server.close_notify());
            CHECK(moved.negotiated().has_value());
            CHECK(server.negotiated().has_value());
        }
    }
}

#ifdef PACE_TEST_LIBSSL
struct peer
{
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx{SSL_CTX_new(TLS_method()), SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};

    explicit peer(
        bool server,
        const char* groups,
        const ech_keys& keys,
        const std::array<std::byte, 32>& sk,
        bool tls12,
        const char* cipher_list
    )
    {
        REQUIRE(ctx);
        REQUIRE(SSL_CTX_set_min_proto_version(ctx.get(), tls12 ? TLS1_2_VERSION : TLS1_3_VERSION) == 1);
        REQUIRE(SSL_CTX_set_max_proto_version(ctx.get(), tls12 ? TLS1_2_VERSION : TLS1_3_VERSION) == 1);
        if (tls12)
        {
            REQUIRE(SSL_CTX_set_cipher_list(ctx.get(), cipher_list) == 1);
        }
        REQUIRE(SSL_CTX_set1_groups_list(ctx.get(), groups) == 1);
        const auto dir = pace::test::certificates();
        if (server)
        {
            REQUIRE(SSL_CTX_use_certificate_chain_file(ctx.get(), (dir / "localhost.pem").string().c_str()) == 1);
            REQUIRE(
                SSL_CTX_use_PrivateKey_file(ctx.get(), (dir / "localhost-key.pem").string().c_str(), SSL_FILETYPE_PEM)
                == 1
            );
        }
        else
        {
            REQUIRE(SSL_CTX_load_verify_locations(ctx.get(), (dir / "ca.pem").string().c_str(), nullptr) == 1);
            SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        }
#ifdef OPENSSL_IS_AWSLC
        if (server && !keys.empty())
        {
            std::unique_ptr<EVP_HPKE_KEY, decltype(&EVP_HPKE_KEY_free)> key(EVP_HPKE_KEY_new(), EVP_HPKE_KEY_free);
            REQUIRE(
                EVP_HPKE_KEY_init(
                    key.get(),
                    EVP_hpke_x25519_hkdf_sha256(),
                    reinterpret_cast<const std::uint8_t*>(sk.data()),
                    sk.size()
                )
                == 1
            );
            std::unique_ptr<SSL_ECH_KEYS, decltype(&SSL_ECH_KEYS_free)> list(SSL_ECH_KEYS_new(), SSL_ECH_KEYS_free);
            auto encoded = keys.front()->encoded();
            REQUIRE(
                SSL_ECH_KEYS_add(
                    list.get(),
                    1,
                    reinterpret_cast<const std::uint8_t*>(encoded.data()),
                    encoded.size(),
                    key.get()
                )
                == 1
            );
            REQUIRE(SSL_CTX_set1_ech_keys(ctx.get(), list.get()) == 1);
        }
#else
        (void)keys;
        (void)sk;
#endif
        ssl.reset(SSL_new(ctx.get()));
        REQUIRE(ssl);
        SSL_set_bio(ssl.get(), BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
        if (server)
        {
            SSL_set_accept_state(ssl.get());
        }
        else
        {
            REQUIRE(SSL_set_tlsext_host_name(ssl.get(), "localhost") == 1);
            REQUIRE(X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl.get()), "localhost", 9) == 1);
#ifdef OPENSSL_IS_AWSLC
            if (!keys.empty())
            {
                auto list = ech_config_list(keys);
                REQUIRE(
                    SSL_set1_ech_config_list(ssl.get(), reinterpret_cast<const std::uint8_t*>(list.data()), list.size())
                    == 1
                );
            }
#endif
            SSL_set_connect_state(ssl.get());
        }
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
};

void interop(
    bool native_client,
    const char* groups,
    bool offer_ech = false,
    const char* tls12_cipher = nullptr,
    bool automatic = false,
    std::optional<cipher> tls13_suite = {},
    bool request_client_certificate = false
)
{
    std::array<std::byte, 32> sk{};
    ech_keys keys;
    auto cc = client_config();
    auto sc = server_config();
    if (offer_ech)
    {
        random_bytes(sk);
        keys.push_back(std::make_shared<ech_key>(42, "public.example", 64, sk));
        cc.ech_configs = ech_config_list(keys);
        sc.decryption_keys = keys;
    }
    if (tls12_cipher && !automatic)
    {
        cc.version = sc.version = protocol_version::tls12;
    }
    if (tls13_suite)
    {
        cc.tls13_ciphers = sc.tls13_ciphers = {*tls13_suite};
    }
    peer other(native_client, groups, keys, sk, tls12_cipher != nullptr, tls12_cipher);
    if (request_client_certificate)
    {
        // Ask for an optional client certificate: the native client answers with an empty Certificate.
        SSL_set_verify(other.ssl.get(), SSL_VERIFY_PEER, nullptr);
    }
    auto native = native_client ? session::client(cc, "localhost") : session::server(sc);
    if (native_client)
    {
        other.put(native.start());
    }
    for (unsigned i = 0; i < 12 && !(native.connected() && SSL_is_init_finished(other.ssl.get())); ++i)
    {
        int result = SSL_do_handshake(other.ssl.get());
        if (result != 1)
        {
            const auto error = SSL_get_error(other.ssl.get(), result);
            INFO("libssl handshake " << std::string(ERR_error_string(ERR_peek_last_error(), nullptr)));
            REQUIRE(error == SSL_ERROR_WANT_READ);
        }
        auto input = other.take();
        for (auto byte : input)
        {
            auto output = native.receive({&byte, 1});
            other.put(output.outbound);
            REQUIRE(output.application.empty());
        }
    }
    REQUIRE(native.connected());
    REQUIRE(SSL_is_init_finished(other.ssl.get()));
    const auto negotiated = negotiated_of(native);
    CHECK(negotiated.version == (tls12_cipher ? protocol_version::tls12 : protocol_version::tls13));
    CHECK(negotiated.cipher_suite == (SSL_CIPHER_get_id(SSL_get_current_cipher(other.ssl.get())) & 0xffff));
    CHECK(negotiated.group.has_value());
    CHECK(negotiated.peer_signature.has_value() == native_client);
    if (tls13_suite)
    {
        auto expected =
            *tls13_suite == cipher::aes_128_gcm ? 0x1301 : (*tls13_suite == cipher::aes_256_gcm ? 0x1302 : 0x1303);
        CHECK((SSL_CIPHER_get_id(SSL_get_current_cipher(other.ssl.get())) & 0xffff) == expected);
    }
#ifdef OPENSSL_IS_AWSLC
    CHECK(static_cast<bool>(SSL_ech_accepted(other.ssl.get())) == offer_ech);
#endif
    const auto ping = pace::test::bytes_of(1, 0, 2, 3);
    if (!tls12_cipher)
    {
        other.put(native.key_update(true));
    }
    other.put(native.write(ping));
    std::array<std::byte, 32> got{};
    REQUIRE(SSL_read(other.ssl.get(), got.data(), got.size()) == static_cast<int>(ping.size()));
    CHECK(std::equal(ping.begin(), ping.end(), got.begin()));
    REQUIRE(SSL_write(other.ssl.get(), ping.data(), static_cast<int>(ping.size())) == static_cast<int>(ping.size()));
    auto output = native.receive(other.take());
    CHECK(output.application == ping);
    other.put(output.outbound);
    other.put(native.close_notify());
    int result = SSL_read(other.ssl.get(), got.data(), got.size());
    CHECK(SSL_get_error(other.ssl.get(), result) == SSL_ERROR_ZERO_RETURN);
    SSL_shutdown(other.ssl.get());
    (void)native.receive(other.take());
    CHECK(native.peer_closed());
}

TEST_CASE("native TLS 1.3 authenticates and exchanges records with a libssl client and server")
{
    for (bool client : {true, false})
    {
        for (auto* name : {"X25519", "X25519MLKEM768", "P-256", "P-384"})
        {
            INFO("native client=" << client << " group=" << name);
            for (auto suite : {cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305})
            {
                interop(client, name, false, nullptr, false, suite);
#ifdef OPENSSL_IS_AWSLC
                interop(client, name, true, nullptr, false, suite);
#endif
            }
        }
    }
}

TEST_CASE("native TLS 1.2 authenticates ECDHE, EMS, Finished and application records in both roles")
{
    for (bool client : {true, false})
    {
        for (auto* suite :
             {"ECDHE-ECDSA-AES128-GCM-SHA256", "ECDHE-ECDSA-AES256-GCM-SHA384", "ECDHE-ECDSA-CHACHA20-POLY1305"})
        {
            INFO("client=" << client << " cipher=" << std::string(suite));
            interop(client, "X25519:P-256", false, suite);
            interop(client, "X25519:P-256", false, suite, true);
        }
    }
}

#endif

TEST_CASE("QUIC TLS authenticates transport parameters and exports both traffic directions")
{
    auto sc = server_config();
    auto cc = client_config();
    cc.alpn = {"h3"};
    sc.alpn = {"h3"};
    const auto server_parameters = pace::test::bytes_of(0x0c, 0);
    auto client = handshake13::client(cc, "localhost", buffer{});
    auto server = handshake13::server(sc, server_parameters);
    auto hello = client.start();
    auto messages = server.receive(hello.level, hello.data);
    REQUIRE(messages.size() == 5);
    for (const auto& msg : messages)
    {
        for (const auto& answer : client.receive(msg.level, msg.data))
        {
            (void)server.receive(answer.level, answer.data);
        }
    }
    REQUIRE(server.connected());
    REQUIRE(client.connected());
    CHECK(server.selected_protocol() == "h3");
    CHECK(std::ranges::equal(client.peer_quic_parameters(), server_parameters));
    CHECK(server.peer_quic_parameters().empty());
    for (auto level : {encryption_level::handshake, encryption_level::application})
    {
        CHECK(
            std::ranges::equal(
                server.traffic_secret(level, direction::encrypt),
                client.traffic_secret(level, direction::decrypt)
            )
        );
    }
}

#ifdef PACE_TEST_LIBSSL
TEST_CASE("a native client answers an optional CertificateRequest with an empty Certificate")
{
    interop(true, "X25519", false, nullptr, false, {}, true);
    interop(true, "X25519", false, "ECDHE-ECDSA-AES128-GCM-SHA256", false, {}, true);
}

#endif

TEST_CASE("native TLS authenticates ECDSA, RSA-PSS and Ed25519 client certificates")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        for (auto* kind : {"ecdsa", "rsa-pss", "ed25519"})
        {
            CAPTURE(static_cast<int>(version));
            CAPTURE(kind);
            auto cc = client_config();
            auto sc = server_config();
            auto identity = client_credentials(kind);
            cc.version = sc.version = version;
            cc.select_client_identity = [&](const client_certificate_request& request)
            {
                CHECK(request.authorities.empty());
                CHECK_FALSE(request.signature_algorithms.empty());
                CHECK(request.certificate_types.empty() == (version == protocol_version::tls13));
                CHECK(request.signature_algorithms_cert.empty() == (version == protocol_version::tls12));
                return identity;
            };
            auto trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
            trust->add_root(identity->chain().back());
            sc.trust = std::move(trust);
            sc.client_auth = pace::tls::client_authentication::require;
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            CHECK(server.peer_certificates().empty());
            CHECK(connect_sessions(client, server).application.empty());
            REQUIRE(client.connected());
            REQUIRE(server.connected());
            CHECK(server.peer_certificates() == identity->chain());
            const auto ping = pace::test::bytes_of(1, 2, 3);
            CHECK(server.receive(client.write(ping)).application == ping);
        }
    }
}

TEST_CASE("TLS advertises configured authorities for client certificate selection")
{
    auto cc = client_config(), sc = server_config();
    const auto selected = client_credentials("ecdsa");
    const std::array candidates{sc.identity, selected};
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(selected->chain().back());
    sc.trust = std::move(trust);
    sc.client_auth = client_authentication::require;
    sc.client_authorities = {
        inspect_certificate(certificates_from_pem(fixture("sni-ca.pem")).front()).subject_der,
        inspect_certificate(selected->chain().back()).subject_der
    };
    unsigned requests = 0;
    cc.select_client_identity = [&](const client_certificate_request& request) -> std::shared_ptr<const credentials>
    {
        ++requests;
        CHECK(std::ranges::equal(request.authorities, sc.client_authorities));
        for (const auto& identity : candidates)
        {
            const auto issuer = inspect_certificate(identity->chain().front()).issuer_der;
            if (std::ranges::find(request.authorities, issuer) != request.authorities.end())
            {
                return identity;
            }
        }
        return {};
    };
    SUBCASE("TLS 1.2")
    {
        cc.version = sc.version = protocol_version::tls12;
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        connect_sessions(client, server);
        REQUIRE(server.connected());
        CHECK(server.peer_certificates() == selected->chain());
        CHECK(requests == 1);
    }
    SUBCASE("TLS 1.3 handshake and post-handshake request")
    {
        cc.version = sc.version = protocol_version::tls13;
        cc.post_handshake_auth = sc.post_handshake_auth = true;
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        connect_sessions(client, server);
        REQUIRE(server.connected());
        CHECK(server.peer_certificates() == selected->chain());
        CHECK(requests == 1);
        auto request = server.request_client_certificate(client_authentication::require);
        (void)server.receive(client.receive(request).outbound);
        CHECK_FALSE(server.client_certificate_pending());
        CHECK(server.peer_certificates() == selected->chain());
        CHECK(requests == 2);
    }
#ifdef PACE_HAS_QUIC
    SUBCASE("QUIC")
    {
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                pace::quic::listener server(io, {"127.0.0.1", 0}, sc);
                pace::quic::connection client(io, cc);
                co_await client.connect(server.local_endpoint(), "localhost");
                const auto peer = co_await server.accept();
                CHECK(peer.peer_certificates() == selected->chain());
                CHECK(requests == 1);
            }
        );
    }
#endif
    SUBCASE("hints do not grant trust")
    {
        sc.trust = cc.trust;
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        CHECK_THROWS_AS(connect_sessions(client, server), alert_error);
        CHECK(requests == 1);
    }
}

TEST_CASE("TLS checks certificate authority names and enclosing lengths at server construction")
{
    auto sc = server_config();
    sc.trust = client_config().trust;
    sc.client_auth = client_authentication::request;
    auto name = inspect_certificate(certificates_from_pem(fixture("client-ca.pem")).front()).subject_der;
    REQUIRE(name.size() < 128);
    auto trailing = name;
    trailing.push_back(std::byte{0});
    auto nonminimal = name;
    nonminimal.insert(nonminimal.begin() + 1, std::byte{0x81});
    auto truncated = name;
    truncated.pop_back();
    for (const auto& bad : {buffer{}, pace::test::bytes_of(0x30, 1, 0), trailing, truncated, nonminimal})
    {
        sc.client_authorities = {bad};
        CHECK_THROWS_AS((void)session::server(sc), std::invalid_argument);
        auto router = server_config();
        add_server_name(router, "invalid.example", sc);
        CHECK_THROWS_AS((void)session::server(router), std::invalid_argument);
    }
    // A CN with 36 ASCII characters takes 49 DER bytes and a two-byte length. 1285 entries fill 65535 bytes.
    auto full = pace::test::bytes_of(0x30, 47, 0x31, 45, 0x30, 43, 6, 3, 0x55, 4, 3, 0x0c, 36);
    full.resize(49, std::byte{'a'});
    auto round_trip = [&]
    {
        auto cc = client_config();
        cc.version = sc.version;
        bool received = false;
        cc.select_client_identity = [&](const client_certificate_request& request)
        {
            received = std::ranges::equal(request.authorities, sc.client_authorities);
            return nullptr;
        };
        auto server = session::server(sc);
        auto client = session::client(cc, "localhost");
        connect_sessions(client, server);
        REQUIRE(server.connected());
        CHECK(received);
    };
    sc.client_authorities.assign(1285, full);
    sc.version = protocol_version::tls12;
    round_trip();
    sc.client_authorities.push_back(name);
    CHECK_THROWS_AS((void)session::server(sc), std::invalid_argument);
    sc.client_authorities.pop_back();
    sc.version = protocol_version::tls13;
    CHECK_THROWS_AS((void)session::server(sc), std::invalid_argument);
    sc.client_authorities.resize(tls13_authorities_limit() / (2 + full.size()));
    round_trip();
}

TEST_CASE("native TLS verifies required client certificates with trust, pins or a callback")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = version;
        cc.identity = client_credentials("ecdsa");
        sc.client_auth = pace::tls::client_authentication::require;
        sc.trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
        auto client = session::client(cc, "localhost");
        auto untrusted = session::server(sc);
        CHECK_THROWS_AS(connect_sessions(client, untrusted), std::system_error);
        CHECK_FALSE(untrusted.connected());
        CHECK(untrusted.peer_certificates().empty());

        std::array<std::byte, 32> pin{};
        std::ranges::copy(spki_sha256(cc.identity->chain().front()), pin.begin());
        sc.spki_pin = pin;
        client = session::client(cc, "localhost");
        auto pinned = session::server(sc);
        connect_sessions(client, pinned);
        CHECK(pinned.connected());

        sc.spki_pin.reset();
        sc.verify_peer = [&](const certificate_chain& chain) { return chain == cc.identity->chain(); };
        client = session::client(cc, "localhost");
        auto callback = session::server(sc);
        connect_sessions(client, callback);
        CHECK(callback.connected());
    }
}

TEST_CASE("TLS 1.3 checks the certificate signature list independently of CertificateVerify")
{
    config settings;
    settings.identity = client_credentials("ed25519");
    constexpr std::array offered{signature_scheme::ed25519};
    constexpr std::array<std::uint16_t, 1> proof{0x0807};
    constexpr std::array<std::uint16_t, 1> ecdsa_sha256{0x0403};
    constexpr std::array<std::uint16_t, 1> ecdsa_sha384{0x0503};
    CHECK(choose_client_certificate(settings, {{}, proof, ecdsa_sha256, {}}, offered).has_value());
    CHECK_FALSE(choose_client_certificate(settings, {{}, proof, ecdsa_sha384, {}}, offered).has_value());
    CHECK_FALSE(choose_client_certificate(settings, {{}, ecdsa_sha256, ecdsa_sha256, {}}, offered).has_value());
}

#ifdef PACE_TEST_LIBSSL
TEST_CASE("native TLS interoperates with a libssl server requesting client certificates")
{
    for (bool tls12 : {false, true})
    {
        for (bool match : {false, true})
        {
            CAPTURE(tls12);
            CAPTURE(match);
            peer other(true, "X25519:P-256", {}, {}, tls12, "ECDHE-ECDSA-AES128-GCM-SHA256");
            REQUIRE(SSL_set1_sigalgs_list(other.ssl.get(), "ecdsa_secp256r1_sha256") == 1);
            const auto ca = (pace::test::certificates() / "client-ca.pem").string();
            REQUIRE(SSL_CTX_load_verify_locations(other.ctx.get(), ca.c_str(), nullptr) == 1);
            SSL_set_client_CA_list(other.ssl.get(), SSL_load_client_CA_file(ca.c_str()));
            SSL_set_verify(other.ssl.get(), SSL_VERIFY_PEER | (match ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), nullptr);
            auto cc = client_config();
            cc.version = tls12 ? protocol_version::tls12 : protocol_version::tls13;
            auto identity = client_credentials(match ? "ecdsa" : "ed25519");
            cc.select_client_identity = [&](const client_certificate_request& request)
            {
                CHECK(request.authorities.size() == 1);
                CHECK(std::ranges::find(request.signature_algorithms, 0x0403) != request.signature_algorithms.end());
                return identity;
            };
            auto client = session::client(cc, "localhost");
            other.put(client.start());
            for (int i = 0; i < 6 && !(client.connected() && SSL_is_init_finished(other.ssl.get())); ++i)
            {
                const int result = SSL_do_handshake(other.ssl.get());
                INFO(std::string(ERR_error_string(ERR_peek_last_error(), nullptr)));
                REQUIRE((result == 1 || SSL_get_error(other.ssl.get(), result) == SSL_ERROR_WANT_READ));
                other.put(client.receive(other.take()).outbound);
            }
            CHECK(client.connected());
            REQUIRE(SSL_is_init_finished(other.ssl.get()));
            CHECK((SSL_get0_peer_certificate(other.ssl.get()) != nullptr) == match);
        }
    }
}

#ifndef OPENSSL_IS_AWSLC
// libssl from OpenSSL implements post-handshake authentication in both roles; AWS-LC's does not.
TEST_CASE("native post-handshake authentication interoperates with libssl in both roles")
{
    const auto dir = pace::test::certificates();
    const auto client_ca = (dir / "client-ca.pem").string();
    auto handshake = [](peer& other, session& native)
    {
        for (unsigned i = 0; i < 12 && !(native.connected() && SSL_is_init_finished(other.ssl.get())); ++i)
        {
            const int result = SSL_do_handshake(other.ssl.get());
            INFO("libssl handshake " << std::string(ERR_error_string(ERR_peek_last_error(), nullptr)));
            REQUIRE((result == 1 || SSL_get_error(other.ssl.get(), result) == SSL_ERROR_WANT_READ));
            other.put(native.receive(other.take()).outbound);
        }
        REQUIRE(native.connected());
        REQUIRE(SSL_is_init_finished(other.ssl.get()));
    };
    std::array<std::byte, 64> got{};
    const auto ping = pace::test::bytes_of(1, 0, 2, 3);
    // A libssl server asks the native client after the handshake.
    for (bool present : {true, false})
    {
        CAPTURE(present);
        peer other(true, "X25519:P-256", {}, {}, false, nullptr);
        REQUIRE(SSL_CTX_load_verify_locations(other.ctx.get(), client_ca.c_str(), nullptr) == 1);
        SSL_set_verify(other.ssl.get(), SSL_VERIFY_PEER | SSL_VERIFY_POST_HANDSHAKE, nullptr);
        auto cc = client_config();
        cc.post_handshake_auth = true;
        if (present)
        {
            cc.identity = client_credentials("ecdsa");
        }
        auto client = session::client(cc, "localhost");
        other.put(client.start());
        handshake(other, client);
        CHECK(SSL_get0_peer_certificate(other.ssl.get()) == nullptr);
        REQUIRE(SSL_verify_client_post_handshake(other.ssl.get()) == 1);
        REQUIRE(
            SSL_write(other.ssl.get(), ping.data(), static_cast<int>(ping.size())) == static_cast<int>(ping.size())
        );
        auto output = client.receive(other.take());
        CHECK(output.application == ping);
        other.put(output.outbound);
        other.put(client.write(ping));
        REQUIRE(SSL_read(other.ssl.get(), got.data(), got.size()) == static_cast<int>(ping.size()));
        CHECK((SSL_get0_peer_certificate(other.ssl.get()) != nullptr) == present);
        CHECK(SSL_get_verify_result(other.ssl.get()) == X509_V_OK);
    }
    // A libssl client answers the native server.
    for (bool present : {true, false})
    {
        CAPTURE(present);
        peer other(false, "X25519:P-256", {}, {}, false, nullptr);
        SSL_set_post_handshake_auth(other.ssl.get(), 1);
        if (present)
        {
            const auto chain = (dir / "client-ecdsa.pem").string();
            const auto key = (dir / "client-ecdsa-key.pem").string();
            REQUIRE(SSL_use_certificate_file(other.ssl.get(), chain.c_str(), SSL_FILETYPE_PEM) == 1);
            REQUIRE(SSL_use_PrivateKey_file(other.ssl.get(), key.c_str(), SSL_FILETYPE_PEM) == 1);
        }
        auto sc = server_config();
        sc.post_handshake_auth = true;
        load_verify_file(sc, dir / "client-ca.pem");
        auto server = session::server(sc);
        handshake(other, server);
        REQUIRE(server.post_handshake_auth_available());
        other.put(server.request_client_certificate());
        // libssl answers while reading; no application data is pending yet.
        CHECK(SSL_read(other.ssl.get(), got.data(), got.size()) <= 0);
        REQUIRE(
            SSL_write(other.ssl.get(), ping.data(), static_cast<int>(ping.size())) == static_cast<int>(ping.size())
        );
        auto output = server.receive(other.take());
        CHECK(output.application == ping);
        CHECK_FALSE(server.client_certificate_pending());
        CHECK(server.peer_verified() == present);
        CHECK(server.peer_certificates().size() == (present ? 1U : 0U));
    }
}
#endif

#endif

TEST_CASE("native PEM file loaders report missing files and invalid contents")
{
    const auto cert = pace::test::certificates() / "localhost.pem";
    const auto bad = pace::test::certificates() / "README.md";
    const auto missing = pace::test::certificates() / "missing.pem";
    const auto other_key = pace::test::certificates() / "a.example-key.pem";
    // Bad contents are bad arguments, like certificates_from_pem; an unreadable file keeps the OS error code.
    CHECK_THROWS_AS((void)credentials::from_pem_files(cert, bad), std::invalid_argument);
    CHECK_THROWS_AS((void)credentials::from_pem_files(bad, other_key), std::invalid_argument);
    CHECK_THROWS_AS((void)credentials::from_pem_files(cert, other_key), std::invalid_argument);
    CHECK_THROWS_AS(
        (void)trust_store(pace::crypto::trust_roots::none).with_roots_from_pem_file(bad),
        std::invalid_argument
    );
    try
    {
        (void)credentials::from_pem_files(cert, missing);
        FAIL("missing TLS key file accepted");
    }
    catch (const std::system_error& error)
    {
        CHECK(error.code() == std::errc::no_such_file_or_directory);
    }
}

#ifdef PACE_TEST_LIBSSL
TEST_CASE("a rejecting HelloRetryRequest authenticates the outer transcript before reporting ECH retry")
{
    std::array<std::byte, 32> key{};
    random_bytes(key);
    auto cfg = client_config();
    cfg.ech_configs = ech_config_list({std::make_shared<ech_key>(1, "localhost", 64, key)});
    random_bytes(key);
    ech_keys replacement{std::make_shared<ech_key>(2, "localhost", 64, key)};
    peer other(true, "P-256", replacement, key, false, nullptr);
    auto client = session::client(cfg, "private.example");
    other.put(client.start());
    bool authenticated = false;
    for (int flight = 0; flight < 4 && !authenticated; ++flight)
    {
        auto result = SSL_do_handshake(other.ssl.get());
        REQUIRE((result == 1 || SSL_get_error(other.ssl.get(), result) == SSL_ERROR_WANT_READ));
        auto output = other.take();
        REQUIRE_FALSE(output.empty());
        try
        {
            other.put(client.receive(output).outbound);
        }
        catch (const ech_retry_error& retry)
        {
            authenticated = true;
#ifdef OPENSSL_IS_AWSLC
            CHECK(retry.retry_configs() == ech_config_list(replacement));
#else
            CHECK(retry.retry_configs().empty());
#endif
            CHECK_FALSE(client.take_pending_alert().empty());
        }
    }
    CHECK(authenticated);
    CHECK_FALSE(client.connected());
}

#endif

template <class Function>
void check_alert(Function operation, alert expected, bool peer = false)
{
    try
    {
        operation();
        FAIL("expected TLS alert");
    }
    catch (const alert_error& error)
    {
        CHECK(error.code() == std::errc::protocol_error);
        CHECK(error.description() == expected);
        CHECK(error.from_peer() == peer);
    }
}

TEST_CASE("TLS sessions and streams report the same alert on both sides of a handshake failure")
{
    auto cc = client_config(), sc = server_config();
    cc.version = sc.version = protocol_version::tls13;
    auto expected = alert::certificate_required;
    bool rejected_by_client = false;
    SUBCASE("missing client certificate after the client Finished")
    {
        sc.trust = cc.trust;
        sc.client_auth = client_authentication::require;
    }
    SUBCASE("TLS 1.2 missing client certificate")
    {
        cc.version = sc.version = protocol_version::tls12;
        sc.trust = cc.trust;
        sc.client_auth = client_authentication::require;
        expected = alert::handshake_failure;
    }
    SUBCASE("disjoint ALPN")
    {
        sc.alpn = {"h2"};
        cc.alpn = {"http/1.1"};
        expected = alert::no_application_protocol;
    }
    SUBCASE("disjoint versions")
    {
        sc.version = protocol_version::tls12;
        expected = alert::protocol_version;
    }
    SUBCASE("locally untrusted certificate")
    {
        cc.trust = std::make_shared<trust_store>(trust_roots::none);
        rejected_by_client = true;
        expected = alert::bad_certificate;
    }

    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    check_alert([&] { connect_sessions(client, server); }, expected);
    auto& local = rejected_by_client ? client : server;
    auto& remote = rejected_by_client ? server : client;
    const auto records = local.take_pending_alert();
    REQUIRE_FALSE(records.empty());
    check_alert([&] { (void)remote.receive(records); }, expected, true);
    CHECK(remote.take_pending_alert().empty());

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            auto observe = [&](stream link, bool is_client) -> pace::task<void>
            {
                try
                {
                    co_await link.handshake(is_client ? "localhost" : "");
                    // TLS 1.3 clients may finish before the server checks the client certificate.
                    std::array<std::byte, 1> out{};
                    (void)co_await link.read_some(out);
                    FAIL("expected TLS stream alert");
                }
                catch (const alert_error& error)
                {
                    CHECK(error.code() == std::errc::protocol_error);
                    CHECK(error.description() == expected);
                    CHECK(error.from_peer() == (is_client != rejected_by_client));
                }
            };
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(observe(stream(std::move(socket), cc, role::client), true));
                    co_await observe(stream(std::move(accepted), sc), false);
                    co_await group.join();
                }
            );
        }
    );
}

TEST_CASE("TLS preserves unknown peer alerts and the original system_error contract")
{
    static_assert(std::is_base_of_v<std::system_error, alert_error>);
    const auto unknown = static_cast<alert>(250);
    const auto records = pace::test::bytes_of(21, 3, 3, 0, 2, 2, 250);
    auto client = session::client(client_config(), "localhost");
    (void)client.start();
    check_alert([&] { (void)client.receive_record(records); }, unknown, true);
    CHECK(client.take_pending_alert().empty());
    auto legacy = session::client(client_config(), "localhost");
    (void)legacy.start();
    try
    {
        (void)legacy.receive(records);
        FAIL("expected protocol error");
    }
    catch (const std::system_error& error)
    {
        CHECK(error.code() == std::errc::protocol_error);
        CHECK(std::string_view(error.what()).find("TLS peer alert") != std::string_view::npos);
    }

    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto peer = co_await listener.accept();
            stream link(std::move(socket), client_config(), role::client);
            co_await peer.write_all(records);
            try
            {
                co_await link.handshake("localhost");
                FAIL("expected unknown TLS stream alert");
            }
            catch (const alert_error& error)
            {
                CHECK(error.description() == unknown);
                CHECK(error.from_peer());
                CHECK(error.code() == std::errc::protocol_error);
            }
        }
    );
}

TEST_CASE("certificate verification rejects weak chains for either peer")
{
    trust_store trust(trust_roots::none);
    trust.add_root(certificates_from_pem(fixture("policy-ca.pem")).front());
    auto check = [&](const char* file, bool accepted)
    {
        CAPTURE(file);
        auto chain = certificates_from_pem(fixture(file));
        auto leaf = pace::crypto::detail::parse_leaf(chain);
        if (accepted)
        {
            CHECK_NOTHROW(trust.verify_server(chain, "localhost"));
            CHECK_NOTHROW(pace::crypto::provider_access::verify_client(trust, leaf.get(), chain));
        }
        else
        {
            CHECK_THROWS_AS(trust.verify_server(chain, "localhost"), pace::crypto::detail::certificate_rejected);
            CHECK_THROWS_AS(
                pace::crypto::provider_access::verify_client(trust, leaf.get(), chain),
                pace::crypto::detail::certificate_rejected
            );
        }
    };
    check("policy-strong-leaf.pem", true);
    check("policy-sha1-leaf.pem", false);
    check("policy-sha1-intermediate.pem", false);
    check("policy-rsa1024-intermediate.pem", false);
}

TEST_CASE("OCSP applies certificate strength to delegated responders")
{
    trust_store trust(trust_roots::none);
    trust.add_root(certificates_from_pem(fixture("policy-ca.pem")).front());
    auto chain = certificates_from_pem(fixture("policy-strong-leaf.pem"));
    CHECK_NOTHROW(trust.verify_server(chain, "localhost", wire::text(fixture("policy-ocsp-strong.der"))));
    CHECK_THROWS_AS(
        trust.verify_server(chain, "localhost", wire::text(fixture("policy-ocsp-sha1.der"))),
        pace::crypto::detail::certificate_rejected
    );
}

TEST_CASE("TLS verifies OCSP with a pin or callback and uses the selected TLS 1.2 host's staple")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        CAPTURE(static_cast<int>(version));
        auto cc = client_config();
        auto sc = server_config();
        const auto key = fixture("localhost-key.pem");
        sc.identity =
            std::make_shared<credentials>(certificates_from_pem(fixture("ocsp-localhost-chain.pem")), wire::text(key));
        sc.version = version;
        cc.request_ocsp = true;
        cc.trust.reset();
        for (bool callback : {false, true})
        {
            CAPTURE(callback);
            if (callback)
            {
                cc.spki_pin.reset();
                cc.verify_peer = [](const auto&) { return true; };
            }
            else
            {
                cc.spki_pin.emplace();
                std::ranges::copy(spki_sha256(sc.identity->chain().front()), cc.spki_pin->begin());
            }
            for (const char* status : {"ocsp-good.der", "ocsp-revoked.der"})
            {
                CAPTURE(status);
                auto listener = server_config();
                listener.ocsp_staple = pace::test::bytes_of(1); // Belongs to the default host only.
                auto staple = fixture(status);
                sc.ocsp_staple = pace::test::owned(staple);
                add_server_name(listener, "localhost", sc);
                auto no_staple = sc;
                no_staple.ocsp_staple.clear();
                add_server_name(listener, "plain.example", no_staple);
                auto client = session::client(cc, "localhost");
                auto server = session::server(listener);
                if (std::string_view(status) == "ocsp-good.der")
                {
                    connect_sessions(client, server);
                    CHECK(server.connected());
                }
                else
                {
                    check_alert([&] { connect_sessions(client, server); }, wire::alert_description::bad_certificate);
                }
                auto plain = cc;
                plain.server_name = "plain.example";
                client = session::client(plain, "localhost");
                server = session::server(listener);
                connect_sessions(client, server);
                CHECK(server.connected());
            }
        }
        cc.verify_peer = {};
        cc.insecure_skip_verify = true;
        CHECK_THROWS_AS((void)session::client(cc, "localhost"), std::invalid_argument);
    }
}

TEST_CASE("optional client authentication accepts an empty chain and verifies a presented chain")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = version;
        sc.client_auth = pace::tls::client_authentication::request;
        sc.tickets = std::make_shared<ticket_keys>();
        auto identity = client_credentials("ecdsa");
        auto trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
        trust->add_root(identity->chain().back());
        sc.trust = trust;
        bool got_ticket = false;
        cc.on_ticket = [&](auto) { got_ticket = true; };
        int requests = 0;
        for (bool send_certificate : {false, true})
        {
            cc.select_client_identity = [&](const auto&)
            {
                ++requests;
                return send_certificate ? identity : nullptr;
            };
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            connect_sessions(client, server);
            CHECK(client.connected());
            CHECK(server.connected());
            CHECK(server.peer_verified() == send_certificate);
            CHECK(server.peer_certificates().empty() != send_certificate);
            CHECK(negotiated_of(server).peer_signature.has_value() == send_certificate);
            CHECK_FALSE(got_ticket);
        }
        CHECK(requests == 2);
        cc.select_client_identity = {};
        cc.identity = identity;
        sc.trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        check_alert([&] { connect_sessions(client, server); }, wire::alert_description::bad_certificate);
        CHECK_FALSE(server.negotiated());
    }
}

TEST_CASE("an automatic client negotiates the version of its SNI-selected host")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.version = protocol_version::tls13;
    auto legacy = sc;
    legacy.version = protocol_version::tls12;
    legacy.alpn = {"legacy"};
    add_server_name(sc, "legacy.example", legacy);
    cc.server_name = "legacy.example";
    cc.alpn = {"legacy"};
    // With TLS 1.3 alone the virtual host cannot negotiate. With both versions it can.
    cc.version = protocol_version::tls13;
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    check_alert([&] { connect_sessions(client, server); }, wire::alert_description::protocol_version);
    cc.version = protocol_version::automatic;
    client = session::client(cc, "localhost");
    server = session::server(sc);
    connect_sessions(client, server);
    REQUIRE(server.connected());
    CHECK(server.selected_protocol() == "legacy");
    CHECK(server.server_name() == "legacy.example");
    CHECK_THROWS_AS((void)server.key_update(false), std::logic_error);
}

TEST_CASE("ECH rejects an unauthenticated outer name as bad_certificate")
{
    std::array<std::byte, 32> key{};
    random_bytes(key);
    auto cc = client_config();
    cc.ech_configs = ech_config_list({std::make_shared<ech_key>(1, "public.example", 64, key)});
    auto client = session::client(cc, "private.example");
    auto server = session::server(server_config());
    check_alert([&] { connect_sessions(client, server); }, wire::alert_description::bad_certificate);
    CHECK_FALSE(client.take_pending_alert().empty());
}

TEST_CASE("native TLS rejects out-of-order messages and wrong identities")
{
    auto client = handshake13::client(client_config(), "wrong.example");
    auto server = handshake13::server(server_config());
    auto hello = client.start();
    auto messages = server.receive(hello.level, hello.data);
    for (std::size_t i = 0; i < 2; ++i)
    {
        (void)client.receive(messages[i].level, messages[i].data);
    }
    CHECK_THROWS((void)client.receive(messages[2].level, messages[2].data));
    CHECK_FALSE(client.connected());
    CHECK_THROWS((void)client.traffic_secret(encryption_level::handshake, direction::encrypt));
    auto other = handshake13::client(client_config(), "localhost");
    (void)other.start();
    CHECK_THROWS((void)other.receive(messages.back().level, messages.back().data));
}
} // namespace

TEST_CASE("failed sessions emit one fatal alert under the active write keys")
{
    auto server = session::server(server_config());
    CHECK_THROWS((void)server.receive(pace::test::bytes_of(21, 3, 3, 0, 1, 0)));
    CHECK(server.take_pending_alert() == pace::test::bytes_of(21, 3, 3, 0, 2, 2, 50));
    CHECK(server.take_pending_alert().empty());
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config(), sc = server_config();
        cc.version = sc.version = version;
        auto client = session::client(cc, "localhost");
        auto peer = session::server(sc);
        auto data = client.start();
        while (!data.empty())
        {
            data = client.receive(peer.receive(data).outbound).outbound;
        }
        REQUIRE(peer.connected());
        auto corrupted = client.write(pace::test::bytes_of(0x42));
        corrupted.back() ^= std::byte{1};
        check_alert([&] { (void)peer.receive(corrupted); }, alert::bad_record_mac);
        auto records = peer.take_pending_alert();
        REQUIRE(records.size() > 7);
        check_alert([&] { (void)client.receive(records); }, alert::bad_record_mac, true);
        CHECK(client.take_pending_alert().empty());
    }
}

TEST_CASE("an ECH-enabled automatic server accepts both plain versions and authenticated ECH")
{
    auto server_settings = server_config();
    std::array<std::byte, 32> sk{};
    random_bytes(sk);
    server_settings.decryption_keys = {std::make_shared<ech_key>(42, "public.example", 64, sk)};
    for (auto version : {protocol_version::tls12, protocol_version::tls13, protocol_version::automatic})
    {
        auto cfg = client_config();
        cfg.version = version;
        bool ech = version == protocol_version::automatic;
        if (ech)
        {
            cfg.ech_configs = ech_config_list(server_settings.decryption_keys);
        }
        auto client = session::client(cfg, "localhost"), server = session::server(server_settings);
        auto data = client.start();
        for (int i = 0; i < 8 && !data.empty(); ++i)
        {
            data = client.receive(server.receive(data).outbound).outbound;
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        CHECK(client.ech_accepted() == ech);
        CHECK(server.ech_accepted() == ech);
        CHECK(server.receive(client.write(pace::test::bytes_of(42))).application == pace::test::bytes_of(42));
    }
}

TEST_CASE("an ECH inner host can use TLS 1.3 on a TLS 1.2 default listener")
{
    auto listener = server_config();
    listener.version = protocol_version::tls12;
    std::array<std::byte, 32> secret{};
    random_bytes(secret);
    listener.decryption_keys = {std::make_shared<ech_key>(7, "public.example", 64, secret)};
    auto host = server_config();
    host.version = protocol_version::tls13;
    host.alpn = {"http/1.1"};
    add_server_name(listener, "localhost", host);

    auto client = client_config();
    client.server_name = "legacy.example";
    auto plain = session::client(client, "localhost");
    auto server = session::server(listener);
    connect_sessions(plain, server);
    REQUIRE(server.connected());
    CHECK_THROWS_AS((void)server.key_update(false), std::logic_error);

    client.server_name.reset();
    client.ech_configs = ech_config_list(listener.decryption_keys);
    client.alpn = {"http/1.1"};
    auto encrypted = session::client(client, "localhost");
    server = session::server(listener);
    connect_sessions(encrypted, server);
    CHECK(server.ech_accepted());
    CHECK(server.server_name() == "localhost");
    CHECK(server.selected_protocol() == "http/1.1");
}

TEST_CASE("TLS virtual hosts select the inner name even when ECH retries the key share")
{
    auto router = server_config();
    router.unknown_sni = sni_policy::reject;
    std::array<std::byte, 32> secret{};
    random_bytes(secret);
    router.decryption_keys = {std::make_shared<ech_key>(42, "public.example", 64, secret)};
    auto selected = server_config();
    selected.alpn = {"tenant"};
    selected.groups = {named_group::p256};
    add_server_name(router, "localhost", selected);
    selected.alpn.clear();
    auto settings = client_config();
    settings.alpn = {"tenant"};
    settings.ech_configs = ech_config_list(router.decryption_keys);
    auto client = session::client(settings, "localhost");
    auto server = session::server(router);
    connect_sessions(client, server);
    REQUIRE(server.connected());
    CHECK(server.ech_accepted());
    CHECK(server.hello_retried());
    CHECK(server.server_name() == "localhost");
    CHECK(client.selected_protocol() == "tenant");
    CHECK(client.peer_verified());
}

TEST_CASE("ECH authenticates the inner handshake in shared and split deployments")
{
    std::array<std::byte, 32> sk{};
    random_bytes(sk);
    ech_keys keys{std::make_shared<ech_key>(42, "public.example", 64, sk)};
    for (bool split : {false, true})
    {
        auto client_settings = client_config();
        client_settings.ech_configs = ech_config_list(keys);
        auto sc = server_config();
        if (split)
        {
            sc.ech_backend = true;
        }
        else
        {
            sc.decryption_keys = keys;
        }
        auto server = handshake13::server(sc);
        auto client = handshake13::client(client_settings, "localhost");
        auto hello = client.start();
        const auto wire = pace::test::text(hello.data);
        CHECK(wire.find("localhost") == std::string::npos);
        CHECK(wire.find("public.example") != std::string::npos);
        ech_frontend frontend(keys);
        if (split)
        {
            auto inner = frontend.open(hello.data);
            REQUIRE(inner);
            hello.data = std::move(*inner);
        }
        auto messages = server.receive(hello.level, hello.data);
        for (const auto& msg : messages)
        {
            for (const auto& fin : client.receive(msg.level, msg.data))
            {
                (void)server.receive(fin.level, fin.data);
            }
        }
        CHECK(client.connected());
        CHECK(server.connected());
    }
}

TEST_CASE("ECH retry configurations reach the client only after authenticating the public name")
{
    std::array<std::byte, 32> sk{};
    random_bytes(sk);
    auto cc = client_config();
    cc.ech_configs = ech_config_list({std::make_shared<ech_key>(1, "localhost", 64, sk)});
    random_bytes(sk);
    auto sc = server_config();
    sc.decryption_keys = {std::make_shared<ech_key>(2, "localhost", 64, sk)};
    auto client = handshake13::client(cc, "private.example");
    auto server = handshake13::server(sc);
    auto hello = client.start();
    auto messages = server.receive(hello.level, hello.data);
    REQUIRE(messages.size() == 5);
    for (unsigned i = 0; i < 4; ++i)
    {
        (void)client.receive(messages[i].level, messages[i].data);
    }
    try
    {
        (void)client.receive(messages[4].level, messages[4].data);
        FAIL("ECH rejection reported a successful connection");
    }
    catch (const ech_retry_error& retry)
    {
        CHECK(retry.retry_configs() == ech_config_list(sc.decryption_keys));
    }
    CHECK_FALSE(client.connected());
}

namespace
{
using native_tcp = pace::tls::stream;
static_assert(pace::byte_stream<native_tcp>);

pace::task<void> native_server(pace::tcp::listener& listener, config sc, const std::string& message)
{
    auto tcp = co_await listener.accept();
    auto hello = co_await inspect_client_hello(tcp, co_await tcp.read_exact(3));
    pace::test::require(hello.hello().server_name == "localhost", "native handoff SNI");
    native_tcp secure(std::move(tcp), std::move(sc), hello.records);
    co_await secure.handshake();
    auto received = co_await pace::read_exact(secure, message.size());
    pace::test::require(pace::as_string_view(received) == message, "native TLS application payload");
    co_await pace::write(secure, received);
    co_await secure.shutdown_write();
}

pace::task<void> native_client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    config cc,
    const std::string& message
)
{
    auto tcp = co_await pace::tcp::connect(std::move(endpoint), {.context = &io});
    native_tcp secure(std::move(tcp), std::move(cc), {}, role::client);
    co_await secure.handshake("localhost");
    co_await pace::write(secure, message);
    auto echoed = co_await pace::read_exact(secure, message.size());
    pace::test::require(pace::as_string_view(echoed) == message, "native TLS echo");
    std::array<std::byte, 1> last{};
    pace::test::require((co_await secure.read_some(last)) == 0, "native close_notify");
    io.stop();
}

TEST_CASE("a native TLS 1.3 stream carries an independent TLS 1.2 session")
{
    pace::io_context io;
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto server = [&]() -> pace::task<void>
    {
        auto sc = server_config();
        sc.version = protocol_version::tls13;
        native_tcp outer(co_await listener.accept(), sc);
        co_await outer.handshake();
        sc.version = protocol_version::tls12;
        native_tcp inner(std::move(outer), sc);
        co_await inner.handshake();
        auto data = co_await pace::read_exact(inner, 4);
        co_await pace::write(inner, data);
        co_await inner.shutdown_write();
    };
    auto client = [&]() -> pace::task<void>
    {
        auto cc = client_config();
        cc.version = protocol_version::tls13;
        auto tcp = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
        native_tcp outer(std::move(tcp), cc, {}, role::client);
        co_await outer.handshake("localhost");
        cc.version = protocol_version::tls12;
        native_tcp inner(std::move(outer), cc, {}, role::client);
        co_await inner.handshake("localhost");
        co_await pace::write(inner, "ping");
        pace::test::require(pace::as_string_view(co_await pace::read_exact(inner, 4)) == "ping", "nested TLS response");
        std::array<std::byte, 1> last{};
        pace::test::require(co_await inner.read_some(last) == 0, "nested close_notify");
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
}

TEST_CASE("native TLS stream handles a pre-read prefix, multiple records and close_notify")
{
    for (auto version : {protocol_version::tls12, protocol_version::automatic})
    {
        pace::io_context io;
        auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
        auto cc = client_config(), sc = server_config();
        cc.version = sc.version = version;
        const std::string message(48000, 'p');
        io.spawn(native_server(listener, std::move(sc), message));
        io.spawn(native_client(io, listener.local_endpoint(), std::move(cc), message));
        io.run();
    }
}
} // namespace

TEST_CASE("a split-mode ECH frontend routes by the inner name and relays an authenticated connection")
{
    std::array<std::byte, 32> sk{};
    random_bytes(sk);
    ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, sk)};
    for (bool retry : {false, true})
    {
        for (bool use_ech : {true, false})
        {
            CAPTURE(retry);
            CAPTURE(use_ech);
            pace::io_context io;
            pace::tcp::listener front(io, {"127.0.0.1", 0});
            pace::tcp::listener back(io, {"127.0.0.1", 0});
            auto sc = server_config();
            sc.ech_backend = use_ech; // Trust ClientHelloInner only from the frontend connection.
            if (retry)
            {
                sc.groups = {named_group::p256}; // Forces a HelloRetryRequest for the client's key shares.
            }
            auto cc = client_config();
            if (use_ech)
            {
                cc.ech_configs = ech_config_list(keys);
            }
            const std::string message = "split ECH";
            std::vector<ech_route> routes;
            bool accepted = false;
            auto frontend = [&]() -> pace::task<void>
            {
                auto connection = co_await front.accept();
                co_await serve_ech_frontend(
                    std::move(connection),
                    keys,
                    [&](const ech_route& route) -> pace::task<pace::tcp::stream>
                    {
                        routes.push_back(route);
                        co_return co_await pace::tcp::connect(back.local_endpoint(), {.context = &io});
                    }
                );
            };
            auto backend = [&]() -> pace::task<void>
            {
                native_tcp secure(co_await back.accept(), sc);
                co_await secure.handshake();
                auto received = co_await pace::read_exact(secure, message.size());
                pace::test::require(pace::as_string_view(received) == message, "split ECH request");
                co_await pace::write(secure, received);
                co_await secure.shutdown_write();
            };
            auto client = [&]() -> pace::task<void>
            {
                native_tcp
                    secure(co_await pace::tcp::connect(front.local_endpoint(), {.context = &io}), cc, {}, role::client);
                co_await secure.handshake("localhost");
                accepted = secure.ech_accepted();
                co_await pace::write(secure, message);
                pace::test::require(
                    pace::as_string_view(co_await pace::read_exact(secure, message.size())) == message,
                    "split ECH reply"
                );
                std::array<std::byte, 1> last{};
                pace::test::require((co_await secure.read_some(last)) == 0, "split ECH close_notify");
                co_await secure.shutdown_write();
                io.stop();
            };
            io.spawn(frontend());
            io.spawn(backend());
            io.spawn(client());
            io.run();
            CHECK(accepted == use_ech);
            REQUIRE(routes.size() == 1);
            CHECK(routes.front().server_name == "localhost");
            CHECK(routes.front().ech_accepted == use_ech);
        }
    }
}

TEST_CASE("TLS 1.3 PSK, key rotation, opt-in early data, and single-use replay protection")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    std::shared_ptr<const session_ticket> ticket;
    cc.on_ticket = [&](auto next) { ticket = std::move(next); };
    cc.alpn = sc.alpn = {"http/1.1"};
    sc.max_early_data = 256;
    const auto request = pace::test::bytes_of(0x41, 0x42, 0x43);
    auto exchange = [&](bool expect_resume, bool send_early, bool accept_early)
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto ch = client.start();
        if (send_early)
        {
            CHECK_THROWS_AS((void)client.write_early(buffer(257)), std::invalid_argument);
            auto data = client.write_early(request);
            ch.insert(ch.end(), data.begin(), data.end());
        }
        else
        {
            CHECK_THROWS_AS((void)client.write_early(request), std::logic_error);
        }
        auto sh = server.receive(ch);
        CHECK(sh.early_data == (accept_early ? request : buffer{}));
        CHECK(sh.application.empty());
        auto fin = client.receive(sh.outbound);
        REQUIRE(client.connected());
        auto nst = server.receive(fin.outbound);
        REQUIRE(server.connected());
        CHECK(client.resumed() == expect_resume);
        CHECK(server.resumed() == expect_resume);
        CHECK(client.early_data_accepted() == accept_early);
        CHECK(server.early_data_accepted() == accept_early);
        CHECK_FALSE(nst.outbound.empty());
        (void)client.receive(nst.outbound);
        CHECK(server.receive(client.write(request)).application == request);
    };
    exchange(false, false, false);
    REQUIRE(ticket);
    cc.resume = ticket;
    exchange(true, false, false);
    cc.max_early_data = 256;
    exchange(true, true, true);
    exchange(true, true, false);
    sc.tickets->rotate();
    exchange(true, true, false);
    sc.tickets->rotate();
    exchange(false, true, false);
}

TEST_CASE("reissued tickets end one ticket lifetime after the full handshake that started the chain")
{
    using namespace std::chrono_literals;
    using pace::tls::detail::ticket_keys_access;
    // RFC 8446 section 4.6.1: resuming again and again does not put off the next full handshake. The ring's ticket
    // clock is stopped and moved by hand, so no step depends on how long a handshake takes.
    for (auto version : {protocol_version::tls13, protocol_version::tls12})
    {
        CAPTURE(static_cast<int>(version));
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = version;
        auto keys = std::make_shared<ticket_keys>(60s);
        sc.tickets = keys;
        std::shared_ptr<const session_ticket> ticket;
        cc.on_ticket = [&](auto next) { ticket = std::move(next); };
        // Whether a TLS 1.2 ServerHello promised a ticket with an empty session_ticket extension (RFC 5077).
        bool promised = false;
        // Whether the server resumes `offered`, which the client offers whatever lifetime it advertised.
        const auto connect = [&](const std::shared_ptr<const session_ticket>& offered)
        {
            if (offered)
            {
                auto copy = std::make_shared<session_ticket>(*offered);
                pace::tls::detail::ticket_access::state(*copy).lifetime = 1h;
                cc.resume = std::move(copy);
            }
            ticket.reset();
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            auto answer = server.receive(client.start()).outbound;
            if (version == protocol_version::tls12)
            {
                // The first record starts with the ServerHello: version, random, session ID, suite, compression.
                wire::reader record(answer);
                REQUIRE(record.integer(1) == 22);
                (void)record.take(2);
                wire::reader messages(record.vector(2));
                REQUIRE(messages.integer(1) == 2);
                wire::reader hello(messages.vector(3));
                (void)hello.take(2 + 32);
                (void)hello.vector(1);
                (void)hello.take(3);
                wire::reader extensions(hello.vector(2));
                promised = false;
                while (!extensions.empty())
                {
                    promised = promised || extensions.integer(2) == 35;
                    (void)extensions.vector(2);
                }
            }
            auto flight = client.receive(answer).outbound;
            for (int i = 0; i < 5 && !flight.empty(); ++i)
            {
                flight = client.receive(server.receive(flight).outbound).outbound;
            }
            REQUIRE(client.connected());
            REQUIRE(server.connected());
            CHECK(client.resumed() == server.resumed());
            return server.resumed();
        };
        const auto start = 1000s;
        ticket_keys_access::fix_clock(*keys, start);
        const bool tls12 = version == protocol_version::tls12;
        CHECK_FALSE(connect(nullptr));
        CHECK(promised == tls12);
        REQUIRE(ticket);
        CHECK(ticket->lifetime() == 60s);
        ticket_keys_access::fix_clock(*keys, start + 30500ms);
        CHECK(connect(ticket));
        CHECK(promised == tls12);
        // The reissued ticket advertises the whole seconds left of the chain, not a fresh lifetime.
        REQUIRE(ticket);
        CHECK(ticket->lifetime() == 29s);
        const auto reissued = ticket;
        // With less than a second left the server still resumes, but issues no ticket; a TLS 1.2 server promises none.
        ticket_keys_access::fix_clock(*keys, start + 59999ms);
        CHECK(connect(reissued));
        CHECK_FALSE(promised);
        CHECK_FALSE(ticket);
        // One lifetime after the full handshake, the ticket issued 30.5 s into it no longer resumes.
        ticket_keys_access::fix_clock(*keys, start + 60s);
        CHECK_FALSE(connect(reissued));
        CHECK(promised == tls12);
        CHECK(ticket);
    }
}

TEST_CASE("a ticket sealed in the 1.0 claims layout falls back to a full handshake")
{
    using pace::tls::detail::ticket_keys_access;
    for (auto version : {protocol_version::tls13, protocol_version::tls12})
    {
        CAPTURE(static_cast<int>(version));
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = version;
        sc.tickets = std::make_shared<ticket_keys>();
        std::shared_ptr<const session_ticket> ticket;
        cc.on_ticket = [&](auto next) { ticket = std::move(next); };
        {
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            connect_sessions(client, server);
        }
        REQUIRE(ticket);
        // Rewrite the genuine claims into the 1.0 layout: the protocol version first, and in TLS 1.3 no time of the
        // full handshake after the time of issue. TLS 1.2 kept one time, so only its first octet differs.
        const auto& identity = pace::tls::detail::ticket_access::state(*ticket).identity;
        auto claims = ticket_keys_access::open(*sc.tickets, identity);
        REQUIRE(claims);
        const bool tls13 = version == protocol_version::tls13;
        CHECK(pace::test::octet((*claims)[0]) == (tls13 ? 0x23u : 0x22u));
        (*claims)[0] = std::byte{tls13 ? std::uint8_t{13} : std::uint8_t{12}};
        if (tls13)
        {
            // Claims: layout, scope (32), cipher suite (2), time of issue (8), time of the full handshake (8).
            const auto authenticated = claims->begin() + 1 + 32 + 2 + 8;
            claims->erase(authenticated, authenticated + 8);
        }
        auto old = std::make_shared<session_ticket>(*ticket);
        pace::tls::detail::ticket_access::state(*old).identity = ticket_keys_access::seal(*sc.tickets, *claims);
        cc.resume = std::move(old);
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        CHECK_NOTHROW(connect_sessions(client, server));
        CHECK(client.connected());
        CHECK(server.connected());
        CHECK_FALSE(server.resumed());
    }
}

TEST_CASE("h2 tickets resume but TCP discards offered HTTP/2 early data")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    sc.alpn = {"h2", "http/1.1"};
    sc.max_early_data = 1024;
    cc.alpn = {"h2", "http/1.1"};
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    connect_sessions(client, server);
    REQUIRE(cc.resume);
    CHECK(cc.resume->max_early_data() == 0);

    auto offered = std::make_shared<session_ticket>(*cc.resume);
    pace::tls::detail::ticket_access::state(*offered).max_early_data = 1024;
    cc.resume = std::move(offered);
    cc.max_early_data = 1024;
    client = session::client(cc, "localhost");
    server = session::server(sc);
    auto hello = client.start();
    wire::append(hello, client.write_early(wire::text("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n")));
    auto flight = server.receive(hello);
    CHECK(flight.early_data.empty());
    auto response = client.receive(flight.outbound);
    (void)server.receive(response.outbound);
    CHECK(client.resumed());
    CHECK(server.resumed());
    CHECK_FALSE(client.early_data_accepted());
}

TEST_CASE("a rejected cached certificate falls back to a full handshake")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = version;
        sc.alpn = cc.alpn = {"http/1.1"};
        sc.tickets = std::make_shared<ticket_keys>();
        sc.max_early_data = 1024;
        std::shared_ptr<const session_ticket> ticket;
        cc.on_ticket = [&](auto next) { ticket = std::move(next); };
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        connect_sessions(client, server);
        REQUIRE(ticket);

        auto expired = std::make_shared<session_ticket>(*ticket);
        pace::tls::detail::ticket_access::state(*expired).chain = certificates_from_pem(fixture("expired.pem"));
        cc.resume = std::move(expired);
        cc.max_early_data = 1024;
        client = session::client(cc, "localhost");
        server = session::server(sc);
        connect_sessions(client, server);
        CHECK(client.connected());
        CHECK(server.connected());
        CHECK_FALSE(client.resumed());
        CHECK_FALSE(client.early_data_accepted());
        CHECK(client.peer_certificates() == sc.identity->chain());
    }
}

TEST_CASE("resumption cannot reuse a cached result after changing trust or a pin")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    for (bool pinned : {false, true})
    {
        CAPTURE(pinned);
        auto first = cc;
        if (pinned)
        {
            first.spki_pin.emplace();
            std::ranges::copy(spki_sha256(sc.identity->chain().front()), first.spki_pin->begin());
        }
        first.on_ticket = [&](auto next) { first.resume = std::move(next); };
        auto client = session::client(first, "localhost");
        auto server = session::server(sc);
        connect_sessions(client, server);
        REQUIRE(first.resume);
        client = session::client(first, "localhost");
        server = session::server(sc);
        connect_sessions(client, server);
        CHECK(client.resumed());
        if (pinned)
        {
            first.spki_pin->front() ^= std::byte{1};
        }
        else
        {
            first.trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
        }
        client = session::client(first, "localhost");
        server = session::server(sc);
        check_alert([&] { connect_sessions(client, server); }, wire::alert_description::bad_certificate);
    }
}

TEST_CASE("ticket verification reruns callbacks on each connection and once across HelloRetryRequest")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.version = cc.version = protocol_version::tls13;
    sc.groups = {named_group::p256};
    sc.tickets = std::make_shared<ticket_keys>();
    int verifications = 0;
    cc.verify_peer = [&](const auto&) { return ++verifications != 3; };
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    for (int round = 0; round < 3; ++round)
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        connect_sessions(client, server);
        CHECK(client.hello_retried());
        CHECK(client.resumed() == (round == 1));
        CHECK(verifications == (round == 2 ? 4 : round + 1));
    }
}

TEST_CASE("a server that rejects ECH skips the client's early data and asks it to retry")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    std::shared_ptr<const session_ticket> ticket;
    cc.on_ticket = [&](auto next) { ticket = std::move(next); };
    cc.alpn = sc.alpn = {"http/1.1"};
    sc.max_early_data = 256;
    std::array<std::byte, 32> sk{};
    random_bytes(sk);
    sc.decryption_keys = {std::make_shared<ech_key>(1, "localhost", 64, sk)};
    cc.ech_configs = ech_config_list(sc.decryption_keys);
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto sh = server.receive(client.start());
        auto fin = client.receive(sh.outbound);
        (void)client.receive(server.receive(fin.outbound).outbound);
        REQUIRE(client.ech_accepted());
        REQUIRE(ticket);
    }
    cc.resume = ticket;
    cc.max_early_data = 256;
    {
        // Accepted ECH: the inner hello's real PSK resumes and its early data is delivered.
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto ch = client.start();
        auto early = client.write_early(pace::test::bytes_of(0x41));
        ch.insert(ch.end(), early.begin(), early.end());
        auto sh = server.receive(ch);
        CHECK(sh.early_data == pace::test::bytes_of(0x41));
        auto fin = client.receive(sh.outbound);
        (void)server.receive(fin.outbound);
        CHECK(client.ech_accepted());
        CHECK(server.resumed());
    }
    // The server rotates to a key the client has not seen yet.
    random_bytes(sk);
    sc.decryption_keys = {std::make_shared<ech_key>(2, "localhost", 64, sk)};
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    auto ch = client.start();
    auto early = client.write_early(pace::test::bytes_of(0x41, 0x42));
    ch.insert(ch.end(), early.begin(), early.end());
    // The outer hello offers early data with a GREASE PSK, so the server skips the early records.
    auto sh = server.receive(ch);
    CHECK(sh.early_data.empty());
    CHECK_FALSE(server.resumed());
    CHECK_THROWS_AS((void)client.receive(sh.outbound), ech_retry_error);
}

namespace
{
bool grease_value(std::uint16_t value)
{
    return (value & 0x0f0f) == 0x0a0a && (value >> 12) == ((value >> 4) & 15);
}

std::uint16_t u16(bytes data, std::size_t at)
{
    return static_cast<std::uint16_t>(
        (std::to_integer<unsigned>(data[at]) << 8) | std::to_integer<unsigned>(data[at + 1])
    );
}

// The extensions of a framed ClientHello, by type, and the first cipher suite.
std::map<std::uint16_t, buffer> hello_extensions(bytes hello, std::uint16_t& first_suite)
{
    std::size_t at = 4 + 2 + 32;
    at += 1 + pace::test::octet(hello[at]);
    first_suite = u16(hello, at + 2);
    at += 2 + u16(hello, at);
    at += 1 + pace::test::octet(hello[at]);
    const auto end = at + 2 + u16(hello, at);
    REQUIRE(end == hello.size());
    std::map<std::uint16_t, buffer> result;
    for (at += 2; at < end;)
    {
        const auto type = u16(hello, at), size = u16(hello, at + 2);
        result.emplace(
            type,
            buffer(
                hello.begin() + static_cast<std::ptrdiff_t>(at + 4),
                hello.begin() + static_cast<std::ptrdiff_t>(at + 4 + size)
            )
        );
        at += 4 + size;
    }
    return result;
}
} // namespace

TEST_CASE("an explicitly selected TLS 1.3 cipher is the only suite in a TLS 1.3 ClientHello")
{
    auto cfg = client_config();
    cfg.tls13_ciphers = {cipher::chacha20_poly1305};
    auto client = handshake13::client(cfg, "localhost");
    const auto hello = client.start();
    constexpr std::size_t session_id_length_offset = 4 + 2 + 32;
    const auto list = session_id_length_offset + 1 + pace::test::octet(hello.data.at(session_id_length_offset));
    REQUIRE(u16(hello.data, list) == 2);
    CHECK(u16(hello.data, list + 2) == 0x1303);
}

TEST_CASE("a ClientHello carries RFC 8701 GREASE in every list and avoids the 256-511 byte range")
{
    for (bool hybrid : {true, false})
    {
        auto cc = client_config();
        if (!hybrid)
        {
            cc.groups = {named_group::x25519, named_group::p256, named_group::p384};
        }
        auto client = handshake13::client(cc, "localhost");
        const auto hello = client.start();
        CAPTURE(hybrid);
        CAPTURE(hello.data.size());
        CHECK((hello.data.size() < 256 || hello.data.size() >= 512));
        std::uint16_t suite{};
        auto ext = hello_extensions(hello.data, suite);
        CHECK(grease_value(suite));
        CHECK(std::ranges::count_if(ext, [](const auto& entry) { return grease_value(entry.first); }) == 1);
        CHECK(grease_value(u16(ext.at(10), 2)));
        CHECK(grease_value(u16(ext.at(13), 2)));
        CHECK(grease_value(u16(ext.at(43), 1)));
        const auto modes = ext.at(45);
        REQUIRE(modes.size() == 3);
        CHECK((pace::test::octet(modes[1]) - 0x0b) % 0x1f == 0);
        CHECK(modes[2] == std::byte{1});
        const auto shares = ext.at(51);
        CHECK(u16(shares, 2) == u16(ext.at(10), 2));
        CHECK(u16(shares, 4) == 1);
        // The real lists follow the GREASE entries, and a full handshake still succeeds.
        auto server = handshake13::server(server_config());
        auto flight = server.receive(hello.level, hello.data);
        for (const auto& message : flight)
        {
            for (const auto& reply : client.receive(message.level, message.data))
            {
                (void)server.receive(reply.level, reply.data);
            }
        }
        CHECK(client.connected());
        CHECK(server.connected());
    }
}

TEST_CASE("a second outer ClientHello drops early_data and inserts the retry cookie before pre_shared_key")
{
    auto retry = [](std::initializer_list<std::uint16_t> types, bool template_layout)
    {
        buffer extensions;
        for (auto type : types)
        {
            wire::extension(extensions, type, pace::test::bytes_of(0));
        }
        auto body = pace::test::bytes_of(3, 3);
        body.resize(2 + 32);
        body.push_back(std::byte{0}); // Empty session ID.
        wire::append(body, pace::test::bytes_of(0, 2, 0x13, 0x01, 1, 0));
        wire::vector(body, 2, extensions);
        const auto retried =
            retry_outer_hello(body, pace::test::bytes_of(0, 0), pace::test::bytes_of(7, 7), template_layout);
        std::vector<std::uint16_t> order;
        for (std::size_t at = 2 + 32 + 1 + 4 + 2 + 2; at < retried.size(); at += 4 + u16(retried, at + 2))
        {
            order.push_back(u16(retried, at));
        }
        return order;
    };
    CHECK(retry({51, 0xfe0d, 41}, false) == std::vector<std::uint16_t>{51, 0xfe0d, 44, 41});
    CHECK(retry({51, 21, 0xfe0d, 42, 41}, false) == std::vector<std::uint16_t>{51, 21, 0xfe0d, 44, 41});
    // A template's second ClientHello has no padding and carries the cookie after key_share.
    CHECK(retry({51, 21, 0xfe0d, 42, 41}, true) == std::vector<std::uint16_t>{51, 44, 0xfe0d, 41});
    CHECK(retry({0xfe0d, 51, 21}, true) == std::vector<std::uint16_t>{0xfe0d, 51, 44});
}

TEST_CASE("a HelloRetryRequest carries a cookie that the second ClientHello must echo")
{
    for (bool tamper : {false, true})
    {
        CAPTURE(tamper);
        auto cc = client_config();
        auto sc = server_config();
        sc.groups = {named_group::p256}; // The client's first key shares are X25519 and the hybrid group.
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        auto first = client.start();
        auto retry = server.receive(first.level, first.data);
        REQUIRE(retry.size() == 1);
        std::uint16_t ignored{};
        // A HelloRetryRequest has the ServerHello layout, which starts like a ClientHello up to the session ID.
        std::size_t at = 4 + 2 + 32;
        at += 1 + pace::test::octet(retry[0].data[at]);
        at += 2 + 1;
        std::map<std::uint16_t, buffer> hrr;
        for (at += 2; at < retry[0].data.size();)
        {
            const auto type = u16(retry[0].data, at), size = u16(retry[0].data, at + 2);
            hrr.emplace(
                type,
                buffer(
                    retry[0].data.begin() + static_cast<std::ptrdiff_t>(at + 4),
                    retry[0].data.begin() + static_cast<std::ptrdiff_t>(at + 4 + size)
                )
            );
            at += 4 + size;
        }
        REQUIRE(hrr.contains(44));
        const buffer cookie(hrr.at(44).begin() + 2, hrr.at(44).end());
        CHECK(cookie.size() == 32);
        auto second = client.receive(retry[0].level, retry[0].data);
        REQUIRE(second.size() == 1);
        auto ext = hello_extensions(second[0].data, ignored);
        REQUIRE(ext.contains(44));
        CHECK(buffer(ext.at(44).begin() + 2, ext.at(44).end()) == cookie);
        auto echoed = second[0].data;
        if (tamper)
        {
            auto found = std::ranges::search(echoed, cookie);
            REQUIRE_FALSE(found.empty());
            found.front() ^= std::byte{1};
            CHECK_THROWS((void)server.receive(second[0].level, echoed));
            continue;
        }
        for (const auto& message : server.receive(second[0].level, echoed))
        {
            for (const auto& reply : client.receive(message.level, message.data))
            {
                (void)server.receive(reply.level, reply.data);
            }
        }
        CHECK(client.connected());
        CHECK(server.connected());
    }
}

TEST_CASE("TLS 1.2 tickets resume an EMS session and expire after key rotation")
{
    auto cc = client_config(), sc = server_config();
    sc.version = protocol_version::tls12;
    sc.tickets = std::make_shared<ticket_keys>();
    cc.on_ticket = [&](auto ticket) { cc.resume = std::move(ticket); };
    auto exchange = [&](bool resume)
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto next = client.start();
        for (int i = 0; i < 5 && !next.empty(); ++i)
        {
            auto flight = server.receive(next);
            next = client.receive(flight.outbound).outbound;
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        CHECK(client.resumed() == resume);
        CHECK(server.resumed() == resume);
        CHECK(server.receive(client.write(pace::test::bytes_of(42))).application == pace::test::bytes_of(42));
        REQUIRE(cc.resume);
    };
    exchange(false);
    exchange(true);
    sc.tickets->rotate();
    sc.tickets->rotate();
    exchange(false);
}

TEST_CASE("native TLS fragments protected records at the negotiated directional limit")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config(), sc = server_config();
        cc.version = sc.version = version;
        cc.record_size_limit = 64;
        sc.record_size_limit = 81;
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto ch = client.start();
        for (int i = 0; i < 5 && !ch.empty(); ++i)
        {
            ch = client.receive(server.receive(ch).outbound).outbound;
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        for (bool from_server : {true, false})
        {
            auto& sender = from_server ? server : client;
            auto& receiver = from_server ? client : server;
            buffer data(1409, std::byte{42});
            auto records = sender.write(data);
            bytes remaining = records;
            int count = 0;
            while (!remaining.empty())
            {
                REQUIRE(remaining.size() >= 5);
                const auto length =
                    (std::size_t{pace::test::octet(remaining[3])} << 8) + pace::test::octet(remaining[4]);
                CHECK(length <= (from_server ? 64 : 81) + (version == protocol_version::tls13 ? 16u : 24u));
                REQUIRE(length + 5 <= remaining.size());
                remaining = remaining.subspan(5 + length);
                ++count;
            }
            CHECK(count > 10);
            CHECK(receiver.receive(records).application == data);
        }
    }
}

#ifdef PACE_HAS_HTTP1
#include <pace/http1.hpp>

namespace
{
pace::task<void> http_early_server(pace::tcp::listener& listener, config sc, std::vector<std::string>& observed)
{
    for (int i = 0; i < 6; ++i)
    {
        native_tcp connection(co_await listener.accept(), sc);
        co_await connection.handshake();
        if (i == 0)
        {
            pace::http::router routes;
            routes.get(
                "/",
                [&](pace::http::request req,
                    pace::http::body_reader& reader,
                    pace::http::body_writer& writer) -> pace::task<void>
                {
                    pace::test::require((co_await reader.read()).empty(), "empty GET body");
                    observed.push_back(req.method + (req.early_data ? " early" : " ordinary"));
                    co_await writer.start({}, 8);
                    co_await writer.write("response");
                }
            );
            co_await pace::http1::serve_connection(std::move(connection), routes);
            continue;
        }
        co_await pace::http1::serve_connection(
            std::move(connection),
            [&](pace::http::request req) -> pace::task<pace::http::response>
            {
                observed.push_back(req.method + (req.early_data ? " early" : " ordinary"));
                co_return pace::http::text("response", req.target == "/retry" && req.early_data ? 425 : 200);
            }
        );
    }
}

pace::task<void> http_early_client(pace::io_context& io, pace::tcp::endpoint endpoint, config cc)
{
    cc.on_ticket = [&](auto ticket) { cc.resume = std::move(ticket); };
    cc.max_early_data = 1024;
    for (auto [method, path] : {std::pair{"GET", "/"}, {"OPTIONS", "/"}, {"GET", "/retry"}, {"POST", "/"}})
    {
        pace::http::request req{.method = method, .target = path};
        auto response = co_await pace::http1::async_fetch(io, cc, endpoint, "localhost", std::move(req));
        pace::test::require(response.status == 200, "early HTTP status");
        pace::test::require(cc.resume != nullptr, "HTTP ticket");
    }
    cc.alpn = {"http/1.1"};
    pace::tcp::stream socket(io);
    co_await socket.connect(endpoint);
    native_tcp stream(std::move(socket), cc, {}, role::client);
    constexpr std::string_view post =
        "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    const auto raw = bytes(reinterpret_cast<const std::byte*>(post.data()), post.size());
    pace::test::require(co_await stream.handshake_with_early_data("localhost", raw), "server accepted early records");
    std::array<std::byte, 13> status{};
    std::size_t offset = 0;
    while (offset < status.size())
    {
        const auto count = co_await stream.read_some(std::span(status).subspan(offset));
        pace::test::require(count != 0, "truncated HTTP status");
        offset += count;
    }
    pace::test::require(
        std::memcmp(status.data(), "HTTP/1.1 425 ", status.size()) == 0,
        "unsafe early request rejected"
    );
    co_await stream.shutdown_write();
    io.stop();
}
} // namespace

TEST_CASE("HTTP sends only safe methods early and retries 425 once after a fresh handshake")
{
    pace::io_context io;
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    sc.alpn = {"http/1.1"};
    sc.max_early_data = 1024;
    std::vector<std::string> observed;
    io.spawn(http_early_server(listener, sc, observed));
    io.spawn(http_early_client(io, listener.local_endpoint(), client_config()));
    io.run();
    CHECK(
        observed
        == std::vector<std::string>{"GET ordinary", "OPTIONS early", "GET early", "GET ordinary", "POST ordinary"}
    );
}
#endif

TEST_CASE("QUIC exports 0-RTT keys only for an eligible ticket and keeps early bytes out of CRYPTO frames")
{
    auto cc = client_config(), sc = server_config();
    cc.alpn = sc.alpn = {"h3"};
    const auto client_parameters = pace::test::bytes_of(1, 0);
    const auto server_parameters = pace::test::bytes_of(2, 0);
    cc.max_early_data = sc.max_early_data = 1024;
    sc.tickets = std::make_shared<ticket_keys>();
    cc.on_ticket = [&](auto t) { cc.resume = std::move(t); };
    for (unsigned round = 0; round < 3; ++round)
    {
        if (round == 2)
        {
            sc.accept_early_data = [](bytes, auto) { return false; };
        }
        auto client = handshake13::client(cc, "localhost", client_parameters);
        auto server = handshake13::server(sc, server_parameters);
        auto ch = client.start();
        auto flight = server.receive(ch.level, ch.data);
        CHECK_FALSE(client.negotiated());
        CHECK_FALSE(server.negotiated());
        CHECK(server.early_data_accepted() == (round == 1));
        if (round == 1)
        {
            CHECK(
                std::ranges::equal(
                    client.traffic_secret(encryption_level::early_data, direction::encrypt),
                    server.traffic_secret(encryption_level::early_data, direction::decrypt)
                )
            );
        }
        for (const auto& message : flight)
        {
            for (const auto& answer : client.receive(message.level, message.data))
            {
                CHECK(answer.level == encryption_level::handshake);
                CHECK(answer.data.front() == std::byte{20});
                for (const auto& ticket : server.receive(answer.level, answer.data))
                {
                    (void)client.receive(ticket.level, ticket.data);
                }
            }
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        REQUIRE(cc.resume);
        CHECK(cc.resume->max_early_data() == UINT32_MAX);
        CHECK(pace::tls::detail::ticket_access::state(*cc.resume).peer_quic_parameters == server_parameters);
        CHECK(client.resumed() == (round != 0));
        CHECK(client.early_data_accepted() == (round == 1));
        auto moved = move_connected(client);
        CHECK(negotiated_of(moved).group == negotiated_of(server).group);
        CHECK(negotiated_of(moved).peer_signature.has_value() == (round == 0));
    }
}

TEST_CASE("TLS servers choose acceptable ciphers in the configured order on each connection")
{
    CHECK(config{}.cipher_order == cipher_preference::server);
    for (const auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        for (const auto order : {cipher_preference::server, cipher_preference::client})
        {
            pace::run(
                [&](pace::io_context& io) -> pace::task<void>
                {
                    auto host = server_config();
                    host.version = version;
                    host.cipher_order = order;
                    host.tls13_ciphers = {cipher::aes_128_gcm, cipher::aes_256_gcm};
                    auto sc = server_config();
                    sc.unknown_sni = sc.missing_sni = sni_policy::reject;
                    add_server_name(sc, "localhost", host);
                    pace::tcp::listener listener(io, {"127.0.0.1", 0});
                    for (bool reverse : {false, true})
                    {
                        // This ECDSA host cannot use the first TLS 1.2 suite (RSA). It excludes ChaCha in TLS 1.3.
                        auto hello = std::make_shared<client_hello_template>();
                        hello->cipher_suites = {grease, 0x1303, 0x1301, 0x1302, 0xc02f, 0xc02b, 0xc02c};
                        if (reverse)
                        {
                            std::swap(hello->cipher_suites[2], hello->cipher_suites[3]);
                            std::swap(hello->cipher_suites[5], hello->cipher_suites[6]);
                        }
                        hello->extensions = {
                            {extension_type::server_name},
                            {extension_type::supported_versions, {0x0304, 0x0303}},
                            {extension_type::supported_groups, {0x001d, 0x0017}},
                            {extension_type::key_share, {0x001d}},
                            {extension_type::signature_algorithms, {0x0804, 0x0403}},
                            {extension_type::extended_master_secret},
                            {extension_type::renegotiation_info}
                        };
                        auto cc = client_config();
                        cc.fingerprint = std::move(hello);
                        auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                        native_tcp client(std::move(socket), cc, {}, role::client);
                        native_tcp server(co_await listener.accept(), sc);
                        co_await pace::with_task_group(
                            [&](pace::task_group& group) -> pace::task<void>
                            {
                                (void)group.spawn(client.handshake("localhost"));
                                co_await server.handshake();
                                co_await group.join();
                            }
                        );
                        const bool prefer_256 = reverse && order == cipher_preference::client;
                        const auto expected = version == protocol_version::tls12 ? (prefer_256 ? 0xc02c : 0xc02b)
                                                                                 : (prefer_256 ? 0x1302 : 0x1301);
                        CHECK(negotiated_of(client).cipher_suite == expected);
                        CHECK(negotiated_of(server).cipher_suite == expected);
                    }
                }
            );
        }
    }
}

TEST_CASE("client cipher order respects TLS 1.3 retry and ticket compatibility")
{
    auto cc = client_config();
    auto sc = server_config();
    cc.tls13_ciphers = {cipher::aes_256_gcm, cipher::aes_128_gcm};
    sc.cipher_order = cipher_preference::client;
    sc.groups = {named_group::p256};
    sc.tickets = std::make_shared<ticket_keys>();
    cc.on_ticket = [&](auto ticket) { cc.resume = std::move(ticket); };
    for (int round = 0; round < 3; ++round)
    {
        if (round == 2)
        {
            std::ranges::reverse(cc.tls13_ciphers);
        }
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        connect_sessions(client, server);
        REQUIRE(cc.resume);
        CHECK(client.hello_retried());
        CHECK(negotiated_of(server).cipher_suite == (round == 2 ? 0x1301 : 0x1302));
        CHECK(client.resumed() == (round == 1));
        CHECK(server.resumed() == (round == 1));
    }
    sc.tls13_ciphers = {cipher::chacha20_poly1305};
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    check_alert([&] { connect_sessions(client, server); }, alert::handshake_failure);
}

#ifdef PACE_HAS_QUIC
TEST_CASE("one QUIC listener can follow each client's cipher order")
{
    auto cc = client_config();
    auto sc = server_config();
    cc.alpn = sc.alpn = {"h3"};
    sc.cipher_order = cipher_preference::client;
    cc.tls13_ciphers = {cipher::aes_256_gcm, cipher::aes_128_gcm};
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::quic::listener listener(io, {"127.0.0.1", 0}, sc);
            for (auto expected : {0x1302, 0x1301})
            {
                pace::quic::connection client(io, cc);
                co_await client.connect(listener.local_endpoint(), "localhost");
                auto peer = co_await listener.accept();
                CHECK(negotiated_of(client).cipher_suite == expected);
                CHECK(negotiated_of(peer).cipher_suite == expected);
                std::ranges::reverse(cc.tls13_ciphers);
            }
        }
    );
}
#endif

TEST_CASE("PACE TLS streams read and write concurrently through close_notify")
{
    for (auto version : {protocol_version::tls12, protocol_version::automatic})
    {
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                auto cc = client_config(), sc = server_config();
                cc.version = sc.version = version;
                pace::tcp::listener listener(io, {"127.0.0.1", 0});
                auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                auto accepted = co_await listener.accept();
                native_tcp client(std::move(socket), cc, {}, role::client);
                native_tcp server(std::move(accepted), sc);
                CHECK_FALSE(client.negotiated());
                CHECK_FALSE(server.negotiated());
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.handshake("localhost"));
                        co_await server.handshake();
                        co_await group.join();
                    }
                );
                CHECK(negotiated_of(client).cipher_suite == negotiated_of(server).cipher_suite);
                co_await pace::test::tls_duplex_echo(client, server);
                auto moved = move_connected(client);
                moved.close();
                CHECK(moved.negotiated().has_value());
            }
        );
    }
}

namespace
{
void small_buffers(const pace::tcp::stream& socket)
{
    constexpr int size = 4096;
    for (auto option : {SO_SNDBUF, SO_RCVBUF})
    {
        pace::test::require(
            ::setsockopt(socket.native_handle(), SOL_SOCKET, option, reinterpret_cast<const char*>(&size), sizeof(size))
                == 0,
            "set small socket buffer"
        );
    }
}

struct blocked_tls_writer
{
    pace::tcp::stream socket;
    pace::channel<bool>& started;
    pace::channel<bool>& release;
    pace::channel<bool>& consumed;
    bool& stall;

    pace::io_context& context() const noexcept
    {
        return socket.context();
    }

    void close() noexcept
    {
        socket.close();
    }

    pace::task<void> shutdown_write()
    {
        return socket.shutdown_write();
    }

    pace::task<std::size_t> read_some(std::span<std::byte> data)
    {
        const auto n = co_await socket.read_some(data);
        (void)consumed.try_send(true);
        co_return n;
    }

    pace::task<void> write_all(std::span<const std::byte> data)
    {
        if (std::exchange(stall, false))
        {
            (void)started.try_send(true);
            (void)co_await release.receive();
        }
        co_await socket.write_all(data);
    }
};
} // namespace

TEST_CASE("TLS drains a large rejected early flight while sending a large certificate chain")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.alpn = cc.alpn = {"http/1.1"};
    sc.tickets = std::make_shared<ticket_keys>();
    sc.max_early_data = cc.max_early_data = 128 * 1024;
    auto chain = certificates_from_pem(fixture("localhost-chain.pem"));
    chain.resize(60, chain.back());
    const auto key = fixture("localhost-key.pem");
    sc.identity = std::make_shared<credentials>(std::move(chain), wire::text(key));
    cc.on_ticket = [&](auto next) { cc.resume = std::move(next); };
    auto seed_client = session::client(cc, "localhost");
    auto seed_server = session::server(sc);
    connect_sessions(seed_client, seed_server);
    REQUIRE(cc.resume);
    sc.tickets->rotate();
    sc.tickets->rotate();
    const buffer data(cc.max_early_data, std::byte{'x'});
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            small_buffers(socket);
            small_buffers(accepted);
            native_tcp client(std::move(socket), cc, role::client);
            native_tcp server(std::move(accepted), sc);
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(std::chrono::seconds(5))},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn([&] { return server.handshake(); });
                    CHECK_FALSE(co_await client.handshake_with_early_data("localhost", data));
                    CHECK_FALSE(client.resumed());
                    co_await group.join();
                    CHECK(server.take_early_data().empty());
                    CHECK(server.peer_certificates().empty());
                }
            );
        }
    );
}

#ifdef PACE_ENABLE_PROFILING
TEST_CASE("TLS over TCP submits adjacent application records in one socket write")
{
    for (const std::uint16_t limit : {0, 64})
    {
        pace::run(
            [limit](pace::io_context& io) -> pace::task<void>
            {
                // The send counter instruments readiness-based sockets.
                if (io.backend() == pace::io_backend::io_uring || io.backend() == pace::io_backend::iocp)
                {
                    co_return;
                }
                auto cc = client_config(), sc = server_config();
                cc.version = sc.version = protocol_version::tls13;
                cc.record_size_limit = sc.record_size_limit = limit;
                pace::tcp::listener listener(io, {"127.0.0.1", 0});
                auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                const int capacity = 128 * 1024;
                REQUIRE(
                    ::setsockopt(
                        socket.native_handle(),
                        SOL_SOCKET,
                        SO_SNDBUF,
                        reinterpret_cast<const char*>(&capacity),
                        sizeof(capacity)
                    )
                    == 0
                );
                native_tcp client(std::move(socket), cc, role::client);
                native_tcp server(co_await listener.accept(), sc);
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.handshake("localhost"));
                        co_await server.handshake();
                        co_await group.join();
                    }
                );
                const buffer payload(limit ? 1024 : 16385, std::byte{42});
                const auto index = static_cast<std::size_t>(pace::profiling::stage::send);
                const auto before = pace::profiling::snapshot()[index].calls;
                co_await client.write_all(payload);
                CHECK(pace::profiling::snapshot()[index].calls == before + 1);
                CHECK(co_await pace::read_exact(server, payload.size()) == payload);
            }
        );
    }
}
#endif

#if defined(PACE_TLS12_AES_GCM_RECORD_LIMIT) && PACE_TLS12_AES_GCM_RECORD_LIMIT == 4
TEST_CASE("TLS 1.2 sends close_notify and reports exhaustion before reusing an AES-GCM key")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto cc = client_config(), sc = server_config();
            cc.version = sc.version = protocol_version::tls12;
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            native_tcp client(std::move(socket), cc, role::client);
            native_tcp server(std::move(accepted), sc);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn([&] { return client.handshake("localhost"); });
                    co_await server.handshake();
                    co_await group.join();
                }
            );
            const std::array data{std::byte{7}};
            co_await client.write_all(data);
            co_await client.write_all(data);
            for (int i = 0; i < 2; ++i)
            {
                try
                {
                    co_await client.write_all(data);
                    FAIL("TLS writer exceeded its key usage limit");
                }
                catch (const std::system_error& error)
                {
                    CHECK(error.code() == std::errc::value_too_large);
                }
            }
            std::array<std::byte, 2> received{};
            co_await pace::read_exact(server, std::span(received));
            CHECK(received == std::array{data.front(), data.front()});
            CHECK(co_await server.read_some(received) == 0);
            CHECK(client.is_open());
        }
    );
}
#endif

TEST_CASE("a fatal alert follows the pending record of a stalled multi-record TLS write")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto raw = co_await pace::tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            pace::channel<bool> started(io, 1), release(io, 1), consumed(io, 1);
            bool stall = false;
            const auto data = std::string(32768, 'x');
            native_tcp server(
                blocked_tls_writer{std::move(accepted), started, release, consumed, stall},
                server_config()
            );
            auto client = session::client(client_config(), "localhost");
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(std::chrono::seconds(5))},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn([&] { return server.handshake(); });
                    auto hello = client.start();
                    co_await raw.write_all(std::as_bytes(std::span(hello)));
                    std::array<std::byte, 8192> input{};
                    while (!client.connected())
                    {
                        auto n = co_await raw.read_some(input);
                        REQUIRE(n > 0);
                        auto result = client.receive({reinterpret_cast<std::byte*>(input.data()), n});
                        co_await raw.write_all(std::as_bytes(std::span(result.outbound)));
                    }
                    co_await group.join();
                }
            );
            (void)consumed.try_receive();
            stall = true;
            bool write_failed = false, read_failed = false;
            co_await pace::with_task_group(
                {.deadline = pace::deadline::after(std::chrono::seconds(5))},
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            try
                            {
                                co_await server.write_all(pace::as_bytes(data));
                            }
                            catch (const std::system_error&)
                            {
                                write_failed = true;
                            }
                        }
                    );
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            std::array<std::byte, 1> out{};
                            try
                            {
                                (void)co_await server.read_some(out);
                            }
                            catch (const alert_error& error)
                            {
                                read_failed = !error.from_peer() && error.description() == alert::bad_record_mac;
                            }
                        }
                    );
                    (void)co_await started.receive();
                    auto altered = client.write(pace::test::bytes_of(1));
                    altered.back() ^= std::byte{1};
                    co_await raw.write_all(std::as_bytes(std::span(altered)));
                    (void)co_await consumed.receive();
                    (void)release.try_send(true);

                    // Read complete records separately so the application record is observable before the alert.
                    auto read_record = [&]() -> pace::task<buffer>
                    {
                        auto head = co_await raw.read_exact(5);
                        const auto size = (pace::test::octet(head[3]) << 8) + pace::test::octet(head[4]);
                        auto body = co_await raw.read_exact(static_cast<std::size_t>(size));
                        head.insert(head.end(), body.begin(), body.end());
                        co_return head;
                    };
                    const auto first = co_await read_record();
                    CHECK(client.receive(first).application == buffer(16384, std::byte{'x'}));
                    const auto alert = co_await read_record();
                    check_alert([&] { (void)client.receive(alert); }, pace::tls::alert::bad_record_mac, true);
                    CHECK(client.take_pending_alert().empty());
                    co_await group.join();
                    CHECK(write_failed);
                    CHECK(read_failed);
                }
            );
        }
    );
}

TEST_CASE("Split ECH skips a resuming client's early records on HelloRetryRequest")
{
    auto cc = client_config(), sc = server_config();
    std::array<std::byte, 32> key{};
    random_bytes(key);
    const ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, key)};
    cc.ech_configs = ech_config_list(keys);
    cc.max_early_data = sc.max_early_data = 1024;
    cc.alpn = sc.alpn = {"http/1.1"};
    cc.on_ticket = [&](auto ticket) { cc.resume = std::move(ticket); };
    sc.tickets = std::make_shared<ticket_keys>();
    sc.decryption_keys = keys;
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto answer = server.receive(client.start());
        auto finished = client.receive(answer.outbound);
        (void)client.receive(server.receive(finished.outbound).outbound);
        REQUIRE(cc.resume);
    }
    sc.decryption_keys.clear();
    sc.ech_backend = true;
    sc.groups = {named_group::p256};
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener front(io, {"127.0.0.1", 0}), back(io, {"127.0.0.1", 0});
            auto route = [&](const ech_route& metadata) -> pace::task<pace::tcp::stream>
            {
                pace::test::require(metadata.ech_accepted && metadata.server_name == "localhost", "inner ECH route");
                co_return co_await pace::tcp::connect(back.local_endpoint());
            };
            auto frontend = [&]() -> pace::task<void>
            {
                auto accepted = co_await front.accept();
                auto serving = serve_ech_frontend(std::move(accepted), keys, route);
                (void)co_await std::move(serving);
            };
            auto backend = [&]() -> pace::task<void>
            {
                auto accepted = co_await back.accept();
                native_tcp server(std::move(accepted), sc);
                co_await server.handshake();
                pace::test::require(server.take_early_data().empty(), "HRR accepted early data");
                co_await pace::write(server, "ok");
                co_await server.shutdown_write();
                std::array<std::byte, 1> eof{};
                pace::test::require(co_await server.read_some(eof) == 0, "client close_notify");
            };
            co_await pace::with_task_group(
                [&](pace::task_group& tasks) -> pace::task<void>
                {
                    (void)tasks.spawn(frontend());
                    (void)tasks.spawn(backend());
                    auto socket = co_await pace::tcp::connect(front.local_endpoint());
                    native_tcp client(std::move(socket), cc, {}, role::client);
                    const buffer early(768, std::byte{0x41});
                    (void)co_await client.handshake_with_early_data("localhost", early);
                    pace::test::require(client.ech_accepted() && !client.early_data_accepted(), "ECH HRR negotiation");
                    pace::test::require(
                        pace::as_string_view(co_await pace::read_exact(client, 2)) == "ok",
                        "ECH HRR application data"
                    );
                    co_await client.shutdown_write();
                    std::array<std::byte, 1> eof{};
                    pace::test::require(co_await client.read_some(eof) == 0, "server close_notify");
                    client.close();
                    co_await tasks.join();
                }
            );
        }
    );
}

TEST_CASE("serve_ech_frontend bounds the ClientHello exchange by its hello_timeout")
{
    std::array<std::byte, 32> key{};
    random_bytes(key);
    const ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, key)};
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener front(io, {"127.0.0.1", 0});
            auto route = [&](const ech_route&) -> pace::task<pace::tcp::stream>
            {
                pace::test::require(false, "route called without a ClientHello");
                co_return co_await pace::tcp::connect(front.local_endpoint());
            };
            // A client that connects and sends nothing.
            auto silent = co_await pace::tcp::connect(front.local_endpoint());
            auto accepted = co_await front.accept();
            const auto started = std::chrono::steady_clock::now();
            std::error_code failure;
            try
            {
                (void)co_await serve_ech_frontend(std::move(accepted), keys, route, {}, std::chrono::milliseconds(100));
            }
            catch (const std::system_error& error)
            {
                failure = error.code();
            }
            const auto elapsed = std::chrono::steady_clock::now() - started;
            pace::test::require(failure == std::errc::timed_out, "ECH frontend hello timeout");
            // Well short of the 5 s default.
            pace::test::require(elapsed >= std::chrono::milliseconds(90), "ECH frontend timed out early");
            pace::test::require(elapsed < std::chrono::seconds(3), "ECH frontend ignored hello_timeout");
            // A timeout that is not positive is a caller error, reported before anything is read.
            for (const auto timeout : {std::chrono::milliseconds(0), std::chrono::milliseconds(-1)})
            {
                auto again = co_await pace::tcp::connect(front.local_endpoint());
                auto peer = co_await front.accept();
                bool invalid = false;
                try
                {
                    (void)co_await serve_ech_frontend(std::move(peer), keys, route, {}, timeout);
                }
                catch (const std::invalid_argument&)
                {
                    invalid = true;
                }
                pace::test::require(invalid, "ECH frontend accepted a non-positive hello_timeout");
            }
        }
    );
}

TEST_CASE("a PEM key file larger than its read buffer loads whole")
{
    // The reader sizes its buffer from the file, so a private key is not left behind in reallocated storage; a
    // file of several read chunks must still arrive complete.
    std::ifstream in(pace::test::certificates() / "localhost-key.pem", std::ios::binary);
    REQUIRE(in.good());
    const std::string key{std::istreambuf_iterator<char>(in), {}};
    const auto path =
        std::filesystem::temp_directory_path()
        / ("pace-large-key-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".pem");
    for (const std::size_t padding :
         {std::size_t{0}, std::size_t{4096} - key.size(), std::size_t{4096}, std::size_t{20000}})
    {
        CAPTURE(padding);
        {
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            out << key << std::string(padding, '\n');
            REQUIRE(out.good());
        }
        const auto loaded = credentials::from_pem_files(pace::test::certificates() / "localhost.pem", path);
        CHECK(loaded->chain() == certificates_from_pem(fixture("localhost.pem")));
    }
#ifndef _WIN32
    // A file that exists and cannot be opened reports the reason the open failed.
    if (::geteuid() != 0)
    {
        std::filesystem::permissions(path, std::filesystem::perms::none);
        std::error_code failure;
        try
        {
            (void)credentials::from_pem_files(pace::test::certificates() / "localhost.pem", path);
        }
        catch (const std::system_error& error)
        {
            failure = error.code();
        }
        CHECK(failure == std::errc::permission_denied);
    }
#endif
    std::filesystem::remove(path);
}

TEST_CASE("TLS HKDF labels agree with the provider across output and label boundaries")
{
    using namespace pace::crypto;
    const std::string label(249, 'a');
    const buffer context(255, std::byte{0x5c});
    for (const auto algorithm : {hash::sha256, hash::sha384})
    {
        const auto size = hash_size(algorithm);
        const buffer secret(size, std::byte{0x13});
        for (const auto length : {std::size_t{0}, std::size_t{12}, size, size + 1})
        {
            constexpr std::string_view prefix = "tls13 ";
            auto info = pace::test::bytes_of(0, length, 255);
            const auto prefix_bytes = pace::as_bytes(prefix);
            const auto label_bytes = pace::as_bytes(label);
            info.insert(info.end(), prefix_bytes.begin(), prefix_bytes.end());
            info.insert(info.end(), label_bytes.begin(), label_bytes.end());
            info.push_back(std::byte{255});
            info.insert(info.end(), context.begin(), context.end());
            CHECK(
                pace::tls::expand_label(algorithm, secret, label, context, length)
                == hkdf_expand(algorithm, secret, info, length)
            );
        }
    }
}

namespace
{
std::string text_of(bytes data)
{
    return pace::test::text(data);
}

buffer joined(std::initializer_list<bytes> parts)
{
    buffer result;
    for (auto part : parts)
    {
        result.insert(result.end(), part.begin(), part.end());
    }
    return result;
}

// A byte stream that is not a tcp::stream, so that tls::stream uses its generic transport constructor. While corked,
// it collects writes so that uncork() sends a TLS record and the raw bytes after it in one TCP segment.
struct plain_tcp
{
    pace::tcp::stream socket;
    std::shared_ptr<std::optional<buffer>> corked = std::make_shared<std::optional<buffer>>();

    pace::io_context& context() const noexcept
    {
        return socket.context();
    }

    void close() noexcept
    {
        socket.close();
    }

    pace::task<void> shutdown_write()
    {
        return socket.shutdown_write();
    }

    pace::task<std::size_t> read_some(std::span<std::byte> data)
    {
        return socket.read_some(data);
    }

    pace::task<void> write_all(std::span<const std::byte> data)
    {
        if (*corked)
        {
            const auto* first = reinterpret_cast<const std::byte*>(data.data());
            (*corked)->insert((*corked)->end(), first, first + data.size());
            co_return;
        }
        co_await socket.write_all(data);
    }

    pace::task<void> uncork()
    {
        auto held = std::move(corked->value());
        corked->reset();
        co_await socket.write_all(std::as_bytes(std::span(held)));
    }
};

pace::task<void> handshake_pair(native_tcp& client, native_tcp& server)
{
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            (void)group.spawn(client.handshake("localhost"));
            co_await server.handshake();
            co_await group.join();
        }
    );
}

// The raw bytes after a detach: first the unread bytes TLS returned, then the transport.
template <class Transport>
pace::task<std::string> read_raw(Transport& transport, const buffer& unread, std::size_t size)
{
    auto result = text_of(unread);
    pace::test::require(result.size() <= size, "unread bytes beyond the raw payload");
    if (result.size() < size)
    {
        result += pace::as_string_view(co_await pace::read_exact(transport, size - result.size()));
    }
    co_return result;
}

template <class Transport>
pace::task<void> switch_to_raw(Transport& client_wire, Transport& server_wire, protocol_version version)
{
    auto cc = client_config(), sc = server_config();
    cc.version = sc.version = version;
    sc.tickets = std::make_shared<ticket_keys>();
    unsigned tickets = 0;
    cc.on_ticket = [&](auto) { ++tickets; };
    constexpr bool same_segment = std::same_as<Transport, plain_tcp>;
    std::shared_ptr<std::optional<buffer>> corked;
    if constexpr (same_segment)
    {
        corked = client_wire.corked;
    }
    native_tcp client(std::move(client_wire), cc, {}, role::client);
    native_tcp server(std::move(server_wire), sc);
    co_await handshake_pair(client, server);
    const std::vector<std::string> upstream{"first", std::string(3000, 'a'), "switch"};
    const std::vector<std::string> downstream{"hello", std::string(16384, 'b'), "switch"};
    const std::string client_raw(5000, 'c');
    const std::string server_raw = "raw bytes after the switch";
    for (const auto& record : upstream)
    {
        if (corked && &record == &upstream.back())
        {
            corked->emplace();
        }
        co_await pace::write(client, record);
    }
    for (const auto& record : downstream)
    {
        co_await pace::write(server, record);
    }
    // The client switches first and sends raw bytes before the server reads its records.
    for (const auto& expected : downstream)
    {
        auto record = co_await client.read_record();
        pace::test::require(record && text_of(*record) == expected, "downstream TLS record");
    }
    auto client_side = co_await client.detach<Transport>();
    CHECK_FALSE(client.is_open());
    CHECK(client_side.unread.empty());
    co_await pace::write(client_side.transport, client_raw);
    if constexpr (same_segment)
    {
        co_await client_side.transport.uncork();
    }
    for (const auto& expected : upstream)
    {
        auto record = co_await server.read_record();
        pace::test::require(record && text_of(*record) == expected, "upstream TLS record");
    }
    auto server_side = co_await server.detach<Transport>();
    if constexpr (same_segment)
    {
        // The transport read that returned the last record also returned the raw bytes behind it.
        CHECK_FALSE(server_side.unread.empty());
    }
    const auto upstream_raw = co_await read_raw(server_side.transport, server_side.unread, client_raw.size());
    CHECK(upstream_raw == client_raw);
    co_await pace::write(server_side.transport, server_raw);
    const auto downstream_raw = co_await read_raw(client_side.transport, client_side.unread, server_raw.size());
    CHECK(downstream_raw == server_raw);
    if (version != protocol_version::tls12)
    {
        CHECK(tickets > 0); // read_record processed the NewSessionTicket ahead of the first record.
    }
}

template <class Function>
pace::task<bool> throws_logic_error(Function operation)
{
    try
    {
        co_await operation();
    }
    catch (const std::logic_error&)
    {
        co_return true;
    }
    co_return false;
}
} // namespace

TEST_CASE("coalesced TLS 1.3 records keep application bytes across a key change and close")
{
    auto client = session::client(client_config(), "localhost");
    auto server = session::server(server_config());
    connect_sessions(client, server);
    const buffer first(16384 + 1, std::byte{0});
    const buffer second(4 * 16384 + 7, std::byte{42});
    const auto records =
        joined({client.write(first), client.key_update(true), client.write(second), client.close_notify()});
    auto expected = first;
    wire::append(expected, second);
    const auto received = server.receive(records);
    CHECK(server.peer_closed());
    CHECK(received.application_record);
    CHECK(received.application == expected);
    CHECK(received.consumed == records.size());
}

TEST_CASE("session receive_record processes one record per call and detach returns buffered ciphertext")
{
    auto client = session::client(client_config(), "localhost");
    auto server = session::server(server_config());
    CHECK_THROWS_AS((void)server.detach(), std::logic_error);
    connect_sessions(client, server);
    REQUIRE(client.connected());
    REQUIRE(server.connected());

    const auto one = client.write(wire::text("one"));
    const auto two = client.write(wire::text("two"));
    const auto three = client.write(wire::text("three"));
    const auto coalesced = joined({one, two, three});
    auto output = server.receive_record(coalesced);
    CHECK(output.consumed == one.size());
    CHECK(output.application_record);
    CHECK(text_of(output.application) == "one");
    auto rest = bytes(coalesced).subspan(output.consumed);
    output = server.receive_record(rest);
    CHECK(output.consumed == two.size());
    CHECK(text_of(output.application) == "two");
    rest = rest.subspan(output.consumed);

    // Input that does not complete a record, even a partial header, is buffered and reported consumed.
    output = server.receive_record(rest.first(3));
    CHECK(output.consumed == 3);
    CHECK_FALSE(output.application_record);
    output = server.receive_record(rest.subspan(3, 4));
    CHECK(output.consumed == 4);
    CHECK(output.application.empty());
    const auto four = client.write(wire::text("four"));
    const auto tail = joined({rest.subspan(7), four});
    output = server.receive_record(tail);
    CHECK(output.consumed == rest.size() - 7);
    CHECK(text_of(output.application) == "three");
    output = server.receive_record(bytes(tail).subspan(output.consumed));
    CHECK(output.consumed == four.size());
    CHECK(text_of(output.application) == "four");

    // receive() still processes every record in its input.
    const auto both = joined({client.write(wire::text("five")), client.write(wire::text("six"))});
    output = server.receive(both);
    CHECK(output.consumed == both.size());
    CHECK(text_of(output.application) == "fivesix");

    // A KeyUpdate record is processed alone; its requested response is owed until detach.
    const auto update = client.key_update(true);
    const auto seven = client.write(wire::text("seven"));
    const auto more = joined({update, seven});
    output = server.receive_record(more);
    CHECK(output.consumed == update.size());
    CHECK_FALSE(output.application_record);
    CHECK(output.outbound.empty());
    output = server.receive_record(bytes(more).subspan(update.size(), 6));
    CHECK(output.consumed == 6);
    auto detached = server.detach();
    CHECK(detached.unread == buffer(seven.begin(), seven.begin() + 6));
    REQUIRE_FALSE(detached.outbound.empty());
    output = client.receive(detached.outbound);
    CHECK(output.consumed == detached.outbound.size());
    CHECK_FALSE(output.application_record);
    CHECK_THROWS_AS((void)server.receive(seven), std::logic_error);
    CHECK_THROWS_AS((void)server.receive_record(seven), std::logic_error);
    CHECK_THROWS_AS((void)server.write(wire::text("x")), std::logic_error);
    CHECK_THROWS_AS((void)server.key_update(false), std::logic_error);
    CHECK_THROWS_AS((void)server.close_notify(), std::logic_error);
    CHECK_THROWS_AS((void)server.detach(), std::logic_error);

    // Nothing after a close_notify is consumed.
    auto closing_client = session::client(client_config(), "localhost");
    auto closing_server = session::server(server_config());
    connect_sessions(closing_client, closing_server);
    const auto alert = closing_server.close_notify();
    const auto closed = joined({alert, wire::text("raw")});
    output = closing_client.receive_record(closed);
    CHECK(output.consumed == alert.size());
    CHECK(closing_client.peer_closed());
    CHECK(closing_client.receive_record(bytes(closed).subspan(alert.size())).consumed == 0);
    CHECK(closing_client.detach().unread.empty());
}

TEST_CASE("TLS streams detach at a record boundary and continue with raw bytes on the same transport")
{
    for (auto version : {protocol_version::tls12, protocol_version::automatic})
    {
        CAPTURE(static_cast<int>(version));
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                pace::tcp::listener listener(io, {"127.0.0.1", 0});
                auto connect = [&]() -> pace::task<std::pair<pace::tcp::stream, pace::tcp::stream>>
                {
                    auto socket = co_await pace::tcp::connect(listener.local_endpoint());
                    auto accepted = co_await listener.accept();
                    co_return std::pair{std::move(socket), std::move(accepted)};
                };
                auto [socket, accepted] = co_await connect();
                co_await switch_to_raw(socket, accepted, version);
                auto [generic, generic_accepted] = co_await connect();
                plain_tcp generic_client{std::move(generic)}, generic_server{std::move(generic_accepted)};
                co_await switch_to_raw(generic_client, generic_server, version);
            }
        );
    }
}

#if defined(PACE_ENABLE_PROFILING) && !defined(_WIN32)
TEST_CASE("a bulk TLS read receives four queued records in one TCP call")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            if (io.backend() == pace::io_backend::io_uring)
            {
                co_return;
            }
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            const int capacity = 256 * 1024;
            REQUIRE(::setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)) == 0);
            const auto fd = accepted.native_handle();
            REQUIRE(::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity)) == 0);
            native_tcp client(std::move(socket), client_config(), role::client);
            native_tcp server(std::move(accepted), server_config());
            co_await handshake_pair(client, server);
            const buffer payload(64 * 1024, std::byte{42});
            co_await client.write_all(payload);
            // Measure only once the four complete TLS 1.3 records are available, independently of TCP segmentation.
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            int queued = 0;
            while (std::cmp_less(queued, payload.size() + 4 * (5 + 1 + 16)))
            {
                REQUIRE(::ioctl(fd, FIONREAD, &queued) == 0);
                REQUIRE(std::chrono::steady_clock::now() < end);
                co_await io.yield();
            }
            const auto index = static_cast<std::size_t>(pace::profiling::stage::recv);
            const auto before = pace::profiling::snapshot()[index].calls;
            CHECK(co_await pace::read_exact(server, payload.size()) == payload);
            CHECK(pace::profiling::snapshot()[index].calls == before + 1);
        }
    );
}
#endif

TEST_CASE("TLS seals a gathered response across segment, record and TCP batch boundaries")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        pace::run(
            [version](pace::io_context& io) -> pace::task<void>
            {
                auto cc = client_config(), sc = server_config();
                cc.version = sc.version = version;
                cc.record_size_limit = sc.record_size_limit = 1024;
                pace::tcp::listener listener(io, {"127.0.0.1", 0});
                native_tcp client(co_await pace::tcp::connect(listener.local_endpoint()), cc, role::client);
                native_tcp server(co_await listener.accept(), sc);
                co_await handshake_pair(client, server);
                const std::string head(37, 'h');
                std::string body(71 * 1024, 'x');
                for (std::size_t i = 0; i < body.size(); ++i)
                {
                    body[i] = static_cast<char>(i % 251);
                }
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(pace::tls::detail::driver::write_parts(server, head, body));
                        const auto expected = head + body;
                        std::size_t offset = 0;
                        while (offset < expected.size())
                        {
                            auto record = co_await client.read_record();
                            REQUIRE(record);
                            REQUIRE_FALSE(record->empty());
                            CHECK(record->size() <= 1024);
                            // Both segments start in the same record.
                            if (offset == 0)
                            {
                                CHECK(record->size() > head.size());
                            }
                            CHECK(
                                pace::as_string_view(*record)
                                == std::string_view(expected).substr(offset, record->size())
                            );
                            offset += record->size();
                        }
                    }
                );
            }
        );
    }
}

TEST_CASE("TLS protocol readers borrow authenticated bytes and preserve the unread suffix")
{
    struct observed_tcp : plain_tcp
    {
        std::span<std::byte>* wire;

        // Hand the server exactly one complete TLS 1.3 application record for the pointer check.
        pace::task<std::size_t> read_some(std::span<std::byte> data)
        {
            if (!wire->empty())
            {
                *wire = data.first(wire->size());
                co_await pace::read_exact(socket, *wire);
                co_return wire->size();
            }
            co_return co_await socket.read_some(data);
        }
    };

    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            std::span<std::byte> wire;
            native_tcp client(std::move(socket), client_config(), role::client);
            native_tcp server(observed_tcp{{co_await listener.accept()}, &wire}, server_config());
            co_await handshake_pair(client, server);
            constexpr std::string_view message = "abcdef";
            std::array<std::byte, 5 + message.size() + 1 + 16> envelope{};
            wire = envelope;
            co_await client.write_all(pace::as_bytes(message));
            auto part = co_await pace::tls::detail::driver::read_view(server, 2);
            CHECK(part.data() == wire.data() + 5);
            CHECK(pace::as_string_view(part) == "ab");
            CHECK(co_await throws_logic_error([&] { return server.read_record(); }));
            CHECK(co_await throws_logic_error([&] { return server.detach(); }));
            std::array<std::byte, 2> copy{};
            CHECK(co_await server.read_some(copy) == 2);
            CHECK(pace::as_string_view(copy) == "cd");
            part = co_await pace::tls::detail::driver::read_view(server, 8192);
            CHECK(part.data() == wire.data() + 9);
            CHECK(pace::as_string_view(part) == "ef");
            wire = {};
            co_await pace::write(client, "next");
            const auto record = co_await server.read_record();
            REQUIRE(record);
            CHECK(pace::as_string_view(*record) == "next");
            co_await client.shutdown_write();
            CHECK((co_await pace::tls::detail::driver::read_view(server, 8192)).empty());
        }
    );
}

TEST_CASE("TLS detach requires an idle established stream and read_record reports close_notify")
{
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            native_tcp client(std::move(socket), client_config(), {}, role::client);
            native_tcp server(std::move(accepted), server_config());
            CHECK(co_await throws_logic_error([&] { return server.detach(); }));
            co_await handshake_pair(client, server);

            bool rejected = false;
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(
                        [&]() -> pace::task<void>
                        {
                            auto record = co_await server.read_record();
                            pace::test::require(record && text_of(*record) == "go", "record after a rejected detach");
                        }
                    );
                    co_await pace::yield();
                    co_await pace::yield();
                    rejected = co_await throws_logic_error([&] { return server.detach(); });
                    co_await pace::write(client, "go");
                    co_await group.join();
                }
            );
            CHECK(rejected);

            // Plaintext that read_some decrypted but did not return blocks read_record and detach.
            co_await pace::write(client, "abcdef");
            std::array<std::byte, 2> part{};
            CHECK(co_await server.read_some(part) == 2);
            CHECK(co_await throws_logic_error([&] { return server.read_record(); }));
            CHECK(co_await throws_logic_error([&] { return server.detach(); }));
            CHECK(pace::as_string_view(co_await pace::read_exact(server, 4)) == "cdef");

            co_await client.shutdown_write();
            auto end = co_await server.read_record();
            CHECK_FALSE(end.has_value());
            CHECK(co_await throws_logic_error([&] { return server.detach<plain_tcp>(); }));
            auto detached = co_await server.detach();
            CHECK(detached.unread.empty());
            CHECK(detached.transport.is_open());
            CHECK(co_await throws_logic_error([&] { return server.read_record(); }));
            CHECK(co_await throws_logic_error([&] { return server.detach(); }));
        }
    );
}

TEST_CASE("TLS detach writes no KeyUpdate response before the raw bytes")
{
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto socket = co_await pace::tcp::connect(listener.local_endpoint());
            native_tcp server(co_await listener.accept(), server_config());
            auto client = session::client(client_config(), "localhost");
            std::array<std::byte, 5 + 16640> input{};
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    (void)group.spawn(server.handshake());
                    const auto hello = client.start();
                    co_await socket.write_all(std::as_bytes(std::span(hello)));
                    while (!client.connected())
                    {
                        const auto count = co_await socket.read_some(input);
                        pace::test::require(count > 0, "EOF during the session handshake");
                        auto output = client.receive(bytes(reinterpret_cast<const std::byte*>(input.data()), count));
                        co_await socket.write_all(std::as_bytes(std::span(output.outbound)));
                    }
                    co_await group.join();
                }
            );
            const auto flight = joined({client.key_update(true), client.write(wire::text("switch"))});
            co_await socket.write_all(std::as_bytes(std::span(flight)));
            auto record = co_await server.read_record();
            REQUIRE(record);
            CHECK(text_of(*record) == "switch");
            auto detached = co_await server.detach();
            CHECK(detached.unread.empty());
            const std::string raw = "raw";
            co_await pace::write(detached.transport, raw);

            // A peer that switched after its last record reads only the raw bytes: detach writes no TLS record.
            buffer received;
            while (received.size() < raw.size())
            {
                const auto count = co_await socket.read_some(input);
                pace::test::require(count > 0, "EOF before the raw bytes");
                const auto* data = reinterpret_cast<const std::byte*>(input.data());
                received.insert(received.end(), data, data + count);
            }
            CHECK(text_of(received) == raw);
        }
    );
}
