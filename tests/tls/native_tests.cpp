#include <pace/net/tcp.hpp>
#include <pace/tls/ech_split.hpp>
#include <pace/tls/session.hpp>
#include <pace/tls/stream.hpp>
#include "support/pace_test.hpp"
#include "support/tls_duplex.hpp"
#include "tls/authentication.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>

#include <openssl/err.h>
#include <openssl/ssl.h>
#ifdef OPENSSL_IS_AWSLC
#include <openssl/hpke.h>
#endif

namespace
{
using namespace pace::crypto;
using namespace pace::tls;

std::string fixture(const char* name)
{
    std::ifstream in(pace::test::certificates() / name, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

config client_config()
{
    auto trust = std::make_shared<trust_store>(false);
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
        bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size())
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
        bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size())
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

struct peer
{
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx{SSL_CTX_new(TLS_method()), SSL_CTX_free};
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};

    explicit peer(
        bool server,
        const char* groups,
        const ech_keys& keys,
        const std::array<std::uint8_t, 32>& sk,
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
            REQUIRE(EVP_HPKE_KEY_init(key.get(), EVP_hpke_x25519_hkdf_sha256(), sk.data(), sk.size()) == 1);
            std::unique_ptr<SSL_ECH_KEYS, decltype(&SSL_ECH_KEYS_free)> list(SSL_ECH_KEYS_new(), SSL_ECH_KEYS_free);
            auto encoded = keys.front()->encoded();
            REQUIRE(SSL_ECH_KEYS_add(list.get(), 1, encoded.data(), encoded.size(), key.get()) == 1);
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
                REQUIRE(SSL_set1_ech_config_list(ssl.get(), list.data(), list.size()) == 1);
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
    std::array<std::uint8_t, 32> sk{};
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
    cc.tls13_cipher = sc.tls13_cipher = tls13_suite;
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
    if (tls13_suite)
    {
        auto expected =
            *tls13_suite == cipher::aes_128_gcm ? 0x1301 : (*tls13_suite == cipher::aes_256_gcm ? 0x1302 : 0x1303);
        CHECK((SSL_CIPHER_get_id(SSL_get_current_cipher(other.ssl.get())) & 0xffff) == expected);
    }
#ifdef OPENSSL_IS_AWSLC
    CHECK(static_cast<bool>(SSL_ech_accepted(other.ssl.get())) == offer_ech);
#endif
    const buffer ping{1, 0, 2, 3};
    if (!tls12_cipher)
    {
        other.put(native.key_update(true));
    }
    other.put(native.write(ping));
    std::array<std::uint8_t, 32> got{};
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
    native.receive(other.take());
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

TEST_CASE("QUIC TLS authenticates transport parameters and exports both traffic directions")
{
    auto sc = server_config();
    auto cc = client_config();
    cc.alpn = {"h3"};
    sc.alpn = {"h3"};
    sc.quic_parameters = buffer{0x0c, 0};
    cc.quic_parameters = buffer{};
    auto client = handshake13::client(cc, "localhost");
    auto server = handshake13::server(sc);
    auto hello = client.start();
    auto messages = server.receive(hello.level, hello.data);
    REQUIRE(messages.size() == 5);
    for (const auto& msg : messages)
    {
        for (const auto& answer : client.receive(msg.level, msg.data))
        {
            server.receive(answer.level, answer.data);
        }
    }
    REQUIRE(server.connected());
    REQUIRE(client.connected());
    CHECK(server.alpn() == "h3");
    CHECK(std::ranges::equal(client.peer_quic_parameters(), *sc.quic_parameters));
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

TEST_CASE("a native client answers an optional CertificateRequest with an empty Certificate")
{
    interop(true, "X25519", false, nullptr, false, {}, true);
    interop(true, "X25519", false, "ECDHE-ECDSA-AES128-GCM-SHA256", false, {}, true);
}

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
                CHECK_FALSE(request.signature_algorithms.empty());
                CHECK(request.certificate_types.empty() == (version == protocol_version::tls13));
                CHECK(request.signature_algorithms_cert.empty() == (version == protocol_version::tls12));
                return identity;
            };
            auto trust = std::make_shared<trust_store>(false);
            trust->add_root(identity->chain().back());
            sc.trust = std::move(trust);
            sc.require_client_certificate = true;
            auto client = session::client(cc, "localhost");
            auto server = session::server(sc);
            CHECK(server.peer_certificates().empty());
            CHECK(connect_sessions(client, server).application.empty());
            REQUIRE(client.connected());
            REQUIRE(server.connected());
            CHECK(server.peer_certificates() == identity->chain());
            const buffer ping{1, 2, 3};
            CHECK(server.receive(client.write(ping)).application == ping);
        }
    }
}

