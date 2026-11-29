#include "quic/native_handshake.hpp"

#include "crypto/cleanse.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <tuple>
#include <utility>

#include <ngtcp2/ngtcp2_crypto.h>
#include <openssl/evp.h>

namespace pace::quic
{
namespace
{
using namespace crypto;
using tls::encryption_level;

void check(int rc)
{
    if (rc != 0)
    {
        throw std::runtime_error(ngtcp2_strerror(rc));
    }
}

ngtcp2_encryption_level wire_level(encryption_level level)
{
    switch (level)
    {
        case encryption_level::initial:
            return NGTCP2_ENCRYPTION_LEVEL_INITIAL;
        case encryption_level::handshake:
            return NGTCP2_ENCRYPTION_LEVEL_HANDSHAKE;
        case encryption_level::application:
            return NGTCP2_ENCRYPTION_LEVEL_1RTT;
        default:
            throw std::logic_error("QUIC cannot send CRYPTO in 0-RTT");
    }
}

ngtcp2_crypto_ctx packet_context(cipher c)
{
    const bool large = c == cipher::aes_256_gcm;
    const bool chacha = c == cipher::chacha20_poly1305;
    const auto* aead = chacha ? EVP_chacha20_poly1305() : (large ? EVP_aes_256_gcm() : EVP_aes_128_gcm());
    const auto* hp = chacha ? EVP_chacha20() : (large ? EVP_aes_256_ecb() : EVP_aes_128_ecb());
    return {
        {const_cast<EVP_CIPHER*>(aead), 16},
        {const_cast<EVP_MD*>(large ? EVP_sha384() : EVP_sha256())},
        {const_cast<EVP_CIPHER*>(hp)},
        uint64_t{1} << (chacha ? 62 : 23),
        uint64_t{1} << (chacha ? 36 : 52)
    };
}

tls::handshake13 make_engine(
    ngtcp2_conn* conn,
    tls::config cfg,
    bool server,
    const std::string& name,
    const ngtcp2_cid& scid
)
{
    if (cfg.quic_parameters)
    {
        throw std::invalid_argument("QUIC transport owns its transport parameters");
    }
    auto local = [conn, scid]()
    {
        auto params = *ngtcp2_conn_get_local_transport_params2(conn);
        params.initial_scid = scid;
        params.initial_scid_present = 1;
        auto n = ngtcp2_transport_params_encode(nullptr, 0, &params);
        if (n < 0)
        {
            check(static_cast<int>(n));
        }
        buffer output(static_cast<std::size_t>(n));
        if (ngtcp2_transport_params_encode(output.data(), n, &params) != n)
        {
            throw std::runtime_error("encoding QUIC parameters");
        }
        return output;
    };
    if (server)
    {
        // Ticket scope includes the persistent limits relevant to early data, without per-connection CIDs.
        auto len = ngtcp2_conn_encode_0rtt_transport_params2(conn, nullptr, 0);
        if (len < 0)
        {
            check(static_cast<int>(len));
        }
        cfg.quic_parameters.emplace(len);
        if (ngtcp2_conn_encode_0rtt_transport_params2(conn, cfg.quic_parameters->data(), len) != len)
        {
            throw std::runtime_error("encoding QUIC early transport parameters");
        }
        return tls::handshake13::server(
            std::move(cfg),
            [conn, local](bytes peer)
            {
                check(ngtcp2_conn_decode_and_set_remote_transport_params(conn, peer.data(), peer.size()));
                return local();
            }
        );
    }
    cfg.quic_parameters = local();
    return tls::handshake13::client(std::move(cfg), name);
}
} // namespace

native_handshake::native_handshake(
    ngtcp2_conn* conn,
    const tls::config& cfg,
    bool server,
    const std::string& name,
    const ngtcp2_cid& scid
)
    : engine(make_engine(conn, cfg, server, name, scid))
    , conn_(conn)
    , server_(server)
{
    if (!server && cfg.resume)
    {
        remembered_ = cfg.resume->peer_quic_parameters;
    }
}

void native_handshake::install(encryption_level level, direction mode)
{
    auto suite = engine.cipher_suite();
    auto context = packet_context(suite);
    if (level == encryption_level::early_data)
    {
        ngtcp2_conn_set_0rtt_crypto_ctx(conn_, &context);
    }
    else
    {
        ngtcp2_conn_set_crypto_ctx(conn_, &context);
    }
    const bool v2 = ngtcp2_conn_get_client_chosen_version2(conn_) == NGTCP2_PROTO_VER_V2;
    auto hash = suite == cipher::aes_256_gcm ? crypto::hash::sha384 : crypto::hash::sha256;
    auto secret = engine.traffic_secret(level, mode);
    auto key = tls::expand_label(hash, secret, v2 ? "quicv2 key" : "quic key", {}, key_size(suite));
    cleanse wipe_key(key);
    auto hp = tls::expand_label(hash, secret, v2 ? "quicv2 hp" : "quic hp", {}, key_size(suite));
    cleanse wipe_hp(hp);
    auto iv = tls::expand_label(hash, secret, v2 ? "quicv2 iv" : "quic iv", {}, 12);
    auto header =
        std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!header
        || EVP_EncryptInit_ex(
               header.get(),
               static_cast<const EVP_CIPHER*>(context.hp.native_handle),
               nullptr,
               hp.data(),
               nullptr
           ) != 1)
    {
        throw std::runtime_error("QUIC header protection setup failed");
    }
    ngtcp2_crypto_cipher_ctx hc{header.get()};
    ngtcp2_crypto_aead_ctx ac{};
    const bool tx = mode == direction::encrypt;
    int rc =
        (tx ? ngtcp2_crypto_aead_ctx_encrypt_init
            : ngtcp2_crypto_aead_ctx_decrypt_init)(&ac, &context.aead, key.data(), iv.size());
    if (rc)
    {
        throw std::runtime_error("QUIC packet protection setup failed");
    }
    if (level == encryption_level::early_data)
    {
        rc = ngtcp2_conn_install_0rtt_key(conn_, &ac, iv.data(), iv.size(), &hc);
    }
    else if (level == encryption_level::handshake)
    {
        rc =
            (tx ? ngtcp2_conn_install_tx_handshake_key
                : ngtcp2_conn_install_rx_handshake_key)(conn_, &ac, iv.data(), iv.size(), &hc);
    }
    else
    {
        rc =
            (tx ? ngtcp2_conn_install_tx_key
                : ngtcp2_conn_install_rx_key)(conn_, secret.data(), secret.size(), &ac, iv.data(), iv.size(), &hc);
    }
    if (rc)
    {
        ngtcp2_crypto_aead_ctx_free(&ac);
        check(rc);
    }
    std::ignore = header.release(); // ngtcp2 owns both contexts after successful installation.
}

