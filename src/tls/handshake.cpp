#include <pace/tls/handshake.hpp>
#include "crypto/cleanse.hpp"
#include "tls/certificate_compression.hpp"
#include "tls/configuration.hpp"
#include "tls/ech_client.hpp"
#include "tls/handshake12.hpp"
#include "tls/record.hpp"
#include "tls/resumption.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <utility>

#include <openssl/evp.h>

namespace pace::tls
{
namespace
{
using namespace crypto;
using namespace wire;
using flight = std::vector<handshake_message>;

enum class phase
{
    fresh_client,
    client_hello,
    server_hello,
    encrypted_extensions,
    certificate,
    certificate_verify,
    server_finished,
    early_end,
    client_certificate,
    client_certificate_verify,
    client_finished,
    connected,
    failed
};

constexpr std::array<std::uint8_t, 32> retry_random{0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c,
                                                    0x02, 0x1e, 0x65, 0xb8, 0x91, 0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb,
                                                    0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c};
constexpr std::array default_suites{cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305};
constexpr std::array signatures{
    signature::ed25519,
    signature::ecdsa_p256_sha256,
    signature::ecdsa_p384_sha384,
    signature::rsa_pss_rsae_sha256,
    signature::rsa_pss_rsae_sha384,
    signature::rsa_pss_pss_sha256,
    signature::rsa_pss_pss_sha384
};

void certificate_signature_extension(buffer& extensions)
{
    buffer algorithms;
    for (auto scheme : signatures)
    {
        integer(algorithms, 2, static_cast<std::uint16_t>(scheme));
    }
    for (auto scheme : {0x0401, 0x0501, 0x0601, 0x0603, 0x0806, 0x080b})
    {
        integer(algorithms, 2, scheme);
    }
    buffer list;
    vector(list, 2, algorithms);
    extension(extensions, 50, list);
}

std::uint16_t suite_id(cipher c)
{
    switch (c)
    {
        case cipher::aes_128_gcm:
            return 0x1301;
        case cipher::aes_256_gcm:
            return 0x1302;
        case cipher::chacha20_poly1305:
            return 0x1303;
    }
    throw std::invalid_argument("invalid TLS 1.3 cipher");
}

} // namespace

struct handshake13::implementation
{
    transport_parameters_callback negotiate_parameters;
    std::function<crypto::buffer()> issued_ticket_parameters;
    config configuration;
    std::string peer_name;
    bool client_side;
    phase state;
    std::vector<group> groups;
    std::span<const cipher> suites;
    std::map<group, std::unique_ptr<key_exchange>> shares;
    std::optional<cipher> suite;
    signature selected_signature = signature::ecdsa_p256_sha256; // Chosen during negotiation.
    std::string selected_alpn, received_sni, offered_sni;
    std::optional<buffer> remote_parameters;
    bool offer_tls12 = false;
    bool rejected_early_before_retry = false;
    std::optional<ech_client> ech;
    std::optional<ech_frontend> frontend;
    bool ech_inner = false, ech_rejected = false, saw_ech = false;
    buffer outer_hello, grease, retry_configs;
    buffer session_id;
    std::array<std::uint8_t, 32> client_random{};
    std::uint16_t peer_limit = 0, grease_id = 0;
    // RFC 8701 values for one connection, kept for a second ClientHello: cipher suite, group, signature scheme,
    // version and PSK mode. Peers must ignore them; a server that selects one is rejected because the lists
    // used to validate its choices hold only real values.
    std::uint16_t grease_suite = 0, grease_group = 0, grease_signature = 0, grease_version = 0;
    std::uint8_t grease_psk_mode = 0;
    bool cookie_echoed = false;
    std::optional<certificate_request_fields> client_request;
    bool retried = false;
    std::optional<group> retry_group;
    buffer cookie, first_hello_identity;
    buffer transcript;
    using digest_context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    digest_context running_hash{nullptr, EVP_MD_CTX_free};
    std::size_t hashed_bytes = 0;
    crypto::certificate_chain peer_chain;
    resumable_authentication authentication;
    crypto::detail::parsed_certificate peer_leaf{nullptr, X509_free};
    bool resumed = false, offered_psk = false, ticket_requested = false, early_offered = false, early_accepted = false;
    unsigned tickets_delivered = 0;
    std::uint32_t early_limit = 0;
    buffer scope, peer_ocsp;
    secret_buffer psk_early, res_master, early_traffic, master, client_hs, server_hs, client_app, server_app;

    implementation(config value, bool client, std::string name)
        : configuration(std::move(value))
        , peer_name(std::move(name))
        , client_side(client)
        , state(client ? phase::fresh_client : phase::client_hello)
    {
        validate_record_limit(configuration.record_size_limit);
        if (configuration.quic_parameters && configuration.record_size_limit)
        {
            throw std::invalid_argument("QUIC has no TLS records");
        }
        if (configuration.version == protocol_version::tls12
            && (client || configuration.quic_parameters || configuration.server_names.empty()
                || (!configuration.ech_backend && configuration.decryption_keys.empty())))
        {
            throw std::invalid_argument("TLS 1.3 engine requires TLS 1.3 configuration");
        }
        if (client
            && ((peer_name.empty() && peer_name_required(configuration)) || peer_name.size() > 253
                || peer_name.find('\0') != std::string::npos))
        {
            throw std::invalid_argument("TLS client requires a peer identity");
        }
        if (client)
        {
            offered_sni = client_sni(configuration, peer_name);
        }
        if (client && !configuration.ech_configs.empty())
        {
            auto selected = select_ech(configuration.ech_configs);
            if (!selected)
            {
                throw std::invalid_argument("no usable ECH configuration");
            }
            ech.emplace(std::move(*selected));
        }
        if (!client && !configuration.decryption_keys.empty())
        {
            frontend.emplace(configuration.decryption_keys);
        }
        configure();
    }

    void configure()
    {
        if (client_side || requests_client_certificate(configuration))
        {
            prepare_verification(configuration);
        }
        if (!client_side && requests_client_certificate(configuration))
        {
            configuration.tickets.reset();
        }
        if (!client_side && !configuration.identity && !configuration.select_identity
            && configuration.server_names.empty())
        {
            throw std::invalid_argument("TLS server requires credentials");
        }
        std::size_t alpn_size = 0;
        for (const auto& protocol : configuration.alpn)
        {
            alpn_size += 1 + protocol.size();
            if (protocol.empty() || protocol.size() > 255 || alpn_size > 65535)
            {
                throw std::invalid_argument("invalid ALPN name");
            }
        }
        if (configuration.quic_parameters && configuration.alpn.empty())
        {
            throw std::invalid_argument("QUIC requires ALPN");
        }
        groups = {group::x25519, group::p256, group::p384};
        if (configuration.hybrid)
        {
            groups.insert(groups.begin(), group::x25519_mlkem768);
        }
        if (configuration.key_exchange_group)
        {
            if (!contains(groups, *configuration.key_exchange_group))
            {
                throw std::invalid_argument("disabled TLS group");
            }
            groups = {*configuration.key_exchange_group};
        }
        suites = default_suites;
        if (configuration.tls13_cipher)
        {
            if (!contains(suites, *configuration.tls13_cipher))
            {
                throw std::invalid_argument("invalid TLS 1.3 cipher");
            }
            suites = std::span<const cipher>(&*configuration.tls13_cipher, 1);
        }
    }

