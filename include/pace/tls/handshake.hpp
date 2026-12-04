#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>
#include <pace/crypto/key_exchange.hpp>
#include <pace/tls/client_hello.hpp>
#include <pace/tls/ech.hpp>
#include <pace/tls/fingerprint.hpp>
#include <pace/tls/ticket.hpp>

#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>

namespace pace::quic
{
struct quic_driver;
} // namespace pace::quic

namespace pace::tls
{
enum class encryption_level
{
    initial,
    early_data,
    handshake,
    application
};

struct handshake_message
{
    encryption_level level;
    std::vector<std::byte> data;
};

enum class protocol_version
{
    automatic,
    tls12,
    tls13
};

struct client_certificate_request
{
    std::span<const std::vector<std::byte>> authorities; // DER-encoded distinguished names.
    std::span<const std::uint16_t> signature_algorithms;
    std::span<const std::uint16_t> signature_algorithms_cert;
    std::span<const std::byte> certificate_types; // TLS 1.2 ClientCertificateType values.
};

struct config;

enum class sni_policy
{
    use_default,
    reject
};

/// The decision returned by a TCP server's ClientHello callback.
class client_hello_action
{
public:
    static client_hello_action proceed() noexcept;
    static client_hello_action select(const config& configuration);
    static client_hello_action reject() noexcept;
    static client_hello_action handoff() noexcept;

private:
    enum class kind
    {
        proceed,
        select,
        reject,
        handoff
    };

