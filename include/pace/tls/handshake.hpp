#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>
#include <pace/crypto/key_exchange.hpp>
#include <pace/tls/alert.hpp>
#include <pace/tls/client_hello.hpp>
#include <pace/tls/ech.hpp>
#include <pace/tls/fingerprint.hpp>
#include <pace/tls/server_hello.hpp>
#include <pace/tls/ticket.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pace::quic::detail
{
struct driver;
} // namespace pace::quic::detail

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
    encryption_level level{};
    std::vector<std::byte> data{};
};

enum class protocol_version
{
    automatic,
    tls12,
    tls13
};

/// Which endpoint orders the mutually acceptable cipher suites on a server.
enum class cipher_preference
{
    server,
    client
};

/// Parameters of the completed initial handshake. The version is never automatic.
struct negotiated_parameters
{
    protocol_version version{};
    /// IANA cipher suite number, including authentication and key exchange for TLS 1.2.
    std::uint16_t cipher_suite{};
    /// Empty on TLS 1.2 resumption, which performs no key exchange.
    std::optional<crypto::named_group> group{};
    /// Empty on resumption or when the peer did not sign a message in the initial handshake.
    std::optional<crypto::signature_scheme> peer_signature{};
};

/// IANA name of a supported suite, or an empty view for an unknown number.
[[nodiscard]] std::string_view cipher_suite_name(std::uint16_t suite) noexcept;

/// Whether a server asks its clients for a certificate.
enum class client_authentication
{
    /// Never ask.
    none,
    /// Ask, and accept a client that sends no certificate.
    request,
    /// Ask, and fail the handshake unless the client sends a certificate.
    require
};