    ~implementation()
    {
        for (auto* secret :
             {&master, &psk_early, &res_master, &early_traffic, &client_hs, &server_hs, &client_app, &server_app})
        {
            erase(*secret);
        }
    }

    // The negotiated cipher suite: set by the first ServerHello (client) or ClientHello (server).
    cipher negotiated() const
    {
        if (!suite)
        {
            throw std::logic_error("TLS cipher suite not negotiated");
        }
        return *suite;
    }

    hash algorithm() const
    {
        return suite_hash(negotiated());
    }

    static void check_digest(bool ok)
    {
        if (!ok)
        {
            throw std::runtime_error("TLS transcript hash failed");
        }
    }

    // HRR, ECH confirmation and PSK binders need alternative byte transcripts
    // until the final ServerHello fixes both the transcript and its hash.
    void start_transcript_hash()
    {
        running_hash.reset(EVP_MD_CTX_new());
        const auto* md = algorithm() == hash::sha384 ? EVP_sha384() : EVP_sha256();
        check_digest(running_hash && EVP_DigestInit_ex(running_hash.get(), md, nullptr) == 1);
        check_digest(EVP_DigestUpdate(running_hash.get(), transcript.data(), transcript.size()) == 1);
        hashed_bytes = transcript.size();
        buffer{}.swap(transcript);
    }

    buffer transcript_hash() const
    {
        if (!running_hash)
        {
            return digest(algorithm(), transcript);
        }
        digest_context snapshot(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        check_digest(snapshot && EVP_MD_CTX_copy_ex(snapshot.get(), running_hash.get()) == 1);
        buffer result(hash_size(algorithm()));
        unsigned int length{};
        check_digest(EVP_DigestFinal_ex(snapshot.get(), result.data(), &length) == 1 && length == result.size());
        return result;
    }

    void record(bytes message)
    {
        // Bound unauthenticated certificate and handshake buffering per connection.
        if (message.size() > std::size_t{2} * 1024 * 1024 - (running_hash ? hashed_bytes : transcript.size()))
        {
            reject("TLS handshake exceeds local size limit");
        }
        if (running_hash)
        {
            check_digest(EVP_DigestUpdate(running_hash.get(), message.data(), message.size()) == 1);
            hashed_bytes += message.size();
        }
        else
        {
            append(transcript, message);
        }
    }

    handshake_message emit(encryption_level level, std::uint8_t type, bytes body)
    {
        handshake_message message{level, framed(type, body)};
        record(message.data);
        return message;
    }

    secret_buffer derive(bytes secret, std::string_view label, bytes context) const
    {
        return expand_label(algorithm(), secret, label, context, hash_size(algorithm()));
    }

    // RFC 8446 section 7.1. Without a PSK, both inputs to the early secret are
    // public constants. Cache only that public derived secret, never traffic keys.
    static const secret_buffer& no_psk_salt(hash md)
    {
        auto compute = [](hash h)
        {
            buffer zeros(hash_size(h), 0);
            return expand_label(h, hkdf_extract(h, zeros, zeros), "derived", empty_transcript_hash(h), zeros.size());
        };
        if (md == hash::sha384)
        {
            static const auto salt = compute(hash::sha384);
            return salt;
        }
        static const auto salt = compute(hash::sha256);
        return salt;
    }

    void handshake_keys(secret_buffer shared)
    {
        cleanse clean_shared(shared);
        start_transcript_hash();
        buffer zeros(hash_size(algorithm()), 0);
        const auto& empty = empty_transcript_hash(algorithm());
        secret_buffer hs;
        if (resumed)
        {
            auto salt = derive(psk_early, "derived", empty);
            cleanse clean_salt(salt);
            hs = hkdf_extract(algorithm(), salt, shared);
        }
        else
        {
            hs = hkdf_extract(algorithm(), no_psk_salt(algorithm()), shared);
        }
        erase(psk_early);
        psk_early.clear();
        cleanse clean_hs(hs);
        auto context = transcript_hash();
        client_hs = derive(hs, "c hs traffic", context);
        server_hs = derive(hs, "s hs traffic", context);
        log_secret(configuration, "CLIENT_HANDSHAKE_TRAFFIC_SECRET", client_random, client_hs);
        log_secret(configuration, "SERVER_HANDSHAKE_TRAFFIC_SECRET", client_random, server_hs);
        auto derived = derive(hs, "derived", empty);
        cleanse clean_derived(derived);
        master = hkdf_extract(algorithm(), derived, zeros);
    }

    void application_keys()
    {
        auto context = transcript_hash();
        client_app = derive(master, "c ap traffic", context);
        server_app = derive(master, "s ap traffic", context);
        log_secret(configuration, "CLIENT_TRAFFIC_SECRET_0", client_random, client_app);
        log_secret(configuration, "SERVER_TRAFFIC_SECRET_0", client_random, server_app);
    }

    void resumption_keys()
    {
        if (client_side ? static_cast<bool>(configuration.on_ticket) : (configuration.tickets && ticket_requested))
        {
            res_master = derive(master, "res master", transcript_hash());
        }
        erase(master);
        master.clear();
        running_hash.reset();
        hashed_bytes = 0;
    }

    secret_buffer finished(bytes traffic) const
    {
        auto key = derive(traffic, "finished", {});
        cleanse clean(key);
        return hmac(algorithm(), key, transcript_hash());
    }

    buffer signed_message(bool from_client) const
    {
        buffer result(64, 0x20);
        append(result, text(from_client ? "TLS 1.3, client CertificateVerify" : "TLS 1.3, server CertificateVerify"));
        result.push_back(0);
        append(result, transcript_hash());
        return result;
    }

    secret_buffer confirmation(bytes message, std::size_t offset, bool retry) const
    {
        buffer input = transcript;
        auto before = input.size();
        append(input, message);
        std::fill_n(input.begin() + static_cast<std::ptrdiff_t>(before + offset), 8, 0);
        auto secret = hkdf_extract(algorithm(), {}, client_random);
        cleanse guard(secret);
        return expand_label(
            algorithm(),
            secret,
            retry ? "hrr ech accept confirmation" : "ech accept confirmation",
            digest(algorithm(), input),
            8
        );
    }

    void confirm_server_hello(buffer& body, std::size_t offset, bool retry)
    {
        auto signal = confirmation(framed(2, body), offset + 4, retry);
        std::ranges::copy(signal, body.begin() + static_cast<std::ptrdiff_t>(offset));
    }

    void retry_transcript()
    {
        auto hash = transcript_hash();
        transcript = framed(254, hash);
        retried = true;
    }

    bool usable_ticket()
    {
        const auto& t = configuration.resume;
        if (!t || t->tls12_suite || !contains(suites, t->cipher_suite) || t->peer_name != peer_name
            || t->identity.empty() || t->identity.size() > 65535
            || t->secret.size() != hash_size(suite_hash(t->cipher_suite)) || t->ech != ech.has_value()
            || t->quic != configuration.quic_parameters.has_value() || t->lifetime <= std::chrono::seconds(0)
            || t->lifetime > std::chrono::hours(168) || std::chrono::steady_clock::now() - t->received >= t->lifetime
            || (retried && suite_hash(t->cipher_suite) != algorithm()))
        {
            return false;
        }
        return authentication.verify_ticket(configuration);
    }

    void early_keys(cipher selected, bytes client_hello)
    {
        auto hash = suite_hash(selected);
        early_traffic = expand_label(hash, psk_early, "c e traffic", digest(hash, client_hello), hash_size(hash));
        log_secret(configuration, "CLIENT_EARLY_TRAFFIC_SECRET", client_random, early_traffic);
    }

    buffer finish_offer(buffer body, buffer extensions, bool pad = true)
    {
        offered_psk = usable_ticket();
        if (offered_psk)
        {
            const auto& t = *configuration.resume;
            bool same_alpn = t.alpn.empty() ? configuration.alpn.empty() : contains(configuration.alpn, t.alpn);
            early_offered = !retried && configuration.max_early_data && t.max_early_data && same_alpn;
            early_limit = early_offered ? std::min(configuration.max_early_data, t.max_early_data) : 0;
            if (early_offered)
            {
                extension(extensions, 42, {});
            }
        }
        if (pad)
        {
            // RFC 7685: some middleboxes fail on a ClientHello of 256 to 511 bytes. Pad the finished message,
            // including the pre_shared_key extension still to come, to at least 512 bytes.
            std::size_t psk_size = 0;
            if (offered_psk)
            {
                const auto& t = *configuration.resume;
                psk_size = 4 + 2 + 2 + t.identity.size() + 4 + 2 + 1 + t.secret.size();
            }
            const auto total = 4 + body.size() + 2 + extensions.size() + psk_size;
            if (total >= 256 && total < 512)
            {
                extension(extensions, 21, buffer(total + 4 >= 512 ? 0 : 512 - total - 4));
            }
        }
        if (offered_psk)
        {
            const auto& t = *configuration.resume;
            buffer identity;
            vector(identity, 2, t.identity);
            auto age =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t.received)
                    .count();
            integer(identity, 4, t.age_add + static_cast<std::uint32_t>(age));
            buffer value;
            vector(value, 2, identity);
            buffer binders;
            vector(binders, 1, buffer(t.secret.size()));
            vector(value, 2, binders);
            extension(extensions, 41, value);
        }
        vector(body, 2, extensions);
        auto message = framed(1, body);
        if (offered_psk)
        {
            const auto& t = *configuration.resume;
            auto end = message.size() - t.secret.size();
            const auto hash = suite_hash(t.cipher_suite);
            if (psk_early.empty())
            {
                psk_early = hkdf_extract(hash, {}, t.secret);
            }
            auto binder = psk_binder(hash, psk_early, transcript, bytes(message).first(end - 3));
            std::ranges::copy(binder, message.begin() + static_cast<std::ptrdiff_t>(end));
            if (early_offered)
            {
                early_keys(t.cipher_suite, message);
            }
        }
        record(message);
        return message;
    }

