#include <pace/tls/handshake.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "tls/certificate_compression.hpp"
#include "tls/configuration.hpp"
#include "tls/ech_client.hpp"
#include "tls/fingerprint.hpp"
#include "tls/handshake12.hpp"
#include "tls/record.hpp"
#include "tls/resumption.hpp"
#include "tls/server_hello_draft.hpp"

#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <utility>

#include <openssl/evp.h>

namespace pace::tls
{
namespace
{
using namespace crypto;
using crypto::detail::buffer;
using crypto::detail::buffer_of;
using crypto::detail::bytes;
using crypto::detail::octets;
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

constexpr auto retry_random = octets(
    0xcf,
    0x21,
    0xad,
    0x74,
    0xe5,
    0x9a,
    0x61,
    0x11,
    0xbe,
    0x1d,
    0x8c,
    0x02,
    0x1e,
    0x65,
    0xb8,
    0x91,
    0xc2,
    0xa2,
    0x11,
    0x16,
    0x7a,
    0xbb,
    0x8c,
    0x5e,
    0x07,
    0x9e,
    0x09,
    0xe2,
    0xc8,
    0xa8,
    0x33,
    0x9c
);
constexpr std::array default_suites{cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305};
constexpr std::array
    default_groups{named_group::x25519_mlkem768, named_group::x25519, named_group::p256, named_group::p384};

template <class Value, std::size_t size>
std::vector<Value> preference_list(
    const std::vector<Value>& configured,
    const std::array<Value, size>& supported,
    const char* error
)
{
    if (configured.empty())
    {
        return {supported.begin(), supported.end()};
    }
    std::vector<Value> result;
    for (auto value : configured)
    {
        if (!contains(supported, value) || contains(result, value))
        {
            throw std::invalid_argument(error);
        }
        result.push_back(value);
    }
    return result;
}

std::vector<named_group> tls13_groups(const config& configuration)
{
    return preference_list(configuration.groups, default_groups, "invalid TLS group list");
}

std::vector<cipher> tls13_ciphers(const config& configuration)
{
    return preference_list(configuration.tls13_ciphers, default_suites, "invalid TLS 1.3 cipher list");
}

constexpr const auto& signatures = detail::tls13_signatures;

// Extension types a PACE client interprets when a server answers them. A server's answer to any other
// extension the client sent, such as a template's trust_anchors, is ignored in EncryptedExtensions and
// CertificateEntry; an answer to an extension the client did not send is rejected.
constexpr std::array<std::uint16_t, 26> interpreted_extensions{0,  5,  10, 11, 13,     16,     18,     20,    21,
                                                               23, 27, 28, 34, 35,     41,     42,     43,    44,
                                                               45, 50, 51, 57, 0x4469, 0x44cd, 0xfe0d, 0xff01};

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

const buffer& certificate_request_algorithms()
{
    static const auto algorithms = []
    {
        buffer extensions;
        algorithm_extension(extensions, 13, signatures);
        certificate_signature_extension(extensions);
        return extensions;
    }();
    return algorithms;
}

buffer certificate_request_body(const config& configuration, bytes context)
{
    auto extensions = certificate_request_algorithms();
    if (!configuration.client_authorities.empty())
    {
        buffer names;
        vector(names, 2, encode_client_authorities(configuration));
        extension(extensions, 47, names);
    }
    buffer body;
    vector(body, 1, context);
    vector(body, 2, extensions);
    return body;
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

// Only a HelloRetryRequest needs a fingerprint of the fields that must survive the retry.
buffer retry_identity(bytes message, reader extension_fields)
{
    // Skip the handshake header, whose length can change on retry.
    auto stable = copy(message.subspan(4, message.size() - 4 - extension_fields.remaining()));
    extensions(
        extension_fields,
        [&](std::uint16_t type, bytes value)
        {
            if (type != 51 && type != 21 && type != 41 && type != 42 && type != 44)
            {
                // RFC 9849 section 7.1.1: the second outer hello encrypts a fresh ECH payload.
                // Only ECHClientHelloType must stay. The inner extension carries just that byte.
                extension(stable, type, type == 0xfe0d ? value.first(std::min<std::size_t>(value.size(), 1)) : value);
            }
        }
    );
    return digest(hash::sha256, stable);
}

// A ClientHello before framing. A padding entry (type 21) is a placeholder sized by render().
struct hello_plan
{
    buffer ciphers;
    std::vector<std::pair<std::uint16_t, buffer>> extensions;
    bool boring_padding = false; // BoringSSL's padding rule; otherwise RFC 7685 as PACE sends it.
};

void split_extensions(bytes block, std::vector<std::pair<std::uint16_t, buffer>>& out)
{
    reader entries(block);
    while (!entries.empty())
    {
        const auto type = static_cast<std::uint16_t>(entries.integer(2));
        out.emplace_back(type, copy(entries.vector(2)));
    }
}

buffer render(const hello_plan& plan, bytes random, bytes session_id)
{
    auto body = buffer_of(3, 3);
    append(body, random);
    vector(body, 1, session_id);
    vector(body, 2, plan.ciphers);
    append(body, buffer_of(1, 0));
    std::size_t size = 0;
    bool padded = false;
    for (const auto& [type, value] : plan.extensions)
    {
        padded |= type == 21;
        size += type == 21 ? 0 : 4 + value.size();
    }
    // Both rules count the four-byte handshake header and keep the message out of 256 to 511 bytes.
    const auto total = 4 + body.size() + 2 + size;
    std::optional<std::size_t> padding;
    if (plan.boring_padding && total > 0xff && total < 0x200)
    {
        const auto gap = 0x200 - total;
        padding = gap >= 5 ? gap - 4 : 1;
    }
    else if (!plan.boring_padding && total >= 256 && total < 512)
    {
        padding = total + 4 >= 512 ? 0 : 512 - total - 4;
    }
    buffer extensions;
    for (const auto& [type, value] : plan.extensions)
    {
        if (type != 21)
        {
            extension(extensions, type, value);
        }
        else if (padded && padding)
        {
            extension(extensions, 21, buffer(*padding));
        }
    }
    vector(body, 2, extensions);
    return framed(1, body);
}

const client_hello_extension* template_entry(const client_hello_template& layout, extension_type type)
{
    auto it = std::ranges::find(layout.extensions, type, &client_hello_extension::type);
    return it == layout.extensions.end() ? nullptr : &*it;
}

// Whether a ServerHello or HelloRetryRequest message carries supported_versions, which TLS 1.3 requires.
bool server_hello_has_versions(bytes message)
{
    reader probe(message.subspan(4));
    probe.take(2 + 32);
    probe.vector(1);
    probe.take(3);
    bool found = false;
    if (!probe.empty())
    {
        reader block(probe.vector(2));
        while (!block.empty())
        {
            const bool versions = block.integer(2) == 43;
            block.vector(2);
            found = found || versions;
        }
    }
    return found;
}

// A uniform index below `bound`.
std::size_t uniform(std::size_t bound)
{
    const auto limit = std::numeric_limits<std::uint32_t>::max() - std::numeric_limits<std::uint32_t>::max() % bound;
    for (;;)
    {
        std::uint32_t value{};
        random_bytes({reinterpret_cast<std::byte*>(&value), sizeof(value)});
        if (value < limit)
        {
            return value % bound;
        }
    }
}

// A server's pending post-handshake client authentication. It lives outside handshake13::implementation: Clang
// with libstdc++ decides whether a class nested in the one that declares std::optional of it is default
// constructible before its default member initializers are parsed, and then refuses optional::emplace().
struct post_handshake_exchange
{
    enum class step
    {
        certificate,
        certificate_verify,
        finished
    };

    buffer context;
    bool required = false;
    step next = step::certificate;
    crypto::certificate_chain chain;
    crypto::detail::parsed_certificate leaf{nullptr, X509_free};
};
} // namespace

std::size_t tls13_authorities_limit()
{
    // The two signature extensions, the certificate_authorities type and size, and its vector length
    // must all fit in the 16-bit CertificateRequest extensions vector.
    return 65535 - certificate_request_algorithms().size() - 6;
}

struct handshake13::implementation
{
    transport_parameters_callback negotiate_parameters;
    std::function<std::vector<std::byte>()> issued_ticket_parameters;
    config configuration;
    // The local quic_transport_parameters extension: present (even empty) for QUIC, absent for TLS over TCP.
    std::optional<buffer> quic_parameters;
    std::string peer_name;
    bool client_side;
    phase state;
    std::vector<named_group> groups;
    std::vector<cipher> suites;
    std::map<named_group, std::unique_ptr<key_exchange>> shares;
    std::optional<cipher> suite;
    std::optional<named_group> exchange_group;
    std::optional<signature_scheme> peer_signature;
    signature_scheme selected_signature = signature_scheme::ecdsa_p256_sha256; // Chosen during negotiation.
    std::string selected_alpn, received_sni, offered_sni;
    std::optional<buffer> remote_parameters;
    bool offer_tls12 = false;
    bool rejected_early_before_retry = false;
    std::optional<ech_client> ech;
    std::optional<ech_frontend> frontend;
    // Set when the session already ran the frontend over the first ClientHello: what it opened, if anything.
    bool opened_hello = false;
    std::optional<buffer> opened_inner;
    bool ech_inner = false, ech_rejected = false, saw_ech = false;
    buffer outer_hello, grease, retry_configs;
    buffer session_id;
    std::array<std::byte, 32> client_random{};
    std::uint16_t peer_limit = 0, grease_id = 0;
    // RFC 8701 values for one connection, kept for a second ClientHello: cipher suite, named_group, signature_scheme
    // scheme, version and PSK mode. Peers must ignore them; a server that selects one is rejected because the lists
    // used to validate its choices hold only real values.
    std::uint16_t grease_suite = 0, grease_group = 0, grease_signature = 0, grease_version = 0;
    std::uint8_t grease_psk_mode = 0;
    // Fingerprint state fixed by the first ClientHello and reused after HelloRetryRequest.
    grease_values template_grease;
    std::vector<std::size_t> extension_order;
    std::vector<cipher> template_suites;
    // What the client offered: TLS 1.3 cipher suites, CertificateVerify schemes, groups, certificate compression
    // algorithms, delegated credential schemes and certificate extensions.
    std::vector<std::uint16_t> offered_suites, offered_signatures, offered_groups, offered_codecs, offered_delegation;
    bool offered_status = false, offered_timestamps = false;
    // Extension types the client sent that PACE does not interpret, without GREASE.
    std::vector<std::uint16_t> uninterpreted_extensions;
    // Whether the ClientHello carried encrypted_client_hello, real or GREASE. A template may leave it out, and then
    // the server must not answer it (RFC 8446 section 4.2).
    bool offered_ech = false;
    std::optional<delegated_credential> peer_delegation;
    // The ALPS code point, protocols and client settings offered, and whether the server negotiated ALPS.
    std::uint16_t alps_type = 0;
    std::vector<std::string> alps_protocols;
    buffer alps_settings;
    bool alps_negotiated = false;
    // The X25519 share is the X25519 component of the hybrid share.
    bool x25519_from_hybrid = false, tls12_ticket_offered = false;
    std::vector<std::pair<named_group, buffer>> offered_shares;
    bool cookie_echoed = false;
    std::optional<certificate_request_fields> client_request;
    // What a server's finalize_server_hello chose: the record layout of its first flight and the sizes of the empty
    // padded application_data records after its Finished and after the client's. Taken by session.
    std::vector<flight_record> flight_layout;
    std::vector<std::size_t> padding_after_finished, padding_after_client_finished;

