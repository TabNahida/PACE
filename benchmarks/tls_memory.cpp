#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

static void check(bool ok, std::source_location loc = std::source_location::current())
{
    if (!ok)
    {
        throw std::runtime_error(std::string("benchmark invariant failed line ") + std::to_string(loc.line()));
    }
}

using buf = std::vector<uint8_t>;

static buf file(const char* path)
{
    std::ifstream f(path);
    check(f.good());
    return buf(std::istreambuf_iterator<char>(f), {});
}
#if defined(PACE_BENCH_NATIVE)
#include <pace/tls/session.hpp>
using namespace pace;

// Run in a fresh process so the first default client includes the platform import.
static void measure_trust(int count)
{
    auto construct = [](const tls::config& cfg, int n)
    {
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i)
        {
            auto client = tls::session::client(cfg, "localhost");
        }
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / n;
    };
    tls::config cfg;
    auto cold = construct(cfg, 1);
    auto warm = construct(cfg, count);
    cfg.trust = crypto::trust_store::system_default();
    std::printf("%.3f,%.3f,%.3f\n", cold, warm, construct(cfg, count));
}

struct Driver
{
    tls::config cc, sc;
    int suite, group;

    Driver(bool v12, bool hybrid)
        : suite(v12 ? 0xc02b : 0x1301)
        , group(hybrid ? 0x11ec : 29)
    {
        auto pem = [](const char* p)
        {
            auto b = file(p);
            return std::string(reinterpret_cast<const char*>(b.data()), b.size());
        };
        auto trust = std::make_shared<crypto::trust_store>(pace::crypto::trust_roots::none);
        trust->add_root(crypto::certificates_from_pem(pem("tests/certs/ca.pem")).front());
        cc.trust = trust;
        const auto key = file("tests/certs/localhost-key.pem");
        sc.identity = std::make_shared<crypto::credentials>(
            crypto::certificates_from_pem(pem("tests/certs/localhost.pem")),
            std::as_bytes(std::span(key))
        );
        if (!hybrid)
        {
            cc.groups = sc.groups = {crypto::named_group::x25519, crypto::named_group::p256, crypto::named_group::p384};
        }
        cc.version = sc.version = v12 ? tls::protocol_version::tls12 : tls::protocol_version::tls13;
    }

    void once()
    {
        auto c = tls::session::client(cc, "localhost"), s = tls::session::server(sc);
        auto wire = c.start();
        bool first = true;
        for (int n = 0; n < 5; ++n)
        {
            auto flight = s.receive(wire).outbound;
            auto at = [&](size_t i) { return std::to_integer<unsigned>(flight.at(i)); };
            if (first)
            {
                check(at(0) == 22 && at(5) == 2);
                size_t pos = 44 + at(43);
                auto u16 = [&](size_t i) { return at(i) * 256 + at(i + 1); };
                check(u16(pos) == static_cast<unsigned>(suite));
                if (suite == 0x1301)
                {
                    pos += 3;
                    size_t end = pos + 2 + u16(pos);
                    pos += 2;
                    bool found = false;
                    while (pos < end)
                    {
                        if (u16(pos) == 51)
                        {
                            check(u16(pos + 4) == static_cast<unsigned>(group));
                            found = true;
                        }
                        pos += 4 + u16(pos + 2);
                    }
                    check(found);
                }
                else
                {
                    bool found = false;
                    for (size_t i = 0; i < flight.size(); i += 5 + u16(i + 3))
                    {
                        if (at(i) == 22 && at(i + 5) == 12)
                        {
                            check(at(i + 9) == 3 && u16(i + 10) == static_cast<unsigned>(group));
                            found = true;
                        }
                    }
                    check(found);
                }
                first = false;
            }
            wire = c.receive(flight).outbound;
            if (c.connected() && s.connected() && wire.empty())
            {
                check(!c.resumed() && !s.resumed());
                return;
            }
        }
        check(false);
    }
};
#elif defined(PACE_BENCH_LIBSSL)
#include <openssl/err.h>
#include <openssl/ssl.h>

struct Driver
{
    SSL_CTX *cc = SSL_CTX_new(TLS_method()), *sc = SSL_CTX_new(TLS_method());
    std::string group;
    int suite;

