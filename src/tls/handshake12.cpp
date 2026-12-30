#include "tls/handshake12.hpp"

#include "crypto/cleanse.hpp"
#include "crypto/provider_access.hpp"
#include "tls/configuration.hpp"
#include "tls/resumption.hpp"

#include <utility>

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
enum class step
{
    start,
    client_hello,
    server_hello,
    certificate,
    certificate_status,
    server_key,
    server_done,
    client_certificate,
    client_key,
    client_certificate_verify,
    ccs,
    finished,
    connected
};

struct suite12
{
    std::uint16_t id;
    cipher aead;
    bool rsa;
};

constexpr std::array suites12{
    suite12{0xc02b, cipher::aes_128_gcm, false},
    suite12{0xc02f, cipher::aes_128_gcm, true},
    suite12{0xc02c, cipher::aes_256_gcm, false},
    suite12{0xc030, cipher::aes_256_gcm, true},
    suite12{0xcca9, cipher::chacha20_poly1305, false},
    suite12{0xcca8, cipher::chacha20_poly1305, true}
};
constexpr std::array groups12{named_group::x25519, named_group::p256, named_group::p384};
constexpr std::array sigs12{
    signature_scheme::ecdsa_p256_sha256,
    signature_scheme::ecdsa_p384_sha384,
    signature_scheme::ed25519,
    signature_scheme::rsa_pss_rsae_sha256,
    signature_scheme::rsa_pss_rsae_sha384,
    signature_scheme::rsa_pss_pss_sha256,
    signature_scheme::rsa_pss_pss_sha384,
    signature_scheme::rsa_pkcs1_sha256,
    signature_scheme::rsa_pkcs1_sha384
};

bool rsa_scheme(signature_scheme s)
{
    return s != signature_scheme::ecdsa_p256_sha256 && s != signature_scheme::ecdsa_p384_sha384
           && s != signature_scheme::ed25519;
}

buffer clear_record(content_type type, bytes payload)
{
    auto out = buffer_of(type, 3, 3);
    vector(out, 2, payload);
    return out;
}
} // namespace

struct handshake12::implementation
{
    config configuration;
    bool client;
    std::string peer_name, selected_alpn, sni;
    step state;
    std::array<std::byte, 32> client_random{}, server_random{};
    const suite12* suite{};
    std::optional<named_group> exchange_group;
    std::optional<signature_scheme> peer_signature;
    signature_scheme scheme = signature_scheme::ecdsa_p256_sha256; // Chosen during negotiation.
    std::optional<key_exchange> key;
    certificate_chain chain;
    resumable_authentication authentication;
    crypto::detail::parsed_certificate peer_leaf{nullptr, X509_free};
    buffer transcript, sid, scope, peer_ocsp;
    secret_buffer agreed, master;
    bool staple = false;
    bool resumed = false, ticket_requested = false, ticket_promised = false;
    // On a server, the ticket_time() of the full handshake whose session this connection carries on, and the lifetime
    // of the ticket it issues.
    std::uint64_t authenticated = 0;
    std::chrono::seconds ticket_lifetime{};
    // What the client's ClientHello offered. A fingerprint template may offer more than PACE negotiates.
    std::vector<std::uint16_t> offered_suites, offered_groups, offered_signatures;
    bool offered_status = false, offered_timestamps = false, offered_resumption = false;
    std::shared_ptr<session_ticket> pending_ticket;
    detail::ticket_state* pending_state = nullptr;
    std::optional<record_protection> read, write;
    std::uint16_t peer_limit = 0;
    bool read_encrypted = false, write_encrypted = false;

    // The TLS 1.2 ECDHE groups config::groups allows, in its order; all of them when it is empty.
    std::vector<named_group> allowed_groups() const
    {
        if (configuration.groups.empty())
        {
            return {groups12.begin(), groups12.end()};
        }
        std::vector<named_group> result;
        std::ranges::copy_if(
            configuration.groups,
            std::back_inserter(result),
            [](named_group g) { return contains(groups12, g); }
        );
        return result;
    }