    kind kind_ = kind::proceed;
    std::shared_ptr<const config> configuration_;
    friend class stream;
};

struct config
{
    std::shared_ptr<const crypto::credentials> identity;
    std::shared_ptr<const crypto::trust_store> trust;
    std::vector<std::string> alpn;
    // When provided, called on the authenticated ECH inner hello or on the ordinary ClientHello.
    // A null result rejects the handshake. The raw message is borrowed for the callback.
    std::function<std::shared_ptr<const crypto::credentials>(std::string_view, std::span<const std::byte>)>
        select_identity;
    // A pin or verification callback replaces CA chain verification.
    // Clients still verify the server's name/IP. A callback receives the peer-supplied DER chain, leaf first.
    std::optional<std::array<std::byte, 32>> certificate_pin, spki_pin;
    std::function<bool(const crypto::certificate_chain&)> verify_peer;
    bool insecure_skip_verify = false;
    bool request_ocsp = false;
    std::vector<std::byte> ocsp_staple;
    std::function<void(std::string_view)> key_log;
    // TCP record protocol. QUIC always requires TLS 1.3.
    protocol_version version = protocol_version::automatic;
    bool hybrid = true;
    // Optional restrictions on ephemeral key exchange and TLS 1.3 cipher negotiation.
    std::optional<crypto::named_group> key_exchange_group;
    std::optional<crypto::cipher> tls13_cipher;
    // Maximum incoming protected plaintext. Zero omits the RFC 8449 extension.
    std::uint16_t record_size_limit = 0;
    std::shared_ptr<ticket_keys> tickets;
    std::shared_ptr<const session_ticket> resume;
    std::function<void(std::shared_ptr<const session_ticket>)> on_ticket;
    // Zero disables early data. Both endpoints must opt in. A shared ring enforces single use locally.
    std::uint32_t max_early_data = 0;
    // Optional additional atomic replay check (for example, a shared cache across workers).
    // Receives SHA-256(ticket) and its expiration after local single-use validation.
    std::function<bool(std::span<const std::byte>, std::chrono::steady_clock::time_point)> accept_early_data;
    std::vector<std::byte> ech_configs;
    ech_keys decryption_keys;
    // Enable only for a trusted connection carrying reconstructed ClientHelloInner from a frontend.
    bool ech_backend = false;
    // Present for QUIC, including an empty block. Parameters are opaque to TLS.
    std::optional<std::vector<std::byte>> quic_parameters;
    // On the client, overrides identity when the server requests authentication. Views are borrowed.
    std::function<std::shared_ptr<const crypto::credentials>(const client_certificate_request&)> select_client_identity;
    // On the server, require a fresh client certificate and apply the configured verification policy.
    bool require_client_certificate = false;
    // Override the client SNI independently of peer verification. An empty string suppresses SNI.
    std::optional<std::string> server_name;
    std::map<std::string, std::shared_ptr<const config>, std::less<>> server_names;
    sni_policy missing_sni = sni_policy::use_default;
    sni_policy unknown_sni = sni_policy::use_default;
    // TCP only. Called once with the first wire ClientHello, before the handshake writes any bytes.
    std::function<client_hello_action(const client_hello&)> on_client_hello;
    // On the server, request a fresh client certificate and accept an empty Certificate.
    // Both client authentication modes disable tickets.
    bool request_client_certificate = false;
    // TCP clients only. Send this ClientHello layout instead of PACE's own; see tls::fingerprints.
    std::shared_ptr<const client_hello_template> fingerprint;
    // TCP clients only. Called for each ClientHello after its key shares exist and before it enters the
    // transcript and is sent; with ECH it receives the encrypted inner ClientHello.
    std::function<void(client_hello_builder&)> finalize_client_hello;
};

/// Add a retained virtual host. Exact DNS names win over the longest matching wildcard suffix.
void add_server_name(config& configuration, std::string_view name, const config& selected);
/// Extend the configured trust store. A null store uses platform roots.
void load_verify_file(config& configuration, const std::string& path);
void load_verify_pem(config& configuration, std::string_view pem);
/// Load a PEM chain and matching private key.
void use_certificate_chain(config& configuration, const std::string& chain, const std::string& key);

class handshake12;

// TLS 1.3 certificate handshake. Each input and output is a complete handshake
// message with its four-byte header. TCP adapters add records; QUIC adapters use CRYPTO frames.
class handshake13
{
public:
    static handshake13 client(config configuration, std::string peer_name);
    using transport_parameters_callback = std::function<std::vector<std::byte>(std::span<const std::byte>)>;
    static handshake13 server(config configuration, transport_parameters_callback negotiate = {});
    // A compatible QUIC version change can change the scope of newly issued tickets after PSK selection.
    static handshake13 server(
        config configuration,
        transport_parameters_callback negotiate,
        std::function<std::vector<std::byte>()> issued_ticket_parameters
    );
    ~handshake13();
    handshake13(handshake13&&) noexcept;
    handshake13& operator=(handshake13&&) noexcept;

    handshake_message start();
    std::vector<handshake_message> receive(encryption_level level, std::span<const std::byte> message);
    bool has_handshake_keys() const noexcept;
    bool connected() const noexcept;
    bool ech_accepted() const noexcept;
    bool hello_retried() const noexcept;
    bool resumed() const noexcept;
    bool early_data_offered() const noexcept;
    bool early_data_accepted() const noexcept;
    std::uint32_t early_data_limit() const noexcept;
    crypto::cipher cipher_suite() const;
    std::span<const std::byte> traffic_secret(encryption_level level, crypto::direction direction) const;
    std::string_view alpn() const noexcept;
    const crypto::certificate_chain& peer_certificates() const noexcept;
    // For transport key installation. Treat these parameters as provisional until Finished.
    std::optional<std::span<const std::byte>> received_quic_parameters() const noexcept;
    std::span<const std::byte> peer_quic_parameters() const;

private:
    friend class session;
    friend struct quic::quic_driver;
    void continue_tls12(handshake12& fallback, std::span<const std::byte> client_hello);
    std::string_view server_name() const noexcept;
    bool peer_verified() const noexcept;
    std::uint16_t peer_record_limit() const noexcept;
    void offer_tls12_fallback();
    struct implementation;
    explicit handshake13(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
