#pragma once
#include <pace/crypto/certificates.hpp>
#include <pace/crypto/key_exchange.hpp>

#include <string>

#include <openssl/x509.h>

namespace pace::crypto::detail
{
using parsed_certificate = std::unique_ptr<X509, decltype(&X509_free)>;
parsed_certificate parse_leaf(const certificate_chain& chain);
void recycle_leaf(parsed_certificate leaf, const buffer& der) noexcept;
bool verify_handshake_signature(X509* leaf, signature scheme, bytes message, bytes signature_bytes, bool tls12);

// Test support for Wycheproof vectors: verification with a DER SubjectPublicKeyInfo, and ECDH with a given
// private scalar through the same peer-point validation as a TLS key share.
bool verify_spki_signature(bytes spki, signature scheme, bytes message, bytes proof);
buffer ecdh_with_private_key(group named_group, bytes private_scalar, bytes peer_point);

struct provider_access
{
    /// Adds the shared platform roots to an OpenSSL store, such as a libssl context's.
    static void add_system_roots(X509_STORE* target);
    static std::shared_ptr<const trust_store> retain_trust_store(X509_STORE* source);
    static EVP_PKEY* private_key(const credentials& identity);

    static void verify_server(
        const trust_store& trust,
        X509* leaf,
        const certificate_chain& chain,
        std::string_view name,
        bytes stapled_ocsp
    );
};
} // namespace pace::crypto::detail
