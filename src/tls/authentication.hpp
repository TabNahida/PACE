#pragma once

#include <pace/tls/handshake.hpp>
#ifdef PACE_HAS_TLS
#include "crypto/provider_access.hpp"
#include "tls/configuration.hpp"
#include "tls/handshake_fields.hpp"
#include "tls/server_hello_draft.hpp"

#include <algorithm>
#include <chrono>
#include <span>

namespace pace::tls
{
inline constexpr auto rsa_sign = std::uint8_t{1};
inline constexpr auto ecdsa_sign = std::uint8_t{64};

inline std::vector<std::vector<std::byte>> certificate_authorities(std::span<const std::byte> data)
{
    wire::reader names(data);
    std::vector<std::vector<std::byte>> result;
    while (!names.empty())
    {
        auto name = names.vector(2);
        if (name.empty())
        {
            wire::reject("empty TLS certificate authority name");
        }
        result.push_back(wire::copy(name));
    }
    return result;
}

struct client_certificate
{
    std::shared_ptr<const crypto::credentials> identity;
    crypto::signature_scheme scheme;
};

inline std::optional<client_certificate> choose_client_certificate(
    const config& cfg,
    const client_certificate_request& request,
    std::span<const crypto::signature_scheme> supported
)
{
    auto identity = cfg.select_client_identity ? cfg.select_client_identity(request) : cfg.identity;
    if (!identity || !crypto::provider_access::allows_client_signing(*identity))
    {
        return {};
    }
    const bool tls12 = !request.certificate_types.empty();
    const auto cert_algorithms =
        request.signature_algorithms_cert.empty() ? request.signature_algorithms : request.signature_algorithms_cert;
    if (!crypto::provider_access::accepts_chain_signatures(*identity, cert_algorithms))
    {
        return {};
    }
    for (auto scheme : supported)
    {
        const auto code = static_cast<std::uint16_t>(scheme);
        const auto type = scheme == crypto::signature_scheme::ed25519
                                  || scheme == crypto::signature_scheme::ecdsa_p256_sha256
                                  || scheme == crypto::signature_scheme::ecdsa_p384_sha384
                              ? ecdsa_sign
                              : rsa_sign;
        if (wire::contains(request.signature_algorithms, code)
            && (!tls12 || wire::contains(request.certificate_types, static_cast<std::byte>(type)))
            && crypto::provider_access::can_sign(*identity, scheme, tls12))
        {
            return client_certificate{std::move(identity), scheme};
        }
    }
    return {};
}

namespace wire
{
struct certificate_request_fields
{
    buffer context, types;
    std::vector<std::uint16_t> signatures, certificate_signatures;
    std::vector<buffer> authorities;

