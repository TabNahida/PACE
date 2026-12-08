#pragma once
#include <pace/crypto/certificates.hpp>
#include <pace/crypto/key_exchange.hpp>
#include "crypto/bytes.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <openssl/x509.h>

namespace pace::crypto::detail
{
using parsed_certificate = std::unique_ptr<X509, decltype(&X509_free)>;
parsed_certificate parse_leaf(const certificate_chain& chain);
void recycle_leaf(parsed_certificate leaf, const buffer& der) noexcept;
bool verify_handshake_signature(X509* leaf, signature_scheme scheme, bytes message, bytes signature_bytes, bool tls12);

// Android's CA store: the system roots without those the user disabled, then the roots the user added. Each
// directory holds one PEM certificate per file, possibly with text around it. Platform independent for tests.
std::vector<parsed_certificate> android_roots(
    const std::filesystem::path& system,
    const std::filesystem::path& added,
    const std::filesystem::path& removed
);

// Test support for Wycheproof vectors: verification with a DER SubjectPublicKeyInfo, and ECDH with a given
// private scalar through the same peer-point validation as a TLS key share.
bool verify_spki_signature(bytes spki, signature_scheme scheme, bytes message, bytes proof);
secret_buffer ecdh_with_private_key(named_group group, bytes private_scalar, bytes peer_point);

// TLS 1.3 verification with a peer-supplied DER SubjectPublicKeyInfo, such as a delegated credential's. False for
// a malformed key, a key weaker than PACE accepts in certificates, a key that does not match the scheme or a bad
// signature.
bool verify_peer_spki_signature(bytes spki, signature_scheme scheme, bytes message, bytes proof);

// RFC 9345 section 4.2: the notBefore of a leaf certificate that may sign delegated credentials (with the
// DelegationUsage extension and the digitalSignature key usage), or nothing.
std::optional<std::chrono::sys_seconds> delegation_not_before(X509* leaf);

// A rejected peer certificate, chain or OCSP response: std::system_error(protocol_error), as the API documents.
class certificate_rejected : public std::system_error
{
public:
    explicit certificate_rejected(const std::string& reason)
        : std::system_error(std::make_error_code(std::errc::protocol_error), reason)
    {
    }

    explicit certificate_rejected(const char* reason)
        : std::system_error(std::make_error_code(std::errc::protocol_error), reason)
    {
    }
};

struct verification_period
{
    std::chrono::sys_seconds not_before = std::chrono::sys_seconds::min();
    std::chrono::sys_seconds not_after = std::chrono::sys_seconds::max();
};

} // namespace pace::crypto::detail

namespace pace::crypto
{
struct provider_access
{
    /// Adds the shared platform roots to an OpenSSL store, such as a libssl context's.
    static void add_system_roots(X509_STORE* target);
    static std::shared_ptr<const trust_store> retain_trust_store(X509_STORE* source);
#ifdef __APPLE__
    /// An empty store that, like trust_store::system_default() on iOS, evaluates chains its own roots do not
    /// anchor with the Security framework. Lets macOS tests exercise the iOS trust path; non-empty `anchors`
    /// replace the platform's anchors in that evaluation.
    static std::shared_ptr<const trust_store> platform_trust_store(certificate_chain anchors = {});
#endif
    static EVP_PKEY* private_key(const credentials& identity);
    /// The classical private key of a TLS key share, for tls::client_hello_builder.
    static secret_buffer ephemeral_private_key(const key_exchange& exchange);
    static bool accepts_chain_signatures(const credentials& identity, std::span<const std::uint16_t> algorithms);
    static bool allows_client_signing(const credentials& identity);
    static bool can_sign(const credentials& identity, signature_scheme scheme, bool tls12);
    static detail::buffer sign(const credentials& identity, signature_scheme scheme, detail::bytes message, bool tls12);

    static void verify_client(const trust_store& trust, X509* leaf, const certificate_chain& chain);
    static void verify_presented_strength(
        X509* leaf,
        const certificate_chain& chain,
        detail::verification_period* validity = nullptr
    );
    /// Rejects a leaf outside its notBefore..notAfter period at the current time.
    static void verify_current(X509* leaf);
    static std::uint64_t trust_version(const trust_store& trust) noexcept;
    /// Whether the store trusts the platform's roots, loaded into it or evaluated by the platform.
    static bool uses_system_roots(const trust_store& trust) noexcept;
    static bool matches_identity(X509* leaf, std::string_view name);
    static std::array<std::byte, 32> spki_sha256(X509* leaf);
    static void verify_presented_ocsp(
        X509* leaf,
        const certificate_chain& chain,
        detail::bytes staple,
        detail::verification_period* validity
    );
    static void verify_server(
        const trust_store& trust,
        X509* leaf,
        const certificate_chain& chain,
        std::string_view name,
        detail::bytes stapled_ocsp,
        detail::verification_period* validity = nullptr
    );

private:
    static void verify_chain(
        const trust_store& trust,
        X509* leaf,
        const certificate_chain& chain,
        std::string_view name,
        detail::bytes stapled_ocsp,
        detail::verification_period* validity
    );
};
} // namespace pace::crypto
