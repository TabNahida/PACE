#include <pace/tls/session.hpp>
#include "crypto/bytes.hpp"
#include "tls/configuration.hpp"
#include "tls/fingerprint.hpp"
#include "tls/handshake12.hpp"
#include "tls/handshake_fields.hpp"
#include "tls/record.hpp"
#include "tls/ticket_state.hpp"

#include <algorithm>
#include <utility>

namespace pace::tls
{
namespace
{
using namespace crypto;
using crypto::detail::as_uint;
using crypto::detail::buffer;
using crypto::detail::buffer_of;
using crypto::detail::bytes;
using namespace wire;

class traffic_epoch
{
public:
    explicit traffic_epoch(direction mode)
        : mode_(mode)
    {
    }

    ~traffic_epoch()
    {
        erase(secret_);
    }

    void install(handshake13& engine, encryption_level level)
    {
        erase(secret_);
        auto traffic = engine.traffic_secret(level, mode_);
        secret_.assign(traffic);
        suite_ = engine.cipher_suite();
        reset();
    }

    void update()
    {
        auto md = suite_ == cipher::aes_256_gcm ? hash::sha384 : hash::sha256;
        auto updated = expand_label(md, secret_, "traffic upd", {}, hash_size(md));
        erase(secret_);
        secret_ = std::move(updated);
        reset();
    }

    record_protection& protection()
    {
        if (!protection_)
        {
            throw std::logic_error("TLS record epoch not installed");
        }
        return *protection_;
    }

    bool installed() const noexcept
    {
        return protection_.has_value();
    }

    // The current traffic secret, which finishes a post-handshake authentication exchange.
    bytes secret() const noexcept
    {
        return secret_;
    }

private:
    void reset()
    {
        protection_.emplace(record_protection::tls13(suite_, mode_, secret_));
    }

    direction mode_;
    cipher suite_{};
    secret_buffer secret_;
    std::optional<record_protection> protection_;
};

void plaintext_record_out(buffer& output, bytes payload)
{
    output.push_back(static_cast<std::byte>(content_type::handshake));
    integer(output, 2, 0x0303);
    vector(output, 2, payload);
}

bool negotiates_tls13(bool server_hello, bytes message, bool& offers_ech)
{
    reader fields(message.subspan(4));
    fields.take(34);
    fields.vector(1);
    if (server_hello)
    {
        fields.take(3);
    }
    else
    {
        fields.vector(2);
        fields.vector(1);
    }
    if (fields.empty())
    {
        return false;
    }
    bool tls13 = false;
    extensions(
        fields,
        [&](std::uint16_t type, bytes data)
        {
            if (type == 0xfe0d)
            {
                offers_ech = true;
            }
            if (type == 43)
            {
                reader version(data);
                if (server_hello)
                {
                    tls13 = version.integer(2) == 0x0304;
                }
                else
                {
                    tls13 = contains(list16(version.vector(1)), 0x0304);
                }
                version.end();
            }
        }
    );
    return tls13;
}

} // namespace

struct session::implementation
{
    std::optional<handshake13> engine;
    std::unique_ptr<handshake12> tls12;

    // The TLS 1.3 engine exists until a TLS 1.2 ServerHello replaces it, and every caller runs on the 1.3 path.
    handshake13& tls13()
    {
        if (!engine)
        {
            throw std::logic_error("TLS 1.3 handshake unavailable");
        }
        return *engine;
    }

    const handshake13& tls13() const
    {
        if (!engine)
        {
            throw std::logic_error("TLS 1.3 handshake unavailable");
        }
        return *engine;
    }

    std::optional<config> fallback, listener;
    std::string fallback_name;
    buffer first_hello;
    traffic_epoch read{direction::decrypt}, write{direction::encrypt};
    std::optional<record_protection> early_read, early_write, trial_probe;
    std::uint32_t early_remaining = 0;
    std::uint16_t local_limit, remembered_limit;

    std::size_t send_limit() const noexcept
    {
        if (tls12)
        {
            auto n = tls12->peer_record_limit();
            return n ? n : 16384;
        }
        auto n = tls13().peer_record_limit();
        return n ? n - 1 : 16384;
    }

    std::size_t discard_remaining = 0;
    bool trial = false, sent_ccs = false, saw_hello = false;
    // The handshake type of the hello this side waits for, ClientHello (1) or ServerHello (2), or 0 once it came.
    // Nothing is authenticated before it, so it is the only message accepted, under the hello size cap.
    unsigned awaited_hello = 0;

    void compatibility_ccs(buffer& output)
    {
        if (!sent_ccs)
        {
            append(output, buffer_of(20, 3, 3, 0, 1, 1));
            sent_ccs = true;
        }
    }

    buffer partial_record, partial_handshake, pending_alert;
    bool peer_fatal = false;
    bool update_requested = false;
    bool failed = false, peer_close = false, local_close = false, key_limit = false, detached = false;
    // tls::stream left the record layer in this direction: the peer's records, or ours, are raw bytes now.
    bool read_left = false, write_left = false;