TEST_CASE("native TLS verifies required client certificates with trust, pins or a callback")
{
    for (auto version : {protocol_version::tls12, protocol_version::tls13})
    {
        auto cc = client_config();
        auto sc = server_config();
        cc.version = sc.version = version;
        cc.identity = client_credentials("ecdsa");
        sc.require_client_certificate = true;
        sc.trust = std::make_shared<trust_store>(false);
        auto client = session::client(cc, "localhost");
        auto untrusted = session::server(sc);
        CHECK_THROWS_AS(connect_sessions(client, untrusted), std::system_error);
        CHECK_FALSE(untrusted.connected());
        CHECK(untrusted.peer_certificates().empty());

        std::array<std::uint8_t, 32> pin{};
        std::ranges::copy(public_key_digest(cc.identity->chain().front()), pin.begin());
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
    constexpr std::array offered{signature::ed25519};
    constexpr std::array<std::uint16_t, 1> proof{0x0807};
    constexpr std::array<std::uint16_t, 1> ecdsa_sha256{0x0403};
    constexpr std::array<std::uint16_t, 1> ecdsa_sha384{0x0503};
    CHECK(choose_client_certificate(settings, {{}, proof, ecdsa_sha256, {}}, offered).has_value());
    CHECK_FALSE(choose_client_certificate(settings, {{}, proof, ecdsa_sha384, {}}, offered).has_value());
    CHECK_FALSE(choose_client_certificate(settings, {{}, ecdsa_sha256, ecdsa_sha256, {}}, offered).has_value());
}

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

TEST_CASE("native PEM file loaders report protocol errors for invalid files and mismatched keys")
{
    const auto cert = (pace::test::certificates() / "localhost.pem").string();
    const auto bad = (pace::test::certificates() / "README.md").string();
    const auto other_key = (pace::test::certificates() / "a.example-key.pem").string();
    const auto require_protocol_error = [](auto load)
    {
        try
        {
            load();
            FAIL("invalid TLS credential file accepted");
        }
        catch (const std::system_error& error)
        {
            CHECK(error.code() == std::errc::protocol_error);
        }
    };
    require_protocol_error([&] { credentials::from_pem_files(cert, bad); });
    require_protocol_error([&] { credentials::from_pem_files(bad, other_key); });
    require_protocol_error([&] { credentials::from_pem_files(cert, other_key); });
    require_protocol_error([&] { trust_store(false).with_roots_from_pem_file(bad); });
}

TEST_CASE("a rejecting HelloRetryRequest authenticates the outer transcript before reporting ECH retry")
{
    std::array<std::uint8_t, 32> key{};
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
        catch (const ech_retry& retry)
        {
            authenticated = true;
#ifdef OPENSSL_IS_AWSLC
            CHECK(retry.configs() == ech_config_list(replacement));
#else
            CHECK(retry.configs().empty());
#endif
            CHECK_FALSE(client.take_pending_alert().empty());
        }
    }
    CHECK(authenticated);
    CHECK_FALSE(client.connected());
}

TEST_CASE("native TLS rejects out-of-order messages and wrong identities")
{
    auto client = handshake13::client(client_config(), "wrong.example");
    auto server = handshake13::server(server_config());
    auto hello = client.start();
    auto messages = server.receive(hello.level, hello.data);
    for (std::size_t i = 0; i < 2; ++i)
    {
        client.receive(messages[i].level, messages[i].data);
    }
    CHECK_THROWS(client.receive(messages[2].level, messages[2].data));
    CHECK_FALSE(client.connected());
    CHECK_THROWS(client.traffic_secret(encryption_level::handshake, direction::encrypt));
    auto other = handshake13::client(client_config(), "localhost");
    other.start();
    CHECK_THROWS(other.receive(messages.back().level, messages.back().data));
}
} // namespace

