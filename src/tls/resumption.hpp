#pragma once

#include "crypto/cleanse.hpp"
#include "tls/authentication.hpp"
#include "tls/record.hpp"

namespace pace::tls
{
inline crypto::hash suite_hash(crypto::cipher suite)
{
    return suite == crypto::cipher::aes_256_gcm ? crypto::hash::sha384 : crypto::hash::sha256;
}

inline std::uint64_t ticket_time()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()
    );
}

inline crypto::buffer psk_binder(crypto::hash hash, crypto::bytes psk, crypto::bytes previous, crypto::bytes truncated)
{
    const auto n = crypto::hash_size(hash);
    auto early = crypto::hkdf_extract(hash, {}, psk);
    crypto::cleanse clean_early(early);
    auto binder = expand_label(hash, early, "res binder", crypto::digest(hash, {}), n);
    crypto::cleanse clean_binder(binder);
    auto finished = expand_label(hash, binder, "finished", {}, n);
    crypto::cleanse clean_finished(finished);
    auto transcript = wire::copy(previous);
    wire::append(transcript, truncated);
    return crypto::hmac(hash, finished, crypto::digest(hash, transcript));
}

struct offered_identity
{
    crypto::bytes identity, binder;
    std::uint32_t age;
};

struct psk_offer
{
    std::vector<offered_identity> entries;
    crypto::bytes truncated;

    void parse(crypto::bytes message, crypto::bytes extension)
    {
        wire::reader ext(extension);
        wire::reader ids(ext.vector(2));
        truncated = message.first(
            static_cast<std::size_t>(extension.data() - message.data()) + extension.size() - ext.remaining()
        );
        wire::reader binders(ext.vector(2));
        ext.end();
        if (ids.empty())
        {
            wire::reject("empty TLS PSK offer");
        }
        while (!ids.empty())
        {
            auto id = ids.vector(2);
            auto age = ids.integer(4);
            auto binder = binders.vector(1);
            if (id.empty() || binder.size() < 32)
            {
                wire::reject("invalid TLS PSK identity or binder");
            }
            entries.push_back({id, binder, age});
        }
        binders.end();
    }
};

inline bool usable_tls12_ticket(const config& cfg, std::string_view name)
{
    const auto& t = cfg.resume;
    if (!t || !t->tls12_suite || t->peer_name != name || t->identity.empty() || t->secret.size() != 48
        || std::chrono::steady_clock::now() - t->received >= t->lifetime)
    {
        return false;
    }
    authenticate(cfg, t->chain, name, t->ocsp);
    return true;
}

inline crypto::buffer resumption_scope(std::string_view sni, std::string_view alpn, const config& cfg, bool inner)
{
    crypto::buffer scope{
        'T',
        'L',
        'S',
        1,
        3,
        static_cast<std::uint8_t>(inner),
        static_cast<std::uint8_t>(cfg.quic_parameters.has_value())
    };
    wire::vector(scope, 2, wire::text(sni));
    wire::vector(scope, 1, wire::text(alpn));
    wire::append(scope, crypto::digest(crypto::hash::sha256, cfg.identity->chain().front()));
    wire::integer(scope, 2, cfg.record_size_limit);
    if (cfg.quic_parameters)
    {
        wire::append(scope, *cfg.quic_parameters);
    }
    return crypto::digest(crypto::hash::sha256, scope);
}
} // namespace pace::tls
