#include <pace/tls/client_hello.hpp>
#include "tls/configuration.hpp"
#include "tls/handshake_fields.hpp"

#include <algorithm>
#include <memory>

#include <openssl/err.h>
#include <openssl/x509.h>

namespace pace::tls
{
std::string_view cipher_suite_name(std::uint16_t suite) noexcept
{
    switch (suite)
    {
        case 0x1301:
            return "TLS_AES_128_GCM_SHA256";
        case 0x1302:
            return "TLS_AES_256_GCM_SHA384";
        case 0x1303:
            return "TLS_CHACHA20_POLY1305_SHA256";
        case 0xc02b:
            return "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256";
        case 0xc02c:
            return "TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384";
        case 0xc02f:
            return "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256";
        case 0xc030:
            return "TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384";
        case 0xcca8:
            return "TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256";
        case 0xcca9:
            return "TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256";
        default:
            return {};
    }
}

namespace
{
std::string dns_name(std::string_view value)
{
    if (value.ends_with('.'))
    {
        value.remove_suffix(1);
    }
    if (value.empty() || value.size() > 253)
    {
        throw std::invalid_argument("TLS SNI requires an ASCII DNS name");
    }
    std::string result(value);
    std::size_t label = 0;
    char previous = '\0';
    for (auto& c : result)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c + ('a' - 'A'));
        }
        if (c == '.')
        {
            if (label == 0 || label > 63 || previous == '-')
            {
                throw std::invalid_argument("invalid TLS SNI DNS label");
            }
            label = 0;
        }
        else
        {
            if (((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-') || (label == 0 && c == '-'))
            {
                throw std::invalid_argument("invalid TLS SNI DNS name");
            }
            ++label;
        }
        previous = c;
    }
    if (label == 0 || label > 63 || result.back() == '-' || wire::ip_address(result))
    {
        throw std::invalid_argument("TLS SNI requires a DNS name, not an IP address");
    }
    return result;
}

// d2i_X509_NAME can accept BER and cache the original bytes. Rebuild the RDNs before comparing
// with DER so a non-minimal length or an unsorted SET cannot pass through that cache.
bool valid_distinguished_name(std::span<const std::byte> encoded)
{
    using name_ptr = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>;
    const auto* data = reinterpret_cast<const unsigned char*>(encoded.data());
    const auto* cursor = data;
    name_ptr parsed(d2i_X509_NAME(nullptr, &cursor, static_cast<long>(encoded.size())), X509_NAME_free);
    if (!parsed || cursor != data + encoded.size())
    {
        return false;
    }
    name_ptr canonical(X509_NAME_new(), X509_NAME_free);
    if (!canonical)
    {
        throw std::bad_alloc();
    }
    int previous = -1;
    const auto count = X509_NAME_entry_count(parsed.get());
    for (int i = 0; i < count; ++i)
    {
        const auto* entry = X509_NAME_get_entry(parsed.get(), i);
        const auto rdn = X509_NAME_ENTRY_set(entry);
        if (X509_NAME_add_entry(canonical.get(), entry, -1, previous == rdn ? -1 : 0) != 1)
        {
            return false;
        }
        previous = rdn;
    }
    const unsigned char* der = nullptr;
    std::size_t length = 0;
    return X509_NAME_get0_der(canonical.get(), &der, &length) == 1 && length == encoded.size()
           && std::equal(data, data + length, der);
}

void validate_client_authorities(const config& configuration)
{
    if (configuration.client_authorities.empty())
    {
        return;
    }
    std::size_t remaining = configuration.version == protocol_version::tls12 ? 65535 : tls13_authorities_limit();
    for (const auto& name : configuration.client_authorities)
    {
        if (remaining < 2 || name.size() > remaining - 2)
        {
            throw std::invalid_argument("TLS certificate authority list too long");
        }
        remaining -= 2 + name.size();
    }
    for (const auto& name : configuration.client_authorities)
    {
        if (name.empty() || !valid_distinguished_name(name))
        {
            ERR_clear_error();
            throw std::invalid_argument("TLS certificate authority must be a DER distinguished name");
        }
    }
}

// The store load_verify_file and load_verify_pem extend. Without a configured store that is an empty one, never the
// system roots: a caller who names its CAs, such as a server naming the issuers of its clients, trusts only those.
std::shared_ptr<const crypto::trust_store> base_roots(const config& configuration)
{
    return configuration.trust ? configuration.trust
                               : std::make_shared<const crypto::trust_store>(crypto::trust_roots::none);
}
} // namespace

void add_server_name(config& configuration, std::string_view name, const config& selected)
{
    const bool wildcard = name.starts_with("*.");
    std::string key = dns_name(wildcard ? name.substr(2) : name);
    if (wildcard)
    {
        key.insert(0, "*.");
    }
    if (&configuration == &selected || !selected.server_names.empty())
    {
        throw std::invalid_argument("TLS virtual hosts must not contain SNI mappings");
    }
    if (!configuration.server_names.try_emplace(std::move(key), std::make_shared<const config>(selected)).second)
    {
        throw std::invalid_argument("duplicate TLS server name");
    }
}

void validate_client_authentication(const config& configuration)
{
    if ((configuration.client_auth != client_authentication::none || configuration.post_handshake_auth)
        && !configuration.trust && !configuration.certificate_pin && !configuration.spki_pin
        && !configuration.verify_peer && !configuration.insecure_skip_verify)
    {
        throw std::invalid_argument(
            "TLS client authentication requires a trust store, a pin, verify_peer or insecure_skip_verify"
        );
    }
    if ((configuration.client_auth != client_authentication::none || configuration.post_handshake_auth)
        && !configuration.verify_validity_period && !configuration.certificate_pin && !configuration.spki_pin
        && !configuration.verify_peer && !configuration.insecure_skip_verify)
    {
        // CA chain verification always checks validity: only a pin or callback can accept an expired certificate.
        throw std::invalid_argument("verify_validity_period = false requires a pin or verify_peer");
    }
}

std::vector<std::byte> encode_client_authorities(const config& configuration)
{
    std::vector<std::byte> names;
    for (const auto& name : configuration.client_authorities)
    {
        wire::vector(names, 2, name);
    }
    return names;
}

void validate_server(const config& configuration)
{
    validate_client_authentication(configuration);
    validate_client_authorities(configuration);
    for (const auto& [key, host] : configuration.server_names)
    {
        // add_server_name stores lower-case DNS names, wildcards as "*." plus a name, without a trailing dot.
        const std::string_view name = key.starts_with("*.") ? std::string_view(key).substr(2) : std::string_view(key);
        const bool normalized =
            !name.empty() && !name.ends_with('.') && !name.starts_with('.')
            && std::ranges::all_of(
                name,
                [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.'; }
            );
        if (!normalized || !host || host.get() == &configuration || !host->server_names.empty())
        {
            throw std::invalid_argument("TLS server_names must be filled with tls::add_server_name");
        }
        validate_client_authentication(*host);
        validate_client_authorities(*host);
    }
}

const config* select_server_name(const config& configuration, std::string_view name)
{
    if (!name.empty() && !configuration.server_names.empty())
    {
        std::string normalized;
        try
        {
            normalized = dns_name(name);
        }
        catch (const std::invalid_argument&)
        {
            wire::reject("invalid TLS SNI name", wire::alert_description::unrecognized_name);
        }
        const auto& hosts = configuration.server_names;
        auto selected = hosts.find(normalized);
        for (auto dot = normalized.find('.'); selected == hosts.end() && dot != std::string::npos;
             dot = normalized.find('.', dot + 1))
        {
            selected = hosts.find("*" + normalized.substr(dot));
        }
        if (selected != hosts.end())
        {
            return selected->second.get();
        }
    }
    if ((name.empty() ? configuration.missing_sni : configuration.unknown_sni) == sni_policy::reject)
    {
        wire::reject("unrecognized TLS SNI name", wire::alert_description::unrecognized_name);
    }
    return nullptr;
}

const config* select_hello_host(const config& configuration, std::span<const std::byte> message)
{
    if (configuration.server_names.empty() && configuration.missing_sni == sni_policy::use_default
        && configuration.unknown_sni == sni_policy::use_default)
    {
        return nullptr;
    }
    client_hello hello;
    try
    {
        hello = parse_client_hello(message);
    }
    catch (const std::system_error& error)
    {
        wire::reject(error.what());
    }
    return select_server_name(configuration, hello.server_name);
}

config server_host_settings(const config& listener, const config& host)
{
    auto selected = host;
    selected.decryption_keys = listener.decryption_keys;
    selected.ech_backend = listener.ech_backend;
    selected.record_size_limit = listener.record_size_limit;
    selected.missing_sni = selected.unknown_sni = sni_policy::use_default;
    return selected;
}

std::string_view client_sni(const config& configuration, const std::string& peer_name)
{
    if (configuration.server_name)
    {
        if (!configuration.server_name->empty())
        {
            (void)dns_name(*configuration.server_name);
        }
        return *configuration.server_name;
    }
    return !peer_name.empty() && wire::ip_address(peer_name) ? std::string_view{} : peer_name;
}

bool peer_name_required(const config& configuration) noexcept
{
    return !configuration.insecure_skip_verify
           && !(
               configuration.allow_empty_peer_name
               && (configuration.verify_peer || configuration.certificate_pin || configuration.spki_pin)
           );
}

void load_verify_file(config& configuration, const std::filesystem::path& path)
{
    if (path.empty())
    {
        throw std::invalid_argument("TLS PEM path must not be empty");
    }
    configuration.trust = base_roots(configuration)->with_roots_from_pem_file(path);
}

void load_verify_pem(config& configuration, std::string_view pem)
{
    configuration.trust = base_roots(configuration)->with_roots(crypto::certificates_from_pem(pem));
}

void use_certificate_chain(config& configuration, const std::filesystem::path& chain, const std::filesystem::path& key)
{
    configuration.identity = crypto::credentials::from_pem_files(chain, key);
}

client_hello_action client_hello_action::proceed() noexcept
{
    return {};
}

client_hello_action client_hello_action::select(const config& configuration)
{
    client_hello_action result;
    result.kind_ = kind::select;
    result.configuration_ = std::make_shared<const config>(configuration);
    return result;
}

client_hello_action client_hello_action::reject() noexcept
{
    client_hello_action result;
    result.kind_ = kind::reject;
    return result;
}

client_hello_action client_hello_action::handoff() noexcept
{
    client_hello_action result;
    result.kind_ = kind::handoff;
    return result;
}
} // namespace pace::tls