TEST_CASE("failed sessions emit one fatal alert under the active write keys")
{
    auto server = session::server(server_config());
    CHECK_THROWS(server.receive(buffer{21, 3, 3, 0, 1, 0}));
    CHECK(server.take_pending_alert() == buffer{21, 3, 3, 0, 2, 2, 50});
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
        auto corrupted = client.write(buffer{0x42});
        corrupted.back() ^= 1;
        CHECK_THROWS(peer.receive(corrupted));
        auto alert = peer.take_pending_alert();
        REQUIRE(alert.size() > 7);
        CHECK_THROWS(client.receive(alert));
        CHECK(client.take_pending_alert().empty());
    }
}

TEST_CASE("an ECH-enabled automatic server accepts both plain versions and authenticated ECH")
{
    auto server_settings = server_config();
    std::array<std::uint8_t, 32> sk{};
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
        CHECK(server.receive(client.write(buffer{42})).application == buffer{42});
    }
}

TEST_CASE("TLS virtual hosts select the inner name even when ECH retries the key share")
{
    auto router = server_config();
    router.unknown_sni = sni_policy::reject;
    std::array<std::uint8_t, 32> secret{};
    random_bytes(secret);
    router.decryption_keys = {std::make_shared<ech_key>(42, "public.example", 64, secret)};
    auto selected = server_config();
    selected.alpn = {"tenant"};
    selected.key_exchange_group = group::p256;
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
    CHECK(client.alpn() == "tenant");
    CHECK(client.peer_verified());
}

TEST_CASE("ECH authenticates the inner handshake in shared and split deployments")
{
    std::array<std::uint8_t, 32> sk{};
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
        std::string wire(hello.data.begin(), hello.data.end());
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
                server.receive(fin.level, fin.data);
            }
        }
        CHECK(client.connected());
        CHECK(server.connected());
    }
}

TEST_CASE("ECH retry configurations reach the client only after authenticating the public name")
{
    std::array<std::uint8_t, 32> sk{};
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
        client.receive(messages[i].level, messages[i].data);
    }
    try
    {
        client.receive(messages[4].level, messages[4].data);
        FAIL("ECH rejection reported a successful connection");
    }
    catch (const ech_retry& retry)
    {
        CHECK(retry.configs() == ech_config_list(sc.decryption_keys));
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
    auto bytes = co_await tcp.read_exact(3);
    auto hello = co_await inspect_client_hello(tcp, buffer(bytes.begin(), bytes.end()));
    pace::test::require(hello.hello().server_name == "localhost", "native handoff SNI");
    native_tcp secure(std::move(tcp), std::move(sc), std::string(hello.records.begin(), hello.records.end()));
    co_await secure.handshake();
    auto received = co_await pace::read_exact(secure, message.size());
    pace::test::require(received == message, "native TLS application payload");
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
    pace::test::require(echoed == message, "native TLS echo");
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
        pace::test::require(co_await pace::read_exact(inner, 4) == "ping", "nested TLS response");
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
    std::array<std::uint8_t, 32> sk{};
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
                sc.key_exchange_group = group::p256; // Forces a HelloRetryRequest for the client's key shares.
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
                pace::test::require(received == message, "split ECH request");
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
                pace::test::require(co_await pace::read_exact(secure, message.size()) == message, "split ECH reply");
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
    cc.alpn = sc.alpn = {"test"};
    sc.max_early_data = 256;
    const buffer request{0x41, 0x42, 0x43};
    auto exchange = [&](bool expect_resume, bool send_early, bool accept_early)
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto ch = client.start();
        if (send_early)
        {
            CHECK_THROWS_AS(client.write_early(buffer(257)), std::length_error);
            auto data = client.write_early(request);
            ch.insert(ch.end(), data.begin(), data.end());
        }
        else
        {
            CHECK_THROWS_AS(client.write_early(request), std::logic_error);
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
        client.receive(nst.outbound);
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

TEST_CASE("a server that rejects ECH skips the client's early data and asks it to retry")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    std::shared_ptr<const session_ticket> ticket;
    cc.on_ticket = [&](auto next) { ticket = std::move(next); };
    cc.alpn = sc.alpn = {"test"};
    sc.max_early_data = 256;
    std::array<std::uint8_t, 32> sk{};
    random_bytes(sk);
    sc.decryption_keys = {std::make_shared<ech_key>(1, "localhost", 64, sk)};
    cc.ech_configs = ech_config_list(sc.decryption_keys);
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto sh = server.receive(client.start());
        auto fin = client.receive(sh.outbound);
        client.receive(server.receive(fin.outbound).outbound);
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
        auto early = client.write_early(buffer{0x41});
        ch.insert(ch.end(), early.begin(), early.end());
        auto sh = server.receive(ch);
        CHECK(sh.early_data == buffer{0x41});
        auto fin = client.receive(sh.outbound);
        server.receive(fin.outbound);
        CHECK(client.ech_accepted());
        CHECK(server.resumed());
    }
    // The server rotates to a key the client has not seen yet.
    random_bytes(sk);
    sc.decryption_keys = {std::make_shared<ech_key>(2, "localhost", 64, sk)};
    auto client = session::client(cc, "localhost");
    auto server = session::server(sc);
    auto ch = client.start();
    auto early = client.write_early(buffer{0x41, 0x42});
    ch.insert(ch.end(), early.begin(), early.end());
    // The outer hello offers early data with a GREASE PSK, so the server skips the early records.
    auto sh = server.receive(ch);
    CHECK(sh.early_data.empty());
    CHECK_FALSE(server.resumed());
    CHECK_THROWS_AS(client.receive(sh.outbound), ech_retry);
}