    void choose_psk(const psk_offer& offer, bytes message, bool dhe)
    {
        if (!configuration.tickets || !dhe)
        {
            return;
        }
        // Only the first identity is eligible for early data. A single lookup also bounds work per ClientHello.
        if (offer.entries.empty())
        {
            return;
        }
        const auto& entry = offer.entries.front();
        auto contents = configuration.tickets->open(entry.identity);
        if (!contents)
        {
            return;
        }
        cleanse clean(*contents);
        reader t(*contents);
        if (t.integer(1) != 13 || !equal(t.take(32), scope) || t.integer(2) != suite_id(negotiated()))
        {
            return;
        }
        std::uint64_t issued = std::uint64_t{t.integer(4)} << 32;
        issued |= t.integer(4);
        auto age_add = t.integer(4);
        auto limit = t.integer(4);
        auto secret = t.vector(1);
        t.end();
        auto now = ticket_time();
        auto lifetime_ms = static_cast<std::uint64_t>(configuration.tickets->lifetime().count()) * 1000;
        if (now < issued || now - issued >= lifetime_ms || secret.size() != hash_size(algorithm()))
        {
            return;
        }
        psk_early = hkdf_extract(algorithm(), {}, secret);
        if (!equal(psk_binder(algorithm(), psk_early, transcript, offer.truncated), entry.binder))
        {
            reject("invalid TLS PSK binder", wire::alert_description::decrypt_error);
        }
        resumed = true;
        auto age = static_cast<std::int64_t>(now - issued);
        auto claimed = static_cast<std::int64_t>(entry.age - age_add);
        if (early_offered && !retried && limit && server_early_data_limit() && std::abs(age - claimed) <= 10000)
        {
            auto expires = std::chrono::steady_clock::now() + std::chrono::milliseconds(lifetime_ms - age);
            early_accepted = configuration.tickets->use_once(entry.identity, expires);
            if (early_accepted && configuration.accept_early_data)
            {
                early_accepted = configuration.accept_early_data(digest(hash::sha256, entry.identity), expires);
            }
            if (early_accepted)
            {
                early_limit = std::min(limit, server_early_data_limit());
                early_keys(negotiated(), message);
            }
        }
    }

    std::uint32_t server_early_data_limit() const noexcept
    {
        return configuration.quic_parameters || selected_alpn == "http/1.1" ? configuration.max_early_data : 0;
    }

    handshake_message issue_ticket()
    {
        std::array<std::uint8_t, 8> nonce{};
        random_bytes(nonce);
        std::uint32_t age_add{};
        random_bytes({reinterpret_cast<std::uint8_t*>(&age_add), sizeof(age_add)});
        buffer claims{13};
        append(claims, scope);
        integer(claims, 2, suite_id(negotiated()));
        auto now = ticket_time();
        integer(claims, 4, now >> 32);
        integer(claims, 4, static_cast<std::uint32_t>(now));
        integer(claims, 4, age_add);
        integer(claims, 4, server_early_data_limit());
        auto secret = derive(res_master, "resumption", nonce);
        cleanse clean_secret(secret);
        vector(claims, 1, secret);
        cleanse clean_claims(claims);
        auto ticket = configuration.tickets->seal(claims);
        buffer body;
        buffer exts;
        integer(body, 4, configuration.tickets->lifetime().count());
        integer(body, 4, age_add);
        vector(body, 1, nonce);
        vector(body, 2, ticket);
        if (const auto limit = server_early_data_limit())
        {
            buffer value;
            integer(value, 4, configuration.quic_parameters ? UINT32_MAX : limit);
            extension(exts, 42, value);
        }
        vector(body, 2, exts);
        return {encryption_level::application, framed(4, body)};
    }

    void accept_ticket(reader& in)
    {
        auto t = std::make_shared<session_ticket>();
        t->lifetime = std::chrono::seconds(in.integer(4));
        t->age_add = in.integer(4);
        auto nonce = in.vector(1);
        t->identity = copy(in.vector(2));
        if (t->identity.empty())
        {
            reject("empty session ticket");
        }
        extensions(
            in,
            [&](auto type, bytes value)
            {
                if (type == 42)
                {
                    reader ext(value);
                    t->max_early_data = ext.integer(4);
                    ext.end();
                    if (configuration.quic_parameters && t->max_early_data != UINT32_MAX)
                    {
                        reject("invalid QUIC early data allowance");
                    }
                }
            }
        );
        // Servers send one or two tickets. Ignore a flood so that it cannot drive unbounded callbacks and copies.
        constexpr unsigned max_tickets = 8;
        if (!configuration.on_ticket || !t->lifetime.count() || t->lifetime > std::chrono::hours(168)
            || tickets_delivered >= max_tickets)
        {
            return;
        }
        ++tickets_delivered;
        const auto secret = derive(res_master, "resumption", nonce);
        t->secret.assign(secret.begin(), secret.end());
        t->cipher_suite = negotiated();
        t->received = std::chrono::steady_clock::now();
        t->peer_name = peer_name;
        t->alpn = selected_alpn;
        t->chain = peer_chain;
        t->ocsp = peer_ocsp;
        if (remote_parameters)
        {
            t->peer_quic_parameters = *remote_parameters;
        }
        t->peer_record_limit = peer_limit;
        t->ech = ech.has_value();
        t->quic = configuration.quic_parameters.has_value();
        authentication.seed(*t);
        configuration.on_ticket(std::move(t));
    }

