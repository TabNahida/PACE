#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/key_exchange.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace pace::tls
{
/// An RFC 8701 GREASE placeholder for cipher suite, group, signature scheme, version and PSK mode lists.
/// Every RFC 8701 value (0x?a?a with equal bytes) marks a GREASE position; each connection substitutes its own value.
inline constexpr std::uint16_t grease = 0x0a0a;

/// ClientHello extension code points that a template describes by fields rather than raw bytes.
/// Any other value is sent with the entry's `data` as its body.
enum class extension_type : std::uint16_t
{
    server_name = 0,
    status_request = 5,
    supported_groups = 10,
    ec_point_formats = 11,
    signature_algorithms = 13,
    alpn = 16,
    signed_certificate_timestamp = 18,
    padding = 21,
    extended_master_secret = 23,
    compress_certificate = 27,
    record_size_limit = 28,
    delegated_credentials = 34,
    session_ticket = 35,
    pre_shared_key = 41,
    early_data = 42,
    supported_versions = 43,
    psk_key_exchange_modes = 45,
    /// Sent with `data` as given. With config::post_handshake_auth it must be empty; without it, the client declines
    /// every post-handshake CertificateRequest with an empty Certificate.
    post_handshake_auth = 49,
    signature_algorithms_cert = 50,
    key_share = 51,
    application_settings_old = 0x4469,
    application_settings = 0x44cd,
    trust_anchors = 0xca34,
    encrypted_client_hello = 0xfe0d,
    renegotiation_info = 0xff01,
    grease = 0x0a0a
};

/// One ClientHello extension in template order. Which fields apply depends on `type`; see the TLS reference.
struct client_hello_extension
{
    extension_type type{};
    /// Ordered code points: groups, signature schemes, versions, PSK modes, compression algorithms or
    /// the groups that get a key share. May contain `tls::grease`.
    std::vector<std::uint16_t> values{};
    /// ALPN or ALPS protocols.
    std::vector<std::string> protocols{};
    /// The body of a GREASE or send-only extension, or the client's ALPS settings.
    std::vector<std::byte> data{};
    /// For `record_size_limit`: the limit to send, or 0 to send `config::record_size_limit`.
    std::uint16_t record_size_limit = 0;
};

/// A declarative ClientHello for TLS over TCP. Set `config::fingerprint` on a client to send it.
struct client_hello_template
{
    /// Wire order, including suites PACE cannot negotiate. May contain `tls::grease`.
    std::vector<std::uint16_t> cipher_suites{};
    std::vector<client_hello_extension> extensions{};
    /// Permute the extensions on each connection, keeping GREASE, padding and pre_shared_key in place.
    bool shuffle_extensions = false;
    /// Send the X25519 component of the X25519MLKEM768 share as the plain X25519 share.
    bool share_hybrid_x25519 = false;
    /// HPKE AEAD IDs and payload plaintext lengths for a GREASE ECH extension; each connection picks one of each.
    std::vector<std::uint16_t> grease_ech_aeads{1};
    std::vector<std::uint16_t> grease_ech_payload_lengths{128, 160, 192, 224};
};

namespace detail
{
struct client_hello_draft;
} // namespace detail

/// The ClientHello that `config::finalize_client_hello` may change before it is sent.
class client_hello_builder
{
public:
    client_hello_builder(const client_hello_builder&) = delete;
    client_hello_builder& operator=(const client_hello_builder&) = delete;
    ~client_hello_builder() = default;

    /// ClientHello.random, valid until the hook returns.
    [[nodiscard]] std::span<const std::byte, 32> random() const noexcept;
    /// legacy_session_id at its current length, valid until it is resized or the hook returns.
    [[nodiscard]] std::span<const std::byte> session_id() const noexcept;
    /// ClientHello.random for writing. Throws std::logic_error after a HelloRetryRequest, where RFC 8446
    /// requires the first ClientHello's value.
    [[nodiscard]] std::span<std::byte, 32> mutable_random();
    /// legacy_session_id for writing. Throws std::logic_error after a HelloRetryRequest.
    [[nodiscard]] std::span<std::byte> mutable_session_id();
    /// Set the session ID length, at most 32 bytes (std::invalid_argument otherwise). Added bytes are zero. Throws
    /// std::logic_error after a HelloRetryRequest.
    void resize_session_id(std::size_t size);
    /// True for the second ClientHello after a HelloRetryRequest. Its random and session ID are the first
    /// ClientHello's and cannot change.
    [[nodiscard]] bool hello_retried() const noexcept;
    /// Groups that carry a key share, in wire order, without GREASE.
    [[nodiscard]] std::vector<crypto::named_group> key_share_groups() const;
    /// The key_exchange bytes sent for a group.
    [[nodiscard]] std::vector<std::byte> key_share(crypto::named_group named_group) const;
    /// The ephemeral classical private key for a group with a key share: the X25519 scalar (for
    /// x25519_mlkem768, its X25519 component) or the big-endian P-256 or P-384 scalar. Throws
    /// std::invalid_argument for a group without a key share.
    [[nodiscard]] crypto::secret_buffer ephemeral_private_key(crypto::named_group named_group) const;
    /// The handshake message with its four-byte header as it will be sent, with the session ID bytes zeroed
    /// and any PSK binders zero.
    [[nodiscard]] std::vector<std::byte> serialized_without_session_id() const;

private:
    friend struct detail::client_hello_draft;
    explicit client_hello_builder(detail::client_hello_draft& draft) noexcept;
    detail::client_hello_draft* draft_;
};

/// Built-in browser templates. Versioned names are fixed; the unversioned names follow the newest preset
/// of each browser and change between PACE releases.
namespace fingerprints
{
[[nodiscard]] std::shared_ptr<const client_hello_template> chrome_131();
[[nodiscard]] std::shared_ptr<const client_hello_template> chrome_133();
[[nodiscard]] std::shared_ptr<const client_hello_template> chrome_155();
[[nodiscard]] std::shared_ptr<const client_hello_template> edge_106();
[[nodiscard]] std::shared_ptr<const client_hello_template> firefox_148();
[[nodiscard]] std::shared_ptr<const client_hello_template> ios_14();
[[nodiscard]] std::shared_ptr<const client_hello_template> safari_16_0();
[[nodiscard]] std::shared_ptr<const client_hello_template> safari_26_3();
/// Currently chrome_155().
[[nodiscard]] std::shared_ptr<const client_hello_template> chrome();
/// Chromium-based: currently chrome_155().
[[nodiscard]] std::shared_ptr<const client_hello_template> edge();
/// Currently firefox_148().
[[nodiscard]] std::shared_ptr<const client_hello_template> firefox();
/// Currently safari_26_3().
[[nodiscard]] std::shared_ptr<const client_hello_template> safari();
} // namespace fingerprints
} // namespace pace::tls
#endif