    // Post-handshake client authentication over TCP (RFC 8446 section 4.6.2). `post_handshake_offered` records the
    // client's post_handshake_auth extension, sent or received. When both sides enable it, `post_handshake_base`
    // keeps the transcript hash through the client Finished, the base of every later exchange.
    bool post_handshake_offered = false;
    std::optional<post_handshake_exchange> post_handshake;
    std::uint64_t post_handshake_requests = 0;
    bool retried = false;
    std::optional<named_group> retry_group;
    buffer cookie, first_hello_identity;
    // SHA-256 of each PSK identity in the first ClientHello. The second may only drop some (RFC 8446 section 4.1.2).
    std::vector<buffer> first_psks;
    // Whether the first ClientHello's first PSK is this server's ticket for a cipher suite with the retry's hash,
    // which the second ClientHello must keep (RFC 8446 section 4.1.2 lets it drop only incompatible PSKs).
    bool first_psk_required = false;

    bool retained_psks(const psk_offer& offer) const
    {
        auto next = first_psks.begin();
        for (const auto& entry : offer.entries)
        {
            next = std::find(next, first_psks.end(), digest(hash::sha256, entry.identity));
            if (next == first_psks.end())
            {
                return false;
            }
            ++next;
        }
        return true;
    }

    buffer transcript;
    using digest_context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    digest_context running_hash{nullptr, EVP_MD_CTX_free};
    digest_context post_handshake_base{nullptr, EVP_MD_CTX_free};
    std::size_t hashed_bytes = 0;
    crypto::certificate_chain peer_chain;
    resumable_authentication authentication;
    crypto::detail::parsed_certificate peer_leaf{nullptr, X509_free};
    bool resumed = false, offered_psk = false, ticket_requested = false, early_offered = false, early_accepted = false;
    unsigned tickets_delivered = 0;
    std::uint32_t early_limit = 0;
    // On a server, the ticket_time() of the full handshake that the resumed ticket's chain started with.
    std::uint64_t ticket_authenticated = 0;
    buffer scope, peer_ocsp;
    secret_buffer psk_early, res_master, early_traffic, master, client_hs, server_hs, client_app, server_app;