struct client_certificate_request
{
    std::span<const std::vector<std::byte>> authorities{}; // DER-encoded distinguished names.
    std::span<const std::uint16_t> signature_algorithms{};
    std::span<const std::uint16_t> signature_algorithms_cert{};
    std::span<const std::byte> certificate_types{}; // TLS 1.2 ClientCertificateType values.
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
    /// Continue the handshake with the listener's configuration.
    [[nodiscard]] static client_hello_action proceed() noexcept;
    /// Continue the handshake with a copy of `configuration`.
    [[nodiscard]] static client_hello_action select(const config& configuration);
    /// Fail the handshake with an alert.
    [[nodiscard]] static client_hello_action reject() noexcept;
    /// Stop before writing any TLS bytes and return the transport (stream::handshake_with_handoff).
    [[nodiscard]] static client_hello_action handoff() noexcept;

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
    std::shared_ptr<const crypto::credentials> identity{};
    std::shared_ptr<const crypto::trust_store> trust{};
    std::vector<std::string> alpn{};
    // On the server, called with the SNI name and the raw ClientHello message (the authenticated ECH inner hello,
    // or the ordinary ClientHello) to choose credentials. A null result rejects the handshake. The message is
    // borrowed for the call.
    std::function<std::shared_ptr<const crypto::credentials>(std::string_view, std::span<const std::byte>)>
        select_identity{};
    // Peer verification. Set at most one of certificate_pin (SHA-256 of the leaf certificate), spki_pin
    // (crypto::spki_sha256 of the leaf), verify_peer and insecure_skip_verify; none selects CA chain verification
    // against `trust`. Setting two throws std::invalid_argument when the stream or session is created. Clients still
    // verify the server's name or IP address under a pin. verify_peer receives the peer's DER chain, leaf first.
    // Pins and verify_peer also require the leaf to be within its validity period.
    std::optional<std::array<std::byte, 32>> certificate_pin{}, spki_pin{};
    std::function<bool(const crypto::certificate_chain&)> verify_peer{};
    bool insecure_skip_verify = false;
    // Clients only. With a pin or verify_peer, accept an empty peer name, so that the pin or callback alone
    // authenticates the server. Otherwise an empty peer name throws std::invalid_argument, as under CA verification.
    bool allow_empty_peer_name = false;
    // Ask the server for an OCSP staple and verify one that it sends. A missing staple is accepted (soft-fail, as
    // browsers do); the TLS Feature (must-staple) certificate extension is not enforced.
    bool request_ocsp = false;
    std::vector<std::byte> ocsp_staple{};
    std::function<void(std::string_view)> key_log{};
    // TCP record protocol. QUIC always requires TLS 1.3.
    protocol_version version = protocol_version::automatic;
    // Key exchange groups, in preference order. Empty selects x25519_mlkem768, x25519, p256, p384. A client sends
    // key shares for the X25519 groups listed, or for the first group when it lists neither. TLS 1.2 uses the
    // listed groups it supports (x25519, p256, p384). A duplicate throws std::invalid_argument.
    std::vector<crypto::named_group> groups{};
    // TLS 1.3 cipher suites, in preference order. Empty selects aes_128_gcm, aes_256_gcm, chacha20_poly1305.
    std::vector<crypto::cipher> tls13_ciphers{};
    // Maximum incoming protected plaintext. Zero omits the RFC 8449 extension.
    std::uint16_t record_size_limit = 0;
    std::shared_ptr<ticket_keys> tickets{};
    std::shared_ptr<const session_ticket> resume{};
    std::function<void(std::shared_ptr<const session_ticket>)> on_ticket{};
    // Zero disables early data. Both endpoints must opt in. The ticket ring refuses a ticket's early data again
    // while a replay of its ClientHello could still pass the ticket age check (at most 20 s).
    std::uint32_t max_early_data = 0;
    // Optional additional replay check against a store kept outside the ring, such as a cache that several workers
    // or processes share. Called after the ring accepted the early data, with SHA-256 of the
    // ticket (32 bytes, borrowed for the call) and the wall-clock time until which a replay could still pass the
    // age check. Atomically record the digest until that time and return true, or return false, when it is already
    // recorded or cannot be, to refuse the early data; the handshake then continues without it. An exception
    // fails the handshake.
    std::function<bool(std::span<const std::byte>, std::chrono::system_clock::time_point)> accept_early_data{};
    std::vector<std::byte> ech_configs{};
    ech_keys decryption_keys{};
    // Enable only for a trusted connection carrying reconstructed ClientHelloInner from a frontend.
    bool ech_backend = false;
    // On the client, overrides identity when the server requests authentication. Views are borrowed.
    std::function<std::shared_ptr<const crypto::credentials>(const client_certificate_request&)>
        select_client_identity{};
    // On the server, whether to ask clients for a fresh certificate. A certificate a client sends is verified under
    // the configured verification policy. Both request and require disable tickets.
    client_authentication client_auth = client_authentication::none;
    // Override the client SNI independently of peer verification. An empty string suppresses SNI.
    std::optional<std::string> server_name{};
    // Virtual hosts. Fill it only with add_server_name, which normalizes the keys (lower case, "*." for a wildcard)
    // and validates the hosts; a server rejects a table with any other key with std::invalid_argument.
    std::map<std::string, std::shared_ptr<const config>, std::less<>> server_names{};
    sni_policy missing_sni = sni_policy::use_default;
    sni_policy unknown_sni = sni_policy::use_default;
    // TCP only. Called once with the first wire ClientHello, before the handshake writes any bytes.
    std::function<client_hello_action(const client_hello&)> on_client_hello{};
    // TCP clients only. Send this ClientHello layout instead of PACE's own; see tls::fingerprints.
    std::shared_ptr<const client_hello_template> fingerprint{};
    // TCP clients only. Called for each ClientHello after its key shares exist and before it enters the
    // transcript and is sent; with ECH it receives the encrypted inner ClientHello.
    std::function<void(client_hello_builder&)> finalize_client_hello{};
    /// TLS 1.3 post-handshake client authentication (RFC 8446 section 4.6.2), over TCP only.
    ///
    /// A client offers it in its ClientHello and answers a server's later CertificateRequest with
    /// select_client_identity or identity, or with an empty Certificate when neither yields a compatible one. With
    /// a ClientHello template, the template needs an empty extension_type::post_handshake_auth slot; a template that
    /// lists one without this flag sends it and declines every request. A server may call
    /// session::request_client_certificate or stream::request_client_certificate when the client offered it, and
    /// verifies the client's certificate under the verification policy of this configuration (trust, a pin,
    /// verify_peer or insecure_skip_verify). That policy must be set, as for client_auth, or creating the server
    /// throws std::invalid_argument. Ignored over QUIC (RFC 9001 section 4.4). Never used on an HTTP/2 connection
    /// (RFC 8740): a client that negotiated h2 fails on a post-handshake CertificateRequest.
    bool post_handshake_auth = false;
    /// TLS 1.3 servers over TCP only. Called for each ServerHello (not a HelloRetryRequest) after the ClientHello
    /// is processed and the credentials are chosen, and before the ServerHello enters the transcript and is sent.
    /// The builder can replace the ServerHello with a template, force the CertificateVerify scheme and lay out and
    /// pad the encrypted records, as a REALITY-style server does. These changes break RFC 8446 on purpose; see the
    /// TLS reference. Unset, the server sends what it always has. A QUIC server throws std::invalid_argument when it
    /// is created; a TLS 1.2 handshake does not call it. An exception fails the handshake with internal_error.
    std::function<void(server_hello_builder&)> finalize_server_hello{};
    /// TLS 1.3 clients only. CertificateVerify signature schemes accepted from a server although the ClientHello
    /// did not offer them, such as ed25519 from a REALITY-style server answering a browser template. The signature
    /// is still verified with the certificate's key. A scheme TLS 1.3 CertificateVerify cannot use throws
    /// std::invalid_argument when the client is created.
    std::vector<crypto::signature_scheme> unoffered_signature_schemes{};
    /// Whether a pin or verify_peer also requires the peer's certificates to be within their validity period.
    /// False skips only that check, for a certificate such as a REALITY server's, whose notBefore and notAfter are
    /// 0001-01-01; names, signatures and key strength are still checked. CA chain verification always checks
    /// validity: false without a pin, verify_peer or insecure_skip_verify throws std::invalid_argument when a
    /// configuration that verifies peers is used.
    bool verify_validity_period = true;
    /// Servers only. DER distinguished names to advertise in initial and post-handshake CertificateRequest
    /// messages. Empty sends no names. This hint never adds trust roots or changes certificate verification.
    /// Invalid encodings or a list that exceeds the wire limits throw std::invalid_argument on server setup.
    std::vector<std::vector<std::byte>> client_authorities{};
    /// Servers only, for TLS 1.2, TLS 1.3 and QUIC. Client order still honors the server's allowlist,
    /// credentials, and the usual session resumption checks.
    cipher_preference cipher_order = cipher_preference::server;
};

