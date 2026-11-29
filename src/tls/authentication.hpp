#pragma once

#include <pace/tls/handshake.hpp>
#ifdef PACE_HAS_NATIVE_TLS
#include "crypto/provider_access.hpp"
#include "tls/handshake_fields.hpp"

namespace pace::tls
{
namespace wire
{
inline void read_certificate_message(
    reader& in,
    bool request_ocsp,
    crypto::certificate_chain& peer_chain,
    buffer& staple
)
{
    if (!in.vector(1).empty())
    {
        reject("unexpected TLS certificate request context", wire::alert_description::unexpected_message);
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
        while (!ext.empty())
        {
            if (ext.integer(2) != 5 || !request_ocsp || !staple.empty() || peer_chain.size() != 1)
            {
                reject("unsolicited TLS certificate extension", wire::alert_description::unsupported_extension);
            }
            reader status(ext.vector(2));
            if (status.integer(1) != 1)
            {
                reject("invalid TLS certificate status type");
            }
            staple = copy(status.vector(3));
            status.end();
            if (staple.empty())
            {
                reject("empty OCSP staple");
            }
        }
    }
}
} // namespace wire

inline void prepare_verification(config& cfg)
{
    const int policies = static_cast<int>(cfg.insecure_skip_verify) + static_cast<int>(cfg.certificate_pin.has_value())
                         + static_cast<int>(cfg.spki_pin.has_value())
                         + static_cast<int>(static_cast<bool>(cfg.verify_peer));
    if (policies > 1)
    {
        throw std::invalid_argument("conflicting TLS verification policies");
    }
    if (!policies && !cfg.trust)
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
    catch (const std::runtime_error& e)
    {
        wire::reject(e.what(), wire::alert_description::bad_certificate);
    }
}

inline void authenticate(
    const config& cfg,
    const crypto::certificate_chain& chain,
    std::string_view name,
    crypto::bytes staple = {},
    X509* parsed_leaf = nullptr
)
{
    if (chain.empty())
    {
        wire::reject("empty TLS certificate chain", wire::alert_description::bad_certificate);
    }
    if (cfg.insecure_skip_verify)
    {
        return;
    }
    if (!cfg.certificate_pin && !cfg.spki_pin && !cfg.verify_peer)
    {
        try
        {
            if (parsed_leaf)
            {
                crypto::detail::provider_access::verify_server(*cfg.trust, parsed_leaf, chain, name, staple);
            }
            else
            {
                cfg.trust->verify_server(chain, name, staple);
            }
        }
        catch (const std::runtime_error& error)
        {
            wire::reject(error.what(), wire::alert_description::bad_certificate);
        }
        return;
    }
    const auto& leaf = chain.front();
    if (!crypto::matches_identity(leaf, name))
    {
        wire::reject("TLS certificate identity mismatch", wire::alert_description::bad_certificate);
    }
    if ((cfg.verify_peer && !cfg.verify_peer(chain))
        || (cfg.certificate_pin && !wire::equal(crypto::digest(crypto::hash::sha256, leaf), *cfg.certificate_pin))
        || (cfg.spki_pin && !wire::equal(crypto::public_key_digest(leaf), *cfg.spki_pin)))
    {
        wire::reject("TLS peer verification failed", wire::alert_description::bad_certificate);
    }
}

inline std::string server_name(crypto::bytes extension)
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
    if (name.empty() || name.size() > 253 || std::ranges::find(name, 0) != name.end())
    {
        wire::reject("invalid TLS server name");
    }
    return {name.begin(), name.end()};
}

inline void log_secret(const config& cfg, std::string_view label, crypto::bytes random, crypto::bytes secret)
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
            line.push_back(hex[b >> 4]);
            line.push_back(hex[b & 15]);
        }
    }
    try
    {
        cfg.key_log(line);
    }
    catch (...) // NOLINT(bugprone-empty-catch): diagnostic callbacks do not affect the handshake.
    {
    }
    crypto::erase({reinterpret_cast<std::uint8_t*>(line.data()), line.size()});
}
} // namespace pace::tls
#endif