    implementation(config value, bool is_client, std::string name)
        : configuration(std::move(value))
        , client(is_client)
        , peer_name(std::move(name))
        , state(client ? step::start : step::client_hello)
    {
        validate_record_limit(configuration.record_size_limit);
        if (allowed_groups().empty())
        {
            throw std::invalid_argument("unsupported TLS 1.2 group");
        }
        if (!configuration.ech_configs.empty() || !configuration.decryption_keys.empty() || configuration.ech_backend)
        {
            throw std::invalid_argument("ECH and QUIC require TLS 1.3");
        }
        if (client)
        {
            if ((peer_name.empty() && peer_name_required(configuration)) || peer_name.size() > 253
                || peer_name.starts_with('.') || peer_name.find('\0') != std::string::npos)
            {
                throw std::invalid_argument("TLS client requires a peer identity");
            }
            sni = client_sni(configuration, peer_name);
            prepare_verification(configuration, false);
        }
        else if (!configuration.identity && !configuration.select_identity && configuration.server_names.empty())
        {
            throw std::invalid_argument("TLS server requires credentials");
        }
        else if (requests_client_certificate(configuration))
        {
            prepare_verification(configuration, true);
            configuration.tickets.reset();
        }
        for (const auto& name : configuration.alpn)
        {
            if (name.empty() || name.size() > 255)
            {
                throw std::invalid_argument("invalid TLS ALPN name");
            }
        }
    }

    ~implementation()
    {
        erase(agreed);
        erase(master);
    }

    void record(bytes message)
    {
        if (message.size() > handshake_size_limit - transcript.size())
        {
            reject("TLS handshake exceeds local size limit");
        }
        append(transcript, message);
    }

    buffer encode(content_type type, bytes data)
    {
        if (!write_encrypted)
        {
            return clear_record(type, data);
        }
        if (!write)
        {
            throw std::logic_error("TLS 1.2 write keys not derived");
        }
        return write->seal(type, data);
    }

    void emit(buffer& out, std::uint8_t type, bytes body)
    {
        auto message = framed(type, body);
        record(message);
        bytes remaining = message;
        while (!remaining.empty())
        {
            auto piece = remaining.first(
                std::min<std::size_t>(remaining.size(), write_encrypted && peer_limit ? peer_limit : 16384)
            );
            append(out, encode(content_type::handshake, piece));
            remaining = remaining.subspan(piece.size());
        }
    }

    hash algorithm() const
    {
        return suite->aead == cipher::aes_256_gcm ? hash::sha384 : hash::sha256;
    }

    void derive_keys()
    {
        if (!resumed)
        {
            master = tls12_prf(algorithm(), agreed, "extended master secret", digest(algorithm(), transcript), 48);
        }
        log_secret(configuration, "CLIENT_RANDOM", client_random, master);
        erase(agreed);
        agreed.clear();
        buffer seed = copy(server_random);
        append(seed, client_random);
        auto k = key_size(suite->aead);
        auto iv = suite->aead == cipher::chacha20_poly1305 ? 12u : 4u;
        auto block = tls12_prf(algorithm(), master, "key expansion", seed, 2 * (k + iv));
        cleanse clean(block);
        bytes keys = block;
        auto ck = keys.first(k);
        auto sk = keys.subspan(k, k);
        auto civ = keys.subspan(2 * k, iv);
        auto siv = keys.last(iv);
        read.emplace(record_protection::tls12(suite->aead, direction::decrypt, client ? sk : ck, client ? siv : civ));
        write.emplace(record_protection::tls12(suite->aead, direction::encrypt, client ? ck : sk, client ? civ : siv));
    }

    secret_buffer finished(bool from_client) const
    {
        return tls12_prf(
            algorithm(),
            master,
            from_client ? "client finished" : "server finished",
            digest(algorithm(), transcript),
            12
        );
    }

    void finish_flight(buffer& out)
    {
        append(out, clear_record(content_type::change_cipher_spec, buffer_of(1)));
        write_encrypted = true;
        emit(out, 20, finished(client));
    }

    void issue_ticket(buffer& out)
    {
        if (!resumed)
        {
            authenticated = ticket_time(*configuration.tickets);
            ticket_lifetime = configuration.tickets->lifetime();
        }
        buffer body;
        integer(body, 4, ticket_lifetime.count());
        auto claims = buffer_of(tls12_ticket_claims);
        append(claims, scope);
        integer(claims, 2, suite->id);
        integer(claims, 4, authenticated >> 32);
        integer(claims, 4, static_cast<std::uint32_t>(authenticated));
        append(claims, master);
        cleanse clean(claims);
        vector(body, 2, detail::ticket_keys_access::seal(*configuration.tickets, claims));
        emit(out, 4, body);
    }