    implementation(config configuration, bool client, std::string name)
        : local_limit(configuration.record_size_limit)
        , remembered_limit(
              configuration.resume ? detail::ticket_access::state(*configuration.resume).peer_record_limit : 0
          )
        , client_side(client)
    {
        validate_record_limit(configuration.record_size_limit);
        if (!client)
        {
            validate_server(configuration);
            awaited_hello = 1;
        }
        if (!client && (configuration.version == protocol_version::automatic || !configuration.server_names.empty()))
        {
            listener.emplace(std::move(configuration));
            return;
        }
        const bool tls12_fallback = client && configuration.version == protocol_version::automatic
                                    && configuration.ech_configs.empty() && !configuration.ech_backend
                                    && configuration.decryption_keys.empty();
        if (client)
        {
            // A template can supply ALPN and the record size limit that both handshake engines use.
            prepare_fingerprint(configuration, tls12_fallback);
            local_limit = configuration.record_size_limit;
        }
        if (tls12_fallback)
        {
            fallback = configuration;
            fallback_name = name;
        }
        if (configuration.version == protocol_version::tls12)
        {
            tls12 = std::make_unique<handshake12>(std::move(configuration), client, std::move(name));
        }
        else if (client)
        {
            engine.emplace(handshake13::client(std::move(configuration), std::move(name)));
        }
        else
        {
            engine.emplace(handshake13::server(std::move(configuration)));
        }
    }

    bool connected() const noexcept
    {
        return tls12 ? tls12->connected() : engine && tls13().connected();
    }

    bool protected_input() const noexcept
    {
        return tls12 ? tls12->protected_input() : read.installed();
    }

    buffer protect(content_type type, bytes payload)
    {
        return tls12 ? tls12->encode(type, payload) : write.protection().seal(type, payload);
    }

    void usable() const
    {
        if (detached)
        {
            throw std::logic_error("TLS session was detached");
        }
        if (failed)
        {
            throw std::logic_error("TLS session has failed");
        }
    }

    void emit(buffer& output, const handshake_message& message)
    {
        bytes pending = message.data;
        while (!pending.empty())
        {
            auto piece = pending.first(
                std::min<std::size_t>(message.level == encryption_level::initial ? 16384 : send_limit(), pending.size())
            );
            if (message.level == encryption_level::initial)
            {
                plaintext_record_out(output, piece);
            }
            else if (message.level == encryption_level::early_data)
            {
                if (!early_write)
                {
                    throw std::logic_error("TLS early data epoch unavailable");
                }
                append(output, early_write->seal(content_type::handshake, piece));
            }
            else
            {
                append(output, write.protection().seal(content_type::handshake, piece));
            }
            pending = pending.subspan(piece.size());
        }
    }

    // Empty application_data records padded to `sizes` on the wire, under the current write keys.
    void padding_records(buffer& outbound, const std::vector<std::size_t>& sizes)
    {
        for (auto size : sizes)
        {
            write.protection()
                .append_sealed(outbound, content_type::application, {}, size - server_hello_builder::record_overhead);
        }
    }

    // A server's encrypted first flight in the records that its finalize_server_hello laid out.
    void emit_layout(buffer& outbound, std::span<handshake_message>& flight, const std::vector<flight_record>& layout)
    {
        for (const auto& entry : layout)
        {
            if (entry.messages > flight.size())
            {
                throw std::logic_error("TLS flight layout does not match the flight");
            }
            buffer plaintext;
            for (const auto& message : flight.first(entry.messages))
            {
                if (message.level != encryption_level::handshake)
                {
                    throw std::logic_error("TLS flight layout does not match the flight");
                }
                append(plaintext, message.data);
            }
            const auto last = flight[entry.messages - 1].data.front();
            flight = flight.subspan(entry.messages);
            const auto size = plaintext.size() + server_hello_builder::record_overhead;
            if (entry.wire_size && size > entry.wire_size)
            {
                // A signing callback returned a longer signature than the key allows.
                throw std::logic_error("TLS handshake messages do not fit their flight record");
            }
            write.protection().append_sealed(
                outbound,
                content_type::handshake,
                plaintext,
                entry.wire_size ? entry.wire_size - size : 0
            );
            if (last == std::byte{20})
            {
                write.install(tls13(), encryption_level::application);
                padding_records(outbound, tls13().take_padding_records(false));
            }
        }
        if (!flight.empty())
        {
            throw std::logic_error("TLS flight layout does not match the flight");
        }
    }

    void emit_flight(buffer& outbound, std::span<handshake_message> flight)
    {
        while (!flight.empty())
        {
            if (!client_side && flight.front().level == encryption_level::handshake)
            {
                if (auto layout = tls13().take_flight_layout(); !layout.empty())
                {
                    emit_layout(outbound, flight, layout);
                    return;
                }
            }
            auto& first = flight.front();
            auto type = first.data.front();
            flight = flight.subspan(1);
            if (!client_side && first.level == encryption_level::handshake)
            {
                // The server's encrypted messages through Finished share one epoch. Pack whole
                // messages that fit together. emit() fragments a large certificate independently.
                const auto limit = send_limit();
                while (type != std::byte{20} && !flight.empty() && flight.front().level == first.level
                       && first.data.size() + flight.front().data.size() <= limit)
                {
                    type = flight.front().data.front();
                    append(first.data, flight.front().data);
                    flight = flight.subspan(1);
                }
            }
            emit(outbound, first);
            if (!client_side && first.level == encryption_level::handshake && type == std::byte{20})
            {
                write.install(tls13(), encryption_level::application);
                padding_records(outbound, tls13().take_padding_records(false));
            }
            if (!client_side && first.level == encryption_level::initial && type == std::byte{2})
            {
                compatibility_ccs(outbound);
            }
        }
    }