    handshake_message client_start()
    {
        buffer body{3, 3};
        if (!retried)
        {
            random_bytes(client_random);
            if (offer_tls12 && usable_tls12_ticket(configuration, peer_name, authentication))
            {
                session_id.resize(32);
                random_bytes(session_id);
            }
        }
        append(body, client_random);
        vector(body, 1, session_id);
        if (!retried)
        {
            std::array<std::uint8_t, 6> random{};
            random_bytes(random);
            auto value = [&](std::size_t i) { return static_cast<std::uint16_t>(0x0a0a + 0x1010 * (random[i] & 15)); };
            grease_suite = value(0);
            grease_group = value(1);
            grease_signature = value(2);
            grease_version = value(3);
            grease_id = value(4);
            // Distinct groups keep supported_groups and key_share free of duplicates.
            if (grease_id == grease_group)
            {
                grease_id ^= 0x1010;
            }
            grease_psk_mode = static_cast<std::uint8_t>(0x0b + 0x1f * (random[5] & 7));
        }
        buffer ciphers;
        if (!configuration.tls13_cipher)
        {
            integer(ciphers, 2, grease_suite);
        }
        for (auto c : suites)
        {
            integer(ciphers, 2, suite_id(c));
        }
        if (offer_tls12)
        {
            for (auto id : {0xc02b, 0xc02f, 0xc02c, 0xc030, 0xcca9, 0xcca8})
            {
                integer(ciphers, 2, id);
            }
        }
        vector(body, 2, ciphers);
        append(body, buffer{1, 0});
        buffer extensions;
        {
            buffer versions;
            integer(versions, 2, grease_version);
            integer(versions, 2, 0x0304);
            if (offer_tls12)
            {
                integer(versions, 2, 0x0303);
            }
            buffer value;
            vector(value, 1, versions);
            extension(extensions, 43, value);
        }
        if (offer_tls12)
        {
            if (configuration.on_ticket || !session_id.empty())
            {
                extension(extensions, 35, session_id.empty() ? bytes{} : bytes(configuration.resume->identity));
            }
            extension(extensions, 23, {});
            extension(extensions, 0xff01, buffer{0});
            extension(extensions, 11, buffer{1, 0});
        }
        if (configuration.request_ocsp)
        {
            extension(extensions, 5, buffer{1, 0, 0, 0, 0});
        }
        algorithm_extension(extensions, 10, groups, grease_group);
        algorithm_extension(extensions, 13, signatures, grease_signature);
        // X.509 is the only negotiated certificate representation.
        // RFC 7250 omits server_certificate_type when X.509 is the only supported type.
        certificate_signature_extension(extensions);
#if defined(PACE_TLS_ZLIB) || defined(PACE_TLS_BROTLI)
        extension(extensions, 27, buffer{2, 0, static_cast<std::uint8_t>(certificate_encoding)});
#endif
        offer_record_limit(extensions, configuration.record_size_limit);
        extension(extensions, grease_id, {});
        extension(extensions, 45, buffer{2, grease_psk_mode, 1});
        buffer keys;
        if (!retry_group)
        {
            // A GREASE key share with a one-byte value; a second ClientHello carries only the requested group.
            integer(keys, 2, grease_group);
            vector(keys, 2, buffer{0});
        }
        for (auto g : groups)
        {
            if (retry_group ? g != *retry_group
                            : (groups.size() > 1 && g != group::x25519 && g != group::x25519_mlkem768))
            {
                continue;
            }
            if (!shares.contains(g))
            {
                shares.emplace(g, std::make_unique<key_exchange>(g));
            }
            integer(keys, 2, static_cast<std::uint16_t>(g));
            vector(keys, 2, shares.at(g)->offer());
        }
        buffer key_list;
        vector(key_list, 2, keys);
        if (ech_rejected)
        {
            offered_psk = early_offered = false;
            auto message = framed(1, retry_outer_hello(bytes(outer_hello).subspan(4), key_list, cookie));
            record(message);
            return {encryption_level::initial, std::move(message)};
        }
        extension(extensions, 51, key_list);
        if (!cookie.empty())
        {
            buffer value;
            vector(value, 2, cookie);
            extension(extensions, 44, value);
        }
        if (!offered_sni.empty())
        {
            buffer hostname{0};
            vector(hostname, 2, text(offered_sni));
            buffer names;
            vector(names, 2, hostname);
            extension(extensions, 0, names);
        }
        alpn_extension(extensions, configuration.alpn);
        if (configuration.quic_parameters)
        {
            extension(extensions, 57, *configuration.quic_parameters);
        }
        state = phase::server_hello;
        if (ech)
        {
            extension(extensions, 0xfe0d, buffer{1});
            auto& sealer = *ech;
            auto inner = finish_offer(std::move(body), std::move(extensions), false);
            outer_hello = framed(1, sealer.seal(bytes(inner).subspan(4), offered_sni.size()));
            return {encryption_level::initial, outer_hello};
        }
        if (!retried)
        {
            grease = grease_ech(body.size() + extensions.size() + 7);
        }
        extension(extensions, 0xfe0d, grease);
        return {encryption_level::initial, finish_offer(std::move(body), std::move(extensions))};
    }

