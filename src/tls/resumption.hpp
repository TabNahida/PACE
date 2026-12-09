#pragma once

#include "crypto/cleanse.hpp"
#include "tls/authentication.hpp"
#include "tls/record.hpp"
#include "tls/ticket_state.hpp"

#include <algorithm>
#include <chrono>

namespace pace::tls
{
// The ticket a configuration resumes. Requires config::resume.
inline const detail::ticket_state& resumed_ticket(const config& configuration) noexcept
{
    return detail::ticket_access::state(*configuration.resume);
}

inline crypto::hash suite_hash(crypto::cipher suite)
{
    return suite == crypto::cipher::aes_256_gcm ? crypto::hash::sha384 : crypto::hash::sha256;
}

// The clock that ticket claims use, in milliseconds: std::chrono::steady_clock, unless a test stopped the ring's.
inline std::uint64_t ticket_time(const ticket_keys& keys)
{
    if (const auto fixed = detail::ticket_keys_access::fixed_clock(keys))
    {
        return fixed;
    }
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()
    );
}

// The first octet of a ticket's sealed claims names their layout. Both layouts carry the ticket_time() of the full
// handshake in which the server last authenticated itself; tickets of the earlier layouts (12 and 13) do not open,
// and their clients fall back to a full handshake.
inline constexpr std::uint8_t tls12_ticket_claims = 0x22, tls13_ticket_claims = 0x23;

// The whole seconds a ticket issued at `now` may live: what remains of `lifetime` since `authenticated`. A ticket
// issued on a resumed connection inherits its chain's `authenticated`, so resuming again and again never stretches
// the chain past one lifetime after the server's last CertificateVerify (RFC 8446 section 4.6.1). Zero when less
// than a second remains.
inline std::chrono::seconds ticket_lifetime_left(
    std::chrono::seconds lifetime,
    std::uint64_t authenticated,
    std::uint64_t now
) noexcept
{
    const auto total = static_cast<std::uint64_t>(lifetime.count()) * 1000;
    const auto elapsed = now > authenticated ? now - authenticated : 0;
    return std::chrono::seconds(elapsed >= total ? 0 : static_cast<std::int64_t>((total - elapsed) / 1000));
}

// A server accepts early data only when the client's claimed ticket age is within this window of the real age
// (RFC 8446 section 8.3).
inline constexpr std::int64_t early_data_age_window_ms = 10000;

// How long a ClientHello with these ages, in milliseconds, stays replayable: a replay repeats the claimed age, so it
// fails the age check once the real age passes claimed + window. Zero when the ages are already outside it.
constexpr std::chrono::milliseconds early_data_replay_horizon(std::int64_t age, std::int64_t claimed) noexcept
{
    const auto remaining = claimed + early_data_age_window_ms - age;
    return std::chrono::milliseconds(
        remaining > 2 * early_data_age_window_ms ? 0 : std::max<std::int64_t>(remaining, 0)
    );
}

inline const std::vector<std::byte>& empty_transcript_hash(crypto::hash hash)
{
    if (hash == crypto::hash::sha384)
    {
        static const auto sha384 = crypto::digest(crypto::hash::sha384, {});
        return sha384;
    }
    static const auto sha256 = crypto::digest(crypto::hash::sha256, {});
    return sha256;
}

inline crypto::secret_buffer psk_binder(
    crypto::hash hash,
    std::span<const std::byte> early,
    std::span<const std::byte> previous,
    std::span<const std::byte> truncated
)
{
    const auto n = crypto::hash_size(hash);
    auto binder = expand_label(hash, early, "res binder", empty_transcript_hash(hash), n);
    crypto::cleanse clean_binder(binder);
    auto finished = expand_label(hash, binder, "finished", {}, n);
    crypto::cleanse clean_finished(finished);
    if (previous.empty())
    {
        return crypto::hmac(hash, finished, crypto::digest(hash, truncated));
    }
    auto transcript = wire::copy(previous);
    wire::append(transcript, truncated);
    return crypto::hmac(hash, finished, crypto::digest(hash, transcript));
}

struct offered_identity
{
    std::span<const std::byte> identity, binder;
    std::uint32_t age;
};

struct psk_offer
{
    std::vector<offered_identity> entries;
    std::span<const std::byte> truncated;

    void parse(std::span<const std::byte> message, std::span<const std::byte> extension)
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
            if (id.empty())
            {
                wire::reject("empty TLS PSK identity");
            }
            entries.push_back({id, {}, age});
        }
        if (binders.empty())
        {
            // PskBinderEntry binders<33..2^16-1>.
            wire::reject("empty TLS PSK binder list");
        }
        std::size_t count = 0;
        while (!binders.empty())
        {
            auto binder = binders.vector(1);
            if (binder.size() < 32)
            {
                wire::reject("invalid TLS PSK binder length");
            }
            if (count < entries.size())
            {
                entries[count].binder = binder;
            }
            ++count;
        }
        if (count != entries.size())
        {
            // One binder per identity (RFC 8446 section 4.2.11); both lists parsed, so the count is semantic.
            wire::reject("TLS PSK identity and binder counts differ", wire::alert_description::illegal_parameter);
        }
    }
};

struct ticket_verification
{
    struct policy
    {
        std::weak_ptr<const crypto::trust_store> trust;
        const crypto::trust_store* store;
        std::uint64_t version;
        std::optional<std::array<std::byte, 32>> certificate_pin, spki_pin;
        bool insecure, ocsp, validity;