    buffer update(bool request)
    {
        auto result = write.protection().seal(content_type::handshake, buffer_of(24, 0, 0, 1, request));
        write.update();
        if (request)
        {
            key_updates = 0; // The peer's answer is solicited.
        }
        return result;
    }

    // Like BoringSSL and OpenSSL, bound the records a peer can make us process without progress: dropped
    // compatibility ChangeCipherSpec records and empty records in a row, and KeyUpdates (each a key derivation)
    // without application data between them.
    static constexpr unsigned max_empty_records = 32, max_key_updates = 32;
    unsigned empty_records = 0, key_updates = 0, certificate_requests = 0;

    void empty_record()
    {
        if (++empty_records > max_empty_records)
        {
            reject("too many empty TLS records", wire::alert_description::unexpected_message);
        }
    }

    void negotiate_server(config&& settings, bytes hello)
    {
        bool offers_ech = false;
        const bool offers_tls13 = negotiates_tls13(false, hello, offers_ech);
        // The engine keeps this frontend: it decrypts the ClientHello once and holds the HPKE context for HRR.
        std::optional<ech_frontend> frontend;
        std::optional<buffer> opened;
        if (!settings.ech_backend && offers_ech && !settings.decryption_keys.empty())
        {
            frontend.emplace(settings.decryption_keys);
            opened = frontend->open(hello);
        }
        const bool inner = settings.ech_backend || opened.has_value();
        // The TLS 1.3 engine routes the authenticated inner hello and retains the HPKE context for HRR.
        if (!inner)
        {
            if (const auto* host = select_hello_host(settings, hello))
            {
                if (!host->identity && !host->select_identity)
                {
                    reject("TLS virtual host has no credentials", alert_description::handshake_failure);
                }
                settings = server_host_settings(settings, *host);
            }
        }
        if (!inner && settings.ech_configs.empty() && settings.version != protocol_version::tls13
            && (!offers_tls13 || settings.version == protocol_version::tls12))
        {
            settings.decryption_keys.clear();
            tls12 = std::make_unique<handshake12>(std::move(settings), false, std::string{});
        }
        else
        {
            engine.emplace(handshake13::server(std::move(settings)));
            if (frontend)
            {
                engine->adopt_ech_frontend(std::move(*frontend), std::move(opened));
            }
        }
    }

    // The largest handshake message of `type` to buffer from the peer, as its handshake's state allows.
    std::size_t message_limit(unsigned type) const noexcept
    {
        if (tls12)
        {
            return tls12->peer_message_limit(type);
        }
        return engine ? tls13().peer_message_limit(type) : wire::handshake_message_limit(type);
    }