    flight accept_hello(reader& hello, bytes message)
    {
        if (!retried)
        {
            if (const auto* selected = select_hello_host(configuration, message))
            {
                if (!selected->identity && !selected->select_identity)
                {
                    reject("TLS virtual host has no credentials", wire::alert_description::handshake_failure);
                }
                configuration = server_host_settings(configuration, *selected);
                configure();
            }
        }
        if (configuration.version == protocol_version::tls12)
        {
            reject("TLS virtual host requires TLS 1.2", wire::alert_description::protocol_version);
        }
        if (hello.integer(2) != 0x0303)
        {
            reject("invalid TLS 1.3 legacy version");
        }
        auto random_field = hello.take(32);
        std::ranges::copy(random_field, client_random.begin());
        session_id = copy(hello.vector(1));
        auto offered = list16(hello.vector(2));
        if (session_id.size() > 32 || (configuration.quic_parameters && !session_id.empty())
            || !equal(hello.vector(1), buffer{0}))
        {
            reject("invalid TLS 1.3 legacy parameters");
        }
        const auto previous_suite = suite;
        suite.reset();
        for (auto c : suites)
        {
            if (contains(offered, suite_id(c)))
            {
                suite = c;
                break;
            }
        }
        std::map<group, bytes> keys;
        std::vector<std::uint16_t> supported;
        std::vector<std::uint16_t> sigs;
        std::vector<std::string> names;
        bool tls13 = false;
        buffer stable;
        append(stable, client_random);
        vector(stable, 1, session_id);
        integer(stable, 2, offered.size() * 2);
        for (auto c : offered)
        {
            integer(stable, 2, c);
        }
        std::string sni;
        bool status_requested = false;
#if defined(PACE_TLS_ZLIB) || defined(PACE_TLS_BROTLI)
        bool compress_certificate = false;
#endif
        psk_offer offer;
        bool dhe = false;
        bool psk_seen = false;
        extensions(
            hello,
            [&](std::uint16_t type, bytes value)
            {
                if (psk_seen)
                {
                    reject("pre_shared_key must be last");
                }
                psk_seen = type == 41;
                if (type != 51 && type != 21 && type != 41 && type != 42 && type != 44)
                {
                    extension(stable, type, value);
                }
                reader ext(value);
                switch (type)
                {
                    case 0:
                        sni = tls::server_name(value);
                        return;
                    case 28:
                        if (configuration.quic_parameters)
                        {
                            reject("record_size_limit in QUIC");
                        }
                        peer_limit = record_limit(value, 16385, true);
                        return;
                    case 20:
                        if (!contains(ext.vector(1), 0))
                        {
                            reject("server requires X.509");
                        }
                        break;
                    case 27:
                    {
                        auto algorithms = list16(ext.vector(1));
#if defined(PACE_TLS_ZLIB) || defined(PACE_TLS_BROTLI)
                        compress_certificate = contains(algorithms, certificate_encoding);
#endif
                        break;
                    }
                    case 50:
                        list16(ext.vector(2));
                        break;
                    case 21:
                        if (!std::ranges::all_of(value, [](auto octet) { return octet == 0; }))
                        {
                            reject("invalid TLS padding");
                        }
                        return;
                    case 5:
                        if (ext.integer(1) != 1)
                        {
                            return;
                        }
                        ext.vector(2);
                        ext.vector(2);
                        status_requested = true;
                        break;
                    case 0xfe0d:
                        saw_ech = true;
                        if (value.empty())
                        {
                            reject("empty ECH extension");
                        }
                        if (value.front() == 1)
                        {
                            if (value.size() != 1 || (!ech_inner && !configuration.ech_backend))
                            {
                                reject("untrusted TLS ClientHelloInner");
                            }
                            ech_inner = true;
                        }
                        else if (value.front() != 0)
                        {
                            reject("unknown ECH payload");
                        }
                        return;
                    case 0xfd00:
                        reject("unexpected compressed ECH extension", wire::alert_description::unexpected_message);
                    case 44:
                        if (!retried || cookie.empty())
                        {
                            reject("unsolicited TLS retry cookie", wire::alert_description::unsupported_extension);
                        }
                        if (!equal(ext.vector(2), cookie))
                        {
                            reject("TLS retry cookie mismatch", wire::alert_description::illegal_parameter);
                        }
                        cookie_echoed = true;
                        break;
                    case 41:
                        offer.parse(message, value);
                        return;
                    case 45:
                        dhe = contains(ext.vector(1), 1);
                        ticket_requested = dhe;
                        break;
                    case 42:
                        early_offered = true;
                        if (retried || !value.empty())
                        {
                            reject("invalid TLS early data offer");
                        }
                        return;
                    case 43:
                        tls13 = contains(list16(ext.vector(1)), 0x0304);
                        break;
                    case 10:
                        supported = list16(ext.vector(2));
                        break;
                    case 13:
                        sigs = list16(ext.vector(2));
                        break;
                    case 16:
                        names = protocols(value);
                        return;
                    case 51:
                    {
                        reader entries(ext.vector(2));
                        while (!entries.empty())
                        {
                            auto g = static_cast<group>(entries.integer(2));
                            auto share = entries.vector(2);
                            if (share.empty() || !keys.emplace(g, share).second)
                            {
                                reject("invalid TLS key shares");
                            }
                        }
                        break;
                    }
                    case 57:
                        if (configuration.quic_parameters)
                        {
                            remote_parameters = copy(value);
                        }
                        return;
                    default:
                        return;
                }
                ext.end();
            }
        );
        if (early_offered && offer.entries.empty())
        {
            reject("early data without PSK");
        }
        if (!tls13 || !suite || sigs.empty() || (configuration.quic_parameters && !remote_parameters))
        {
            reject("missing common TLS parameters", wire::alert_description::handshake_failure);
        }
        for (const auto& [g, value] : keys)
        {
            if (!contains(supported, static_cast<std::uint16_t>(g)))
            {
                reject("key share outside supported groups", wire::alert_description::illegal_parameter);
            }
        }
        auto g = std::ranges::find_if(groups, [&](group group) { return keys.contains(group); });
        if (retried
            && (!equal(first_hello_identity, digest(hash::sha256, stable)) || suite != previous_suite
                || keys.size() != 1 || !keys.contains(*retry_group)))
        {
            reject("inconsistent second ClientHello", wire::alert_description::illegal_parameter);
        }
        if (retried && !cookie_echoed)
        {
            reject("second ClientHello without the retry cookie", wire::alert_description::missing_extension);
        }
        if (g == groups.end())
        {
            auto requested = std::ranges::find_if(
                groups,
                [&](group value) { return contains(supported, static_cast<std::uint16_t>(value)); }
            );
            if (retried || requested == groups.end())
            {
                reject("no common TLS group", wire::alert_description::handshake_failure);
            }
            rejected_early_before_retry = early_offered;
            early_offered = false;
            retry_group = *requested;
            first_hello_identity = digest(hash::sha256, stable);
            record(message);
            retry_transcript();
            buffer hrr{3, 3};
            append(hrr, retry_random);
            vector(hrr, 1, session_id);
            integer(hrr, 2, suite_id(negotiated()));
            hrr.push_back(0);
            buffer exts;
            buffer selected;
            extension(exts, 43, buffer{3, 4});
            integer(selected, 2, static_cast<std::uint16_t>(*requested));
            extension(exts, 51, selected);
            // The client must echo this cookie, which proves that the second ClientHello answers this one.
            cookie.resize(32);
            random_bytes(cookie);
            buffer echoed;
            vector(echoed, 2, cookie);
            extension(exts, 44, echoed);
            if (ech_inner)
            {
                extension(exts, 0xfe0d, buffer(8));
            }
            vector(hrr, 2, exts);
            if (ech_inner)
            {
                confirm_server_hello(hrr, hrr.size() - 8, true);
            }
            return {emit(encryption_level::initial, 2, hrr)};
        }
        if (configuration.select_identity)
        {
            configuration.identity = configuration.select_identity(sni, message);
            if (!configuration.identity)
            {
                reject("TLS identity selection rejected ClientHello");
            }
        }
        if (!configuration.identity)
        {
            reject("TLS server has no credentials for this name", wire::alert_description::handshake_failure);
        }
        for (const auto& protocol : configuration.alpn)
        {
            if (contains(names, protocol))
            {
                selected_alpn = protocol;
                break;
            }
        }
        if ((configuration.quic_parameters || (!names.empty() && !configuration.alpn.empty())) && selected_alpn.empty())
        {
            reject("no common ALPN protocol", wire::alert_description::no_application_protocol);
        }

        if (configuration.tickets)
        {
            scope = resumption_scope(sni, selected_alpn, configuration, ech_inner);
        }
        received_sni = sni;
        choose_psk(offer, message, dhe);
        if (!resumed)
        {
            // An iterator: MSVC's array iterators are not pointers.
            // NOLINTNEXTLINE(readability-qualified-auto)
            auto scheme = std::ranges::find_if(
                signatures,
                [&](signature s)
                { return contains(sigs, static_cast<std::uint16_t>(s)) && configuration.identity->supports(s); }
            );
            if (scheme == signatures.end())
            {
                reject("no common TLS signature scheme", wire::alert_description::handshake_failure);
            }
            selected_signature = *scheme;
        }
        auto agreement = key_exchange::accept(*g, keys.at(*g));
        record(message);
        buffer body{3, 3};
        std::array<std::uint8_t, 32> random{};
        random_bytes(random);
        append(body, random);
        vector(body, 1, session_id);
        integer(body, 2, suite_id(negotiated()));
        body.push_back(0);
        buffer ext;
        buffer key;
        extension(ext, 43, buffer{3, 4});
        integer(key, 2, static_cast<std::uint16_t>(*g));
        vector(key, 2, agreement.share);
        extension(ext, 51, key);
        if (resumed)
        {
            extension(ext, 41, buffer{0, 0});
        }
        vector(body, 2, ext);
        if (ech_inner)
        {
            confirm_server_hello(body, 2 + 24, false);
        }
        flight result;
        result.push_back(emit(encryption_level::initial, 2, body));
        handshake_keys(std::move(agreement.secret));

        ext.clear();
        if (peer_limit)
        {
            offer_record_limit(ext, configuration.record_size_limit ? configuration.record_size_limit : 16385);
        }
        if (early_accepted)
        {
            extension(ext, 42, {});
        }
        if (saw_ech && !ech_inner && !configuration.decryption_keys.empty())
        {
            extension(ext, 0xfe0d, ech_config_list(configuration.decryption_keys));
        }
        if (!selected_alpn.empty())
        {
            alpn_extension(ext, {selected_alpn});
        }
        if (configuration.quic_parameters)
        {
            if (negotiate_parameters)
            {
                auto negotiated_parameters = negotiate_parameters(*remote_parameters);
                if (configuration.tickets && issued_ticket_parameters)
                {
                    configuration.quic_parameters = issued_ticket_parameters();
                    scope = resumption_scope(sni, selected_alpn, configuration, ech_inner);
                }
                configuration.quic_parameters = std::move(negotiated_parameters);
            }
            extension(ext, 57, *configuration.quic_parameters);
        }
        body.clear();
        vector(body, 2, ext);
        result.push_back(emit(encryption_level::handshake, 8, body));
        if (!resumed)
        {
            if (requests_client_certificate(configuration))
            {
                buffer request_extensions;
                algorithm_extension(request_extensions, 13, signatures);
                certificate_signature_extension(request_extensions);
                body = {0}; // The initial handshake uses an empty request context.
                vector(body, 2, request_extensions);
                result.push_back(emit(encryption_level::handshake, 13, body));
            }
            buffer chain;
            for (const auto& cert : configuration.identity->chain())
            {
                vector(chain, 3, cert);
                buffer cert_ext;
                if (status_requested && &cert == &configuration.identity->chain().front()
                    && !configuration.ocsp_staple.empty())
                {
                    buffer status{1};
                    vector(status, 3, configuration.ocsp_staple);
                    extension(cert_ext, 5, status);
                }
                vector(chain, 2, cert_ext);
            }
            body = {0};
            vector(body, 3, chain);
#if defined(PACE_TLS_ZLIB) || defined(PACE_TLS_BROTLI)
            if (compress_certificate)
            {
                result.push_back(emit(encryption_level::handshake, 25, compressed_certificate(body)));
            }
            else
#endif
            {
                result.push_back(emit(encryption_level::handshake, 11, body));
            }
            body.clear();
            integer(body, 2, static_cast<std::uint16_t>(selected_signature));
            vector(body, 2, configuration.identity->sign(selected_signature, signed_message(false)));
            result.push_back(emit(encryption_level::handshake, 15, body));
        }
        result.push_back(emit(encryption_level::handshake, 20, finished(server_hs)));
        application_keys();
        if (requests_client_certificate(configuration))
        {
            state = phase::client_certificate;
        }
        else
        {
            state = early_accepted && !configuration.quic_parameters ? phase::early_end : phase::client_finished;
        }
        return result;
    }