namespace
{
bool grease_value(std::uint16_t value)
{
    return (value & 0x0f0f) == 0x0a0a && (value >> 12) == ((value >> 4) & 15);
}

std::uint16_t u16(bytes data, std::size_t at)
{
    return static_cast<std::uint16_t>((data[at] << 8) | data[at + 1]);
}

// The extensions of a framed ClientHello, by type, and the first cipher suite.
std::map<std::uint16_t, buffer> hello_extensions(bytes hello, std::uint16_t& first_suite)
{
    std::size_t at = 4 + 2 + 32;
    at += 1 + hello[at];
    first_suite = u16(hello, at + 2);
    at += 2 + u16(hello, at);
    at += 1 + hello[at];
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
    cfg.tls13_cipher = cipher::chacha20_poly1305;
    auto client = handshake13::client(cfg, "localhost");
    const auto hello = client.start();
    constexpr std::size_t session_id_length_offset = 4 + 2 + 32;
    const auto list = session_id_length_offset + 1 + hello.data.at(session_id_length_offset);
    REQUIRE(u16(hello.data, list) == 2);
    CHECK(u16(hello.data, list + 2) == 0x1303);
}

TEST_CASE("a ClientHello carries RFC 8701 GREASE in every list and avoids the 256-511 byte range")
{
    for (bool hybrid : {true, false})
    {
        auto cc = client_config();
        cc.hybrid = hybrid;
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
        CHECK((modes[1] - 0x0b) % 0x1f == 0);
        CHECK(modes[2] == 1);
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
                server.receive(reply.level, reply.data);
            }
        }
        CHECK(client.connected());
        CHECK(server.connected());
    }
}