    bool restore(bytes identity)
    {
        auto claims = detail::ticket_keys_access::open(*configuration.tickets, identity);
        if (!claims)
        {
            return false;
        }
        cleanse clean(*claims);
        reader t(*claims);
        if (t.integer(1) != tls12_ticket_claims || !equal(t.take(32), scope) || t.integer(2) != suite->id)
        {
            return false;
        }
        // The ticket lives one lifetime from the full handshake its session started with, however often it was
        // reissued since.
        std::uint64_t since = std::uint64_t{t.integer(4)} << 32;
        since |= t.integer(4);
        auto now = ticket_time(*configuration.tickets);
        if (since > now || now - since >= static_cast<std::uint64_t>(configuration.tickets->lifetime().count()) * 1000)
        {
            return false;
        }
        const auto restored = t.take(48);
        master.assign(restored);
        t.end();
        authenticated = since;
        return true;
    }

    buffer start()
    {
        if (state != step::start)
        {
            throw std::logic_error("TLS client already started or unavailable");
        }
        auto body = buffer_of(3, 3);
        random_bytes(client_random);
        append(body, client_random);
        if (usable_tls12_ticket(configuration, peer_name, authentication))
        {
            sid.resize(32);
            random_bytes(sid);
        }
        vector(body, 1, sid);
        buffer suites;
        for (const auto& s : suites12)
        {
            integer(suites, 2, s.id);
        }
        vector(body, 2, suites);
        append(body, buffer_of(1, 0));
        buffer ext;
        const bool ticket = configuration.on_ticket || !sid.empty();
        if (ticket)
        {
            extension(ext, 35, sid.empty() ? bytes{} : bytes(resumed_ticket(configuration).identity));
        }
        extension(ext, 23, {});
        extension(ext, 0xff01, buffer_of(0));
        algorithm_extension(ext, 10, allowed_groups());
        algorithm_extension(ext, 13, sigs12);
        if (configuration.request_ocsp)
        {
            extension(ext, 5, buffer_of(1, 0, 0, 0, 0));
        }
        offer_record_limit(ext, std::min<std::uint16_t>(16384, configuration.record_size_limit));
        extension(ext, 11, buffer_of(1, 0));
        if (!sni.empty())
        {
            auto name = buffer_of(0);
            buffer names;
            vector(name, 2, text(sni));
            vector(names, 2, name);
            extension(ext, 0, names);
        }
        alpn_extension(ext, configuration.alpn);
        vector(body, 2, ext);
        state = step::server_hello;
        buffer out;
        emit(out, 1, body);
        learn_offer(framed(1, body));
        return out;
    }

    // Record what a client's own ClientHello offered, so that server choices outside it are rejected.
    void learn_offer(bytes message)
    {
        reader frame(message);
        frame.take(4 + 2 + 32);
        frame.vector(1);
        offered_suites = list16(frame.vector(2));
        frame.vector(1);
        if (frame.empty())
        {
            return;
        }
        extensions(
            frame,
            [&](std::uint16_t type, bytes value)
            {
                reader ext(value);
                switch (type)
                {
                    case 5:
                        offered_status = true;
                        break;
                    case 18:
                        offered_timestamps = true;
                        break;
                    case 35:
                        ticket_requested = true;
                        offered_resumption = !value.empty() && !sid.empty();
                        break;
                    case 10:
                        offered_groups = list16(ext.vector(2));
                        break;
                    case 13:
                        offered_signatures = list16(ext.vector(2));
                        break;
                    default:
                        break;
                }
            }
        );
    }

    buffer signed_params(bytes parameters) const
    {
        buffer result = copy(client_random);
        append(result, server_random);
        append(result, parameters);
        return result;
    }