        explicit policy(const config& cfg)
            : trust(cfg.trust)
            , store(cfg.trust.get())
            , version(cfg.trust ? crypto::provider_access::trust_version(*cfg.trust) : 0)
            , certificate_pin(cfg.certificate_pin)
            , spki_pin(cfg.spki_pin)
            , insecure(cfg.insecure_skip_verify)
            , ocsp(cfg.request_ocsp)
            , validity(cfg.verify_validity_period)
        {
        }

        bool operator==(const policy& other) const
        {
            return store == other.store && !trust.owner_before(other.trust) && !other.trust.owner_before(trust)
                   && version == other.version && certificate_pin == other.certificate_pin && spki_pin == other.spki_pin
                   && insecure == other.insecure && ocsp == other.ocsp && validity == other.validity;
        }
    };

    static bool current(const crypto::detail::verification_period& period)
    {
        const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
        return now >= period.not_before && now < period.not_after;
    }

    static const ticket_verification* find(const detail::ticket_state& ticket, const policy& expected)
    {
        const auto& cached = ticket.verification;
        if (cached && expected == cached->verified_policy && current(cached->validity)
            && ticket.identity == cached->snapshot.identity && ticket.secret == cached->snapshot.secret
            && ticket.peer_name == cached->snapshot.peer_name && ticket.chain == cached->snapshot.chain
            && ticket.ocsp == cached->snapshot.ocsp && ticket.received == cached->snapshot.received
            && ticket.lifetime == cached->snapshot.lifetime)
        {
            return cached.get();
        }
        return nullptr;
    }

    static void retain(
        detail::ticket_state& ticket,
        const policy& checked,
        const crypto::detail::verification_period& validity
    )
    {
        auto verified = std::make_shared<ticket_verification>(ticket, checked, validity);
        verified->snapshot.verification.reset();
        ticket.verification = std::move(verified);
    }

    detail::ticket_state snapshot;
    policy verified_policy;
    crypto::detail::verification_period validity;
};

class resumable_authentication
{
public:
    void authenticate(
        const config& cfg,
        const crypto::certificate_chain& chain,
        std::string_view name,
        std::span<const std::byte> staple,
        X509* leaf
    )
    {
        try
        {
            if (cfg.on_ticket && !cfg.verify_peer && !cfg.insecure_skip_verify)
            {
                policy_.emplace(cfg);
                validity_ = {};
            }
            verify_server_policy(cfg, chain, name, staple, leaf, policy_ ? &validity_ : nullptr);
        }
        catch (const crypto::detail::certificate_rejected& error)
        {
            wire::reject(error.what(), wire::alert_description::bad_certificate);
        }
    }

    bool verify_ticket(const config& cfg)
    {
        if (checked_)
        {
            return accepted_ && ticket_verification::current(validity_);
        }
        checked_ = true;
        const auto& ticket = resumed_ticket(cfg);
        policy_.reset();
        if (!cfg.verify_peer && !cfg.insecure_skip_verify)
        {
            policy_.emplace(cfg);
            if (const auto* cache = ticket_verification::find(ticket, *policy_))
            {
                validity_ = cache->validity;
                accepted_ = true;
                return true;
            }
        }
        try
        {
            auto leaf = crypto::detail::parse_leaf(ticket.chain);
            verify_server_policy(cfg, ticket.chain, ticket.peer_name, ticket.ocsp, leaf.get(), &validity_);
            crypto::detail::recycle_leaf(std::move(leaf), ticket.chain.front());
            accepted_ = ticket_verification::current(validity_);
            return accepted_;
        }
        catch (const crypto::detail::certificate_rejected&)
        {
            return false;
        }
    }

    void seed(detail::ticket_state& ticket) const
    {
        if (policy_ && ticket_verification::current(validity_))
        {
            ticket_verification::retain(ticket, *policy_, validity_);
        }
    }

private:
    std::optional<ticket_verification::policy> policy_;
    crypto::detail::verification_period validity_;
    bool checked_ = false, accepted_ = false;
};

inline bool usable_tls12_ticket(const config& cfg, std::string_view name, resumable_authentication& authentication)
{
    if (!cfg.resume)
    {
        return false;
    }
    const auto* t = &resumed_ticket(cfg);
    return t->tls12_suite && !t->quic && t->peer_name == name && !t->identity.empty() && t->identity.size() <= 65535
           && t->secret.size() == 48 && t->lifetime > std::chrono::seconds(0) && t->lifetime <= std::chrono::hours(168)
           && std::chrono::steady_clock::now() - t->received < t->lifetime && authentication.verify_ticket(cfg);
}

inline std::vector<std::byte> resumption_scope(
    std::string_view sni,
    std::string_view alpn,
    const config& cfg,
    const std::optional<std::vector<std::byte>>& quic_parameters,
    bool inner
)
{
    auto scope = crypto::detail::buffer_of('T', 'L', 'S', 1, 3, inner, quic_parameters.has_value());
    wire::vector(scope, 2, wire::text(sni));
    wire::vector(scope, 1, wire::text(alpn));
    wire::append(scope, crypto::digest(crypto::hash::sha256, cfg.identity->chain().front()));
    wire::integer(scope, 2, cfg.record_size_limit);
    if (quic_parameters)
    {
        wire::append(scope, *quic_parameters);
    }
    return crypto::digest(crypto::hash::sha256, scope);
}
} // namespace pace::tls