/// Add a retained virtual host. Exact DNS names win over the longest matching wildcard suffix.
void add_server_name(config& configuration, std::string_view name, const config& selected);
/// Replace `configuration.trust` with a store that holds its roots and the PEM certificates in a file. When `trust`
/// is null the new store holds only the file's certificates, not the system roots: a server that loads the CA of
/// its clients trusts that CA alone. To add a CA to the system roots, set `trust` to
/// crypto::trust_store::system_default() first, or use its with_roots_from_pem_file.
/// Throws std::system_error with the operating system's code for an unreadable file, std::invalid_argument for
/// invalid PEM or an empty path.
void load_verify_file(config& configuration, const std::filesystem::path& path);
/// As load_verify_file, for PEM certificates in memory. Throws std::invalid_argument for invalid PEM.
void load_verify_pem(config& configuration, std::string_view pem);
/// Load a PEM chain and its matching private key; errors as for load_verify_file.
void use_certificate_chain(config& configuration, const std::filesystem::path& chain, const std::filesystem::path& key);

namespace detail
{
class handshake12;
} // namespace detail

// TLS 1.3 certificate handshake. Each input and output is a complete handshake
// message with its four-byte header. TCP adapters add records; QUIC adapters use CRYPTO frames.
// Views returned by accessors stay valid until the object is next modified, moved or destroyed. A moved-from
// handshake may only be destroyed or assigned to; its const accessors then report "not connected" and empty values.
class handshake13
{
public:
    /// A TLS 1.3 client for TLS over TCP.
    [[nodiscard]] static handshake13 client(config configuration, std::string peer_name);
    /// A QUIC client sending `quic_parameters` (opaque to TLS, possibly empty) as its quic_transport_parameters.
    [[nodiscard]] static handshake13 client(
        config configuration,
        std::string peer_name,
        std::vector<std::byte> quic_parameters
    );
    using transport_parameters_callback = std::function<std::vector<std::byte>(std::span<const std::byte>)>;
    /// A TLS 1.3 server for TLS over TCP.
    [[nodiscard]] static handshake13 server(config configuration);
    /// A QUIC server. `quic_parameters` scope its tickets and are sent unless `negotiate` is set, in which case
    /// `negotiate` receives the client's parameters and returns the server's. A compatible QUIC version change can
    /// change the scope of newly issued tickets after PSK selection: `issued_ticket_parameters`, when set, returns it.
    [[nodiscard]] static handshake13 server(
        config configuration,
        std::vector<std::byte> quic_parameters,
        transport_parameters_callback negotiate = {},
        std::function<std::vector<std::byte>()> issued_ticket_parameters = {}
    );
    ~handshake13();
    handshake13(handshake13&&) noexcept;
    handshake13& operator=(handshake13&&) noexcept;