TEST_CASE("a HelloRetryRequest carries a cookie that the second ClientHello must echo")
{
    for (bool tamper : {false, true})
    {
        CAPTURE(tamper);
        auto cc = client_config();
        auto sc = server_config();
        sc.key_exchange_group = group::p256; // The client's first key shares are X25519 and the hybrid group.
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        auto first = client.start();
        auto retry = server.receive(first.level, first.data);
        REQUIRE(retry.size() == 1);
        std::uint16_t ignored{};
        // A HelloRetryRequest has the ServerHello layout, which starts like a ClientHello up to the session ID.
        std::size_t at = 4 + 2 + 32;
        at += 1 + retry[0].data[at];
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
            found.front() ^= 1;
            CHECK_THROWS(server.receive(second[0].level, echoed));
            continue;
        }
        for (const auto& message : server.receive(second[0].level, echoed))
        {
            for (const auto& reply : client.receive(message.level, message.data))
            {
                server.receive(reply.level, reply.data);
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
        CHECK(server.receive(client.write(buffer{42})).application == buffer{42});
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
            buffer data(1409, 42);
            auto records = sender.write(data);
            bytes remaining = records;
            int count = 0;
            while (!remaining.empty())
            {
                REQUIRE(remaining.size() >= 5);
                const auto length = (std::size_t{remaining[3]} << 8) + remaining[4];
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
            co_await pace::http::serve_connection(std::move(connection), routes);
            continue;
        }
        co_await pace::http::serve_connection(
            std::move(connection),
            [&](pace::http::request req) -> pace::task<pace::http::server_response>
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
        auto response = co_await pace::http::async_fetch(io, endpoint, cc, "localhost", std::move(req));
        pace::test::require(response.status == 200, "early HTTP status");
        pace::test::require(cc.resume != nullptr, "HTTP ticket");
    }
    cc.alpn = {"http/1.1"};
    pace::tcp::stream socket(io);
    co_await socket.connect(endpoint);
    native_tcp stream(std::move(socket), cc, {}, role::client);
    constexpr std::string_view post =
        "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    const auto raw = bytes(reinterpret_cast<const std::uint8_t*>(post.data()), post.size());
    pace::test::require(co_await stream.try_early_handshake("localhost", raw), "server accepted early records");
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
    cc.quic_parameters = buffer{1, 0};
    sc.quic_parameters = buffer{2, 0};
    cc.max_early_data = sc.max_early_data = 1024;
    sc.tickets = std::make_shared<ticket_keys>();
    cc.on_ticket = [&](auto t) { cc.resume = std::move(t); };
    for (unsigned round = 0; round < 3; ++round)
    {
        if (round == 2)
        {
            sc.accept_early_data = [](bytes, auto) { return false; };
        }
        auto client = handshake13::client(cc, "localhost");
        auto server = handshake13::server(sc);
        auto ch = client.start();
        auto flight = server.receive(ch.level, ch.data);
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
                CHECK(answer.data.front() == 20);
                for (const auto& ticket : server.receive(answer.level, answer.data))
                {
                    client.receive(ticket.level, ticket.data);
                }
            }
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
        REQUIRE(cc.resume);
        CHECK(cc.resume->max_early_data == UINT32_MAX);
        CHECK(cc.resume->peer_quic_parameters == *sc.quic_parameters);
        CHECK(client.resumed() == (round != 0));
        CHECK(client.early_data_accepted() == (round == 1));
    }
}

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
                co_await pace::with_task_group(
                    [&](pace::task_group& group) -> pace::task<void>
                    {
                        (void)group.spawn(client.handshake("localhost"));
                        co_await server.handshake();
                        co_await group.join();
                    }
                );
                co_await pace::test::tls_duplex_echo(client, server);
            }
        );
    }
}

TEST_CASE("Split ECH skips a resuming client's early records on HelloRetryRequest")
{
    auto cc = client_config(), sc = server_config();
    std::array<std::uint8_t, 32> key{};
    random_bytes(key);
    const ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, key)};
    cc.ech_configs = ech_config_list(keys);
    cc.max_early_data = sc.max_early_data = 1024;
    cc.alpn = sc.alpn = {"test"};
    cc.on_ticket = [&](auto ticket) { cc.resume = std::move(ticket); };
    sc.tickets = std::make_shared<ticket_keys>();
    sc.decryption_keys = keys;
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto answer = server.receive(client.start());
        auto finished = client.receive(answer.outbound);
        client.receive(server.receive(finished.outbound).outbound);
        REQUIRE(cc.resume);
    }
    sc.decryption_keys.clear();
    sc.ech_backend = true;
    sc.key_exchange_group = group::p256;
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
                    const buffer early(768, 0x41);
                    (void)co_await client.try_early_handshake("localhost", early);
                    pace::test::require(client.ech_accepted() && !client.early_data_accepted(), "ECH HRR negotiation");
                    pace::test::require(co_await pace::read_exact(client, 2) == "ok", "ECH HRR application data");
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