    implementation(config value, bool client, std::string name, std::optional<buffer> quic = std::nullopt)
        : configuration(std::move(value))
        , quic_parameters(std::move(quic))
        , peer_name(std::move(name))
        , client_side(client)
        , state(client ? phase::fresh_client : phase::client_hello)
    {
        validate_record_limit(configuration.record_size_limit);
        if (!client)
        {
            validate_server(configuration);
        }
        if (quic_parameters && configuration.record_size_limit)
        {
            throw std::invalid_argument("QUIC has no TLS records");
        }
        if (configuration.version == protocol_version::tls12
            && (client || quic_parameters || configuration.server_names.empty()
                || (!configuration.ech_backend && configuration.decryption_keys.empty())))
        {
            throw std::invalid_argument("TLS 1.3 engine requires TLS 1.3 configuration");
        }
        if (client
            && ((peer_name.empty() && peer_name_required(configuration)) || peer_name.size() > 253
                || peer_name.starts_with('.') || peer_name.find('\0') != std::string::npos))
        {
            throw std::invalid_argument("TLS client requires a peer identity");
        }
        if (quic_parameters && (configuration.fingerprint || configuration.finalize_client_hello))
        {
            throw std::invalid_argument(
                "TLS ClientHello templates and finalize_client_hello apply to TLS over TCP, not QUIC"
            );
        }
        if (quic_parameters && !client
            && (configuration.finalize_server_hello
                || std::ranges::any_of(
                    configuration.server_names,
                    [](const auto& host) { return host.second && host.second->finalize_server_hello; }
                )))
        {
            throw std::invalid_argument("finalize_server_hello applies to TLS over TCP, not QUIC");
        }
        if (client)
        {
            prepare_fingerprint(configuration, false);
            offered_sni = client_sni(configuration, peer_name);
            if (configuration.fingerprint && !offered_sni.empty()
                && !template_entry(*configuration.fingerprint, extension_type::server_name))
            {
                throw std::invalid_argument("TLS fingerprint has no server_name slot for the client SNI");
            }
            const auto* slot = configuration.fingerprint
                                   ? template_entry(*configuration.fingerprint, extension_type::post_handshake_auth)
                                   : nullptr;
            if (configuration.fingerprint && configuration.post_handshake_auth && (!slot || !slot->data.empty()))
            {
                throw std::invalid_argument("TLS fingerprint needs an empty post_handshake_auth slot");
            }
            // A template that lists the extension sends it as 1.0 did; without the flag the client declines.
            post_handshake_offered = (configuration.post_handshake_auth || slot) && !quic_parameters;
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
        if (client_side || requests_client_certificate(configuration) || configuration.post_handshake_auth)
        {
            prepare_verification(configuration, !client_side);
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
        if (quic_parameters && configuration.alpn.empty())
        {
            throw std::invalid_argument("QUIC requires ALPN");
        }
        if (client_side && configuration.fingerprint)
        {
            configure_fingerprint(*configuration.fingerprint);
            return;
        }
        groups = tls13_groups(configuration);
        suites = tls13_ciphers(configuration);
        if (!client_side)
        {
            return;
        }
        offered_suites.clear();
        for (auto c : suites)
        {
            offered_suites.push_back(suite_id(c));
        }
        offered_signatures.clear();
        for (auto scheme : signatures)
        {
            offered_signatures.push_back(static_cast<std::uint16_t>(scheme));
        }
        offered_groups.clear();
        for (auto g : groups)
        {
            offered_groups.push_back(static_cast<std::uint16_t>(g));
        }
        offered_codecs.assign(certificate_codecs.begin(), certificate_codecs.end());
        offered_status = configuration.request_ocsp;
    }

    // The negotiable subset of a validated template (see prepare_fingerprint).
    void configure_fingerprint(const client_hello_template& layout)
    {
        groups = fingerprint_groups(layout);
        template_suites.clear();
        offered_suites.clear();
        for (auto id : layout.cipher_suites)
        {
            if (is_grease(id))
            {
                continue;
            }
            offered_suites.push_back(id);
            // An iterator: MSVC's array iterators are not pointers.
            // NOLINTNEXTLINE(readability-qualified-auto)
            const auto c = std::ranges::find_if(default_suites, [id](cipher value) { return suite_id(value) == id; });
            if (c != default_suites.end()
                && (configuration.tls13_ciphers.empty() || contains(configuration.tls13_ciphers, *c)))
            {
                template_suites.push_back(*c);
            }
        }
        suites = template_suites;
        offered_signatures.clear();
        for (auto scheme : template_entry(layout, extension_type::signature_algorithms)->values)
        {
            if (!is_grease(scheme))
            {
                offered_signatures.push_back(scheme);
            }
        }
        auto real_values = [&](extension_type type)
        {
            std::vector<std::uint16_t> result;
            if (const auto* entry = template_entry(layout, type))
            {
                std::ranges::copy_if(entry->values, std::back_inserter(result), [](auto v) { return !is_grease(v); });
            }
            return result;
        };
        offered_groups = real_values(extension_type::supported_groups);
        offered_codecs = real_values(extension_type::compress_certificate);
        offered_delegation = real_values(extension_type::delegated_credentials);
        offered_status = template_entry(layout, extension_type::status_request) != nullptr;
        offered_timestamps = template_entry(layout, extension_type::signed_certificate_timestamp) != nullptr;
        for (auto type : {extension_type::application_settings, extension_type::application_settings_old})
        {
            const auto* alps = template_entry(layout, type);
            if (!alps)
            {
                continue;
            }
            alps_protocols.clear();
            for (const auto& protocol : alps->protocols)
            {
                if (contains(configuration.alpn, protocol))
                {
                    alps_protocols.push_back(protocol);
                }
            }
            alps_type = alps_protocols.empty() ? 0 : static_cast<std::uint16_t>(type);
            alps_settings = alps->data;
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

    static digest_context copy_transcript_hash(const EVP_MD_CTX* source)
    {
        digest_context copy(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        check_digest(copy && EVP_MD_CTX_copy_ex(copy.get(), source) == 1);
        return copy;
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
        check_digest(
            EVP_DigestFinal_ex(snapshot.get(), crypto::detail::raw(result.data()), &length) == 1
            && length == result.size()
        );
        return result;
    }

    void record(bytes message)
    {
        // Bound unauthenticated certificate and handshake buffering per connection.
        if (message.size() > handshake_size_limit - (running_hash ? hashed_bytes : transcript.size()))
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
            buffer zeros(hash_size(h));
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
        buffer zeros(hash_size(algorithm()));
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
        if (post_handshake_offered && (client_side || configuration.post_handshake_auth) && running_hash)
        {
            post_handshake_base = copy_transcript_hash(running_hash.get());
        }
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
        buffer result(64, std::byte{0x20});
        append(result, text(from_client ? "TLS 1.3, client CertificateVerify" : "TLS 1.3, server CertificateVerify"));
        result.push_back(std::byte{0});
        append(result, transcript_hash());
        return result;
    }

    secret_buffer confirmation(bytes message, std::size_t offset, bool retry) const
    {
        buffer input = transcript;
        auto before = input.size();
        append(input, message);
        std::fill_n(input.begin() + static_cast<std::ptrdiff_t>(before + offset), 8, std::byte{0});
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

    // RFC 8446 section 4.2.9: a ClientHello offers a PSK only with psk_key_exchange_modes, and PACE resumes only
    // with psk_dhe_ke.
    bool offers_psk_dhe() const
    {
        const auto* layout = configuration.fingerprint.get();
        if (!layout)
        {
            return true;
        }
        const auto* modes = template_entry(*layout, extension_type::psk_key_exchange_modes);
        return modes && contains(modes->values, 1);
    }

    bool usable_ticket()
    {
        if (!configuration.resume)
        {
            return false;
        }
        const auto* t = &resumed_ticket(configuration);
        if (!offers_psk_dhe() || t->tls12_suite || !contains(suites, t->cipher_suite) || t->peer_name != peer_name
            || t->identity.empty() || t->identity.size() > 65535
            || t->secret.size() != hash_size(suite_hash(t->cipher_suite)) || t->ech != ech.has_value()
            || t->quic != quic_parameters.has_value() || t->lifetime <= std::chrono::seconds(0)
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

    // Decide on a PSK and early data for the next ClientHello.
    void offer_resumption()
    {
        offered_psk = usable_ticket();
        if (offered_psk)
        {
            const auto& t = resumed_ticket(configuration);
            bool same_alpn = t.alpn.empty() ? configuration.alpn.empty() : contains(configuration.alpn, t.alpn);
            early_offered = !retried && configuration.max_early_data && t.max_early_data && same_alpn;
            early_limit = early_offered ? std::min(configuration.max_early_data, t.max_early_data) : 0;
        }
    }

    // The pre_shared_key value with zero binders. finish_offer() computes them once the hello is final.
    buffer psk_value() const
    {
        const auto& t = resumed_ticket(configuration);
        buffer identity;
        vector(identity, 2, t.identity);
        auto age = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t.received)
                       .count();
        integer(identity, 4, t.age_add + static_cast<std::uint32_t>(age));
        buffer value;
        vector(value, 2, identity);
        buffer binders;
        vector(binders, 1, buffer(t.secret.size()));
        vector(value, 2, binders);
        return value;
    }

    // Fill the PSK binder of a final ClientHello, derive early keys and add the message to the transcript.
    void finish_offer(buffer& message)
    {
        if (offered_psk)
        {
            const auto& t = resumed_ticket(configuration);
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
    }

    // Whether the first PSK opens as this server's TLS 1.3 ticket for a suite with the negotiated suite's hash.
    bool compatible_first_psk(const psk_offer& offer, bool dhe) const
    {
        if (!configuration.tickets || !dhe || offer.entries.empty())
        {
            return false;
        }
        auto contents = detail::ticket_keys_access::open(*configuration.tickets, offer.entries.front().identity);
        if (!contents)
        {
            return false;
        }
        cleanse clean(*contents);
        reader t(*contents);
        if (t.integer(1) != tls13_ticket_claims)
        {
            return false;
        }
        t.take(32);
        const auto id = t.integer(2);
        return std::ranges::any_of(
            std::array{cipher::aes_128_gcm, cipher::aes_256_gcm, cipher::chacha20_poly1305},
            [&](cipher c) { return suite_id(c) == id && suite_hash(c) == algorithm(); }
        );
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
        auto contents = detail::ticket_keys_access::open(*configuration.tickets, entry.identity);
        if (!contents)
        {
            return;
        }
        cleanse clean(*contents);
        reader t(*contents);
        if (t.integer(1) != tls13_ticket_claims || !equal(t.take(32), scope) || t.integer(2) != suite_id(negotiated()))
        {
            return;
        }
        const auto read_time = [&t]
        {
            const std::uint64_t high = t.integer(4);
            return (high << 32) | t.integer(4);
        };
        const auto issued = read_time();
        const auto authenticated = read_time();
        auto age_add = t.integer(4);
        auto limit = t.integer(4);
        auto secret = t.vector(1);
        t.end();
        auto now = ticket_time(*configuration.tickets);
        auto lifetime_ms = static_cast<std::uint64_t>(configuration.tickets->lifetime().count()) * 1000;
        // A reissued ticket lives no longer than one lifetime from the full handshake that started its chain.
        if (now < issued || issued < authenticated || now - authenticated >= lifetime_ms
            || secret.size() != hash_size(algorithm()))
        {
            return;
        }
        psk_early = hkdf_extract(algorithm(), {}, secret);
        if (!equal(psk_binder(algorithm(), psk_early, transcript, offer.truncated), entry.binder))
        {
            reject("invalid TLS PSK binder", wire::alert_description::decrypt_error);
        }
        resumed = true;
        ticket_authenticated = authenticated;
        auto age = static_cast<std::int64_t>(now - issued);
        auto claimed = static_cast<std::int64_t>(entry.age - age_add);
        const auto horizon = early_data_replay_horizon(age, claimed);
        if (early_offered && !retried && limit && server_early_data_limit() && horizon.count() > 0)
        {
            const auto start = std::chrono::steady_clock::now();
            // RFC 8446 sections 8.2 and 8.3: a replay of this ClientHello fails the age check within the horizon,
            // at most 20 s, so remembering the ticket until then keeps its early data single-use while the set
            // holds only recent tickets.
            const auto replayable = std::min(std::chrono::milliseconds(lifetime_ms - (now - authenticated)), horizon);
            early_accepted =
                detail::ticket_keys_access::use_once(*configuration.tickets, entry.identity, start + replayable);
            if (early_accepted && configuration.accept_early_data)
            {
                // The same horizon on the wall clock, which a cache outside this process can share.
                early_accepted = configuration.accept_early_data(
                    digest(hash::sha256, entry.identity),
                    std::chrono::system_clock::now() + replayable
                );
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
        return quic_parameters || selected_alpn == "http/1.1" ? configuration.max_early_data : 0;
    }

    // A NewSessionTicket, or nothing when the ticket chain this connection resumed has less than a second left.
    std::optional<handshake_message> issue_ticket()
    {
        const auto now = ticket_time(*configuration.tickets);
        const auto authenticated = resumed ? ticket_authenticated : now;
        const auto lifetime = ticket_lifetime_left(configuration.tickets->lifetime(), authenticated, now);
        if (!lifetime.count())
        {
            return std::nullopt;
        }
        std::array<std::byte, 8> nonce{};
        random_bytes(nonce);
        std::uint32_t age_add{};
        random_bytes({reinterpret_cast<std::byte*>(&age_add), sizeof(age_add)});
        auto claims = buffer_of(tls13_ticket_claims);
        append(claims, scope);
        integer(claims, 2, suite_id(negotiated()));
        for (const auto stamp : {now, authenticated})
        {
            integer(claims, 4, stamp >> 32);
            integer(claims, 4, static_cast<std::uint32_t>(stamp));
        }
        integer(claims, 4, age_add);
        integer(claims, 4, server_early_data_limit());
        auto secret = derive(res_master, "resumption", nonce);
        cleanse clean_secret(secret);
        vector(claims, 1, secret);
        cleanse clean_claims(claims);
        auto ticket = detail::ticket_keys_access::seal(*configuration.tickets, claims);
        buffer body;
        buffer exts;
        integer(body, 4, lifetime.count());
        integer(body, 4, age_add);
        vector(body, 1, nonce);
        vector(body, 2, ticket);
        if (const auto limit = server_early_data_limit())
        {
            buffer value;
            integer(value, 4, quic_parameters ? UINT32_MAX : limit);
            extension(exts, 42, value);
        }
        vector(body, 2, exts);
        return handshake_message{encryption_level::application, framed(4, body)};
    }

    void accept_ticket(reader& in)
    {
        auto ticket = detail::ticket_access::make();
        auto* t = &detail::ticket_access::state(*ticket);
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
                    if (quic_parameters && t->max_early_data != UINT32_MAX)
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
        t->quic = quic_parameters.has_value();
        authentication.seed(*t);
        configuration.on_ticket(std::move(ticket));
    }

    bool has_share(named_group g) const
    {
        return shares.contains(g) || (g == named_group::x25519 && x25519_from_hybrid);
    }

    secret_buffer ephemeral_private(named_group g) const
    {
        return crypto::provider_access::ephemeral_private_key(
            *(g == named_group::x25519 && x25519_from_hybrid ? shares.at(named_group::x25519_mlkem768) : shares.at(g))
        );
    }

    secret_buffer agree(named_group g, bytes remote) const
    {
        if (g == named_group::x25519 && x25519_from_hybrid)
        {
            auto local = ephemeral_private(g);
            cleanse clean(local);
            return x25519_shared(std::span<const std::byte, 32>(local.data(), 32), remote);
        }
        return shares.at(g)->finish(remote);
    }

    void add_share(buffer& keys, named_group g, bool reuse_hybrid)
    {
        if (reuse_hybrid)
        {
            g = named_group::x25519_mlkem768;
        }
        if (!shares.contains(g))
        {
            shares.emplace(g, std::make_unique<key_exchange>(g));
        }
        auto offer = shares.at(g)->offer();
        if (reuse_hybrid)
        {
            g = named_group::x25519;
            x25519_from_hybrid = true;
            offer.erase(offer.begin(), offer.end() - 32);
        }
        integer(keys, 2, static_cast<std::uint16_t>(g));
        vector(keys, 2, offer);
        offered_shares.emplace_back(g, std::move(offer));
    }

    buffer key_share_list()
    {
        buffer keys;
        offered_shares.clear();
        if (const auto* layout = configuration.fingerprint.get())
        {
            if (retry_group)
            {
                add_share(keys, *retry_group, false);
            }
            else
            {
                for (auto value : template_entry(*layout, extension_type::key_share)->values)
                {
                    if (is_grease(value))
                    {
                        integer(keys, 2, template_grease.group);
                        vector(keys, 2, buffer_of(0));
                        continue;
                    }
                    const auto g = static_cast<named_group>(value);
                    add_share(keys, g, g == named_group::x25519 && layout->share_hybrid_x25519);
                }
            }
        }
        else
        {
            if (!retry_group)
            {
                // A GREASE key share with a one-byte value; a second ClientHello carries only the requested group.
                integer(keys, 2, grease_group);
                vector(keys, 2, buffer_of(0));
            }
            // Shares for the X25519 groups offered, or for the first group when neither X25519 group is.
            const bool x25519_offered = std::ranges::any_of(
                groups,
                [](named_group g) { return g == named_group::x25519 || g == named_group::x25519_mlkem768; }
            );
            for (auto g : groups)
            {
                const bool shared = x25519_offered ? g == named_group::x25519 || g == named_group::x25519_mlkem768
                                                   : g == groups.front();
                if (retry_group ? g != *retry_group : !shared)
                {
                    continue;
                }
                add_share(keys, g, false);
            }
        }
        buffer key_list;
        vector(key_list, 2, keys);
        return key_list;
    }

    hello_plan default_plan(bytes key_list, bytes psk)
    {
        hello_plan plan;
        if (configuration.tls13_ciphers.empty())
        {
            integer(plan.ciphers, 2, grease_suite);
        }
        for (auto c : suites)
        {
            integer(plan.ciphers, 2, suite_id(c));
        }
        if (offer_tls12)
        {
            for (auto id : {0xc02b, 0xc02f, 0xc02c, 0xc030, 0xcca9, 0xcca8})
            {
                integer(plan.ciphers, 2, id);
            }
        }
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
            if (configuration.on_ticket || tls12_ticket_offered)
            {
                extension(
                    extensions,
                    35,
                    tls12_ticket_offered ? bytes(resumed_ticket(configuration).identity) : bytes{}
                );
            }
            extension(extensions, 23, {});
            extension(extensions, 0xff01, buffer_of(0));
            extension(extensions, 11, buffer_of(1, 0));
        }
        if (configuration.request_ocsp)
        {
            extension(extensions, 5, buffer_of(1, 0, 0, 0, 0));
        }
        algorithm_extension(extensions, 10, groups, grease_group);
        if (offer_tls12)
        {
            // RFC 8446 section 4.2.3 allows rsa_pkcs1 schemes here for TLS 1.2, which needs them for older RSA
            // servers. TLS 1.3 CertificateVerify still accepts only `signatures`.
            std::vector<signature_scheme> schemes(signatures.begin(), signatures.end());
            schemes.push_back(signature_scheme::rsa_pkcs1_sha256);
            schemes.push_back(signature_scheme::rsa_pkcs1_sha384);
            algorithm_extension(extensions, 13, schemes, grease_signature);
        }
        else
        {
            algorithm_extension(extensions, 13, signatures, grease_signature);
        }
        // X.509 is the only negotiated certificate representation.
        // RFC 7250 omits server_certificate_type when X.509 is the only supported type.
        certificate_signature_extension(extensions);
        if (!certificate_codecs.empty())
        {
            buffer algorithms;
            for (auto codec : certificate_codecs)
            {
                integer(algorithms, 2, codec);
            }
            buffer value;
            vector(value, 1, algorithms);
            extension(extensions, 27, value);
        }
        offer_record_limit(extensions, configuration.record_size_limit);
        extension(extensions, grease_id, {});
        extension(extensions, 45, buffer_of(2, grease_psk_mode, 1));
        extension(extensions, 51, key_list);
        if (!cookie.empty())
        {
            buffer value;
            vector(value, 2, cookie);
            extension(extensions, 44, value);
        }
        if (!offered_sni.empty())
        {
            auto hostname = buffer_of(0);
            vector(hostname, 2, text(offered_sni));
            buffer names;
            vector(names, 2, hostname);
            extension(extensions, 0, names);
        }
        alpn_extension(extensions, configuration.alpn);
        if (post_handshake_offered)
        {
            extension(extensions, 49, {});
        }
        if (quic_parameters)
        {
            extension(extensions, 57, *quic_parameters);
        }
        split_extensions(extensions, plan.extensions);
        if (ech)
        {
            plan.extensions.emplace_back(0xfe0d, buffer_of(1));
        }
        else
        {
            if (!retried)
            {
                grease =
                    grease_ech(2 + 32 + 1 + session_id.size() + 2 + plan.ciphers.size() + 2 + extensions.size() + 7);
            }
            plan.extensions.emplace_back(0xfe0d, grease);
        }
        if (offered_psk && early_offered)
        {
            plan.extensions.emplace_back(42, buffer{});
        }
        if (!ech)
        {
            plan.extensions.emplace_back(21, buffer{});
        }
        if (offered_psk)
        {
            plan.extensions.emplace_back(41, copy(psk));
        }
        return plan;
    }

    struct template_inputs
    {
        std::string_view sni;
        bytes key_list, ech, psk;
        bool early = false;
        // An ECH ClientHelloInner offers only TLS 1.3, as BoringSSL's does (RFC 9849 section 6.1).
        bool inner = false;
    };

    hello_plan template_plan(const template_inputs& in) const
    {
        const auto& layout = *configuration.fingerprint;
        const auto& g = template_grease;
        hello_plan plan;
        plan.boring_padding = true;
        for (auto id : layout.cipher_suites)
        {
            if (!in.inner || is_grease(id) || (id >> 8) == 0x13)
            {
                integer(plan.ciphers, 2, is_grease(id) ? g.cipher : id);
            }
        }
        auto& out = plan.extensions;
        auto list = [](const std::vector<std::uint16_t>& values, unsigned width, std::uint16_t replacement)
        {
            buffer items;
            for (auto value : values)
            {
                integer(items, 2, is_grease(value) ? replacement : value);
            }
            buffer body;
            vector(body, width, items);
            return body;
        };
        auto protocol_list = [](const std::vector<std::string>& protocols)
        {
            buffer block;
            alpn_extension(block, protocols);
            return copy(bytes(block).subspan(4));
        };
        bool first_grease = true;
        bool early_placed = false;
        bool psk_placed = false;
        for (auto index : extension_order)
        {
            const auto& entry = layout.extensions[index];
            const auto type = static_cast<std::uint16_t>(entry.type);
            if (is_grease(type))
            {
                out.emplace_back(first_grease ? g.extension1 : g.extension2, entry.data);
                first_grease = false;
                continue;
            }
            if (in.inner
                && (entry.type == extension_type::extended_master_secret
                    || entry.type == extension_type::renegotiation_info
                    || entry.type == extension_type::ec_point_formats || entry.type == extension_type::session_ticket))
            {
                continue;
            }
            switch (entry.type)
            {
                case extension_type::server_name:
                    if (!in.sni.empty())
                    {
                        auto hostname = buffer_of(0);
                        vector(hostname, 2, text(in.sni));
                        buffer names;
                        vector(names, 2, hostname);
                        out.emplace_back(type, std::move(names));
                    }
                    break;
                case extension_type::extended_master_secret:
                case extension_type::signed_certificate_timestamp:
                    out.emplace_back(type, buffer{});
                    break;
                case extension_type::post_handshake_auth:
                    out.emplace_back(type, entry.data);
                    break;
                case extension_type::renegotiation_info:
                    out.emplace_back(type, buffer_of(0));
                    break;
                case extension_type::ec_point_formats:
                    out.emplace_back(type, buffer_of(1, 0));
                    break;
                case extension_type::status_request:
                    out.emplace_back(type, buffer_of(1, 0, 0, 0, 0));
                    break;
                case extension_type::session_ticket:
                    out.emplace_back(
                        type,
                        tls12_ticket_offered ? copy(resumed_ticket(configuration).identity) : buffer{}
                    );
                    break;
                case extension_type::supported_groups:
                    out.emplace_back(type, list(entry.values, 2, g.group));
                    break;
                case extension_type::signature_algorithms:
                case extension_type::signature_algorithms_cert:
                case extension_type::delegated_credentials:
                    out.emplace_back(type, list(entry.values, 2, g.signature));
                    break;
                case extension_type::supported_versions:
                {
                    auto versions = entry.values;
                    if (in.inner)
                    {
                        std::erase_if(versions, [](auto v) { return !is_grease(v) && v < 0x0304; });
                    }
                    out.emplace_back(type, list(versions, 1, g.version));
                    break;
                }
                case extension_type::compress_certificate:
                    out.emplace_back(type, list(entry.values, 1, 0));
                    break;
                case extension_type::psk_key_exchange_modes:
                {
                    buffer modes;
                    for (auto mode : entry.values)
                    {
                        modes.push_back(static_cast<std::byte>(is_grease(mode) ? g.psk_mode : mode));
                    }
                    buffer body;
                    vector(body, 1, modes);
                    out.emplace_back(type, std::move(body));
                    break;
                }
                case extension_type::record_size_limit:
                {
                    buffer body;
                    integer(body, 2, configuration.record_size_limit);
                    out.emplace_back(type, std::move(body));
                    break;
                }
                case extension_type::key_share:
                    out.emplace_back(type, copy(in.key_list));
                    if (!cookie.empty())
                    {
                        buffer value;
                        vector(value, 2, cookie);
                        out.emplace_back(44, std::move(value));
                    }
                    break;
                case extension_type::alpn:
                    if (!configuration.alpn.empty())
                    {
                        out.emplace_back(type, protocol_list(configuration.alpn));
                    }
                    break;
                case extension_type::application_settings:
                case extension_type::application_settings_old:
                    if (type == alps_type)
                    {
                        out.emplace_back(type, protocol_list(alps_protocols));
                    }
                    break;
                case extension_type::padding:
                    // BoringSSL does not pad a second ClientHello.
                    if (!retried)
                    {
                        out.emplace_back(type, buffer{});
                    }
                    break;
                case extension_type::encrypted_client_hello:
                    if (!in.ech.empty())
                    {
                        out.emplace_back(type, copy(in.ech));
                    }
                    break;
                case extension_type::early_data:
                    early_placed = true;
                    if (in.early)
                    {
                        out.emplace_back(type, buffer{});
                    }
                    break;
                case extension_type::pre_shared_key:
                    psk_placed = true;
                    if (!in.psk.empty())
                    {
                        out.emplace_back(type, copy(in.psk));
                    }
                    break;
                default:
                    out.emplace_back(type, entry.data);
            }
        }
        if (in.early && !early_placed)
        {
            const bool before_psk = !out.empty() && out.back().first == 41;
            out.emplace(before_psk ? out.end() - 1 : out.end(), 42, buffer{});
        }
        if (!in.psk.empty() && !psk_placed)
        {
            out.emplace_back(41, copy(in.psk));
        }
        return plan;
    }

    // Chrome permutes all extensions except GREASE, padding and pre_shared_key on each connection.
    void order_extensions(const client_hello_template& layout)
    {
        extension_order.resize(layout.extensions.size());
        std::iota(extension_order.begin(), extension_order.end(), std::size_t{0});
        if (!layout.shuffle_extensions)
        {
            return;
        }
        std::vector<std::size_t> movable;
        for (std::size_t i = 0; i < layout.extensions.size(); ++i)
        {
            const auto type = layout.extensions[i].type;
            if (!is_grease(static_cast<std::uint16_t>(type)) && type != extension_type::padding
                && type != extension_type::pre_shared_key)
            {
                movable.push_back(i);
            }
        }
        auto permuted = movable;
        for (auto k = permuted.size(); k > 1; --k)
        {
            std::swap(permuted[k - 1], permuted[uniform(k)]);
        }
        for (std::size_t i = 0; i < movable.size(); ++i)
        {
            extension_order[movable[i]] = permuted[i];
        }
    }

    void finalize(const hello_plan& plan)
    {
        if (!configuration.finalize_client_hello)
        {
            return;
        }
        detail::client_hello_draft draft{
            client_random,
            &session_id,
            retried,
            offered_shares,
            [this](named_group g) { return ephemeral_private(g); },
            [&] { return render(plan, client_random, buffer(session_id.size())); }
        };
        // RFC 8446 section 4.1.2: the second ClientHello repeats the first one's random and session ID.
        const auto first_random = client_random;
        const auto first_session_id = session_id;
        auto builder = draft.builder();
        configuration.finalize_client_hello(builder);
        if (retried && (client_random != first_random || session_id != first_session_id))
        {
            throw std::logic_error("finalize_client_hello changed the random or session ID after HelloRetryRequest");
        }
    }

    // Remember which extensions the ClientHello carries, to accept answers to those PACE does not interpret.
    void remember_extensions(const hello_plan& plan)
    {
        uninterpreted_extensions.clear();
        offered_ech = ech.has_value();
        for (const auto& [type, value] : plan.extensions)
        {
            offered_ech = offered_ech || type == 0xfe0d;
            if (!is_grease(type) && !contains(interpreted_extensions, type))
            {
                uninterpreted_extensions.push_back(type);
            }
        }
    }

    handshake_message client_start()
    {
        const auto* layout = configuration.fingerprint.get();
        if (!retried)
        {
            random_bytes(client_random);
            tls12_ticket_offered = offer_tls12 && (!layout || template_entry(*layout, extension_type::session_ticket))
                                   && usable_tls12_ticket(configuration, peer_name, authentication);
            if (layout || tls12_ticket_offered)
            {
                session_id.resize(32);
                random_bytes(session_id);
            }
            std::array<std::uint8_t, 6> random{};
            random_bytes(std::as_writable_bytes(std::span(random)));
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
            if (layout)
            {
                template_grease = grease_values::generate();
                order_extensions(*layout);
                if (!ech && template_entry(*layout, extension_type::encrypted_client_hello))
                {
                    std::array<std::uint8_t, 3> choice{};
                    random_bytes(std::as_writable_bytes(std::span(choice)));
                    const auto& aeads = layout->grease_ech_aeads;
                    const auto& sizes = layout->grease_ech_payload_lengths;
                    grease = grease_ech(
                        aeads[choice[0] % aeads.size()],
                        choice[1],
                        std::size_t{sizes[choice[2] % sizes.size()]} + 16
                    );
                }
            }
        }
        const auto key_list = key_share_list();
        if (ech_rejected)
        {
            offered_psk = early_offered = false;
            auto message =
                framed(1, retry_outer_hello(bytes(outer_hello).subspan(4), key_list, cookie, layout != nullptr));
            record(message);
            return {encryption_level::initial, std::move(message)};
        }
        offer_resumption();
        const auto psk = offered_psk ? psk_value() : buffer{};
        state = phase::server_hello;
        const auto inner_marker = buffer_of(1);
        const auto plan = layout ? template_plan(
                                       {offered_sni,
                                        key_list,
                                        ech ? bytes(inner_marker) : bytes(grease),
                                        psk,
                                        offered_psk && early_offered,
                                        ech.has_value()}
                                   )
                                 : default_plan(key_list, psk);
        finalize(plan);
        remember_extensions(plan);
        auto message = render(plan, client_random, session_id);
        finish_offer(message);
        if (!ech)
        {
            return {encryption_level::initial, std::move(message)};
        }
        auto& sealer = *ech;
        ech_client::outer_layout outer;
        if (layout)
        {
            // The public ClientHello follows the same template, with the public name and the real ECH payload.
            outer = [&](bytes value, bytes inner_psk)
            {
                const auto fake = inner_psk.empty() ? buffer{} : grease_psk(inner_psk);
                auto hello = render(
                    template_plan({sealer.public_name(), key_list, value, fake, offered_psk && early_offered}),
                    client_random,
                    session_id
                );
                return buffer(hello.begin() + 4, hello.end());
            };
        }
        outer_hello = framed(1, sealer.seal(bytes(message).subspan(4), offered_sni.size(), outer));
        return {encryption_level::initial, outer_hello};
    }

    // config::finalize_server_hello. `leading` holds EncryptedExtensions and `certificate` the Certificate or
    // CompressedCertificate of a full handshake; `request_size` is the CertificateRequest's, or zero without one.
    void finalize_server_hello(
        buffer& hello,
        exchange_result& agreement,
        named_group group,
        const std::map<named_group, bytes>& keys,
        const std::vector<std::uint16_t>& offered,
        std::vector<flight_message> leading,
        std::size_t request_size,
        flight_message certificate,
        bool signature_needed
    )
    {
        detail::server_hello_draft draft;
        draft.message = std::move(hello);
        draft.session_id = session_id;
        draft.offered_suites = offered;
        draft.client_shares = &keys;
        draft.suites = suites;
        draft.groups = groups;
        draft.suite = negotiated();
        draft.group = group;
        draft.agreement = std::move(agreement);
        draft.retried = retried;
        draft.resumed = resumed;
        draft.record_limit = peer_limit ? peer_limit : 16385;
        draft.identity = configuration.identity.get();
        if (!signature_needed)
        {
            draft.signature = selected_signature;
        }
        draft.leading = std::move(leading);
        if (request_size)
        {
            draft.leading.push_back({13, request_size});
        }
        if (!resumed)
        {
            draft.leading.push_back(certificate);
            // The largest signature of the leaf's key: Ed25519's 64 bytes, a DER ECDSA signature or the RSA modulus.
            auto leaf = crypto::detail::parse_leaf(configuration.identity->chain());
            const auto limit = EVP_PKEY_size(X509_get0_pubkey(leaf.get()));
            if (limit <= 0)
            {
                throw std::runtime_error("TLS signature size unavailable");
            }
            draft.verify_size = 4 + 2 + 2 + static_cast<std::size_t>(limit);
        }
        {
            auto builder = draft.builder();
            configuration.finalize_server_hello(builder);
        }
        // A template or a forced scheme set after the layout may have changed the flight.
        draft.check_layout(draft.layout);
        hello = std::move(draft.message);
        agreement = std::move(draft.agreement);
        suite = draft.suite;
        exchange_group = draft.group;
        if (!draft.signature)
        {
            reject("no common TLS signature_scheme scheme", wire::alert_description::handshake_failure);
        }
        selected_signature = *draft.signature;
        flight_layout = std::move(draft.layout);
        padding_after_finished = std::move(draft.after_finished);
        padding_after_client_finished = std::move(draft.after_client_finished);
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
        const auto legacy_version = hello.integer(2);
        if (legacy_version <= 0x0300)
        {
            // RFC 8446 appendix D.5: SSL 3.0 or below.
            reject("TLS ClientHello legacy_version below TLS 1.0", wire::alert_description::protocol_version);
        }
        if (legacy_version != 0x0303)
        {
            reject("invalid TLS 1.3 legacy version");
        }
        auto random_field = hello.take(32);
        std::ranges::copy(random_field, client_random.begin());
        session_id = copy(hello.vector(1));
        auto offered = list16(hello.vector(2));
        if (session_id.size() > 32 || (quic_parameters && !session_id.empty()))
        {
            reject("invalid TLS 1.3 legacy parameters");
        }
        if (!equal(hello.vector(1), buffer_of(0)))
        {
            // RFC 8446 section 4.1.2: legacy_compression_methods is exactly the null method.
            reject("invalid TLS 1.3 compression methods", wire::alert_description::illegal_parameter);
        }
        const auto previous_suite = suite;
        suite.reset();
        choose_cipher(
            configuration.cipher_order,
            suites,
            offered,
            suite_id,
            [&](cipher candidate)
            {
                suite = candidate;
                return true;
            }
        );
        std::map<named_group, bytes> keys;
        std::vector<std::uint16_t> supported;
        std::vector<std::uint16_t> sigs;
        std::vector<std::string> names;
        bool tls13 = false;
        const auto extension_fields = hello;
        std::string sni;
        bool status_requested = false;
        std::optional<std::uint16_t> compress_certificate;
        psk_offer offer;
        bool dhe = false;
        bool psk_modes = false;
        bool psk_seen = false;
        bool groups_sent = false;
        bool shares_sent = false;
        extensions(
            hello,
            [&](std::uint16_t type, bytes value)
            {
                if (psk_seen)
                {
                    // RFC 8446 section 4.2.11.
                    reject("pre_shared_key must be last", wire::alert_description::illegal_parameter);
                }
                psk_seen = type == 41;
                reader ext(value);
                switch (type)
                {
                    case 0:
                        sni = tls::server_name(value);
                        return;
                    case 28:
                        if (quic_parameters)
                        {
                            reject("record_size_limit in QUIC");
                        }
                        peer_limit = record_limit(value, 16385, true);
                        return;
                    case 20:
                        if (!contains(ext.vector(1), std::byte{0}))
                        {
                            reject("server requires X.509");
                        }
                        break;
                    case 27:
                    {
                        auto algorithms = list16(ext.vector(1));
                        // The first configured codec that the client offers.
                        const auto codec = std::ranges::find_if(
                            certificate_codecs,
                            [&](std::uint16_t value) { return contains(algorithms, value); }
                        );
                        if (codec != certificate_codecs.end())
                        {
                            compress_certificate = *codec;
                        }
                        break;
                    }
                    case 50:
                        list16(ext.vector(2));
                        break;
                    case 21:
                        if (!std::ranges::all_of(value, [](auto octet) { return octet == std::byte{0}; }))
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
                        if (value.front() == std::byte{1})
                        {
                            if (value.size() != 1 || (!ech_inner && !configuration.ech_backend))
                            {
                                reject("untrusted TLS ClientHelloInner");
                            }
                            ech_inner = true;
                        }
                        else if (value.front() != std::byte{0})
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
                        dhe = contains(ext.vector(1), std::byte{1});
                        ticket_requested = dhe;
                        psk_modes = true;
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
                        groups_sent = true;
                        break;
                    case 13:
                        sigs = list16(ext.vector(2));
                        break;
                    case 16:
                        names = protocols(value);
                        return;
                    case 51:
                    {
                        shares_sent = true;
                        reader entries(ext.vector(2));
                        while (!entries.empty())
                        {
                            auto g = static_cast<named_group>(entries.integer(2));
                            auto share = entries.vector(2);
                            if (share.empty() || !keys.emplace(g, share).second)
                            {
                                reject("invalid TLS key shares");
                            }
                        }
                        break;
                    }
                    case 57:
                        if (quic_parameters)
                        {
                            remote_parameters = copy(value);
                        }
                        return;
                    case 49:
                        // RFC 9001 section 4.4: QUIC servers never request post-handshake authentication.
                        post_handshake_offered = !quic_parameters;
                        break;
                    default:
                        return;
                }
                ext.end();
            }
        );
        // Early data without a PSK cannot be accepted. RFC 8446 section 4.2.10 lets the server skip it as rejected
        // early data, which the record layer does within its bound.
        if (!offer.entries.empty() && !psk_modes)
        {
            // RFC 8446 section 4.2.9.
            reject("TLS PSK without psk_key_exchange_modes", wire::alert_description::missing_extension);
        }
        if (!tls13)
        {
            // A TLS 1.3-only server: RFC 8446 section 4.2.1.
            reject("TLS client does not offer TLS 1.3", wire::alert_description::protocol_version);
        }
        if (groups_sent != shares_sent)
        {
            // RFC 8446 section 9.2: supported_groups and key_share come together.
            reject(
                "TLS supported_groups without key_share, or the reverse",
                wire::alert_description::missing_extension
            );
        }
        if (!suite || sigs.empty() || (quic_parameters && !remote_parameters))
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
        auto g = std::ranges::find_if(groups, [&](named_group group) { return keys.contains(group); });
        if (retried
            && (!equal(first_hello_identity, retry_identity(message, extension_fields)) || suite != previous_suite
                || keys.size() != 1 || !keys.contains(*retry_group) || !retained_psks(offer)))
        {
            reject("inconsistent second ClientHello", wire::alert_description::illegal_parameter);
        }
        if (retried && first_psk_required
            && std::ranges::none_of(
                offer.entries,
                [&](const auto& entry) { return equal(digest(hash::sha256, entry.identity), first_psks.front()); }
            ))
        {
            if (offer.entries.empty())
            {
                reject("second ClientHello without the compatible PSK", wire::alert_description::missing_extension);
            }
            reject("second ClientHello dropped a compatible PSK", wire::alert_description::illegal_parameter);
        }
        if (retried && !cookie_echoed)
        {
            reject("second ClientHello without the retry cookie", wire::alert_description::missing_extension);
        }
        if (g == groups.end())
        {
            auto requested = std::ranges::find_if(
                groups,
                [&](named_group value) { return contains(supported, static_cast<std::uint16_t>(value)); }
            );
            if (retried || requested == groups.end())
            {
                reject("no common TLS group", wire::alert_description::handshake_failure);
            }
            rejected_early_before_retry = early_offered;
            early_offered = false;
            retry_group = *requested;
            first_hello_identity = retry_identity(message, extension_fields);
            first_psks.clear();
            for (const auto& entry : offer.entries)
            {
                first_psks.push_back(digest(hash::sha256, entry.identity));
            }
            first_psk_required = compatible_first_psk(offer, dhe);
            record(message);
            retry_transcript();
            auto hrr = buffer_of(3, 3);
            append(hrr, retry_random);
            vector(hrr, 1, session_id);
            integer(hrr, 2, suite_id(negotiated()));
            hrr.push_back(std::byte{0});
            buffer exts;
            buffer selected;
            extension(exts, 43, buffer_of(3, 4));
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
        if ((quic_parameters || (!names.empty() && !configuration.alpn.empty())) && selected_alpn.empty())
        {
            reject("no common ALPN protocol", wire::alert_description::no_application_protocol);
        }

        if (configuration.tickets)
        {
            scope = resumption_scope(sni, selected_alpn, configuration, quic_parameters, ech_inner);
        }
        received_sni = sni;
        choose_psk(offer, message, dhe);
        // Without a common scheme, finalize_server_hello may still force one.
        bool signature_needed = false;
        if (!resumed)
        {
            // An iterator: MSVC's array iterators are not pointers.
            // NOLINTNEXTLINE(readability-qualified-auto)
            auto scheme = std::ranges::find_if(
                signatures,
                [&](signature_scheme s)
                { return contains(sigs, static_cast<std::uint16_t>(s)) && configuration.identity->supports(s); }
            );
            if (scheme == signatures.end())
            {
                if (!configuration.finalize_server_hello)
                {
                    reject("no common TLS signature_scheme scheme", wire::alert_description::handshake_failure);
                }
                signature_needed = true;
            }
            else
            {
                selected_signature = *scheme;
            }
        }
        auto agreement = with_peer_share([&] { return key_exchange::accept(*g, keys.at(*g)); });
        record(message);
        auto body = buffer_of(3, 3);
        std::array<std::byte, 32> random{};
        random_bytes(random);
        append(body, random);
        vector(body, 1, session_id);
        integer(body, 2, suite_id(negotiated()));
        body.push_back(std::byte{0});
        buffer ext;
        buffer key;
        extension(ext, 43, buffer_of(3, 4));
        integer(key, 2, static_cast<std::uint16_t>(*g));
        vector(key, 2, agreement.share);
        extension(ext, 51, key);
        if (resumed)
        {
            extension(ext, 41, buffer_of(0, 0));
        }
        vector(body, 2, ext);

        // The encrypted flight before CertificateVerify, which does not depend on the ServerHello.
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
        if (!received_sni.empty() && !resumed)
        {
            // RFC 6066 section 3: the server name the certificate was chosen for, acknowledged with an empty
            // extension. A resumed handshake chooses no certificate and sends none, as in TLS 1.2.
            extension(ext, 0, {});
        }
        if (!selected_alpn.empty())
        {
            alpn_extension(ext, {selected_alpn});
        }
        if (quic_parameters)
        {
            if (negotiate_parameters)
            {
                auto negotiated_parameters = negotiate_parameters(*remote_parameters);
                if (configuration.tickets && issued_ticket_parameters)
                {
                    quic_parameters = issued_ticket_parameters();
                    scope = resumption_scope(sni, selected_alpn, configuration, quic_parameters, ech_inner);
                }
                quic_parameters = std::move(negotiated_parameters);
            }
            extension(ext, 57, *quic_parameters);
        }
        buffer extensions_body;
        vector(extensions_body, 2, ext);
        std::optional<buffer> request_body;
        std::uint8_t certificate_type = 11;
        buffer certificate_body;
        if (!resumed)
        {
            if (requests_client_certificate(configuration))
            {
                request_body = certificate_request_body(configuration, {});
            }
            buffer chain;
            for (const auto& cert : configuration.identity->chain())
            {
                vector(chain, 3, cert);
                buffer cert_ext;
                if (status_requested && &cert == &configuration.identity->chain().front()
                    && !configuration.ocsp_staple.empty())
                {
                    auto status = buffer_of(1);
                    vector(status, 3, configuration.ocsp_staple);
                    extension(cert_ext, 5, status);
                }
                vector(chain, 2, cert_ext);
            }
            certificate_body = {std::byte{0}};
            vector(certificate_body, 3, chain);
            if (compress_certificate)
            {
                certificate_type = 25;
                certificate_body = cached_compressed_certificate(*compress_certificate, certificate_body);
            }
        }

        // The hook may select a different offered key share in the final ServerHello.
        exchange_group = *g;
        if (configuration.finalize_server_hello)
        {
            auto hello = framed(2, body);
            finalize_server_hello(
                hello,
                agreement,
                *g,
                keys,
                offered,
                {{8, 4 + extensions_body.size()}},
                request_body ? 4 + request_body->size() : 0,
                {certificate_type, 4 + certificate_body.size()},
                signature_needed
            );
            body.assign(hello.begin() + 4, hello.end());
        }
        if (ech_inner)
        {
            confirm_server_hello(body, 2 + 24, false);
        }
        flight result;
        result.push_back(emit(encryption_level::initial, 2, body));
        handshake_keys(std::move(agreement.secret));

        result.push_back(emit(encryption_level::handshake, 8, extensions_body));
        if (!resumed)
        {
            if (request_body)
            {
                result.push_back(emit(encryption_level::handshake, 13, *request_body));
            }
            result.push_back(emit(encryption_level::handshake, certificate_type, certificate_body));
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
            state = early_accepted && !quic_parameters ? phase::early_end : phase::client_finished;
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
            // RFC 8446 section 4.1.4.
            reject("repeated HelloRetryRequest", wire::alert_description::unexpected_message);
        }
        if (!server_hello_has_versions(message))
        {
            // RFC 8446 section 4.2.1: without supported_versions the server chose TLS 1.2 or older, which this client
            // did not offer.
            reject("TLS server selected a version below 1.3", wire::alert_description::protocol_version);
        }
        if (!equal(hello.vector(1), session_id))
        {
            reject("TLS session ID mismatch", wire::alert_description::illegal_parameter);
        }
        auto id = hello.integer(2);
        auto selected = std::ranges::find_if(suites, [id](cipher c) { return suite_id(c) == id; });
        if (selected == suites.end())
        {
            // A template may offer TLS 1.3 suites that PACE cannot negotiate. A TLS 1.2 suite is never valid here.
            if ((id >> 8) == 0x13 && contains(offered_suites, id))
            {
                reject("unsupported TLS ServerHello cipher", wire::alert_description::handshake_failure);
            }
            reject("invalid TLS ServerHello cipher", wire::alert_description::illegal_parameter);
        }
        if (hello.integer(1) != 0)
        {
            reject("invalid TLS ServerHello compression", wire::alert_description::illegal_parameter);
        }
        if (retried && suite != *selected)
        {
            reject("TLS cipher changed after retry", wire::alert_description::illegal_parameter);
        }
        suite = *selected;
        std::optional<std::size_t> hrr_signal;
        named_group selected_group = named_group::x25519; // Replaced by the ServerHello key share.
        bytes remote;
        bool key_share = false;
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
                    selected_group = static_cast<named_group>(ext.integer(2));
                    if (retry)
                    {
                        const auto code = static_cast<std::uint16_t>(selected_group);
                        if (has_share(selected_group) || !contains(offered_groups, code))
                        {
                            reject("invalid TLS retry group", wire::alert_description::illegal_parameter);
                        }
                        // A template may offer groups that PACE does not implement.
                        if (!contains(groups, selected_group))
                        {
                            reject("unsupported TLS retry group", wire::alert_description::handshake_failure);
                        }
                        retry_group = selected_group;
                    }
                    else
                    {
                        remote = ext.vector(2);
                        key_share = true;
                    }
                }
                else if (!retry && type == 41)
                {
                    if (!offered_psk || ext.integer(2) != 0
                        || algorithm() != suite_hash(resumed_ticket(configuration).cipher_suite))
                    {
                        reject("server selected unoffered PSK");
                    }
                    resumed = true;
                    peer_chain = resumed_ticket(configuration).chain;
                    peer_ocsp = resumed_ticket(configuration).ocsp;
                }
                else if (retry && type == 0xfe0d && offered_ech)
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
            if (!tls13)
            {
                reject("TLS retry request without TLS 1.3");
            }
            if (!retry_group && cookie.empty())
            {
                // RFC 8446 section 4.1.4: a retry request that would not change the ClientHello.
                reject("empty TLS retry request", wire::alert_description::illegal_parameter);
            }
            if (retry_group)
            {
                shares.clear();
                x25519_from_hybrid = false;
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
        if (tls13 && !key_share)
        {
            // PACE offers PSKs only with psk_dhe_ke, so every TLS 1.3 ServerHello carries a key share.
            reject("TLS ServerHello without key_share", wire::alert_description::missing_extension);
        }
        if (!tls13 || !has_share(selected_group))
        {
            reject("invalid TLS ServerHello parameters", wire::alert_description::illegal_parameter);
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
        auto shared = with_peer_share([&] { return agree(selected_group, remote); });
        exchange_group = selected_group;
        shares.clear();
        x25519_from_hybrid = false;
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
                if (type != 0 && type == alps_type)
                {
                    // The server's ALPS settings are not used; the client answers with its own.
                    alps_negotiated = true;
                    return;
                }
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
                        if (offered_sni.empty())
                        {
                            reject(
                                "unsolicited TLS SNI acknowledgement",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        if (!value.empty())
                        {
                            reject("invalid SNI acknowledgement");
                        }
                        break;
                    case 16:
                    {
                        auto names = protocols(value);
                        if (configuration.alpn.empty())
                        {
                            reject("unsolicited TLS ALPN", wire::alert_description::unsupported_extension);
                        }
                        if (names.size() != 1 || !contains(configuration.alpn, names.front()))
                        {
                            reject("TLS ALPN selection was not offered", wire::alert_description::illegal_parameter);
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
                        if (!early_offered || !resumed || retried || !value.empty())
                        {
                            reject(
                                "unsolicited TLS early data acknowledgement",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        // The server now reads early data keys, which also protect an alert until EndOfEarlyData.
                        early_accepted = true;
                        if (negotiated() != resumed_ticket(configuration).cipher_suite)
                        {
                            // RFC 8446 section 4.2.10: early data needs the ticket's cipher suite.
                            reject(
                                "TLS early data accepted with another cipher",
                                wire::alert_description::illegal_parameter
                            );
                        }
                        break;
                    case 0xfe0d:
                        if (!offered_ech)
                        {
                            reject("unsolicited TLS ECH retry_configs", wire::alert_description::unsupported_extension);
                        }
                        if (ech && !ech_rejected)
                        {
                            // RFC 9849 section 6.1.4.
                            reject(
                                "ECH retry_configs after acceptance",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        select_ech(value);
                        if (ech_rejected)
                        {
                            retry_configs = copy(value);
                        }
                        break;
                    case 57:
                        if (!quic_parameters)
                        {
                            reject(
                                "unsolicited QUIC transport parameters",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        remote_parameters = copy(value);
                        break;
                    default:
                        if (!contains(uninterpreted_extensions, type))
                        {
                            reject(
                                "unsolicited TLS EncryptedExtensions",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        // An answer to an extension PACE sends without interpreting, such as trust_anchors.
                        break;
                }
            }
        );
        if (alps_negotiated && !contains(alps_protocols, selected_alpn))
        {
            reject("unsolicited TLS application settings", wire::alert_description::unsupported_extension);
        }
        if (early_accepted && selected_alpn != resumed_ticket(configuration).alpn)
        {
            reject("early data ALPN changed");
        }
        if (quic_parameters && (!remote_parameters || selected_alpn.empty()))
        {
            reject("missing QUIC transport parameters or ALPN");
        }
    }

    void accept_certificate(reader& in)
    {
        buffer delegation;
        wire::read_certificate_message(
            in,
            {offered_status,
             configuration.request_ocsp,
             offered_timestamps,
             !offered_delegation.empty(),
             uninterpreted_extensions},
            peer_chain,
            peer_ocsp,
            &delegation
        );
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
                crypto::provider_access::verify_server(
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
        if (!delegation.empty())
        {
            peer_delegation = verify_delegated_credential(
                delegation,
                peer_leaf.get(),
                peer_chain.front(),
                offered_signatures,
                offered_delegation,
                signatures,
                std::chrono::system_clock::now()
            );
        }
    }

    void send_client_certificate(
        flight& output,
        const certificate_request_fields& request,
        encryption_level level = encryption_level::handshake,
        bool decline = false
    )
    {
        auto selected = decline ? std::nullopt : choose_client_certificate(configuration, request.view(), signatures);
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
        output.push_back(emit(level, 11, body));
        if (selected)
        {
            body.clear();
            integer(body, 2, static_cast<std::uint16_t>(selected->scheme));
            vector(body, 2, selected->identity->sign(selected->scheme, signed_message(true)));
            output.push_back(emit(level, 15, body));
        }
    }

    // RFC 8446 section 4.4.1: each post-handshake exchange hashes its own messages after the handshake transcript.
    void start_post_handshake_transcript()
    {
        running_hash = copy_transcript_hash(post_handshake_base.get());
        hashed_bytes = 0;
    }

    bool post_handshake_usable() const noexcept
    {
        // RFC 8740 section 3: never on HTTP/2.
        return state == phase::connected && post_handshake_base && selected_alpn != "h2";
    }

    handshake_message request_client_certificate(bool required)
    {
        if (client_side || !post_handshake_usable() || post_handshake)
        {
            throw std::logic_error(
                client_side      ? "only a TLS server requests client certificates"
                : post_handshake ? "a TLS client certificate request is already pending"
                                 : "TLS post-handshake authentication is unavailable on this connection"
            );
        }
        auto& exchange = post_handshake.emplace();
        exchange.required = required;
        // RFC 8446 section 4.3.2: unique within the connection.
        const auto sequence = ++post_handshake_requests;
        integer(exchange.context, 4, static_cast<std::uint32_t>(sequence >> 32));
        integer(exchange.context, 4, static_cast<std::uint32_t>(sequence));
        auto body = certificate_request_body(configuration, exchange.context);
        start_post_handshake_transcript();
        return emit(encryption_level::application, 13, body);
    }

    // The client's answer to a post-handshake CertificateRequest, finished with its current application traffic
    // secret.
    flight answer_certificate_request(bytes message, reader& in, bytes client_secret)
    {
        if (!post_handshake_base)
        {
            reject("unsolicited post-handshake TLS CertificateRequest", wire::alert_description::unexpected_message);
        }
        if (selected_alpn == "h2")
        {
            reject("TLS post-handshake authentication on HTTP/2", wire::alert_description::unexpected_message);
        }
        const auto request = read_certificate_request13(in, true);
        start_post_handshake_transcript();
        record(message);
        flight output;
        // Offered by a ClientHello template only: decline with an empty Certificate.
        send_client_certificate(output, request, encryption_level::application, !configuration.post_handshake_auth);
        output.push_back(emit(encryption_level::application, 20, finished(client_secret)));
        running_hash.reset();
        return output;
    }

    // `exchange` is *post_handshake, which the Finished clears.
    void accept_client_authentication(
        post_handshake_exchange& exchange,
        std::uint8_t type,
        bytes message,
        reader& in,
        bytes client_secret
    )
    {
        using step = post_handshake_exchange::step;
        if (exchange.next == step::certificate && type == 11)
        {
            buffer ignored;
            wire::read_certificate_message(in, {}, exchange.chain, ignored, nullptr, exchange.context);
            if (exchange.chain.empty())
            {
                if (exchange.required)
                {
                    reject("client certificate required", wire::alert_description::certificate_required);
                }
                exchange.next = step::finished;
            }
            else
            {
                exchange.leaf = parse_peer_leaf(exchange.chain);
                authenticate_client(configuration, exchange.chain, exchange.leaf.get());
                exchange.next = step::certificate_verify;
            }
            record(message);
        }
        else if (exchange.next == step::certificate_verify && type == 15)
        {
            auto scheme = static_cast<signature_scheme>(in.integer(2));
            auto sig = in.vector(2);
            in.end();
            if (!contains(signatures, scheme))
            {
                reject("unoffered TLS CertificateVerify scheme", wire::alert_description::illegal_parameter);
            }
            if (!crypto::detail::verify_handshake_signature(
                    exchange.leaf.get(),
                    scheme,
                    signed_message(true),
                    sig,
                    false
                ))
            {
                reject("invalid TLS CertificateVerify", wire::alert_description::decrypt_error);
            }
            exchange.next = step::finished;
            record(message);
        }
        else if (exchange.next == step::finished && type == 20)
        {
            if (message.size() != 4 + hash_size(algorithm()))
            {
                reject("invalid TLS Finished length");
            }
            if (!equal(message.subspan(4), finished(client_secret)))
            {
                reject("invalid TLS Finished", wire::alert_description::decrypt_error);
            }
            peer_chain = std::move(exchange.chain);
            running_hash.reset();
            post_handshake.reset();
        }
        else
        {
            reject("unexpected TLS post-handshake message", wire::alert_description::unexpected_message);
        }
    }

    flight receive_post_handshake(bytes message, bytes client_secret)
    {
        reader frame(message);
        const auto type = static_cast<std::uint8_t>(frame.integer(1));
        reader in(frame.vector(3));
        frame.end();
        if (state != phase::connected || message.size() > handshake_message_limit(type))
        {
            reject("unexpected TLS post-handshake message", wire::alert_description::unexpected_message);
        }
        if (client_side && type == 13)
        {
            return answer_certificate_request(message, in, client_secret);
        }
        if (!client_side && post_handshake)
        {
            accept_client_authentication(*post_handshake, type, message, in, client_secret);
            return {};
        }
        reject("unexpected TLS post-handshake message", wire::alert_description::unexpected_message);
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
        if (state == phase::early_end && type == 5 && level == encryption_level::early_data)
        {
            in.end(); // EndOfEarlyData has an empty body.
            record(message);
            state = phase::client_finished;
            return {};
        }
        const bool initial = state == phase::client_hello || state == phase::server_hello;
        if (message.size() > handshake_message_limit(type))
        {
            reject("TLS handshake message too large");
        }
        if (level != (initial ? encryption_level::initial : encryption_level::handshake))
        {
            // A message under the wrong keys, such as anything but EndOfEarlyData under early data keys.
            reject("TLS handshake message at the wrong encryption level", wire::alert_description::unexpected_message);
        }
        if (state == phase::client_hello && type == 1)
        {
            if (frontend)
            {
                auto inner = opened_hello ? std::move(opened_inner) : frontend->open(message);
                opened_hello = false;
                opened_inner.reset();
                if (inner)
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
        else if (client_side && state == phase::certificate && type == 25)
        {
            if (offered_codecs.empty())
            {
                reject("unsolicited TLS CompressedCertificate", wire::alert_description::unexpected_message);
            }
            auto uncompressed = decompress_certificate(in, offered_codecs);
            reader certificate(uncompressed);
            accept_certificate(certificate);
            state = phase::certificate_verify;
        }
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
            wire::read_certificate_message(in, {}, peer_chain, peer_ocsp);
            if (peer_chain.empty())
            {
                if (configuration.client_auth == client_authentication::require)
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
            auto scheme = static_cast<signature_scheme>(in.integer(2));
            auto sig = in.vector(2);
            in.end();
            // RFC 9345 section 4.1.3: with a delegated credential, its key signs with its scheme, which the
            // client offered in delegated_credentials.
            if (client_side
                && (peer_delegation ? static_cast<std::uint16_t>(scheme) != peer_delegation->scheme
                                    : !contains(offered_signatures, static_cast<std::uint16_t>(scheme))
                                          && !contains(configuration.unoffered_signature_schemes, scheme)))
            {
                reject("unoffered TLS CertificateVerify scheme", wire::alert_description::illegal_parameter);
            }
            if (!contains(signatures, scheme))
            {
                reject("unsupported TLS CertificateVerify scheme", wire::alert_description::handshake_failure);
            }
            const bool verified = client_side && peer_delegation ? crypto::detail::verify_peer_spki_signature(
                                                                       peer_delegation->public_key,
                                                                       scheme,
                                                                       signed_message(!client_side),
                                                                       sig
                                                                   )
                                                                 : crypto::detail::verify_handshake_signature(
                                                                       peer_leaf.get(),
                                                                       scheme,
                                                                       signed_message(!client_side),
                                                                       sig,
                                                                       false
                                                                   );
            if (!verified)
            {
                reject("invalid TLS CertificateVerify", wire::alert_description::decrypt_error);
            }
            peer_signature = scheme;
            crypto::detail::recycle_leaf(std::move(peer_leaf), peer_chain.front());
            state = client_side ? phase::server_finished : phase::client_finished;
        }
        else if ((state == phase::server_finished || state == phase::client_finished) && type == 20)
        {
            if (message.size() != 4 + hash_size(algorithm()))
            {
                reject("invalid TLS Finished length"); // RFC 8446 section 4.4.4: Hash.length bytes.
            }
            if (!equal(message.subspan(4), finished(client_side ? server_hs : client_hs)))
            {
                reject("invalid TLS Finished", wire::alert_description::decrypt_error);
            }
            if (ech_rejected)
            {
                throw ech_retry_error(std::move(retry_configs));
            }
            record(message);
            state = phase::connected;
            if (client_side)
            {
                application_keys();
                flight output;
                if (early_accepted && !quic_parameters)
                {
                    output.push_back(emit(encryption_level::early_data, 5, {}));
                }
                if (alps_negotiated)
                {
                    buffer settings;
                    extension(settings, alps_type, alps_settings);
                    buffer body;
                    vector(body, 2, settings);
                    output.push_back(emit(encryption_level::handshake, 8, body));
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
                if (auto ticket = issue_ticket())
                {
                    return {std::move(*ticket)};
                }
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

handshake13 handshake13::client(config configuration, std::string name, std::vector<std::byte> quic_parameters)
{
    return handshake13(
        std::make_unique<implementation>(std::move(configuration), true, std::move(name), std::move(quic_parameters))
    );
}

handshake13 handshake13::server(config configuration)
{
    return handshake13(std::make_unique<implementation>(std::move(configuration), false, std::string{}));
}

handshake13 handshake13::server(
    config configuration,
    std::vector<std::byte> quic_parameters,
    transport_parameters_callback negotiate,
    std::function<std::vector<std::byte>()> issued_ticket_parameters
)
{
    auto impl =
        std::make_unique<implementation>(std::move(configuration), false, std::string{}, std::move(quic_parameters));
    impl->issued_ticket_parameters = std::move(issued_ticket_parameters);
    impl->negotiate_parameters = std::move(negotiate);
    return handshake13(std::move(impl));
}

void handshake13::continue_tls12(detail::handshake12& fallback, bytes client_hello)
{
    fallback.use_client_hello(client_hello, std::move(impl_->authentication));
}

void handshake13::offer_tls12_fallback()
{
    impl_->offer_tls12 = true;
}

void handshake13::adopt_ech_frontend(ech_frontend frontend, std::optional<buffer> inner)
{
    if (impl_->client_side || impl_->state != phase::client_hello)
    {
        throw std::logic_error("TLS ECH frontend adopted after the first ClientHello");
    }
    impl_->frontend.emplace(std::move(frontend));
    impl_->opened_hello = true;
    impl_->opened_inner = std::move(inner);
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
    return impl_ && impl_->state != phase::failed && !impl_->client_hs.empty();
}

bool handshake13::connected() const noexcept
{
    return impl_ && impl_->state == phase::connected;
}

bool handshake13::resumed() const noexcept
{
    return impl_ && impl_->resumed;
}

std::optional<negotiated_parameters> handshake13::negotiated() const noexcept
{
    if (!connected() || !impl_->suite)
    {
        return std::nullopt;
    }
    return negotiated_parameters{
        protocol_version::tls13,
        suite_id(*impl_->suite),
        impl_->exchange_group,
        impl_->peer_signature,
    };
}

bool handshake13::early_data_offered() const noexcept
{
    return impl_
           && (impl_->early_offered || (impl_->rejected_early_before_retry && impl_->state == phase::client_hello));
}

std::uint16_t handshake13::peer_record_limit() const noexcept
{
    return impl_ ? impl_->peer_limit : 0;
}

std::size_t handshake13::peer_message_limit(unsigned type) const noexcept
{
    if (!impl_ || impl_->client_side)
    {
        return wire::handshake_message_limit(type);
    }
    // A server takes a certificate chain only when it asked for one, in the handshake or after it. Nothing else a
    // client sends comes near the ClientHello cap, and a client that has not authenticated may make it buffer no
    // more.
    const auto& exchange = impl_->post_handshake;
    const bool requested = impl_->state == phase::client_certificate
                           || (exchange && exchange->next == post_handshake_exchange::step::certificate);
    return type == 11 && requested ? wire::handshake_size_limit : wire::hello_size_limit;
}

bool handshake13::ech_accepted() const noexcept
{
    return connected() && (impl_->client_side ? impl_->ech.has_value() && !impl_->ech_rejected : impl_->ech_inner);
}

bool handshake13::hello_retried() const noexcept
{
    return impl_ && impl_->retried;
}

bool handshake13::early_data_accepted() const noexcept
{
    return impl_ && impl_->early_accepted;
}

std::uint32_t handshake13::early_data_limit() const noexcept
{
    return impl_ ? impl_->early_limit : 0;
}

crypto::cipher handshake13::cipher_suite() const
{
    if (impl_->suite)
    {
        return *impl_->suite;
    }
    if (impl_->offered_psk)
    {
        return resumed_ticket(impl_->configuration).cipher_suite;
    }
    throw std::logic_error("no negotiated TLS cipher");
}

std::span<const std::byte> handshake13::traffic_secret(encryption_level level, crypto::direction direction) const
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
    if (!impl_)
    {
        return {};
    }
    return impl_->client_side ? impl_->offered_sni : impl_->received_sni;
}

std::string_view handshake13::selected_protocol() const noexcept
{
    return impl_ ? std::string_view(impl_->selected_alpn) : std::string_view{};
}

bool handshake13::post_handshake_auth_available() const noexcept
{
    return impl_ && !impl_->client_side && impl_->post_handshake_usable() && !impl_->post_handshake;
}

handshake_message handshake13::request_client_certificate(bool required)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS handshake");
    }
    return impl_->request_client_certificate(required);
}

flight handshake13::receive_post_handshake(bytes message, bytes client_secret)
{
    try
    {
        return impl_->receive_post_handshake(message, client_secret);
    }
    catch (...)
    {
        impl_->state = phase::failed;
        throw;
    }
}

bool handshake13::client_certificate_pending() const noexcept
{
    return impl_ && impl_->post_handshake.has_value();
}

bool handshake13::client_certificate_answer_started() const noexcept
{
    return impl_ && impl_->post_handshake && impl_->post_handshake->next != post_handshake_exchange::step::certificate;
}

std::vector<flight_record> handshake13::take_flight_layout() noexcept
{
    return impl_ ? std::exchange(impl_->flight_layout, {}) : std::vector<flight_record>{};
}

std::vector<std::size_t> handshake13::take_padding_records(bool after_client_finished) noexcept
{
    if (!impl_)
    {
        return {};
    }
    return std::exchange(
        after_client_finished ? impl_->padding_after_client_finished : impl_->padding_after_finished,
        {}
    );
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

std::optional<std::span<const std::byte>> handshake13::received_quic_parameters() const noexcept
{
    if (!impl_ || !impl_->remote_parameters || impl_->state == phase::failed)
    {
        return std::nullopt;
    }
    return std::span<const std::byte>(*impl_->remote_parameters);
}

std::span<const std::byte> handshake13::peer_quic_parameters() const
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
