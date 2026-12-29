#pragma once

#include <pace/crypto/primitives.hpp>

#ifdef PACE_HAS_CRYPTO
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>

namespace pace::crypto
{
/// TLS SignatureScheme code points (RFC 8446 section 4.2.3) that PACE can sign and verify.
enum class signature_scheme : std::uint16_t
{
    rsa_pkcs1_sha256 = 0x0401,
    rsa_pkcs1_sha384 = 0x0501,
    ecdsa_p256_sha256 = 0x0403,
    ecdsa_p384_sha384 = 0x0503,
    rsa_pss_rsae_sha256 = 0x0804,
    rsa_pss_rsae_sha384 = 0x0805,
    ed25519 = 0x0807,
    rsa_pss_pss_sha256 = 0x0809,
    rsa_pss_pss_sha384 = 0x080a
};

/// DER certificates, leaf first.
using certificate_chain = std::vector<std::vector<std::byte>>;
/// Parses every CERTIFICATE block of `pem`. Throws std::invalid_argument for anything else, for a block that does not
/// parse or for no certificate.
[[nodiscard]] certificate_chain certificates_from_pem(std::string_view pem);

/// Owned metadata from one certificate. Use subject and issuer for display only.
struct certificate_info
{
    /// Unsigned big-endian magnitude, without DER sign padding.
    std::vector<std::byte> serial_number{};
    std::string subject{}, issuer{};
    std::vector<std::byte> subject_der{}, issuer_der{};
    std::vector<std::string> dns_names{}, email_addresses{}, uris{};
    /// Each address is four or sixteen bytes in network order.
    std::vector<std::vector<std::byte>> ip_addresses{};
    std::chrono::sys_seconds not_before{}, not_after{};
    /// The CA flag from Basic Constraints. False when the extension is absent.
    bool is_ca = false;
    /// Extended Key Usage object identifiers in dotted decimal form.
    std::vector<std::string> extended_key_usages{};
};

/// Reads a single DER certificate without verifying trust, identity, signature or validity.
/// Throws std::invalid_argument for malformed input. Use trust_store for chain verification.
[[nodiscard]] certificate_info inspect_certificate(std::span<const std::byte> certificate);

/// A certificate chain and the private key or signer that proves it. Immutable and shared by reference counting.
class credentials
{
public:
    /// The chain is leaf first, in DER. The private key may be unencrypted PEM or DER. Throws
    /// std::invalid_argument for an empty chain, unparsable input or a key that does not match the leaf.
    credentials(certificate_chain chain, std::span<const std::byte> private_key);
    /// Fresh P-256 key and one-day self-signed certificate for fingerprint-authenticated sessions.
    [[nodiscard]] static std::shared_ptr<const credentials> self_signed_p256();
    /// Loads a PEM chain and its unencrypted PEM private key from files. Throws std::system_error with the
    /// operating system's code for an unreadable file and std::invalid_argument for invalid PEM or a mismatched key.
    [[nodiscard]] static std::shared_ptr<const credentials> from_pem_files(
        const std::filesystem::path& chain,
        const std::filesystem::path& key
    );
    /// An encrypted PEM private key (for example PKCS#8 with PBES2). PACE wipes its copy of the password after
    /// loading; the caller's string is the caller's to wipe.
    credentials(certificate_chain chain, std::span<const std::byte> private_key, std::string password);
    /// Signs with an external key. The callback receives the selected scheme and the message, runs synchronously
    /// on the context of the handshake that needs it, and must not block. It returns the signature or throws.
    /// Throws std::invalid_argument for an empty chain or callback, or a certificate that does not parse.
    using signing_callback = std::function<std::vector<std::byte>(signature_scheme, std::span<const std::byte>)>;
    credentials(certificate_chain chain, signing_callback sign);
    ~credentials();
    credentials(const credentials&) = delete;
    credentials& operator=(const credentials&) = delete;
    [[nodiscard]] const certificate_chain& chain() const noexcept;
    [[nodiscard]] bool supports(signature_scheme scheme) const;
    [[nodiscard]] std::vector<std::byte> sign(signature_scheme scheme, std::span<const std::byte> message) const;

private:
    friend struct provider_access;
    struct implementation;
    explicit credentials(std::unique_ptr<implementation> identity);
    std::unique_ptr<implementation> impl_;
};

/// Whether the DER `certificate` is valid for `name`: a DNS name, matched against the subject alternative names
/// with a whole leftmost wildcard label, or an IPv4 or IPv6 literal, matched against the IP addresses. The
/// subject's common name is never consulted. A `name` that is empty, starts with a dot or contains a NUL matches
/// no certificate. An empty or unparsable `certificate` throws std::invalid_argument, as in spki_sha256 and
/// verify_signature.
[[nodiscard]] bool matches_identity(std::span<const std::byte> certificate, std::string_view name);
/// SHA-256 of the DER SubjectPublicKeyInfo of `certificate`: the value tls::config::spki_pin expects.
[[nodiscard]] std::array<std::byte, 32> spki_sha256(std::span<const std::byte> certificate);
/// Verifies `signature` over `message` with the public key of the DER `certificate`. Returns false for a bad
/// signature or a key that does not fit `scheme`; a public key that does not decode throws std::invalid_argument.
[[nodiscard]] bool verify_signature(
    std::span<const std::byte> certificate,
    signature_scheme scheme,
    std::span<const std::byte> message,
    std::span<const std::byte> signature
);

/// The roots a new trust_store starts with.
enum class trust_roots
{
    system,
    none
};

/// Trust anchors for server certificate verification. Shared as std::shared_ptr<const trust_store>.
class trust_store
{
public:
    /// Read-only platform roots, loaded on first successful use and shared across clients.
    [[nodiscard]] static std::shared_ptr<const trust_store> system_default();
    explicit trust_store(trust_roots initial = trust_roots::system);
    ~trust_store();
    trust_store(const trust_store&) = delete;
    trust_store& operator=(const trust_store&) = delete;
    /// Adds a DER root. Only before the store is shared: a store in use by a connection must not change. Throws
    /// std::invalid_argument for a certificate that does not parse.
    void add_root(std::span<const std::byte> certificate);
    /// Returns an independent store including these additional anchors.
    [[nodiscard]] std::shared_ptr<const trust_store> with_roots(const certificate_chain& additional) const;
    /// Returns an independent store including the PEM certificates in the file. Throws std::system_error with the
    /// operating system's code for an unreadable file and std::invalid_argument for invalid PEM.
    [[nodiscard]] std::shared_ptr<const trust_store> with_roots_from_pem_file(const std::filesystem::path& path) const;
    /// Verifies a chain presented by a server for `peer_name`, matched as by matches_identity. Throws
    /// std::system_error(protocol_error) for an untrusted or invalid chain, an identity mismatch or an invalid
    /// stapled OCSP response, and std::invalid_argument for a `peer_name` that is empty, starts with a dot or
    /// contains a NUL.
    void verify_server(
        const certificate_chain& chain,
        std::string_view peer_name,
        std::span<const std::byte> stapled_ocsp = {}
    ) const;

private:
    friend struct provider_access;
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::crypto
#endif