    void client_hello(reader& in, buffer& out, bytes message)
    {
        if (in.integer(2) != 0x0303)
        {
            reject("TLS 1.2 required", wire::alert_description::protocol_version);
        }
        std::ranges::copy(in.take(32), client_random.begin());
        sid = copy(in.vector(1));
        if (sid.size() > 32)
        {
            reject("invalid TLS session ID");
        }
        auto suites = list16(in.vector(2));
        if (!contains(in.vector(1), std::byte{0}))
        {
            reject("TLS compression unsupported");
        }
        bytes offered_ticket;
        bool ems = false;
        bool secure_renegotiation = contains(suites, 0x00ff);
        bool point_formats = false;
        bool status_requested = false;
        std::vector<std::uint16_t> supported;
        std::vector<std::uint16_t> algorithms;
        std::vector<std::string> names;
        extensions(
            in,
            [&](std::uint16_t t, bytes v)
            {
                reader ext(v);
                switch (t)
                {
                    case 5:
                        if (ext.integer(1) != 1)
                        {
                            return;
                        }
                        ext.vector(2);
                        ext.vector(2);
                        status_requested = true;
                        break;
                    case 28:
                        peer_limit = record_limit(v, 16384, true);
                        return;
                    case 35:
                        ticket_requested = true;
                        offered_ticket = v;
                        return;
                    case 0:
                        sni = tls::server_name(v);
                        return;
                    case 23:
                        ems = true;
                        break;
                    case 0xff01:
                        if (!ext.vector(1).empty())
                        {
                            reject("TLS renegotiation unsupported");
                        }
                        secure_renegotiation = true;
                        break;
                    case 10:
                        supported = list16(ext.vector(2));
                        break;
                    case 13:
                        algorithms = list16(ext.vector(2));
                        break;
                    case 11:
                        point_formats = contains(ext.vector(1), std::byte{0});
                        if (!point_formats)
                        {
                            reject("unsupported TLS point format");
                        }
                        break;
                    case 16:
                        names = protocols(v);
                        return;
                    case 43:
                        if (!contains(list16(ext.vector(1)), 0x0303))
                        {
                            reject("TLS 1.2 not offered", wire::alert_description::protocol_version);
                        }
                        break;
                    default:
                        return;
                }
                ext.end();
            }
        );
        if (const auto* selected = select_server_name(configuration, sni))
        {
            auto next = *selected;
            if (next.version == protocol_version::tls13)
            {
                reject("TLS virtual host requires TLS 1.3", wire::alert_description::protocol_version);
            }
            next.record_size_limit = configuration.record_size_limit;
            if (requests_client_certificate(next))
            {
                prepare_verification(next, true);
                next.tickets.reset();
            }
            configuration = std::move(next);
        }
        staple = status_requested && !configuration.ocsp_staple.empty();
        if (!ems || !secure_renegotiation)
        {
            reject("TLS 1.2 requires EMS and secure renegotiation indication");
        }
        // An iterator: MSVC's array iterators are not pointers.
        // NOLINTNEXTLINE(readability-qualified-auto)
        const auto allowed = allowed_groups();
        auto g = std::ranges::find_if(
            allowed,
            [&](named_group value)
            { return supported.empty() || contains(supported, static_cast<std::uint16_t>(value)); }
        );
        if (g == allowed.end())
        {
            reject("no common ECDHE group", wire::alert_description::handshake_failure);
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
        choose_cipher(
            configuration.cipher_order,
            suites12,
            suites,
            &suite12::id,
            [&](const suite12& candidate)
            {
                // An iterator: MSVC's array iterators are not pointers.
                // NOLINTNEXTLINE(readability-qualified-auto)
                auto selected = std::ranges::find_if(
                    sigs12,
                    [&](signature_scheme s)
                    {
                        bool certificate_group =
                            supported.empty()
                            || ((s != signature_scheme::ecdsa_p256_sha256
                                 || contains(supported, static_cast<std::uint16_t>(named_group::p256)))
                                && (s != signature_scheme::ecdsa_p384_sha384
                                    || contains(supported, static_cast<std::uint16_t>(named_group::p384))));
                        return certificate_group && rsa_scheme(s) == candidate.rsa
                               && contains(algorithms, static_cast<std::uint16_t>(s))
                               && configuration.identity->supports(s);
                    }
                );
                if (selected == sigs12.end())
                {
                    return false;
                }
                suite = &candidate;
                scheme = *selected;
                return true;
            }
        );
        if (!suite)
        {
            reject("no common ECDHE cipher and signature", wire::alert_description::handshake_failure);
        }
        buffer ext;
        extension(ext, 23, {});
        extension(ext, 0xff01, buffer_of(0));
        if (peer_limit)
        {
            offer_record_limit(
                ext,
                configuration.record_size_limit ? std::min<std::uint16_t>(16384, configuration.record_size_limit)
                                                : 16384
            );
        }
        if (point_formats)
        {
            extension(ext, 11, buffer_of(1, 0));
        }
        if (!configuration.alpn.empty() && !names.empty())
        {
            auto p = std::ranges::find_if(configuration.alpn, [&](const auto& n) { return contains(names, n); });
            if (p == configuration.alpn.end())
            {
                reject("no common TLS ALPN", wire::alert_description::no_application_protocol);
            }
            selected_alpn = *p;
            alpn_extension(ext, {selected_alpn});
        }
        if (configuration.tickets && ticket_requested)
        {
            scope = resumption_scope(sni, selected_alpn, configuration, std::nullopt, false);
            if (!offered_ticket.empty())
            {
                resumed = restore(offered_ticket);
            }
            // A resumed session's new ticket gets what is left of its chain; with less than a second left, the server
            // promises none: an empty session_ticket extension announces a NewSessionTicket (RFC 5077 section 3.2).
            if (resumed)
            {
                ticket_lifetime = ticket_lifetime_left(
                    configuration.tickets->lifetime(),
                    authenticated,
                    ticket_time(*configuration.tickets)
                );
            }
            ticket_promised = !resumed || ticket_lifetime.count() > 0;
            if (ticket_promised)
            {
                extension(ext, 35, {});
            }
        }
        if (staple && !resumed)
        {
            extension(ext, 5, {});
        }
        if (!sni.empty() && !resumed)
        {
            // RFC 6066 section 3: acknowledge the server name the certificate was chosen for, except on resumption.
            extension(ext, 0, {});
        }
        auto body = buffer_of(3, 3);
        random_bytes(server_random);
        if (configuration.version == protocol_version::automatic)
        {
            constexpr auto sentinel = octets('D', 'O', 'W', 'N', 'G', 'R', 'D', 1);
            std::ranges::copy(sentinel, server_random.end() - 8);
        }
        append(body, server_random);
        vector(body, 1, resumed ? bytes(sid) : bytes{});
        integer(body, 2, suite->id);
        body.push_back(std::byte{0});
        vector(body, 2, ext);
        emit(out, 2, body);
        if (resumed)
        {
            derive_keys();
            if (ticket_promised)
            {
                issue_ticket(out);
            }
            finish_flight(out);
            state = step::ccs;
            return;
        }
        send_certificate(out, configuration.identity->chain());
        if (staple)
        {
            body = {std::byte{1}};
            vector(body, 3, configuration.ocsp_staple);
            emit(out, 22, body);
        }
        key.emplace(*g);
        exchange_group = *g;
        body = {std::byte{3}};
        integer(body, 2, static_cast<std::uint16_t>(*g));
        vector(body, 1, key->offer());
        auto sig = configuration.identity->sign(scheme, signed_params(body));
        integer(body, 2, static_cast<std::uint16_t>(scheme));
        vector(body, 2, sig);
        emit(out, 12, body);
        if (requests_client_certificate(configuration))
        {
            auto types = buffer_of(rsa_sign, ecdsa_sign);
            buffer algorithms;
            for (auto s : sigs12)
            {
                integer(algorithms, 2, static_cast<std::uint16_t>(s));
            }
            body.clear();
            vector(body, 1, types);
            vector(body, 2, algorithms);
            vector(body, 2, encode_client_authorities(configuration));
            emit(out, 13, body);
        }
        emit(out, 14, {});
        state = requests_client_certificate(configuration) ? step::client_certificate : step::client_key;
    }

    void server_hello(reader& in)
    {
        if (in.integer(2) != 0x0303)
        {
            reject("TLS 1.2 required", wire::alert_description::protocol_version);
        }
        std::ranges::copy(in.take(32), server_random.begin());
        if (configuration.version == protocol_version::automatic)
        {
            auto suffix = std::span(server_random).last<8>();
            if (std::ranges::equal(suffix.first<7>(), text("DOWNGRD")) && suffix.back() <= std::byte{1})
            {
                reject("TLS downgrade detected", wire::alert_description::illegal_parameter);
            }
        }
        auto echoed = in.vector(1);
        if (echoed.size() > 32)
        {
            reject("invalid TLS session ID");
        }
        auto id = in.integer(2);
        // An iterator: MSVC's array iterators are not pointers.
        // NOLINTNEXTLINE(readability-qualified-auto)
        auto it = std::ranges::find_if(suites12, [id](const auto& s) { return s.id == id; });
        if (!contains(offered_suites, id))
        {
            reject("unoffered TLS 1.2 suite", wire::alert_description::illegal_parameter);
        }
        if (it == suites12.end())
        {
            reject("unsupported TLS 1.2 suite", wire::alert_description::handshake_failure);
        }
        if (in.integer(1) != 0)
        {
            reject("invalid TLS 1.2 compression", wire::alert_description::illegal_parameter);
        }
        suite = &*it;
        bool ems = false;
        bool reneg = false;
        extensions(
            in,
            [&](std::uint16_t t, bytes value)
            {
                reader ext(value);
                switch (t)
                {
                    case 23:
                        ems = true;
                        break;
                    case 0xff01:
                        reneg = ext.vector(1).empty();
                        break;
                    case 11:
                        if (!contains(ext.vector(1), std::byte{0}))
                        {
                            reject("invalid TLS point formats");
                        }
                        break;
                    case 5:
                        if (!offered_status)
                        {
                            reject("unsolicited OCSP acknowledgement", wire::alert_description::unsupported_extension);
                        }
                        staple = true;
                        break;
                    case 18:
                        if (!offered_timestamps)
                        {
                            reject(
                                "unsolicited TLS certificate timestamps",
                                wire::alert_description::unsupported_extension
                            );
                        }
                        return;
                    case 28:
                        if (!configuration.record_size_limit)
                        {
                            reject("unsolicited record_size_limit", wire::alert_description::unsupported_extension);
                        }
                        peer_limit = record_limit(value, 16384, false);
                        return;
                    case 35:
                        if (!ticket_requested)
                        {
                            reject("unsolicited TLS ticket extension", wire::alert_description::unsupported_extension);
                        }
                        ticket_promised = true;
                        break;
                    case 0:
                        if (sni.empty())
                        {
                            reject("unsolicited TLS SNI", wire::alert_description::unsupported_extension);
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
                        selected_alpn = names.front();
                        return;
                    }
                    default:
                        reject("unsolicited TLS 1.2 extension", wire::alert_description::unsupported_extension);
                }
                ext.end();
            }
        );
        if (!ems || !reneg)
        {
            reject("TLS 1.2 EMS or secure renegotiation indication missing");
        }
        if (offered_resumption && equal(sid, echoed))
        {
            const auto& t = resumed_ticket(configuration);
            if (suite->id != t.tls12_suite || selected_alpn != t.alpn)
            {
                reject("TLS resumption parameters changed");
            }
            resumed = true;
            master.assign(t.secret);
            if (staple)
            {
                reject("OCSP status on abbreviated handshake");
            }
            chain = t.chain;
            peer_ocsp = t.ocsp;
            derive_keys();
            state = step::ccs;
        }
        else
        {
            state = step::certificate;
        }
    }

    void certificate(reader& in)
    {
        reader list(in.vector(3));
        in.end();
        while (!list.empty())
        {
            auto entry = list.vector(3);
            if (entry.empty() || chain.size() >= 64)
            {
                reject("invalid TLS certificate list");
            }
            chain.push_back(copy(entry));
        }
        if (!client)
        {
            if (chain.empty())
            {
                if (configuration.client_auth == client_authentication::require)
                {
                    reject("client certificate required", wire::alert_description::handshake_failure);
                }
            }
            else
            {
                peer_leaf = parse_peer_leaf(chain);
                authenticate_client(configuration, chain, peer_leaf.get());
            }
            state = step::client_key;
            return;
        }
        peer_leaf = parse_peer_leaf(chain);
        if (staple)
        {
            state = step::certificate_status;
            return;
        }
        authentication.authenticate(configuration, chain, peer_name, {}, peer_leaf.get());
        state = step::server_key;
    }

    buffer client_share;
    std::optional<certificate_request_fields> client_request;

    void send_certificate(buffer& out, const certificate_chain& certificates)
    {
        buffer list;
        for (const auto& cert : certificates)
        {
            vector(list, 3, cert);
        }
        buffer body;
        vector(body, 3, list);
        emit(out, 11, body);
    }

    void send_client_flight(buffer& out)
    {
        std::optional<client_certificate> selected;
        if (client_request)
        {
            selected = choose_client_certificate(configuration, client_request->view(), sigs12);
            static const certificate_chain empty;
            send_certificate(out, selected ? selected->identity->chain() : empty);
        }
        buffer body;
        vector(body, 1, client_share);
        emit(out, 16, body);
        // EMS uses the transcript through ClientKeyExchange. CertificateVerify and Finished use their own hashes.
        derive_keys();
        if (selected)
        {
            body.clear();
            integer(body, 2, static_cast<std::uint16_t>(selected->scheme));
            vector(body, 2, crypto::provider_access::sign(*selected->identity, selected->scheme, transcript, true));
            emit(out, 15, body);
        }
        finish_flight(out);
        state = step::ccs;
    }

    void server_key(reader& in, bytes body)
    {
        if (in.integer(1) != 3)
        {
            reject("TLS requires a named ECDHE group");
        }
        auto g = static_cast<named_group>(in.integer(2));
        if (!contains(offered_groups, static_cast<std::uint16_t>(g)))
        {
            reject("unoffered TLS group", wire::alert_description::illegal_parameter);
        }
        if (!contains(allowed_groups(), g))
        {
            reject("unsupported TLS 1.2 group", wire::alert_description::handshake_failure);
        }
        auto share = in.vector(1);
        auto params = body.first(body.size() - in.remaining());
        auto sig = static_cast<signature_scheme>(in.integer(2));
        auto proof = in.vector(2);
        in.end();
        // RFC 5246 section 7.4.1.4.1: the server signs with a scheme the client offered. PACE's own ClientHello
        // offers rsa_pkcs1 schemes when it allows TLS 1.2.
        if (!contains(offered_signatures, static_cast<std::uint16_t>(sig)))
        {
            reject("unoffered TLS 1.2 signature_scheme scheme", wire::alert_description::illegal_parameter);
        }
        if (!contains(sigs12, sig))
        {
            reject("unsupported TLS 1.2 signature_scheme scheme", wire::alert_description::handshake_failure);
        }
        if (rsa_scheme(sig) != suite->rsa
            || !crypto::detail::verify_handshake_signature(peer_leaf.get(), sig, signed_params(params), proof, true))
        {
            reject("invalid TLS ServerKeyExchange signature", wire::alert_description::decrypt_error);
        }
        crypto::detail::recycle_leaf(std::move(peer_leaf), chain.front());
        auto exchange = with_peer_share([&] { return key_exchange::accept(g, share); });
        exchange_group = g;
        peer_signature = sig;
        client_share = std::move(exchange.share);
        agreed = std::move(exchange.secret);
        state = step::server_done;
    }

    void consume(bytes message, buffer& out)
    {
        reader frame(message);
        auto type = frame.integer(1);
        auto body = frame.vector(3);
        frame.end();
        reader in(body);
        if (state == step::connected && (client ? type == 0 : type == 1))
        {
            // A HelloRequest or a renegotiating ClientHello. RFC 5246 section 7.2.2 names the alert.
            reject("TLS renegotiation is not supported", wire::alert_description::no_renegotiation);
        }
        if (state == step::finished && type == 20)
        {
            if (body.size() != 12)
            {
                reject("invalid TLS 1.2 Finished length"); // RFC 5246 section 7.4.9: verify_data<12>.
            }
            if (!equal(body, finished(!client)))
            {
                reject("invalid TLS 1.2 Finished", wire::alert_description::decrypt_error);
            }
            record(message);
            if (!client && !resumed)
            {
                if (ticket_promised)
                {
                    issue_ticket(out);
                }
                finish_flight(out);
            }
            if (client && resumed)
            {
                finish_flight(out);
            }
            if (client && pending_ticket && configuration.on_ticket && !pending_state->identity.empty())
            {
                pending_state->secret.assign(master.begin(), master.end());
                pending_state->tls12_suite = suite->id;
                pending_state->cipher_suite = suite->aead;
                pending_state->peer_name = peer_name;
                pending_state->alpn = selected_alpn;
                pending_state->chain = chain;
                pending_state->ocsp = peer_ocsp;
                authentication.seed(*pending_state);
                configuration.on_ticket(std::move(pending_ticket));
            }
            state = step::connected;
            erase(master);
            master.clear();
            transcript.clear();
            return;
        }
        if (state == step::client_certificate_verify && type == 15)
        {
            auto scheme = static_cast<signature_scheme>(in.integer(2));
            auto proof = in.vector(2);
            in.end();
            if (!contains(sigs12, scheme)
                || !crypto::detail::verify_handshake_signature(peer_leaf.get(), scheme, transcript, proof, true))
            {
                reject("invalid TLS 1.2 CertificateVerify", wire::alert_description::decrypt_error);
            }
            peer_signature = scheme;
            crypto::detail::recycle_leaf(std::move(peer_leaf), chain.front());
            record(message);
            state = step::ccs;
            return;
        }
        record(message);
        if (client && state == step::ccs && type == 4 && ticket_promised && !pending_ticket)
        {
            pending_ticket = detail::ticket_access::make();
            pending_state = &detail::ticket_access::state(*pending_ticket);
            pending_state->received = std::chrono::steady_clock::now();
            auto lifetime = in.integer(4);
            pending_state->lifetime = std::chrono::seconds(lifetime ? std::min(lifetime, 604800u) : 3600);
            pending_state->identity = copy(in.vector(2));
            in.end();
            return;
        }
        if (state == step::client_hello && type == 1)
        {
            client_hello(in, out, message);
        }
        else if (state == step::server_hello && type == 2)
        {
            server_hello(in);
        }
        else if ((state == step::certificate || state == step::client_certificate) && type == 11)
        {
            certificate(in);
        }
        else if (state == step::certificate_status && type == 22)
        {
            if (in.integer(1) != 1)
            {
                reject("invalid certificate status type");
            }
            peer_ocsp = copy(in.vector(3));
            in.end();
            if (peer_ocsp.empty())
            {
                reject("empty OCSP response");
            }
            if (!configuration.request_ocsp)
            {
                peer_ocsp.clear(); // Solicited by a fingerprint template only.
            }
            authentication.authenticate(configuration, chain, peer_name, peer_ocsp, peer_leaf.get());
            state = step::server_key;
        }
        else if ((state == step::server_key || state == step::certificate_status) && type == 12)
        {
            if (state == step::certificate_status)
            {
                // RFC 6066 section 8: a server that acknowledged status_request may still omit CertificateStatus.
                // The chain is then verified as when no staple was offered (request_ocsp is soft-fail).
                authentication.authenticate(configuration, chain, peer_name, {}, peer_leaf.get());
            }
            server_key(in, body);
        }
        else if (state == step::server_done && type == 13 && !client_request)
        {
            client_request = read_certificate_request12(in);
        }
        else if (state == step::server_done && type == 14)
        {
            in.end();
            send_client_flight(out);
        }
        else if (state == step::client_key && type == 16)
        {
            if (!key)
            {
                throw std::logic_error("TLS 1.2 server key share missing");
            }
            const auto share = in.vector(1);
            agreed = with_peer_share([&] { return key->finish(share); });
            in.end();
            key.reset();
            derive_keys();
            state = peer_leaf ? step::client_certificate_verify : step::ccs;
        }
        else
        {
            reject("unexpected TLS 1.2 handshake message", wire::alert_description::unexpected_message);
        }
    }
};

handshake12::handshake12(config configuration, bool client, std::string peer_name)
    : impl_(std::make_unique<implementation>(std::move(configuration), client, std::move(peer_name)))
{
}

handshake12::~handshake12() = default;

buffer handshake12::start()
{
    return impl_->start();
}

void handshake12::use_client_hello(bytes message, resumable_authentication&& verified)
{
    if (impl_->state != step::start || message.size() < 38)
    {
        throw std::logic_error("invalid saved ClientHello");
    }
    std::ranges::copy(message.subspan(6, 32), impl_->client_random.begin());
    reader hello(message.subspan(38));
    impl_->sid = copy(hello.vector(1));
    impl_->learn_offer(message);
    impl_->authentication = std::move(verified);
    impl_->record(message);
    impl_->state = step::server_hello;
}

void handshake12::consume(bytes message, buffer& out)
{
    impl_->consume(message, out);
}

bool handshake12::resumed() const noexcept
{
    return impl_->resumed;
}

std::optional<negotiated_parameters> handshake12::negotiated() const noexcept
{
    if (!connected() || !impl_->suite)
    {
        return std::nullopt;
    }
    return negotiated_parameters{
        protocol_version::tls12,
        impl_->suite->id,
        impl_->exchange_group,
        impl_->peer_signature,
    };
}

bool handshake12::connected() const noexcept
{
    return impl_->state == step::connected;
}

std::uint16_t handshake12::peer_record_limit() const noexcept
{
    return impl_->peer_limit;
}

std::size_t handshake12::peer_message_limit(unsigned type) const noexcept
{
    // A server takes a certificate chain only when it asked for one. Nothing else a client sends comes near the
    // ClientHello cap, and a client that has not authenticated may make it buffer no more.
    if (!impl_->client)
    {
        return type == 11 && impl_->state == step::client_certificate ? wire::handshake_size_limit
                                                                      : wire::hello_size_limit;
    }
    return wire::handshake_message_limit(type);
}

bool handshake12::protected_input() const noexcept
{
    return impl_->read_encrypted;
}

bool handshake12::can_write_before_close(std::size_t records) const noexcept
{
    return impl_->write && impl_->write->can_write_before_close(records);
}

void handshake12::change_cipher_spec()
{
    if (impl_->state != step::ccs || !impl_->read)
    {
        reject("unexpected TLS 1.2 ChangeCipherSpec", wire::alert_description::unexpected_message);
    }
    impl_->state = step::finished;
    impl_->read_encrypted = true;
}

plaintext_record handshake12::decode(bytes record)
{
    if (!impl_->read)
    {
        throw std::logic_error("TLS 1.2 read keys not derived");
    }
    return impl_->read->open(record);
}

buffer handshake12::encode(content_type type, bytes payload)
{
    return impl_->encode(type, payload);
}

std::string_view handshake12::alpn() const noexcept
{
    return impl_->selected_alpn;
}

std::string_view handshake12::server_name() const noexcept
{
    return impl_->sni;
}

bool handshake12::peer_verified() const noexcept
{
    return connected() && !impl_->configuration.insecure_skip_verify && !peer_certificates().empty();
}

const crypto::certificate_chain& handshake12::peer_certificates() const noexcept
{
    static const crypto::certificate_chain empty;
    return connected() ? impl_->chain : empty;
}
} // namespace pace::tls