    client_certificate_request view() const
    {
        return {authorities, signatures, certificate_signatures, types};
    }
};

// `post_handshake` allows the request context that a post-handshake CertificateRequest carries (RFC 8446 section
// 4.3.2).
inline certificate_request_fields read_certificate_request13(reader& in, bool post_handshake = false)
{
    certificate_request_fields result;
    result.context = copy(in.vector(1));
    if (!result.context.empty() && !post_handshake)
    {
        reject("nonempty initial TLS certificate request context", wire::alert_description::illegal_parameter);
    }
    extensions(
        in,
        [&](std::uint16_t type, bytes value)
        {
            reader list(value);
            switch (type)
            {
                case 13:
                    result.signatures = list16(list.vector(2));
                    break;
                case 50:
                    result.certificate_signatures = list16(list.vector(2));
                    break;
                case 47:
                    result.authorities = certificate_authorities(list.vector(2));
                    if (result.authorities.empty())
                    {
                        reject("empty TLS certificate authorities extension");
                    }
                    break;
                default:
                    return;
            }
            list.end();
        }
    );
    in.end();
    if (result.signatures.empty())
    {
        reject("CertificateRequest without signature_algorithms", wire::alert_description::missing_extension);
    }
    return result;
}

inline certificate_request_fields read_certificate_request12(reader& in)
{
    certificate_request_fields result;
    result.types = copy(in.vector(1));
    if (result.types.empty())
    {
        reject("empty TLS 1.2 client certificate types");
    }
    result.signatures = list16(in.vector(2));
    result.authorities = certificate_authorities(in.vector(2));
    in.end();
    return result;
}

// CertificateEntry extensions the receiver solicited. Only `status` and `keep_status` apply to a client chain.
struct certificate_extensions
{
    bool status = false;      // status_request was offered.
    bool keep_status = false; // The application asked for OCSP; otherwise a staple is ignored.
    bool timestamps = false;  // signed_certificate_timestamp was offered; timestamps are ignored.
    bool delegation = false;  // delegated_credentials was offered; the leaf's credential is returned.
    // Other offered extension types that PACE does not interpret, such as trust_anchors; ignored in any entry.
    std::span<const std::uint16_t> ignored;
};

inline void read_certificate_message(
    reader& in,
    certificate_extensions offered,
    crypto::certificate_chain& peer_chain,
    buffer& staple,
    buffer* delegated_credential = nullptr,
    bytes request_context = {}
)
{
    // Empty except in an answer to a post-handshake CertificateRequest, which it echoes.
    if (!equal(in.vector(1), request_context))
    {
        reject("unexpected TLS certificate request context", wire::alert_description::illegal_parameter);
    }
    reader chain(in.vector(3));
    in.end();

    while (!chain.empty())
    {
        auto cert = chain.vector(3);
        if (cert.empty() || peer_chain.size() >= 64)
        {
            reject("invalid TLS certificate chain");
        }
        peer_chain.push_back(copy(cert));
        reader ext(chain.vector(2));
        std::bitset<65536> seen;
        while (!ext.empty())
        {
            const auto type = static_cast<std::uint16_t>(ext.integer(2));
            auto value = ext.vector(2);
            const bool leaf = peer_chain.size() == 1;
            if (seen.test(type))
            {
                reject("duplicate TLS certificate extension");
            }
            seen.set(type);
            if (type == 18 && offered.timestamps && leaf)
            {
                continue;
            }
            if (type == 34 && leaf)
            {
                // RFC 9345 section 4.1.1.
                if (!offered.delegation || !delegated_credential)
                {
                    reject("unsolicited TLS delegated credential", wire::alert_description::unexpected_message);
                }
                *delegated_credential = copy(value);
                continue;
            }
            if (contains(offered.ignored, type))
            {
                continue;
            }
            if (type != 5 || !offered.status || !leaf)
            {
                reject("unsolicited TLS certificate extension", wire::alert_description::unsupported_extension);
            }
            reader status(value);
            if (status.integer(1) != 1)
            {
                reject("invalid TLS certificate status type");
            }
            auto response = status.vector(3);
            status.end();
            if (response.empty())
            {
                reject("empty OCSP staple");
            }
            if (offered.keep_status)
            {
                staple = copy(response);
            }
        }
    }
}
} // namespace wire

inline bool requests_client_certificate(const config& cfg) noexcept
{
    return cfg.client_auth != client_authentication::none;
}

// `server` is true for a server that requests client certificates, false for a client.
inline void prepare_verification(config& cfg, bool server)
{
    const int policies = static_cast<int>(cfg.insecure_skip_verify) + static_cast<int>(cfg.certificate_pin.has_value())
                         + static_cast<int>(cfg.spki_pin.has_value())
                         + static_cast<int>(static_cast<bool>(cfg.verify_peer));
    if (policies > 1)
    {
        throw std::invalid_argument("conflicting TLS verification policies");
    }
    if (cfg.request_ocsp && cfg.insecure_skip_verify)
    {
        throw std::invalid_argument("OCSP requires TLS peer verification");
    }
    if (!cfg.verify_validity_period && !policies)
    {
        // CA chain verification always checks validity: only a pin or callback can accept an expired certificate.
        throw std::invalid_argument("verify_validity_period = false requires a pin or verify_peer");
    }
    if (!server
        && !std::ranges::all_of(
            cfg.unoffered_signature_schemes,
            [](crypto::signature_scheme scheme) { return wire::contains(detail::tls13_signatures, scheme); }
        ))
    {
        throw std::invalid_argument("unoffered_signature_schemes lists a scheme TLS 1.3 cannot verify");
    }
    if (server)
    {
        // A server names the issuers of its clients itself: the public roots would admit any certificate they issued.
        validate_client_authentication(cfg);
    }
    else if (!policies && !cfg.trust)
    {
        // Shared read-only roots. Function-local initialization synchronizes concurrent first use
        // and retries if loading the system store throws. Custom trust stores remain independent.
        cfg.trust = crypto::trust_store::system_default();
    }
}

inline crypto::detail::parsed_certificate parse_peer_leaf(const crypto::certificate_chain& chain)
{
    try
    {
        return crypto::detail::parse_leaf(chain);
    }
    catch (const crypto::detail::certificate_rejected& e)
    {
        wire::reject(e.what(), wire::alert_description::bad_certificate);
    }
}

inline bool uses_trust_store(const config& cfg)
{
    return !cfg.certificate_pin && !cfg.spki_pin && !cfg.verify_peer;
}

inline void check_peer_policy(const config& cfg, const crypto::certificate_chain& chain, X509* parsed_leaf)
{
    const auto& leaf = chain.front();
    bool accepted = true;
    if (cfg.verify_peer)
    {
        try
        {
            accepted = cfg.verify_peer(chain);
        }
        catch (...)
        {
            throw crypto::detail::certificate_rejected("TLS peer verification callback failed");
        }
    }
    if (!accepted
        || (cfg.certificate_pin && !wire::equal(crypto::digest(crypto::hash::sha256, leaf), *cfg.certificate_pin))
        || (cfg.spki_pin && !wire::equal(crypto::provider_access::spki_sha256(parsed_leaf), *cfg.spki_pin)))
    {
        throw crypto::detail::certificate_rejected("TLS peer verification failed");
    }
    // A pin or callback replaces chain verification, but not the leaf's validity period, which resumption also
    // requires, unless the configuration opts out.
    if (cfg.verify_validity_period)
    {
        crypto::provider_access::verify_current(parsed_leaf);
    }
}

inline void authenticate_client(const config& cfg, const crypto::certificate_chain& chain, X509* leaf)
{
    if (cfg.insecure_skip_verify)
    {
        return;
    }
    try
    {
        if (uses_trust_store(cfg))
        {
            crypto::provider_access::verify_client(*cfg.trust, leaf, chain);
        }
        else
        {
            check_peer_policy(cfg, chain, leaf);
            crypto::provider_access::verify_presented_strength(leaf, chain);
        }
    }
    catch (const crypto::detail::certificate_rejected& error)
    {
        wire::reject(error.what(), wire::alert_description::bad_certificate);
    }
}

inline void verify_server_policy(
    const config& cfg,
    const crypto::certificate_chain& chain,
    std::string_view name,
    std::span<const std::byte> staple,
    X509* leaf,
    crypto::detail::verification_period* validity
)
{
    if (cfg.insecure_skip_verify)
    {
        if (validity)
        {
            crypto::provider_access::verify_presented_strength(leaf, chain, validity);
        }
        return;
    }
    if (!cfg.request_ocsp)
    {
        staple = {};
    }
    if (uses_trust_store(cfg))
    {
        crypto::provider_access::verify_server(*cfg.trust, leaf, chain, name, staple, validity);
        return;
    }
    if (!name.empty() && !crypto::provider_access::matches_identity(leaf, name))
    {
        throw crypto::detail::certificate_rejected("TLS certificate identity mismatch");
    }
    check_peer_policy(cfg, chain, leaf);
    // Without the validity check, resumption does not bound a ticket by the certificates' validity either.
    crypto::provider_access::verify_presented_strength(leaf, chain, cfg.verify_validity_period ? validity : nullptr);
    if (!staple.empty())
    {
        crypto::provider_access::verify_presented_ocsp(leaf, chain, staple, validity);
    }
}

inline std::string server_name(std::span<const std::byte> extension)
{
    wire::reader field(extension);
    wire::reader names(field.vector(2));
    field.end();
    if (names.integer(1) != 0)
    {
        wire::reject("unknown TLS server name type");
    }
    auto name = names.vector(2);
    names.end();
    if (name.empty() || name.size() > 253 || std::ranges::find(name, std::byte{0}) != name.end())
    {
        wire::reject("invalid TLS server name");
    }
    return std::string(wire::chars(name));
}

// An RFC 9345 delegated credential that a server's CertificateVerify must use.
struct delegated_credential
{
    std::vector<std::byte> public_key; // DER SubjectPublicKeyInfo.
    std::uint16_t scheme = 0;
};

// Validate a server's delegated credential (RFC 9345 section 4.1.3) against the leaf that signed it. `signatures`
// are the client's signature_algorithms and `delegation` the schemes of its delegated_credentials extension;
// `supported` are the schemes PACE verifies. Invalid credentials fail with illegal_parameter.
inline delegated_credential verify_delegated_credential(
    std::span<const std::byte> credential,
    X509* leaf,
    std::span<const std::byte> leaf_der,
    std::span<const std::uint16_t> signatures,
    std::span<const std::uint16_t> delegation,
    std::span<const crypto::signature_scheme> supported,
    std::chrono::system_clock::time_point now
)
{
    using wire::alert_description;
    wire::reader in(credential);
    const auto valid_time = in.integer(4);
    const auto scheme = static_cast<std::uint16_t>(in.integer(2));
    const auto public_key = in.vector(3);
    const auto cred = credential.first(credential.size() - in.remaining());
    const auto algorithm = static_cast<std::uint16_t>(in.integer(2));
    const auto proof = in.vector(2);
    in.end();
    if (public_key.empty() || proof.empty())
    {
        wire::reject("invalid TLS delegated credential");
    }
    if (!wire::contains(delegation, scheme) || !wire::contains(signatures, algorithm))
    {
        wire::reject("TLS delegated credential uses an unoffered scheme", alert_description::illegal_parameter);
    }
    // RFC 9345 section 4: a credential's RSA key must not be an rsaEncryption key, so the rsa_pss_rsae schemes
    // (0x0804 to 0x0806) are not allowed as its algorithm. The certificate may still sign the credential with one.
    if (scheme >= 0x0804 && scheme <= 0x0806)
    {
        wire::reject("TLS delegated credential uses an rsa_pss_rsae scheme", alert_description::illegal_parameter);
    }
    auto pace_verifies = [&](std::uint16_t code)
    { return std::ranges::any_of(supported, [code](auto s) { return static_cast<std::uint16_t>(s) == code; }); };
    if (!pace_verifies(scheme) || !pace_verifies(algorithm))
    {
        wire::reject("unsupported TLS delegated credential scheme", alert_description::handshake_failure);
    }
    const auto not_before = crypto::detail::delegation_not_before(leaf);
    if (!not_before)
    {
        wire::reject("TLS certificate cannot delegate credentials", alert_description::illegal_parameter);
    }
    // The credential expires valid_time seconds after the certificate's notBefore, at most 7 days from now.
    const auto expiry = *not_before + std::chrono::seconds(valid_time);
    if (now >= expiry || expiry > now + std::chrono::days(7))
    {
        wire::reject("expired or overlong TLS delegated credential", alert_description::illegal_parameter);
    }
    std::vector<std::byte> signed_content(64, std::byte{0x20});
    wire::append(signed_content, wire::text("TLS, server delegated credentials"));
    signed_content.push_back(std::byte{0});
    wire::append(signed_content, leaf_der);
    wire::append(signed_content, cred);
    wire::integer(signed_content, 2, algorithm);
    if (!crypto::detail::verify_handshake_signature(
            leaf,
            static_cast<crypto::signature_scheme>(algorithm),
            signed_content,
            proof,
            false
        ))
    {
        wire::reject("invalid TLS delegated credential signature", alert_description::illegal_parameter);
    }
    return {wire::copy(public_key), scheme};
}

inline void log_secret(
    const config& cfg,
    std::string_view label,
    std::span<const std::byte> random,
    std::span<const std::byte> secret
)
{
    if (!cfg.key_log)
    {
        return;
    }
    constexpr std::string_view hex = "0123456789abcdef";
    std::string line(label);
    for (auto field : {random, secret})
    {
        line.push_back(' ');
        for (auto b : field)
        {
            line.push_back(hex[std::to_integer<unsigned>(b) >> 4]);
            line.push_back(hex[std::to_integer<unsigned>(b) & 15]);
        }
    }
    try
    {
        cfg.key_log(line);
    }
    catch (...) // NOLINT(bugprone-empty-catch): diagnostic callbacks do not affect the handshake.
    {
    }
    crypto::erase({reinterpret_cast<std::byte*>(line.data()), line.size()});
}
} // namespace pace::tls
#endif