    void handshake(bytes payload, buffer& outbound)
    {
        append(partial_handshake, payload);
        bytes pending = partial_handshake;
        while (!pending.empty())
        {
            const auto type = as_uint(pending.front());
            // Refuse any other message before the peer's hello as soon as its type arrives, so that an
            // unauthenticated peer cannot make us buffer more than a hello's worth.
            if (awaited_hello && type != awaited_hello)
            {
                reject(
                    client_side ? "expected TLS ServerHello" : "expected TLS ClientHello",
                    alert_description::unexpected_message
                );
            }
            if (pending.size() < 4)
            {
                break;
            }
            const std::size_t size = 4 + (std::size_t{as_uint(pending[1])} << 16)
                                     + (std::size_t{as_uint(pending[2])} << 8) + as_uint(pending[3]);
            if (size > message_limit(type))
            {
                reject("TLS handshake message too large");
            }
            if (size > pending.size())
            {
                break;
            }
            const auto message = pending.first(size);
            pending = pending.subspan(size);
            awaited_hello = 0;
            if (type == 1)
            {
                saw_hello = true;
            }
            if (listener)
            {
                negotiate_server(std::move(*listener), message);
                listener.reset();
            }
            if (fallback && type == 2)
            {
                bool offers_ech = false;
                if (!negotiates_tls13(true, message, offers_ech))
                {
                    if (tls13().early_data_offered())
                    {
                        reject("TLS 1.2 fallback after early data offer");
                    }
                    tls12 = std::make_unique<handshake12>(std::move(*fallback), true, std::move(fallback_name));
                    tls13().continue_tls12(*tls12, first_hello);
                    engine.reset();
                }
                fallback.reset();
                first_hello.clear();
            }
            if (tls12)
            {
                tls12->consume(message, outbound);
                continue;
            }
            // A post-handshake Finished changes no keys.
            if ((type == 1 || type == 2 || type == 5 || (type == 20 && !connected()) || type == 24) && !pending.empty())
            {
                // RFC 8446 section 5.1.
                reject("TLS key transition inside record", wire::alert_description::unexpected_message);
            }
            if (connected())
            {
                if (type == 4 && client_side)
                {
                    (void)tls13().receive(encryption_level::application, message);
                }
                else if (type == 13 && client_side)
                {
                    // Each answer signs: bound the requests between application records, as for KeyUpdate.
                    if (++certificate_requests > max_key_updates)
                    {
                        reject("too many TLS CertificateRequests", alert_description::unexpected_message);
                    }
                    if (write_left)
                    {
                        reject(
                            "TLS CertificateRequest after leaving TLS for writing",
                            alert_description::unexpected_message
                        );
                    }
                    // Answer a post-handshake CertificateRequest, unless close_notify already ended our side.
                    auto answer = tls13().receive_post_handshake(message, write.secret());
                    if (!local_close)
                    {
                        for (const auto& reply : answer)
                        {
                            emit(outbound, reply);
                        }
                    }
                }
                else if (
                    (type == 11 || type == 15 || type == 20) && !client_side && tls13().client_certificate_pending()
                )
                {
                    (void)tls13().receive_post_handshake(message, read.secret());
                }
                else if (type == 24)
                {
                    if (tls13().client_certificate_answer_started())
                    {
                        // RFC 8446 section 4.6.2: Certificate, CertificateVerify and Finished arrive together.
                        reject(
                            "TLS KeyUpdate inside a client authentication answer",
                            alert_description::unexpected_message
                        );
                    }
                    if (message.size() != 5)
                    {
                        reject("malformed TLS KeyUpdate");
                    }
                    if (as_uint(message[4]) > 1)
                    {
                        reject("invalid TLS KeyUpdate request", wire::alert_description::illegal_parameter);
                    }
                    if (++key_updates > max_key_updates)
                    {
                        reject("too many TLS KeyUpdates", wire::alert_description::unexpected_message);
                    }
                    read.update();
                    if (message[4] != std::byte{0} && !local_close && !write_left)
                    {
                        update_requested = true;
                    }
                }
                else
                {
                    reject("unexpected post-handshake TLS message", wire::alert_description::unexpected_message);
                }
                continue;
            }
            auto level = read.installed() ? encryption_level::handshake : encryption_level::initial;
            if (early_read)
            {
                level = encryption_level::early_data;
            }
            const bool retried = tls13().hello_retried();
            const bool second_hello = type == 1 && !client_side && retried;
            auto flight = tls13().receive(level, message);
            if (!retried && tls13().hello_retried())
            {
                // After a HelloRetryRequest the peer owes this side another hello.
                awaited_hello = client_side ? 2 : 1;
            }
            if (early_read && type == 5)
            {
                early_read.reset();
            }
            if (second_hello)
            {
                // Rejected early data precedes the second ClientHello; nothing after it is skipped.
                trial = false;
                trial_probe.reset();
            }
            if (type == 1 && !client_side && tls13().early_data_offered())
            {
                if (tls13().early_data_accepted())
                {
                    early_read.emplace(
                        record_protection::tls13(
                            tls13().cipher_suite(),
                            direction::decrypt,
                            tls13().traffic_secret(encryption_level::early_data, direction::decrypt)
                        )
                    );
                    early_remaining = tls13().early_data_limit();
                }
                else
                {
                    // Bound rejected early ciphertext (including record overhead) before the first handshake-key
                    // record.
                    trial = true;
                    discard_remaining = std::size_t{256} * 1024;
                }
            }
            if (!read.installed() && (type == 1 || type == 2) && tls13().has_handshake_keys())
            {
                read.install(*engine, encryption_level::handshake);
                write.install(*engine, encryption_level::handshake);
            }

            if (client_side && type == 2)
            {
                compatibility_ccs(outbound);
            }
            emit_flight(outbound, flight);
            if (connected())
            {
                read.install(*engine, encryption_level::application);
                if (client_side)
                {
                    write.install(*engine, encryption_level::application);
                }
                else
                {
                    padding_records(outbound, tls13().take_padding_records(true));
                }
                early_write.reset();
            }
        }
        if (pending.empty() && connected())
        {
            buffer().swap(partial_handshake);
            return;
        }
        partial_handshake.erase(
            partial_handshake.begin(),
            partial_handshake.end() - static_cast<std::ptrdiff_t>(pending.size())
        );
    }

    void enforce_limit(std::size_t size, bool early) const
    {
        const bool negotiated = tls12 ? tls12->peer_record_limit() != 0 : tls13().peer_record_limit() != 0;
        if (local_limit && (negotiated || early) && size > local_limit)
        {
            reject("TLS record exceeds negotiated limit", wire::alert_description::record_overflow);
        }
    }

    bool client_side = false;