    flight accept_server_hello(reader& hello, bytes message)
    {
        if (hello.integer(2) != 0x0303)
        {
            reject("invalid TLS ServerHello version");
        }
        bool retry = equal(hello.take(32), retry_random);
        if (retry && retried)
        {
            reject("repeated HelloRetryRequest", wire::alert_description::illegal_parameter);
        }
        if (!equal(hello.vector(1), session_id))
        {
            reject("TLS session ID mismatch", wire::alert_description::illegal_parameter);
        }
        auto id = hello.integer(2);
        auto selected = std::ranges::find_if(suites, [id](cipher c) { return suite_id(c) == id; });
        if (selected == suites.end() || hello.integer(1) != 0)
        {
            reject("invalid TLS ServerHello cipher");
        }
        if (retried && suite != *selected)
        {
            reject("TLS cipher changed after retry", wire::alert_description::illegal_parameter);
        }
        suite = *selected;
        std::optional<std::size_t> hrr_signal;
        group selected_group = group::x25519; // Replaced by the ServerHello key share.
        bytes remote;
        bool tls13 = false;
        extensions(
            hello,
            [&](std::uint16_t type, bytes value)
            {
                reader ext(value);
                if (type == 43)
                {
                    tls13 = ext.integer(2) == 0x0304;
                }
                else if (type == 51)
                {
                    selected_group = static_cast<group>(ext.integer(2));
                    if (retry)
                    {
                        if (shares.contains(selected_group) || !contains(groups, selected_group))
                        {
                            reject("invalid TLS retry group", wire::alert_description::illegal_parameter);
                        }
                        retry_group = selected_group;
                    }
                    else
                    {
                        remote = ext.vector(2);
                    }
                }
                else if (!retry && type == 41)
                {
                    if (!offered_psk || ext.integer(2) != 0
                        || algorithm() != suite_hash(configuration.resume->cipher_suite))
                    {
                        reject("server selected unoffered PSK");
                    }
                    resumed = true;
                    peer_chain = configuration.resume->chain;
                    peer_ocsp = configuration.resume->ocsp;
                }
                else if (retry && type == 0xfe0d)
                {
                    if (value.size() != 8)
                    {
                        reject("invalid ECH retry confirmation");
                    }
                    hrr_signal = static_cast<std::size_t>(value.data() - message.data());
                    return;
                }
                else if (retry && type == 44)
                {
                    cookie = copy(ext.vector(2));
                    if (cookie.empty())
                    {
                        reject("empty TLS retry cookie");
                    }
                }
                else
                {
                    reject("unsolicited TLS ServerHello extension", wire::alert_description::unsupported_extension);
                }
                ext.end();
            }
        );
        if (retry)
        {
            if (!tls13 || (!retry_group && cookie.empty()))
            {
                reject("empty TLS retry request");
            }
            if (retry_group)
            {
                shares.clear();
            }
            retry_transcript();
            if (ech
                && (!hrr_signal || !equal(message.subspan(*hrr_signal, 8), confirmation(message, *hrr_signal, true))))
            {
                ech_rejected = true;
                transcript = framed(254, digest(algorithm(), outer_hello));
                std::ranges::copy(bytes(outer_hello).subspan(6, 32), client_random.begin());
            }
            record(message);
            return {client_start()};
        }
        if (!tls13 || !shares.contains(selected_group))
        {
            reject("invalid TLS ServerHello parameters");
        }
        if (ech && !ech_rejected)
        {
            constexpr std::size_t offset = 4 + 2 + 24;
            ech_rejected = !equal(message.subspan(offset, 8), confirmation(message, offset, false));
            if (ech_rejected)
            {
                if (retried || resumed)
                {
                    reject("inconsistent ECH acceptance", wire::alert_description::illegal_parameter);
                }
                // The connection continues with the outer hello, so key log lines must name its random.
                std::copy_n(outer_hello.begin() + 6, client_random.size(), client_random.begin());
                transcript = std::move(outer_hello);
            }
        }
        auto shared = shares.at(selected_group)->finish(remote);
        shares.clear();
        record(message);
        handshake_keys(std::move(shared));
        state = phase::encrypted_extensions;
        return {};
    }

