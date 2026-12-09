#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace pace::tls
{
/// One handshake message of a TLS 1.3 server's encrypted first flight, in flight order.
struct flight_message
{
    /// Handshake type: encrypted_extensions (8), certificate_request (13), certificate (11),
    /// compressed_certificate (25), certificate_verify (15) or finished (20).
    std::uint8_t type = 0;
    /// Length with the four-byte handshake header. For CertificateVerify, the largest length its signature can have.
    std::size_t size = 0;
};

/// One TLS record of a TLS 1.3 server's encrypted first flight; see server_hello_builder::set_flight_layout.
struct flight_record
{
    /// How many consecutive handshake messages of the flight the record carries, at least one.
    std::size_t messages = 1;
    /// The record's length on the wire, its five-byte header included, reached with TLS 1.3 record padding.
    /// Zero sends the record without padding.
    std::size_t wire_size = 0;
};

namespace detail
{
struct server_hello_draft;
} // namespace detail

/// The ServerHello and first flight that `config::finalize_server_hello` may change. Every change deliberately
/// departs from what RFC 8446 lets a server send, so that the handshake resembles another server's; see the TLS
/// reference before using one.
class server_hello_builder
{
public:
    /// Bytes a TLS 1.3 record adds to the handshake messages it carries: the five-byte header, the inner content
    /// type and the 16-byte AEAD tag of every TLS 1.3 cipher suite.
    static constexpr std::size_t record_overhead = 22;

    server_hello_builder(const server_hello_builder&) = delete;
    server_hello_builder& operator=(const server_hello_builder&) = delete;
    ~server_hello_builder() = default;

    /// The ServerHello handshake message, with its four-byte header, as it will be sent (an accepted ECH
    /// confirmation is written into its random afterwards). Valid until the builder changes or the hook returns.
    [[nodiscard]] std::span<const std::byte> message() const noexcept;
    /// True for the ServerHello that answers the second ClientHello after a HelloRetryRequest.
    [[nodiscard]] bool hello_retried() const noexcept;
    /// True when the server accepted a PSK: the flight then has no Certificate or CertificateVerify.
    [[nodiscard]] bool resumed() const noexcept;
    /// The largest record, in bytes on the wire, that the client accepts: its record_size_limit plus 21, or 16406.
    [[nodiscard]] std::size_t max_record_size() const noexcept;
    /// The handshake messages of the encrypted first flight under the current ServerHello and signature scheme.
    [[nodiscard]] std::vector<flight_message> flight() const;

    /// Send `server_hello`, a complete ServerHello handshake message with its four-byte header such as another
    /// server's answer to this ClientHello, instead of PACE's own. PACE keeps its random, legacy_session_id,
    /// cipher suite and extension order, writes its own key share into the key_share extension and uses it in the
    /// transcript. The random is sent as given: never reuse one template across connections. Throws
    /// std::invalid_argument unless it selects TLS 1.3 with a cipher suite and group that this server is configured
    /// for and the client offered, echoes the client's legacy_session_id, carries a key share of the length this
    /// server's share for that group has, and has no extension but supported_versions, key_share and, exactly when the
    /// server accepted a PSK, pre_shared_key selecting identity 0. After a HelloRetryRequest the cipher suite and group
    /// must be the retry's; with a PSK, the cipher suite must be the server's choice.
    void use_template(std::span<const std::byte> server_hello);
    /// Sign CertificateVerify with `scheme` even when the client's signature_algorithms does not offer it. Throws
    /// std::invalid_argument for a scheme TLS 1.3 CertificateVerify cannot use or the credentials do not support.
    /// A resumed handshake sends no CertificateVerify, so the scheme then has no effect.
    void force_signature_scheme(crypto::signature_scheme scheme);
    /// Lay out the encrypted first flight (see flight()) in these records, in order. Each record carries whole
    /// messages; together the records carry every message. Throws std::invalid_argument for a record without
    /// messages, a message count that differs from the flight's, a wire_size above max_record_size(), or a record
    /// whose messages plus record_overhead exceed its wire_size, or max_record_size() when it has none. An empty
    /// layout restores PACE's own, which packs consecutive messages into as few records as fit.
    void set_flight_layout(std::vector<flight_record> layout);
    /// Send empty application_data records padded to these wire sizes: `after_finished` right after the record
    /// with the server's Finished, `after_client_finished` once the client's Finished is processed (after any
    /// NewSessionTicket). Throws std::invalid_argument for a size below record_overhead or above max_record_size().
    /// A later call replaces both lists.
    void add_padding_records(std::vector<std::size_t> after_finished, std::vector<std::size_t> after_client_finished);

private:
    friend struct detail::server_hello_draft;
    explicit server_hello_builder(detail::server_hello_draft& draft) noexcept;
    detail::server_hello_draft* draft_;
};
} // namespace pace::tls
#endif