    void process(bytes record, session_output& result, record_input* direct = nullptr)
    {
        auto type = static_cast<content_type>(record[0]);
        auto payload = record.subspan(5);
        if (peer_close)
        {
            return;
        } // RFC 8446 section 6.1
        if (!tls12 && type == content_type::change_cipher_spec && saw_hello && partial_handshake.empty()
            && !connected()
            // RFC 8446 section 5.1: legacy_record_version is ignored; middlebox-compatible clients send 0x0301 here.
            && payload.size() == 1 && payload.front() == std::byte{1} && record[1] == std::byte{3})
        {
            empty_record();
            return;
        }
        buffer decoded;
        bool early = early_read.has_value();
        if (trial && type == content_type::application)
        {
            if (read.installed())
            {
                // A discarded early record must not consume a handshake-key sequence number, so a separate epoch
                // at sequence 0 tells the first handshake-key record from early data. Derive it once.
                if (!trial_probe)
                {
                    trial_probe.emplace(
                        record_protection::tls13(
                            tls13().cipher_suite(),
                            direction::decrypt,
                            tls13().traffic_secret(encryption_level::handshake, direction::decrypt)
                        )
                    );
                }
                if (trial_probe->authenticates(record))
                {
                    trial = false;
                    trial_probe.reset();
                }
            }
            if (trial)
            {
                if (record.size() > discard_remaining)
                {
                    reject("excess rejected TLS early data", wire::alert_description::unexpected_message);
                }
                discard_remaining -= record.size();
                return;
            }
        }
        const bool encrypted = protected_input();
        const auto application_start = result.application.size();
        const bool append_to_application = encrypted && !early && !tls12;
        if (append_to_application)
        {
            // Open consecutive records directly in the caller's plaintext buffer. Control records
            // use its tail as scratch until they have been processed below.
            if (direct)
            {
                const auto opened = read.protection().open_in_place(direct->wire);
                type = opened.type;
                payload = opened.payload;
            }
            else
            {
                type = read.protection().append_opened(record, result.application);
                payload = bytes(result.application).subspan(application_start);
            }
        }
        else if (encrypted)
        {
            auto inner = early_read ? early_read->open(record) : tls12->decode(record);
            decoded = std::move(inner.payload);
            type = inner.type;
            payload = decoded;
        }
        else if (type == content_type::application)
        {
            // RFC 8446 section 5: no application data before the keys that protect it.
            reject("TLS application data before Finished", wire::alert_description::unexpected_message);
        }
        else if (
            record[1] != std::byte{3}
            || (record[2] != std::byte{3} && (saw_hello || client_side || type != content_type::handshake))
        )
        {
            reject("invalid plaintext TLS record version");
        }
        const auto protected_size = encrypted && !tls12 ? record.size() - 5 - 16 : payload.size();
        if (encrypted)
        {
            enforce_limit(protected_size, early);
        }
        if (type != content_type::handshake && !partial_handshake.empty())
        {
            reject("interleaved TLS handshake fragment", wire::alert_description::unexpected_message);
        }
        if (payload.empty())
        {
            empty_record(); // Only application data records may be empty.
        }
        else
        {
            empty_records = 0;
            if (type == content_type::application)
            {
                key_updates = certificate_requests = 0;
            }
        }
        switch (type)
        {
            case content_type::change_cipher_spec:
                if (!tls12 || payload.size() != 1 || payload[0] != std::byte{1})
                {
                    reject("invalid TLS ChangeCipherSpec", wire::alert_description::unexpected_message);
                }
                tls12->change_cipher_spec();
                break;
            case content_type::handshake:
                if (payload.empty())
                {
                    reject("empty TLS handshake record");
                }
                handshake(payload, result.outbound);
                if (encrypted)
                {
                    enforce_limit(protected_size, early);
                }
                break;
            case content_type::alert:
                if (payload.size() != 2)
                {
                    reject("malformed TLS alert");
                }
                if (tls12 && payload[0] != std::byte{1} && payload[0] != std::byte{2})
                {
                    // TLS 1.2 alerts are warning (1) or fatal (2); TLS 1.3 ignores the level (RFC 8446 section 6).
                    reject("invalid TLS alert level", wire::alert_description::illegal_parameter);
                }
                if (payload[1] != std::byte{0} || !connected())
                {
                    peer_fatal = true;
                    reject("TLS peer alert", static_cast<alert_description>(payload[1]));
                }
                peer_close = true;
                break;
            case content_type::application:
                if (early)
                {
                    if (payload.size() > early_remaining)
                    {
                        // RFC 8446 section 4.2.10.
                        reject("TLS early data limit exceeded", wire::alert_description::unexpected_message);
                    }
                    early_remaining -= static_cast<std::uint32_t>(payload.size());
                    append(result.early_data, payload);
                }
                else
                {
                    if (!connected())
                    {
                        reject("TLS application data before Finished", wire::alert_description::unexpected_message);
                    }
                    result.application_record = true;
                    if (append_to_application)
                    {
                        if (direct)
                        {
                            direct->application = payload;
                        }
                        break;
                    }
                    if (result.application.empty())
                    {
                        result.application = std::move(decoded);
                    }
                    else
                    {
                        append(result.application, payload);
                    }
                }
                break;
            default:
                reject("unexpected TLS record", wire::alert_description::unexpected_message);
        }
        if (append_to_application && type != content_type::application)
        {
            result.application.resize(application_start);
        }
    }

    void fail(buffer prefix, alert_description description) noexcept
    {
        failed = true;
        // No alert after leaving TLS for writing: the peer reads raw bytes from this side.
        if (peer_fatal || write_left)
        {
            return;
        }
        try
        {
            auto payload = buffer_of(2, description);
            if (client_side && early_write && engine && engine->early_data_accepted())
            {
                // Before EndOfEarlyData the server reads this client's early data keys.
                append(prefix, early_write->seal(content_type::alert, payload));
            }
            else if (tls12 || write.installed())
            {
                append(prefix, protect(content_type::alert, payload));
            }
            else
            {
                append(prefix, buffer_of(21, 3, 3, 0, 2));
                append(prefix, payload);
            }
            pending_alert = std::move(prefix);
        }
        catch (...) // NOLINT(bugprone-empty-catch): the original protocol error takes precedence.
        {
        }
    }