    void accept_extensions(reader& in)
    {
        extensions(
            in,
            [&](std::uint16_t type, bytes value)
            {
                switch (type)
                {
                    case 28:
                        if (!configuration.record_size_limit)
                        {
                            reject("unsolicited record_size_limit", wire::alert_description::unsupported_extension);
                        }
                        peer_limit = record_limit(value, 16385, false);
                        break;
                    case 20:
                        reject("unsolicited server certificate type", wire::alert_description::unsupported_extension);
                    case 0:
                        if (offered_sni.empty() || !value.empty())
                        {
                            reject("invalid SNI acknowledgement");
                        }
                        break;
                    case 16:
                    {
                        auto names = protocols(value);
                        if (names.size() != 1 || !contains(configuration.alpn, names.front()))
                        {
                            reject("unsolicited TLS ALPN", wire::alert_description::unsupported_extension);
                        }
                        selected_alpn = std::move(names.front());
                        break;
                    }
                    case 10:
                    {
                        reader ext(value);
                        list16(ext.vector(2));
                        ext.end();
                        break;
                    }
                    case 42:
                        if (!early_offered || !resumed || retried || !value.empty()
                            || negotiated() != configuration.resume->cipher_suite)
                        {
                            reject(
                                "unsolicited TLS early data acknowledgement",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        early_accepted = true;
                        break;
                    case 0xfe0d:
                        if (ech && !ech_rejected)
                        {
                            reject("ECH retry_configs after acceptance");
                        }
                        select_ech(value);
                        if (ech_rejected)
                        {
                            retry_configs = copy(value);
                        }
                        break;
                    case 57:
                        if (!configuration.quic_parameters)
                        {
                            reject(
                                "unsolicited QUIC transport parameters",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        remote_parameters = copy(value);
                        break;
                    default:
                        reject("unsolicited TLS EncryptedExtensions", wire::alert_description::unsupported_extension);
                }
            }
        );
        if (early_accepted && selected_alpn != configuration.resume->alpn)
        {
            reject("early data ALPN changed");
        }
        if (configuration.quic_parameters && (!remote_parameters || selected_alpn.empty()))
        {
            reject("missing QUIC transport parameters or ALPN");
        }
    }

    void accept_certificate(reader& in)
    {
        wire::read_certificate_message(in, configuration.request_ocsp, peer_chain, peer_ocsp);
        peer_leaf = parse_peer_leaf(peer_chain);
        if (ech_rejected)
        {
            // Only PKI authentication of public_name can authorize replacement ECH configurations.
            if (!configuration.trust)
            {
                reject("ECH retry requires a trusted public name", wire::alert_description::bad_certificate);
            }
            try
            {
                crypto::detail::provider_access::verify_server(
                    *configuration.trust,
                    peer_leaf.get(),
                    peer_chain,
                    ech ? ech->public_name() : throw std::logic_error("ECH retry without an ECH offer"),
                    peer_ocsp
                );
            }
            catch (const crypto::detail::certificate_rejected& error)
            {
                reject(error.what(), wire::alert_description::bad_certificate);
            }
        }
        else
        {
            authentication.authenticate(configuration, peer_chain, peer_name, peer_ocsp, peer_leaf.get());
        }
    }

    void send_client_certificate(flight& output, const certificate_request_fields& request)
    {
        auto selected = choose_client_certificate(configuration, request.view(), signatures);
        buffer chain;
        if (selected)
        {
            for (const auto& cert : selected->identity->chain())
            {
                vector(chain, 3, cert);
                vector(chain, 2, {});
            }
        }
        buffer body;
        vector(body, 1, request.context);
        vector(body, 3, chain);
        output.push_back(emit(encryption_level::handshake, 11, body));
        if (selected)
        {
            body.clear();
            integer(body, 2, static_cast<std::uint16_t>(selected->scheme));
            vector(body, 2, selected->identity->sign(selected->scheme, signed_message(true)));
            output.push_back(emit(encryption_level::handshake, 15, body));
        }
    }

    flight consume(encryption_level level, bytes message)
    {
        reader frame(message);
        auto type = frame.integer(1);
        reader in(frame.vector(3));
        frame.end();
        if (state == phase::connected && client_side && type == 4 && level == encryption_level::application)
        {
            accept_ticket(in);
            return {};
        }
        if (state == phase::connected && type == 13)
        {
            reject("post-handshake client authentication is unsupported", wire::alert_description::unexpected_message);
        }
        if (state == phase::early_end && type == 5 && level == encryption_level::early_data && in.empty())
        {
            record(message);
            state = phase::client_finished;
            return {};
        }
        const bool initial = state == phase::client_hello || state == phase::server_hello;
        if (level != (initial ? encryption_level::initial : encryption_level::handshake)
            || message.size() > std::size_t{2} * 1024 * 1024)
        {
            reject("invalid TLS handshake level or message size");
        }
        if (state == phase::client_hello && type == 1)
        {
            if (frontend)
            {
                if (auto inner = frontend->open(message))
                {
                    ech_inner = true;
                    reader body(bytes(*inner).subspan(4));
                    return accept_hello(body, *inner);
                }
            }
            return accept_hello(in, message);
        }
        if (state == phase::server_hello && type == 2)
        {
            return accept_server_hello(in, message);
        }
        if (state == phase::encrypted_extensions && type == 8)
        {
            accept_extensions(in);
            state = resumed ? phase::server_finished : phase::certificate;
        }
#if defined(PACE_TLS_ZLIB) || defined(PACE_TLS_BROTLI)
        else if (state == phase::certificate && type == 25)
        {
            auto uncompressed = decompress_certificate(in);
            reader certificate(uncompressed);
            accept_certificate(certificate);
            state = phase::certificate_verify;
        }
#endif
        else if (client_side && state == phase::certificate && type == 13 && !client_request)
        {
            client_request = read_certificate_request13(in);
        }
        else if (state == phase::certificate && type == 11)
        {
            accept_certificate(in);
            state = phase::certificate_verify;
        }
        else if (state == phase::client_certificate && type == 11)
        {
            wire::read_certificate_message(in, false, peer_chain, peer_ocsp);
            if (peer_chain.empty())
            {
                if (configuration.require_client_certificate)
                {
                    reject("client certificate required", wire::alert_description::certificate_required);
                }
                state = phase::client_finished;
            }
            else
            {
                peer_leaf = parse_peer_leaf(peer_chain);
                authenticate_client(configuration, peer_chain, peer_leaf.get());
                state = phase::client_certificate_verify;
            }
        }
        else if ((state == phase::certificate_verify || state == phase::client_certificate_verify) && type == 15)
        {
            auto scheme = static_cast<signature>(in.integer(2));
            auto sig = in.vector(2);
            in.end();
            if (!contains(signatures, scheme)
                || !crypto::detail::verify_handshake_signature(
                    peer_leaf.get(),
                    scheme,
                    signed_message(!client_side),
                    sig,
                    false
                ))
            {
                reject("invalid TLS CertificateVerify", wire::alert_description::decrypt_error);
            }
            crypto::detail::recycle_leaf(std::move(peer_leaf), peer_chain.front());
            state = client_side ? phase::server_finished : phase::client_finished;
        }
        else if ((state == phase::server_finished || state == phase::client_finished) && type == 20)
        {
            if (!equal(message.subspan(4), finished(client_side ? server_hs : client_hs)))
            {
                reject("invalid TLS Finished", wire::alert_description::decrypt_error);
            }
            if (ech_rejected)
            {
                throw ech_retry(std::move(retry_configs));
            }
            record(message);
            state = phase::connected;
            if (client_side)
            {
                application_keys();
                flight output;
                if (early_accepted && !configuration.quic_parameters)
                {
                    output.push_back(emit(encryption_level::early_data, 5, {}));
                }
                if (client_request)
                {
                    send_client_certificate(output, *client_request);
                }
                output.push_back(emit(encryption_level::handshake, 20, finished(client_hs)));
                resumption_keys();
                return output;
            }
            resumption_keys();
            if (configuration.tickets && ticket_requested)
            {
                return {issue_ticket()};
            }
            return {};
        }
        else
        {
            reject("unexpected TLS handshake message", wire::alert_description::unexpected_message);
        }
        record(message);
        return {};
    }
};

handshake13::handshake13(std::unique_ptr<implementation> state)
    : impl_(std::move(state))
{
}

handshake13::~handshake13() = default;
handshake13::handshake13(handshake13&&) noexcept = default;
handshake13& handshake13::operator=(handshake13&&) noexcept = default;

handshake13 handshake13::client(config configuration, std::string name)
{
    return handshake13(std::make_unique<implementation>(std::move(configuration), true, std::move(name)));
}

handshake13 handshake13::server(config configuration, transport_parameters_callback negotiate)
{
    return server(std::move(configuration), std::move(negotiate), {});
}

handshake13 handshake13::server(
    config configuration,
    transport_parameters_callback negotiate,
    std::function<crypto::buffer()> issued_ticket_parameters
)
{
    auto impl = std::make_unique<implementation>(std::move(configuration), false, std::string{});
    impl->issued_ticket_parameters = std::move(issued_ticket_parameters);
    impl->negotiate_parameters = std::move(negotiate);
    return handshake13(std::move(impl));
}

void handshake13::continue_tls12(handshake12& fallback, bytes client_hello)
{
    fallback.use_client_hello(client_hello, std::move(impl_->authentication));
}

void handshake13::offer_tls12_fallback()
{
    impl_->offer_tls12 = true;
}

handshake_message handshake13::start()
{
    if (impl_->state != phase::fresh_client)
    {
        throw std::logic_error("TLS client already started or unavailable");
    }
    try
    {
        return impl_->client_start();
    }
    catch (...)
    {
        impl_->state = phase::failed;
        throw;
    }
}

flight handshake13::receive(encryption_level level, bytes message)
{
    try
    {
        return impl_->consume(level, message);
    }
    catch (...)
    {
        impl_->state = phase::failed;
        throw;
    }
}

bool handshake13::has_handshake_keys() const noexcept
{
    return impl_->state != phase::failed && !impl_->client_hs.empty();
}

bool handshake13::connected() const noexcept
{
    return impl_->state == phase::connected;
}

bool handshake13::resumed() const noexcept
{
    return impl_->resumed;
}

bool handshake13::early_data_offered() const noexcept
{
    return impl_->early_offered || (impl_->rejected_early_before_retry && impl_->state == phase::client_hello);
}

std::uint16_t handshake13::peer_record_limit() const noexcept
{
    return impl_->peer_limit;
}

bool handshake13::ech_accepted() const noexcept
{
    return connected() && (impl_->client_side ? impl_->ech.has_value() && !impl_->ech_rejected : impl_->ech_inner);
}

bool handshake13::hello_retried() const noexcept
{
    return impl_->retried;
}

bool handshake13::early_data_accepted() const noexcept
{
    return impl_->early_accepted;
}

std::uint32_t handshake13::early_data_limit() const noexcept
{
    return impl_->early_limit;
}

crypto::cipher handshake13::cipher_suite() const
{
    if (impl_->suite)
    {
        return *impl_->suite;
    }
    if (impl_->offered_psk)
    {
        return impl_->configuration.resume->cipher_suite;
    }
    throw std::logic_error("no negotiated TLS cipher");
}

crypto::bytes handshake13::traffic_secret(encryption_level level, crypto::direction direction) const
{
    if (impl_->state == phase::failed || level == encryption_level::initial)
    {
        throw std::logic_error("TLS traffic keys unavailable");
    }
    const bool client = impl_->client_side == (direction == crypto::direction::encrypt);
    if (level == encryption_level::early_data)
    {
        if (!client || impl_->early_traffic.empty())
        {
            throw std::logic_error("TLS early traffic key unavailable");
        }
        return impl_->early_traffic;
    }
    const auto& secret = level == encryption_level::handshake ? (client ? impl_->client_hs : impl_->server_hs)
                                                              : (client ? impl_->client_app : impl_->server_app);
    if (secret.empty() || (level == encryption_level::application && client && !connected()))
    {
        throw std::logic_error("TLS traffic keys unavailable");
    }
    return secret;
}

std::string_view handshake13::server_name() const noexcept
{
    return impl_->client_side ? impl_->offered_sni : impl_->received_sni;
}

std::string_view handshake13::alpn() const noexcept
{
    return impl_->selected_alpn;
}

bool handshake13::peer_verified() const noexcept
{
    return connected() && !impl_->configuration.insecure_skip_verify && !impl_->peer_chain.empty();
}

const crypto::certificate_chain& handshake13::peer_certificates() const noexcept
{
    static const crypto::certificate_chain empty;
    return connected() ? impl_->peer_chain : empty;
}

std::optional<crypto::bytes> handshake13::received_quic_parameters() const noexcept
{
    if (!impl_->remote_parameters || impl_->state == phase::failed)
    {
        return std::nullopt;
    }
    return crypto::bytes(*impl_->remote_parameters);
}

crypto::bytes handshake13::peer_quic_parameters() const
{
    if (!connected())
    {
        throw std::logic_error("TLS handshake incomplete");
    }
    if (!impl_->remote_parameters)
    {
        throw std::logic_error("peer sent no QUIC transport parameters");
    }
    return *impl_->remote_parameters;
}
} // namespace pace::tls
