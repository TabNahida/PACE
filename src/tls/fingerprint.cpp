#include "tls/fingerprint.hpp"

#include "tls/certificate_compression.hpp"
#include "tls/handshake_fields.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <stdexcept>
#include <string>

namespace pace::tls
{
namespace
{
using crypto::named_group;
using wire::contains;

constexpr std::array<std::uint16_t, 3> tls13_suites{0x1301, 0x1302, 0x1303};
constexpr std::array<std::uint16_t, 6> tls12_suites{0xc02b, 0xc02f, 0xc02c, 0xc030, 0xcca9, 0xcca8};
constexpr std::array<std::uint16_t, 4> tls13_groups{0x11ec, 0x001d, 0x0017, 0x0018};
constexpr std::array<std::uint16_t, 3> tls12_groups{0x001d, 0x0017, 0x0018};
constexpr std::array<std::uint16_t, 7> tls13_signatures{0x0807, 0x0403, 0x0503, 0x0804, 0x0805, 0x0809, 0x080a};

[[noreturn]] void invalid(const char* reason)
{
    throw std::invalid_argument(reason);
}

const client_hello_extension* find(const client_hello_template& layout, extension_type type)
{
    auto it = std::ranges::find(layout.extensions, type, &client_hello_extension::type);
    return it == layout.extensions.end() ? nullptr : &*it;
}

bool any_of(const std::vector<std::uint16_t>& values, std::span<const std::uint16_t> wanted)
{
    return std::ranges::any_of(values, [&](std::uint16_t value) { return contains(wanted, value); });
}

void check_values(const client_hello_extension& entry, bool values, bool protocols, bool data)
{
    if ((!values && !entry.values.empty()) || (!protocols && !entry.protocols.empty()) || (!data && !entry.data.empty())
        || (entry.type != extension_type::record_size_limit && entry.record_size_limit != 0))
    {
        invalid("TLS fingerprint extension has fields its type does not use");
    }
}

void check_protocols(const std::vector<std::string>& protocols)
{
    std::size_t size = 0;
    for (const auto& protocol : protocols)
    {
        size += 1 + protocol.size();
        if (protocol.empty() || protocol.size() > 255 || size > 65535)
        {
            invalid("invalid TLS fingerprint protocol name");
        }
    }
}

// A client must decode every certificate compression algorithm it offers (RFC 8879 section 4).
void check_compression(const std::vector<std::uint16_t>& algorithms)
{
    for (auto algorithm : algorithms)
    {
        if (is_grease(algorithm))
        {
            invalid("TLS fingerprint certificate compression cannot use GREASE");
        }
        const auto* name = wire::certificate_codec_name(algorithm);
        if (!name)
        {
            invalid("TLS fingerprint offers a certificate compression algorithm PACE does not implement");
        }
        if (!wire::decodes_certificate(algorithm))
        {
            throw std::invalid_argument(
                std::string("TLS fingerprint offers ") + name
                + " certificate compression, which this PACE build cannot decode: add " + name
                + " to the certificate_compression build option"
            );
        }
    }
}

void check_entry(config& configuration, const client_hello_template& layout, const client_hello_extension& entry)
{
    switch (entry.type)
    {
        case extension_type::server_name:
        case extension_type::extended_master_secret:
        case extension_type::renegotiation_info:
        case extension_type::ec_point_formats:
        case extension_type::status_request:
        case extension_type::signed_certificate_timestamp:
        case extension_type::session_ticket:
        case extension_type::padding:
        case extension_type::early_data:
        case extension_type::pre_shared_key:
        case extension_type::encrypted_client_hello:
            check_values(entry, false, false, false);
            break;
        case extension_type::supported_groups:
        case extension_type::signature_algorithms:
        case extension_type::signature_algorithms_cert:
        case extension_type::delegated_credentials:
        case extension_type::supported_versions:
        case extension_type::psk_key_exchange_modes:
        case extension_type::compress_certificate:
            check_values(entry, true, false, false);
            if (entry.values.empty() || entry.values.size() > 255)
            {
                invalid("TLS fingerprint list must hold 1 to 255 values");
            }
            if (entry.type == extension_type::compress_certificate)
            {
                check_compression(entry.values);
            }
            if (entry.type == extension_type::psk_key_exchange_modes)
            {
                if (std::ranges::any_of(entry.values, [](auto value) { return !is_grease(value) && value > 255; }))
                {
                    invalid("invalid TLS fingerprint PSK mode");
                }
                // RFC 8446 section 4.2.9: psk_ke alone gives up forward secrecy, and PACE resumes only with
                // psk_dhe_ke.
                if (contains(entry.values, 0) && !contains(entry.values, 1))
                {
                    invalid("TLS fingerprint offers psk_ke without psk_dhe_ke");
                }
            }
            break;
        case extension_type::key_share:
            check_values(entry, true, false, false);
            break;
        case extension_type::alpn:
            check_values(entry, false, true, false);
            check_protocols(entry.protocols);
            // config.alpn replaces the template's protocols, which only document what the browser sends.
            if (!entry.protocols.empty() && configuration.alpn.empty())
            {
                invalid(
                    "TLS fingerprint lists ALPN protocols: set config.alpn to the protocols the application "
                    "speaks, such as the browser's h2 and http/1.1"
                );
            }
            break;
        case extension_type::application_settings_old:
        case extension_type::application_settings:
            check_values(entry, false, true, true);
            check_protocols(entry.protocols);
            if (entry.protocols.empty())
            {
                invalid("TLS fingerprint ALPS lists no protocol");
            }
            if (find(
                    layout,
                    entry.type == extension_type::application_settings ? extension_type::application_settings_old
                                                                       : extension_type::application_settings
                ))
            {
                invalid("TLS fingerprint lists both ALPS code points");
            }
            break;
        case extension_type::record_size_limit:
        {
            check_values(entry, false, false, false);
            const auto limit = entry.record_size_limit;
            if (limit && (limit < 64 || limit > 16385))
            {
                invalid("invalid TLS fingerprint record_size_limit");
            }
            if (limit)
            {
                if (!configuration.record_size_limit)
                {
                    configuration.record_size_limit = limit;
                }
                else if (configuration.record_size_limit != limit)
                {
                    invalid("TLS fingerprint record_size_limit differs from config.record_size_limit");
                }
            }
            else if (!configuration.record_size_limit)
            {
                invalid("TLS fingerprint record_size_limit slot needs config.record_size_limit");
            }
            break;
        }
        default:
        {
            const auto type = static_cast<std::uint16_t>(entry.type);
            if (type == 44 || type == 57 || type == 0xfd00)
            {
                invalid("TLS fingerprint cannot list cookie, QUIC or ECH outer extensions");
            }
            check_values(entry, false, false, true);
            if (entry.data.size() > 65535)
            {
                invalid("TLS fingerprint extension is too large");
            }
        }
    }
}
} // namespace

grease_values grease_values::generate()
{
    std::array<std::uint8_t, 7> seed{};
    crypto::random_bytes(std::as_writable_bytes(std::span(seed)));
    auto value = [&](std::size_t i) { return static_cast<std::uint16_t>(((seed[i] & 0xf0) | 0x0a) * 0x0101); };
    grease_values result;
    result.cipher = value(0);
    result.group = value(1);
    result.extension1 = value(2);
    result.extension2 = value(3);
    if (result.extension1 == result.extension2)
    {
        result.extension2 ^= 0x1010;
    }
    result.version = value(4);
    result.signature = value(5);
    result.psk_mode = static_cast<std::uint8_t>(0x0b + 0x1f * (seed[6] & 7));
    return result;
}

std::vector<crypto::named_group> fingerprint_groups(const client_hello_template& layout)
{
    std::vector<named_group> result;
    if (const auto* groups = find(layout, extension_type::supported_groups))
    {
        for (auto value : groups->values)
        {
            if (contains(tls13_groups, value) && !contains(result, static_cast<named_group>(value)))
            {
                result.push_back(static_cast<named_group>(value));
            }
        }
    }
    return result;
}

void prepare_fingerprint(config& configuration, bool tls12)
{
    if (configuration.quic_parameters && (configuration.fingerprint || configuration.finalize_client_hello))
    {
        invalid("TLS fingerprint templates and finalize_client_hello apply to TLS over TCP, not QUIC");
    }
    if (configuration.finalize_client_hello && configuration.version == protocol_version::tls12)
    {
        invalid("finalize_client_hello requires a configuration that allows TLS 1.3");
    }
    if (!configuration.fingerprint)
    {
        return;
    }
    const auto& layout = *configuration.fingerprint;
    if (configuration.version == protocol_version::tls12)
    {
        invalid("TLS fingerprint templates require TLS 1.3");
    }
    const auto& ciphers = layout.cipher_suites;
    if (ciphers.empty() || ciphers.size() > 32767 || !any_of(ciphers, tls13_suites))
    {
        invalid("TLS fingerprint cipher suites must include a PACE TLS 1.3 suite");
    }
    if (configuration.tls13_cipher)
    {
        constexpr std::array<std::uint16_t, 3> ids{0x1301, 0x1302, 0x1303};
        if (!contains(ciphers, ids.at(static_cast<std::size_t>(*configuration.tls13_cipher))))
        {
            invalid("TLS fingerprint does not offer config.tls13_cipher");
        }
    }
    std::bitset<65536> seen;
    unsigned grease_extensions = 0;
    for (const auto& entry : layout.extensions)
    {
        const auto type = static_cast<std::uint16_t>(entry.type);
        if (is_grease(type))
        {
            check_values(entry, false, false, true);
            if (++grease_extensions > 2 || entry.data.size() > 65535)
            {
                invalid("TLS fingerprint allows at most two GREASE extensions");
            }
            continue;
        }
        if (seen.test(type))
        {
            invalid("duplicate TLS fingerprint extension");
        }
        seen.set(type);
        check_entry(configuration, layout, entry);
    }
    const auto* psk = find(layout, extension_type::pre_shared_key);
    if (psk && psk != &layout.extensions.back())
    {
        invalid("TLS fingerprint must list pre_shared_key last");
    }
    const auto* groups = find(layout, extension_type::supported_groups);
    const auto* signatures = find(layout, extension_type::signature_algorithms);
    const auto* versions = find(layout, extension_type::supported_versions);
    const auto* shares = find(layout, extension_type::key_share);
    if (!groups || !signatures || !versions || !shares)
    {
        invalid("TLS fingerprint needs supported_groups, signature_algorithms, supported_versions and key_share");
    }
    if (!contains(versions->values, 0x0304) || (tls12 && !contains(versions->values, 0x0303)))
    {
        invalid("TLS fingerprint supported_versions omits a version config allows");
    }
    if (!any_of(signatures->values, tls13_signatures))
    {
        invalid("TLS fingerprint offers no signature_scheme scheme PACE verifies");
    }
    const auto offered = fingerprint_groups(layout);
    if (offered.empty())
    {
        invalid("TLS fingerprint offers no group PACE supports");
    }
    for (auto g : offered)
    {
        if ((g == named_group::x25519_mlkem768 && !configuration.hybrid)
            || (configuration.key_exchange_group && g != *configuration.key_exchange_group))
        {
            invalid("TLS fingerprint offers a group the configuration disables");
        }
    }
    for (auto value : shares->values)
    {
        if (!contains(groups->values, value) || (!is_grease(value) && !contains(tls13_groups, value))
            || std::ranges::count(shares->values, value) != 1)
        {
            invalid("TLS fingerprint key shares must be distinct supported groups PACE implements");
        }
    }
    if (layout.share_hybrid_x25519 && (!contains(shares->values, 0x11ec) || !contains(shares->values, 0x001d)))
    {
        invalid("TLS fingerprint shares the hybrid X25519 key without both key shares");
    }
    if (find(layout, extension_type::encrypted_client_hello))
    {
        if (layout.grease_ech_aeads.empty() || layout.grease_ech_payload_lengths.empty()
            || std::ranges::any_of(layout.grease_ech_payload_lengths, [](auto size) { return size > 65000; }))
        {
            invalid("invalid TLS fingerprint GREASE ECH parameters");
        }
    }
    else if (!configuration.ech_configs.empty())
    {
        invalid("TLS fingerprint has no encrypted_client_hello slot for config.ech_configs");
    }
    if (!configuration.alpn.empty() && !find(layout, extension_type::alpn))
    {
        invalid("TLS fingerprint has no ALPN slot for config.alpn");
    }
    if (configuration.record_size_limit && !find(layout, extension_type::record_size_limit))
    {
        invalid("TLS fingerprint has no record_size_limit slot for config.record_size_limit");
    }
    if (configuration.request_ocsp && !find(layout, extension_type::status_request))
    {
        invalid("TLS fingerprint has no status_request slot for config.request_ocsp");
    }
    if (tls12
        && (!find(layout, extension_type::extended_master_secret)
            || (!find(layout, extension_type::renegotiation_info) && !contains(ciphers, 0x00ff))
            || !any_of(ciphers, tls12_suites) || !any_of(groups->values, tls12_groups)))
    {
        invalid("TLS fingerprint cannot negotiate the TLS 1.2 that config allows");
    }
}

client_hello_builder::client_hello_builder(client_hello_draft& draft) noexcept
    : draft_(&draft)
{
}

std::span<const std::byte, 32> client_hello_builder::random() const noexcept
{
    return draft_->random;
}

std::span<const std::byte> client_hello_builder::session_id() const noexcept
{
    return *draft_->session_id;
}

void client_hello_draft::writable() const
{
    if (retry)
    {
        throw std::logic_error("the ClientHello after HelloRetryRequest keeps the first random and session ID");
    }
}

std::span<std::byte, 32> client_hello_builder::mutable_random()
{
    draft_->writable();
    return draft_->random;
}

std::span<std::byte> client_hello_builder::mutable_session_id()
{
    draft_->writable();
    return *draft_->session_id;
}

void client_hello_builder::resize_session_id(std::size_t size)
{
    draft_->writable();
    if (size > 32)
    {
        throw std::length_error("TLS session ID exceeds 32 bytes");
    }
    draft_->session_id->resize(size);
}

bool client_hello_builder::hello_retry() const noexcept
{
    return draft_->retry;
}

std::vector<crypto::named_group> client_hello_builder::key_share_groups() const
{
    std::vector<crypto::named_group> result;
    result.reserve(draft_->shares.size());
    for (const auto& [named_group, share] : draft_->shares)
    {
        result.push_back(named_group);
    }
    return result;
}

std::vector<std::byte> client_hello_builder::key_share(crypto::named_group named_group) const
{
    for (const auto& [candidate, share] : draft_->shares)
    {
        if (candidate == named_group)
        {
            return share;
        }
    }
    throw std::invalid_argument("no key share for this TLS group");
}

crypto::secret_buffer client_hello_builder::ephemeral_private_key(crypto::named_group named_group) const
{
    (void)key_share(named_group);
    return draft_->private_key(named_group);
}

std::vector<std::byte> client_hello_builder::serialized_without_session_id() const
{
    return draft_->serialize();
}

namespace fingerprints
{
namespace
{
using type = extension_type;
using values = std::vector<std::uint16_t>;

client_hello_extension entry(type kind, values list = {}, std::vector<std::string> protocols = {})
{
    return {kind, std::move(list), std::move(protocols), {}, 0};
}

client_hello_extension grease_extension(bool trailing)
{
    return {type::grease, {}, {}, trailing ? std::vector<std::byte>{std::byte{0}} : std::vector<std::byte>{}, 0};
}

std::shared_ptr<const client_hello_template> share(client_hello_template layout)
{
    return std::make_shared<const client_hello_template>(std::move(layout));
}

values chromium_ciphers()
{
    return {
        grease,
        0x1301,
        0x1302,
        0x1303,
        0xc02b,
        0xc02f,
        0xc02c,
        0xc030,
        0xcca9,
        0xcca8,
        0xc013,
        0xc014,
        0x009c,
        0x009d,
        0x002f,
        0x0035
    };
}

values chromium_signatures()
{
    return {0x0403, 0x0804, 0x0401, 0x0503, 0x0805, 0x0501, 0x0806, 0x0601};
}

// Trust anchor IDs of the Chrome 155 trust_anchors extension: a u16 list of u8-prefixed IDs.
std::vector<std::byte> chrome_155_trust_anchors()
{
    std::vector<std::byte> ids;
    auto add = [&](std::initializer_list<std::uint8_t> prefix, std::initializer_list<std::uint8_t> suffixes)
    {
        for (auto last : suffixes)
        {
            ids.push_back(static_cast<std::byte>(prefix.size() + 1));
            for (auto octet : prefix)
            {
                ids.push_back(static_cast<std::byte>(octet));
            }
            ids.push_back(static_cast<std::byte>(last));
        }
    };
    add({0x82, 0xdf, 0x13, 0x02}, {0x01, 0x06, 0x0d, 0x0e, 0x0f, 0x12, 0x13, 0x14});
    add({0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01}, {0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x12, 0x13});
    add({0xd6, 0x79, 0x09}, {0x01, 0x04, 0x05, 0x06, 0x07, 0x08, 0x0a, 0x0b, 0x0c, 0x0d, 0x0f});
    std::vector<std::byte> body;
    wire::vector(body, 2, ids);
    return body;
}

client_hello_template chrome(values signatures, type alps, bool trust_anchors)
{
    client_hello_template layout;
    layout.cipher_suites = chromium_ciphers();
    layout.shuffle_extensions = true;
    layout.extensions = {
        grease_extension(false),
        entry(type::server_name),
        entry(type::extended_master_secret),
        entry(type::renegotiation_info),
        entry(type::supported_groups, {grease, 0x11ec, 0x001d, 0x0017, 0x0018}),
        entry(type::ec_point_formats),
        entry(type::session_ticket),
        entry(type::alpn, {}, {"h2", "http/1.1"}),
        entry(type::status_request),
        entry(type::signature_algorithms, std::move(signatures)),
        entry(type::signed_certificate_timestamp),
        entry(type::key_share, {grease, 0x11ec, 0x001d}),
        entry(type::psk_key_exchange_modes, {1}),
        entry(type::supported_versions, {grease, 0x0304, 0x0303}),
        entry(type::compress_certificate, {2}),
        entry(alps, {}, {"h2"}),
    };
    if (trust_anchors)
    {
        layout.extensions.push_back({type::trust_anchors, {}, {}, chrome_155_trust_anchors(), 0});
    }
    layout.extensions.push_back(entry(type::encrypted_client_hello));
    layout.extensions.push_back(grease_extension(true));
    return layout;
}

values with_grease(values list)
{
    list.insert(list.begin(), grease);
    return list;
}
} // namespace

std::shared_ptr<const client_hello_template> chrome_131()
{
    static const auto layout = share(chrome(chromium_signatures(), type::application_settings_old, false));
    return layout;
}

std::shared_ptr<const client_hello_template> chrome_133()
{
    static const auto layout = share(chrome(chromium_signatures(), type::application_settings, false));
    return layout;
}

std::shared_ptr<const client_hello_template> chrome_155()
{
    static const auto layout = []
    {
        auto signatures = chromium_signatures();
        signatures.insert(signatures.begin(), {grease, 0x0904, 0x0905, 0x0906});
        return share(chrome(std::move(signatures), type::application_settings, true));
    }();
    return layout;
}

std::shared_ptr<const client_hello_template> edge_106()
{
    static const auto layout = []
    {
        client_hello_template result;
        result.cipher_suites = chromium_ciphers();
        result.extensions = {
            grease_extension(false),
            entry(type::server_name),
            entry(type::extended_master_secret),
            entry(type::renegotiation_info),
            entry(type::supported_groups, {grease, 0x001d, 0x0017, 0x0018}),
            entry(type::ec_point_formats),
            entry(type::session_ticket),
            entry(type::alpn, {}, {"h2", "http/1.1"}),
            entry(type::status_request),
            entry(type::signature_algorithms, chromium_signatures()),
            entry(type::signed_certificate_timestamp),
            entry(type::key_share, {grease, 0x001d}),
            entry(type::psk_key_exchange_modes, {1}),
            entry(type::supported_versions, {grease, 0x0304, 0x0303}),
            entry(type::compress_certificate, {2}),
            entry(type::application_settings_old, {}, {"h2"}),
            grease_extension(true),
            entry(type::padding),
        };
        return share(std::move(result));
    }();
    return layout;
}

std::shared_ptr<const client_hello_template> firefox_148()
{
    static const auto layout = []
    {
        client_hello_template result;
        result.cipher_suites = {
            0x1301,
            0x1303,
            0x1302,
            0xc02b,
            0xc02f,
            0xcca9,
            0xcca8,
            0xc02c,
            0xc030,
            0xc00a,
            0xc009,
            0xc013,
            0xc014,
            0x009c,
            0x009d,
            0x002f,
            0x0035
        };
        result.share_hybrid_x25519 = true;
        result.grease_ech_aeads = {1, 3};
        result.grease_ech_payload_lengths = {223};
        result.extensions = {
            entry(type::server_name),
            entry(type::extended_master_secret),
            entry(type::renegotiation_info),
            entry(type::supported_groups, {0x11ec, 0x001d, 0x0017, 0x0018, 0x0019, 0x0100, 0x0101}),
            entry(type::ec_point_formats),
            entry(type::alpn, {}, {"h2", "http/1.1"}),
            entry(type::status_request),
            entry(type::delegated_credentials, {0x0403, 0x0503, 0x0603, 0x0203}),
            entry(type::signed_certificate_timestamp),
            entry(type::key_share, {0x11ec, 0x001d, 0x0017}),
            entry(type::supported_versions, {0x0304, 0x0303}),
            entry(
                type::signature_algorithms,
                {0x0403, 0x0503, 0x0603, 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601, 0x0203, 0x0201}
            ),
            {type::record_size_limit, {}, {}, {}, 0x4001},
            entry(type::compress_certificate, {1, 2, 3}),
            entry(type::encrypted_client_hello),
        };
        return share(std::move(result));
    }();
    return layout;
}

std::shared_ptr<const client_hello_template> safari_26_3()
{
    static const auto layout = []
    {
        client_hello_template result;
        result.cipher_suites = {grease, 0x1302, 0x1303, 0x1301, 0xc02c, 0xc02b, 0xcca9, 0xc030, 0xc02f, 0xcca8, 0xc00a,
                                0xc009, 0xc014, 0xc013, 0x009d, 0x009c, 0x0035, 0x002f, 0xc008, 0xc012, 0x000a};
        result.extensions = {
            grease_extension(false),
            entry(type::server_name),
            entry(type::extended_master_secret),
            entry(type::renegotiation_info),
            entry(type::supported_groups, {grease, 0x11ec, 0x001d, 0x0017, 0x0018, 0x0019}),
            entry(type::ec_point_formats),
            entry(type::alpn, {}, {"h2", "http/1.1"}),
            entry(type::status_request),
            entry(
                type::signature_algorithms,
                {0x0403, 0x0804, 0x0401, 0x0503, 0x0805, 0x0805, 0x0501, 0x0806, 0x0601, 0x0201}
            ),
            entry(type::signed_certificate_timestamp),
            entry(type::key_share, {grease, 0x11ec, 0x001d}),
            entry(type::psk_key_exchange_modes, {1}),
            entry(type::supported_versions, {grease, 0x0304, 0x0303}),
            entry(type::compress_certificate, {1}),
            grease_extension(true),
        };
        return share(std::move(result));
    }();
    return layout;
}

std::shared_ptr<const client_hello_template> safari_16_0()
{
    static const auto layout = []
    {
        client_hello_template result;
        result.cipher_suites = {grease, 0x1301, 0x1302, 0x1303, 0xc02c, 0xc02b, 0xcca9, 0xc030, 0xc02f, 0xcca8, 0xc00a,
                                0xc009, 0xc014, 0xc013, 0x009d, 0x009c, 0x0035, 0x002f, 0xc008, 0xc012, 0x000a};
        result.extensions = {
            grease_extension(false),
            entry(type::server_name),
            entry(type::extended_master_secret),
            entry(type::renegotiation_info),
            entry(type::supported_groups, with_grease({0x001d, 0x0017, 0x0018, 0x0019})),
            entry(type::ec_point_formats),
            entry(type::alpn, {}, {"h2", "http/1.1"}),
            entry(type::status_request),
            entry(
                type::signature_algorithms,
                {0x0403, 0x0804, 0x0401, 0x0503, 0x0203, 0x0805, 0x0805, 0x0501, 0x0806, 0x0601, 0x0201}
            ),
            entry(type::signed_certificate_timestamp),
            entry(type::key_share, {grease, 0x001d}),
            entry(type::psk_key_exchange_modes, {1}),
            entry(type::supported_versions, {grease, 0x0304, 0x0303, 0x0302, 0x0301}),
            entry(type::compress_certificate, {1}),
            grease_extension(true),
            entry(type::padding),
        };
        return share(std::move(result));
    }();
    return layout;
}

std::shared_ptr<const client_hello_template> ios_14()
{
    static const auto layout = []
    {
        client_hello_template result;
        result.cipher_suites = {grease, 0x1301, 0x1302, 0x1303, 0xc02c, 0xc02b, 0xcca9, 0xc030, 0xc02f,
                                0xcca8, 0xc024, 0xc023, 0xc00a, 0xc009, 0xc028, 0xc027, 0xc014, 0xc013,
                                0x009d, 0x009c, 0x003d, 0x003c, 0x0035, 0x002f, 0xc008, 0xc012, 0x000a};
        result.extensions = {
            grease_extension(false),
            entry(type::server_name),
            entry(type::extended_master_secret),
            entry(type::renegotiation_info),
            entry(type::supported_groups, with_grease({0x001d, 0x0017, 0x0018, 0x0019})),
            entry(type::ec_point_formats),
            entry(type::alpn, {}, {"h2", "http/1.1"}),
            entry(type::status_request),
            entry(
                type::signature_algorithms,
                {0x0403, 0x0804, 0x0401, 0x0503, 0x0203, 0x0805, 0x0805, 0x0501, 0x0806, 0x0601, 0x0201}
            ),
            entry(type::signed_certificate_timestamp),
            entry(type::key_share, {grease, 0x001d}),
            entry(type::psk_key_exchange_modes, {1}),
            entry(type::supported_versions, {grease, 0x0304, 0x0303, 0x0302, 0x0301}),
            grease_extension(true),
            entry(type::padding),
        };
        return share(std::move(result));
    }();
    return layout;
}

std::shared_ptr<const client_hello_template> chrome()
{
    return chrome_155();
}

std::shared_ptr<const client_hello_template> edge()
{
    return chrome_155();
}

std::shared_ptr<const client_hello_template> firefox()
{
    return firefox_148();
}

std::shared_ptr<const client_hello_template> safari()
{
    return safari_26_3();
}
} // namespace fingerprints
} // namespace pace::tls