    Driver(bool v12, bool hybrid)
        : group(hybrid ? "X25519MLKEM768" : "X25519")
        , suite(v12 ? 0xc02b : 0x1301)
    {
        for (auto ctx : {cc, sc})
        {
            int v = v12 ? TLS1_2_VERSION : TLS1_3_VERSION;
            check(SSL_CTX_set_min_proto_version(ctx, v) && SSL_CTX_set_max_proto_version(ctx, v));
            check(SSL_CTX_set1_groups_list(ctx, v12 ? "X25519:P-256" : group.c_str()));
            check(SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256"));
            check(SSL_CTX_set_cipher_list(ctx, "ECDHE-ECDSA-AES128-GCM-SHA256"));
            SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
            SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
            check(SSL_CTX_set_num_tickets(ctx, 0));
        }
        check(SSL_CTX_use_certificate_chain_file(sc, "tests/certs/localhost.pem"));
        check(SSL_CTX_use_PrivateKey_file(sc, "tests/certs/localhost-key.pem", SSL_FILETYPE_PEM));
        SSL_CTX_set_verify(cc, SSL_VERIFY_PEER, nullptr);
        check(SSL_CTX_load_verify_locations(cc, "tests/certs/ca.pem", nullptr));
    }

    ~Driver()
    {
        SSL_CTX_free(cc);
        SSL_CTX_free(sc);
    }

    void once()
    {
        SSL *c = SSL_new(cc), *s = SSL_new(sc);
        BIO *a, *b;
        check(BIO_new_bio_pair(&a, 0, &b, 0));
        SSL_set_bio(c, a, a);
        SSL_set_bio(s, b, b);
        SSL_set_connect_state(c);
        SSL_set_accept_state(s);
        check(SSL_set1_host(c, "localhost") && SSL_set_tlsext_host_name(c, "localhost"));
        for (int i = 0; i < 8 && !(SSL_is_init_finished(c) && SSL_is_init_finished(s)); ++i)
        {
            for (auto p : {c, s})
            {
                if (!SSL_is_init_finished(p))
                {
                    int r = SSL_do_handshake(p);
                    if (r != 1 && SSL_get_error(p, r) != SSL_ERROR_WANT_READ)
                    {
                        ERR_print_errors_fp(stderr);
                        check(false);
                    }
                }
            }
        }
        check(SSL_is_init_finished(c) && SSL_is_init_finished(s) && !SSL_session_reused(c));
        check(
            SSL_get_verify_result(c) == X509_V_OK
            && (group == SSL_get0_group_name(c)
                || (group == "X25519" && std::string_view(SSL_get0_group_name(c)) == "x25519"))
        );
        check(SSL_CIPHER_get_protocol_id(SSL_get_current_cipher(c)) == suite);
        SSL_free(c);
        SSL_free(s);
    }
};
#else
extern "C"
{
#ifndef __STDC_VERSION__
#define __STDC_VERSION__ 202311L
#endif
#define DEFINE_AWS_LC_RS
#include <rustls.h>
}

static void ok(rustls_result r)
{
    if (r != RUSTLS_RESULT_OK)
    {
        throw std::runtime_error(std::to_string(r));
    }
}

struct Driver
{
    const rustls_client_config* cc;
    const rustls_server_config* sc;
    int suite, group;