    std::size_t record_size(bytes header) const
    {
        const auto size = (std::size_t{as_uint(header[3])} << 8) + as_uint(header[4]);
        if (size > (protected_input() ? 16640u : 16384u))
        {
            reject("TLS record overflow", wire::alert_description::record_overflow);
        }
        return size + 5;
    }

    // With `single`, stop after the first complete record so that the rest of the input stays unprocessed.
    void receive(bytes input, session_output& result, bool single, record_input* direct)
    {
        const auto total = input.size();
        while (!input.empty() && !peer_close)
        {
            if (partial_record.empty() && input.size() >= 5)
            {
                const auto size = record_size(input.first(5));
                if (size <= input.size())
                {
                    // A solitary complete record can stay in the stream's socket buffer. Reassembly and
                    // coalesced records use contiguous owned output for the whole read.
                    process(input.first(size), result, size == total ? direct : nullptr);
                    input = input.subspan(size);
                    if (single)
                    {
                        break;
                    }
                    continue;
                }
                partial_record.assign(input.begin(), input.end());
                input = {};
                break;
            }
            if (partial_record.size() < 5)
            {
                auto part = input.first(std::min(input.size(), 5 - partial_record.size()));
                append(partial_record, part);
                input = input.subspan(part.size());
                if (partial_record.size() != 5)
                {
                    break;
                }
            }
            const auto size = record_size(partial_record);
            auto part = input.first(std::min(input.size(), size - partial_record.size()));
            if (partial_record.size() + part.size() > partial_record.capacity() && partial_record.capacity() > size / 2)
            {
                // Cap geometric growth at this validated record's length as its fragments arrive.
                partial_record.reserve(size);
            }
            append(partial_record, part);
            input = input.subspan(part.size());
            if (partial_record.size() == size)
            {
                process(partial_record, result);
                buffer().swap(partial_record);
                if (single)
                {
                    break;
                }
            }
        }
        result.consumed = total - input.size();
    }
};

session::session(std::unique_ptr<implementation> state)
    : impl_(std::move(state))
{
}

session::~session() = default;
session::session(session&&) noexcept = default;
session& session::operator=(session&&) noexcept = default;

session session::client(config configuration, std::string peer_name)
{
    return session(std::make_unique<implementation>(std::move(configuration), true, std::move(peer_name)));
}

session session::server(config configuration)
{
    return session(std::make_unique<implementation>(std::move(configuration), false, std::string{}));
}

buffer session::start()
{
    impl_->usable();
    buffer result;
    if (impl_->listener)
    {
        throw std::logic_error("TLS only starts on the client");
    }
    if (impl_->tls12)
    {
        result = impl_->tls12->start();
    }
    else
    {
        if (impl_->fallback)
        {
            impl_->tls13().offer_tls12_fallback();
        }
        auto hello = impl_->tls13().start();
        if (impl_->fallback)
        {
            impl_->first_hello = hello.data;
        }
        impl_->emit(result, hello);
        if (impl_->tls13().early_data_offered())
        {
            impl_->compatibility_ccs(result);
            impl_->early_write.emplace(
                record_protection::tls13(
                    impl_->tls13().cipher_suite(),
                    direction::encrypt,
                    impl_->tls13().traffic_secret(encryption_level::early_data, direction::encrypt)
                )
            );
            impl_->early_remaining = impl_->tls13().early_data_limit();
        }
    }
    impl_->saw_hello = true;
    impl_->awaited_hello = 2;
    return result;
}

session_output session::receive(bytes ciphertext)
{
    return receive_input(ciphertext, false);
}

session_output session::receive_record(bytes ciphertext)
{
    return receive_input(ciphertext, true);
}

session_output session::receive_input(bytes ciphertext, bool single_record, buffer&& storage, record_input* direct)
{
    impl_->usable();
    if (impl_->read_left)
    {
        throw std::logic_error("TLS session left reading");
    }
    storage.clear();
    session_output result{.application = std::move(storage)};
    try
    {
        impl_->receive(ciphertext, result, single_record, direct);
        return result;
    }
    catch (const protocol_error& error)
    {
        impl_->fail(std::move(result.outbound), error.description);
        throw alert_error(error, error.description, impl_->peer_fatal);
    }
    catch (const ech_retry_error&)
    {
        impl_->fail(std::move(result.outbound), alert_description::ech_required);
        throw;
    }
    catch (...)
    {
        impl_->fail(std::move(result.outbound), alert_description::internal_error);
        throw;
    }
}

buffer session::take_pending_alert() noexcept
{
    return impl_ ? std::exchange(impl_->pending_alert, {}) : buffer{};
}

std::size_t session::stream_write_limit(bool tcp) const noexcept
{
    constexpr std::size_t fragment = 16384;
    // Keep the existing 16 KiB handoff for small negotiated records, TLS 1.2's
    // close_notify reservation and custom transports. TCP can gather four full-size records.
    return tcp && !impl_->tls12 ? std::max(fragment, 4 * impl_->send_limit()) : fragment;
}

buffer session::write(bytes plaintext)
{
    buffer result;
    std::span<const std::string_view> tail;
    write_into(plaintext, tail, plaintext.size(), result);
    return result;
}

template <class Buffer>
void session::write_into(bytes& head, std::span<const std::string_view>& tail, std::size_t length, Buffer& result)
{
    record_source source{head, tail};
    source.advance(0);
    if (impl_->key_limit)
    {
        throw record_key_exhausted();
    }
    if (!connected() || impl_->local_close || impl_->write_left)
    {
        throw std::logic_error("TLS session not writable");
    }
    if (impl_->tls12 && length != 0 && !impl_->tls12->can_write_before_close(1 + (length - 1) / impl_->send_limit()))
    {
        impl_->pending_alert = close_notify();
        impl_->key_limit = true;
        throw record_key_exhausted();
    }
    result.clear();
    const auto add_record = [&](buffer record)
    {
        if constexpr (std::is_same_v<Buffer, buffer>)
        {
            if (result.empty())
            {
                result = std::move(record);
                return;
            }
        }
        result.insert(result.end(), record.begin(), record.end());
    };
    try
    {
        if (length != 0 && std::exchange(impl_->update_requested, false))
        {
            add_record(impl_->update(false));
        }
        // Gathered TCP writes may cover several records. Reserve the bounded
        // batch once instead of growing the output at every record boundary.
        if (!impl_->tls12 && length <= 131072 && length > impl_->send_limit())
        {
            const auto records = 1 + (length - 1) / impl_->send_limit();
            result.reserve(result.size() + length + records * server_hello_builder::record_overhead);
        }
        while (length != 0)
        {
            if (!impl_->tls12 && impl_->write.protection().needs_rekey())
            {
                add_record(impl_->update(false)); // Rekey long before the AES-GCM record limit.
            }
            const auto count = std::min<std::size_t>(impl_->send_limit(), length);
            if (impl_->tls12)
            {
                buffer assembled;
                auto part = source.head.first(std::min(count, source.head.size()));
                if (part.size() == count)
                {
                    source.advance(count);
                }
                else
                {
                    assembled.resize(count);
                    source.copy_to(assembled);
                    part = assembled;
                }
                add_record(impl_->tls12->encode(content_type::application, part));
            }
            else
            {
                impl_->write.protection().append_sealed(result, content_type::application, source, count, 0);
            }
            length -= count;
        }
        head = source.head;
        tail = source.tail;
    }
    catch (...)
    {
        impl_->failed = true;
        throw;
    }
}

template void session::write_into(bytes&, std::span<const std::string_view>&, std::size_t, buffer&);
template void session::write_into(bytes&, std::span<const std::string_view>&, std::size_t, record_output&);

buffer session::write_early_response(bytes plaintext)
{
    impl_->usable();
    if (impl_->client_side || !impl_->early_read || !early_data_accepted() || impl_->local_close)
    {
        throw std::logic_error("TLS early response epoch unavailable");
    }
    buffer out;
    try
    {
        while (!plaintext.empty())
        {
            auto part = plaintext.first(std::min(plaintext.size(), impl_->send_limit()));
            append(out, impl_->protect(content_type::application, part));
            plaintext = plaintext.subspan(part.size());
        }
    }
    catch (...)
    {
        impl_->failed = true;
        throw;
    }
    return out;
}

buffer session::write_early(bytes plaintext)
{
    impl_->usable();
    if (!impl_->engine || !impl_->early_write || impl_->read.installed() || !impl_->tls13().early_data_offered())
    {
        throw std::logic_error("TLS early write epoch unavailable");
    }
    if (plaintext.size() > impl_->early_remaining)
    {
        throw std::invalid_argument("TLS early data exceeds early_write_capacity()");
    }
    buffer result;
    impl_->early_remaining -= static_cast<std::uint32_t>(plaintext.size());
    try
    {
        while (!plaintext.empty())
        {
            auto part = plaintext.first(
                std::min<std::size_t>(
                    plaintext.size(),
                    impl_->remembered_limit >= 64 ? impl_->remembered_limit - 1 : 16384
                )
            );
            if (!impl_->early_write)
            {
                throw std::logic_error("TLS early data epoch unavailable");
            }
            append(result, impl_->early_write->seal(content_type::application, part));
            plaintext = plaintext.subspan(part.size());
        }
    }
    catch (...)
    {
        impl_->failed = true;
        throw;
    }
    return result;
}

std::uint32_t session::early_write_capacity() const noexcept
{
    return impl_ && !impl_->failed && impl_->early_write && !impl_->read.installed() ? impl_->early_remaining : 0;
}

bool session::ech_accepted() const noexcept
{
    return connected() && impl_->engine && impl_->tls13().ech_accepted();
}

bool session::hello_retried() const noexcept
{
    return impl_ && impl_->engine && impl_->tls13().hello_retried();
}

bool session::early_data_offered() const noexcept
{
    return impl_ && impl_->engine && impl_->tls13().early_data_offered();
}

bool session::early_data_accepted() const noexcept
{
    return impl_ && impl_->engine && impl_->tls13().early_data_accepted();
}

bool session::resumed() const noexcept
{
    return impl_ && (impl_->tls12 ? impl_->tls12->resumed() : impl_->engine && impl_->tls13().resumed());
}

std::optional<negotiated_parameters> session::negotiated() const noexcept
{
    if (!impl_ || impl_->failed)
    {
        return std::nullopt;
    }
    if (impl_->tls12)
    {
        return impl_->tls12->negotiated();
    }
    return impl_->engine ? impl_->engine->negotiated() : std::nullopt;
}

buffer session::key_update(bool request)
{
    if (!connected() || impl_->local_close || impl_->write_left)
    {
        throw std::logic_error("TLS session not writable");
    }
    if (impl_->tls12)
    {
        throw std::logic_error("KeyUpdate requires TLS 1.3");
    }
    try
    {
        buffer result;
        if (std::exchange(impl_->update_requested, false))
        {
            result = impl_->update(false);
            if (!request)
            {
                return result;
            }
        }
        append(result, impl_->update(request));
        return result;
    }
    catch (...)
    {
        impl_->failed = true;
        throw;
    }
}

buffer session::close_notify()
{
    if (!connected())
    {
        throw std::logic_error("TLS handshake incomplete");
    }
    if (impl_->local_close || impl_->write_left)
    {
        impl_->local_close = true;
        return {};
    }
    impl_->local_close = true;
    return impl_->protect(content_type::alert, buffer_of(1, 0));
}

detached_session session::detach()
{
    impl_->usable();
    if (!connected())
    {
        throw std::logic_error("TLS handshake incomplete");
    }
    detached_session result;
    try
    {
        if (std::exchange(impl_->update_requested, false) && !impl_->local_close && !impl_->write_left)
        {
            result.outbound = impl_->update(false);
        }
    }
    catch (...)
    {
        impl_->failed = true;
        throw;
    }
    result.unread = std::exchange(impl_->partial_record, {});
    impl_->detached = impl_->failed = true;
    return result;
}

buffer session::leave_read()
{
    impl_->usable();
    if (!connected())
    {
        throw std::logic_error("TLS handshake incomplete");
    }
    if (impl_->tls12)
    {
        throw std::system_error(
            std::make_error_code(std::errc::operation_not_supported),
            "leaving TLS one direction at a time requires TLS 1.3"
        );
    }
    if (impl_->read_left)
    {
        throw std::logic_error("TLS session already left reading");
    }
    impl_->read_left = true;
    buffer().swap(impl_->partial_handshake);
    return std::exchange(impl_->partial_record, {});
}

void session::leave_write()
{
    impl_->usable();
    if (!connected())
    {
        throw std::logic_error("TLS handshake incomplete");
    }
    if (impl_->tls12)
    {
        throw std::system_error(
            std::make_error_code(std::errc::operation_not_supported),
            "leaving TLS one direction at a time requires TLS 1.3"
        );
    }
    if (impl_->write_left || impl_->local_close)
    {
        throw std::logic_error("TLS session not writable");
    }
    // A KeyUpdate response is owed only before our next application record, and none follows.
    impl_->write_left = true;
    impl_->update_requested = false;
}

bool session::connected() const noexcept
{
    return impl_ && !impl_->failed && impl_->connected();
}

bool session::peer_closed() const noexcept
{
    return impl_ && impl_->peer_close;
}

std::string_view session::selected_protocol() const noexcept
{
    if (!impl_)
    {
        return {};
    }
    return impl_->tls12 ? impl_->tls12->alpn()
                        : (impl_->engine ? impl_->tls13().selected_protocol() : std::string_view{});
}

std::string_view session::server_name() const noexcept
{
    if (!impl_)
    {
        return {};
    }
    return impl_->tls12 ? impl_->tls12->server_name()
                        : (impl_->engine ? impl_->tls13().server_name() : std::string_view{});
}

bool session::peer_verified() const noexcept
{
    return impl_ && (impl_->tls12 ? impl_->tls12->peer_verified() : impl_->engine && impl_->tls13().peer_verified());
}

const crypto::certificate_chain& session::peer_certificates() const noexcept
{
    static const crypto::certificate_chain empty;
    if (!impl_ || (!impl_->tls12 && !impl_->engine))
    {
        return empty;
    }
    return impl_->tls12 ? impl_->tls12->peer_certificates() : impl_->tls13().peer_certificates();
}

bool session::post_handshake_auth_available() const noexcept
{
    return impl_ && !impl_->tls12 && impl_->engine && !impl_->failed && !impl_->detached && !impl_->local_close
           && !impl_->peer_close && !impl_->read_left && !impl_->write_left
           && impl_->tls13().post_handshake_auth_available();
}

buffer session::request_client_certificate(client_authentication policy)
{
    impl_->usable();
    if (policy == client_authentication::none)
    {
        throw std::invalid_argument("a TLS client certificate request needs request or require");
    }
    if (impl_->tls12 || !impl_->engine || impl_->local_close || impl_->peer_close || impl_->read_left
        || impl_->write_left)
    {
        throw std::logic_error("TLS post-handshake authentication is unavailable on this connection");
    }
    auto message = impl_->tls13().request_client_certificate(policy == client_authentication::require);
    buffer output;
    impl_->emit(output, message);
    return output;
}

bool session::client_certificate_pending() const noexcept
{
    return impl_ && !impl_->tls12 && impl_->engine && impl_->tls13().client_certificate_pending();
}
} // namespace pace::tls