void native_handshake::submit(const tls::handshake_message& msg)
{
    check(ngtcp2_conn_submit_crypto_data(conn_, wire_level(msg.level), msg.data.data(), msg.data.size()));
}

void native_handshake::start()
{
    submit(engine.start());
    if (engine.early_data_offered())
    {
        check(ngtcp2_conn_decode_and_set_0rtt_transport_params(conn_, remembered_.data(), remembered_.size()));
        install(encryption_level::early_data, direction::encrypt);
        early_keys = true;
    }
}

void native_handshake::sync()
{
    if (!server_ && !parameters_)
    {
        if (auto peer = engine.received_quic_parameters())
        {
            check(ngtcp2_conn_decode_and_set_remote_transport_params(conn_, peer->data(), peer->size()));
            parameters_ = true;
        }
    }
    if (!handshake_keys_ && engine.has_handshake_keys())
    {
        if (server_ && engine.early_data_accepted())
        {
            install(encryption_level::early_data, direction::decrypt);
            early_keys = true;
        }
        install(encryption_level::handshake, direction::decrypt);
        install(encryption_level::handshake, direction::encrypt);
        handshake_keys_ = true;
    }
    if (handshake_keys_ && !app_write_ && (server_ || engine.connected()))
    {
        install(encryption_level::application, direction::encrypt);
        app_write_ = true;
    }
    if (!complete_ && engine.connected())
    {
        if (!server_ && early_keys && !engine.early_data_accepted())
        {
            check(ngtcp2_conn_tls_early_data_rejected(conn_));
        }
        install(encryption_level::application, direction::decrypt);
        ngtcp2_conn_tls_handshake_completed(conn_);
        complete_ = true;
    }
}

void native_handshake::receive(ngtcp2_encryption_level level, bytes data)
{
    auto l = level == NGTCP2_ENCRYPTION_LEVEL_INITIAL     ? encryption_level::initial
             : level == NGTCP2_ENCRYPTION_LEVEL_HANDSHAKE ? encryption_level::handshake
                                                          : encryption_level::application;
    if (level != wire_level(l))
    {
        throw std::runtime_error("unexpected QUIC CRYPTO level");
    }
    auto& buf = pending_[l == encryption_level::initial ? 0 : (l == encryption_level::handshake ? 1 : 2)];
    while (!data.empty())
    {
        std::size_t target = 4;
        if (buf.size() >= 4)
        {
            target += (std::size_t{buf[1]} << 16) + (std::size_t{buf[2]} << 8) + buf[3];
        }
        if (target > std::size_t{2} * 1024 * 1024)
        {
            throw std::runtime_error("oversized QUIC handshake frame");
        }
        auto part = data.first(std::min(data.size(), target - buf.size()));
        buf.insert(buf.end(), part.begin(), part.end());
        data = data.subspan(part.size());
        if (buf.size() < 4 || buf.size() != 4 + (std::size_t{buf[1]} << 16) + (std::size_t{buf[2]} << 8) + buf[3])
        {
            continue;
        }
        auto flight = engine.receive(l, buf);
        buf.clear();
        sync();
        for (const auto& message : flight)
        {
            submit(message);
        }
    }
}
} // namespace pace::quic