    Driver(bool v12, bool hybrid)
        : suite(v12 ? 0xc02b : 0x1301)
        , group(hybrid ? 0x11ec : 29)
    {
        auto roots = rustls_root_cert_store_builder_new();
        auto ca = file("tests/certs/ca.pem"), cert = file("tests/certs/localhost.pem"),
             key = file("tests/certs/localhost-key.pem");
        ok(rustls_root_cert_store_builder_add_pem(roots, ca.data(), ca.size(), true));
        const rustls_root_cert_store* store;
        ok(rustls_root_cert_store_builder_build(roots, &store));
        auto vb = rustls_web_pki_server_cert_verifier_builder_new(store);
        rustls_server_cert_verifier* verifier;
        ok(rustls_web_pki_server_cert_verifier_builder_build(vb, &verifier));
        const rustls_certified_key* identity;
        ok(rustls_certified_key_build(cert.data(), cert.size(), key.data(), key.size(), &identity));
        auto base = rustls_aws_lc_rs_crypto_provider();
        auto pb = rustls_crypto_provider_builder_new_with_base(base);
        const rustls_supported_ciphersuite* cipher = nullptr;
        for (size_t i = 0; i < rustls_crypto_provider_ciphersuites_len(base); i++)
        {
            auto p = rustls_crypto_provider_ciphersuites_get(base, i);
            if (rustls_supported_ciphersuite_get_suite(p) == suite)
            {
                cipher = p;
            }
        }
        check(cipher);
        ok(rustls_crypto_provider_builder_set_cipher_suites(pb, &cipher, 1));
        const rustls_crypto_provider* provider;
        ok(rustls_crypto_provider_builder_build(pb, &provider));
        uint16_t v = v12 ? 0x303 : 0x304;
        rustls_client_config_builder* cb;
        rustls_server_config_builder* sb;
        ok(rustls_client_config_builder_new_custom(provider, &v, 1, &cb));
        ok(rustls_server_config_builder_new_custom(provider, &v, 1, &sb));
        if (v12)
        {
            rustls_server_config_builder_set_persistence(
                sb,
                [](rustls_session_store_userdata, const rustls_slice_bytes*, int, uint8_t*, size_t, size_t*) -> uint32_t
                { return RUSTLS_RESULT_NOT_FOUND; },
                [](rustls_session_store_userdata, const rustls_slice_bytes*, const rustls_slice_bytes*) -> uint32_t
                { return RUSTLS_RESULT_IO; }
            );
        }
        rustls_client_config_builder_set_server_verifier(cb, verifier);
        ok(rustls_server_config_builder_set_certified_keys(sb, &identity, 1));
        ok(rustls_server_config_builder_set_send_tls13_tickets(sb, 0));
        ok(rustls_server_config_builder_set_max_tls13_tickets(sb, 0));
        if (!v12 && std::getenv("PACE_BENCH_NO_ECH_GREASE") == nullptr)
        {
            ok(rustls_client_config_builder_enable_ech_grease(cb, rustls_supported_hpke()));
        }
        ok(rustls_client_config_builder_build(cb, &cc));
        ok(rustls_server_config_builder_build(sb, &sc));
        rustls_root_cert_store_builder_free(roots);
        rustls_web_pki_server_cert_verifier_builder_free(vb);
        rustls_crypto_provider_builder_free(pb);
        rustls_crypto_provider_free(provider);
        rustls_crypto_provider_free(base);
        rustls_certified_key_free(identity);
        rustls_server_cert_verifier_free(verifier);
        rustls_root_cert_store_free(store);
    }

    ~Driver()
    {
        rustls_client_config_free(cc);
        rustls_server_config_free(sc);
    }

    static void pump(rustls_connection* from, rustls_connection* to)
    {
        buf wire;
        while (rustls_connection_wants_write(from))
        {
            size_t count;
            check(
                !rustls_connection_write_tls(
                    from,
                    [](void* p, const uint8_t* b, size_t n, size_t* out)
                    {
                        auto& w = *static_cast<buf*>(p);
                        w.insert(w.end(), b, b + n);
                        *out = n;
                        return 0;
                    },
                    &wire,
                    &count
                )
                && count
            );
        }
        std::span<const uint8_t> view(wire);
        while (!view.empty())
        {
            size_t count;
            check(
                !rustls_connection_read_tls(
                    to,
                    [](void* p, uint8_t* b, size_t n, size_t* out)
                    {
                        auto& v = *static_cast<std::span<const uint8_t>*>(p);
                        *out = std::min(n, v.size());
                        memcpy(b, v.data(), *out);
                        v = v.subspan(*out);
                        return 0;
                    },
                    &view,
                    &count
                )
                && count
            );
            ok(rustls_connection_process_new_packets(to));
        }
    }

    void once()
    {
        rustls_connection *c, *s;
        ok(rustls_client_connection_new(cc, "localhost", &c));
        ok(rustls_server_connection_new(sc, &s));
        for (int i = 0; i < 6; i++)
        {
            pump(c, s);
            pump(s, c);
            if (!rustls_connection_is_handshaking(c) && !rustls_connection_is_handshaking(s)
                && !rustls_connection_wants_write(c))
            {
                break;
            }
        }
        check(!rustls_connection_is_handshaking(c) && !rustls_connection_is_handshaking(s));
        check(rustls_connection_handshake_kind(c) == RUSTLS_HANDSHAKE_KIND_FULL);
        check(
            rustls_connection_get_negotiated_ciphersuite(c) == suite
            && rustls_connection_get_negotiated_key_exchange_group(c) == group
        );
        rustls_connection_free(c);
        rustls_connection_free(s);
    }
};
#endif
int main(int argc, char** argv)
{
    check(argc == 3);
    std::string_view mode(argv[1]);
    int n = std::stoi(argv[2]);
    check(n > 0);
#ifdef PACE_BENCH_NATIVE
    if (mode == "trust")
    {
        measure_trust(n);
        return 0;
    }
#endif
    check(mode == "12" || mode == "x" || mode == "hybrid");
    Driver driver(mode == "12", mode == "hybrid");
    for (int i = 0; i < 20; i++)
    {
        driver.once();
    }
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < n; i++)
    {
        driver.once();
    }
    std::printf("%.3f\n", n / std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}