    /// The client's first message. Send it.
    [[nodiscard]] handshake_message start();
    /// Processes one message and returns the messages to send, in order.
    [[nodiscard]] std::vector<handshake_message> receive(encryption_level level, std::span<const std::byte> message);
    [[nodiscard]] bool has_handshake_keys() const noexcept;
    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] bool ech_accepted() const noexcept;
    [[nodiscard]] bool hello_retried() const noexcept;
    [[nodiscard]] bool resumed() const noexcept;
    /// Empty until the handshake completes and on a moved-from engine.
    [[nodiscard]] std::optional<negotiated_parameters> negotiated() const noexcept;
    [[nodiscard]] bool early_data_offered() const noexcept;
    [[nodiscard]] bool early_data_accepted() const noexcept;
    [[nodiscard]] std::uint32_t early_data_limit() const noexcept;
    [[nodiscard]] crypto::cipher cipher_suite() const;
    [[nodiscard]] std::span<const std::byte> traffic_secret(encryption_level level, crypto::direction direction) const;
    /// The negotiated ALPN protocol, or an empty view.
    [[nodiscard]] std::string_view selected_protocol() const noexcept;
    [[nodiscard]] const crypto::certificate_chain& peer_certificates() const noexcept;
    // For transport key installation. Treat these parameters as provisional until Finished.
    [[nodiscard]] std::optional<std::span<const std::byte>> received_quic_parameters() const noexcept;
    [[nodiscard]] std::span<const std::byte> peer_quic_parameters() const;

private:
    friend class session;
    friend struct quic::detail::driver;
    void continue_tls12(detail::handshake12& fallback, std::span<const std::byte> client_hello);
    [[nodiscard]] std::string_view server_name() const noexcept;
    [[nodiscard]] bool peer_verified() const noexcept;
    [[nodiscard]] std::uint16_t peer_record_limit() const noexcept;
    // The largest handshake message, with its header, to buffer from the peer when it starts with `type`.
    [[nodiscard]] std::size_t peer_message_limit(unsigned type) const noexcept;
    void offer_tls12_fallback();
    // A server takes the ECH frontend that already processed its first ClientHello, and the inner hello it opened,
    // so that ClientHello is decrypted once.
    void adopt_ech_frontend(ech_frontend frontend, std::optional<std::vector<std::byte>> inner);
    // Post-handshake client authentication over TCP (RFC 8446 section 4.6.2), driven by session. `client_secret` is
    // the client's current application traffic secret.
    [[nodiscard]] bool post_handshake_auth_available() const noexcept;
    [[nodiscard]] handshake_message request_client_certificate(bool required);
    [[nodiscard]] std::vector<handshake_message> receive_post_handshake(
        std::span<const std::byte> message,
        std::span<const std::byte> client_secret
    );
    [[nodiscard]] bool client_certificate_pending() const noexcept;
    [[nodiscard]] bool client_certificate_answer_started() const noexcept;
    // What a server's config::finalize_server_hello chose for its records, taken once by session: the layout of
    // the encrypted first flight (empty for PACE's own) and the wire sizes of the padding records sent after the
    // server's Finished or after the client's.
    [[nodiscard]] std::vector<flight_record> take_flight_layout() noexcept;
    [[nodiscard]] std::vector<std::size_t> take_padding_records(bool after_client_finished) noexcept;
    struct implementation;
    explicit handshake13(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
