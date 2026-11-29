#pragma once
#include <pace/crypto/certificates.hpp>

#include <string>

#include <openssl/x509.h>

namespace pace::crypto::detail
{
using parsed_certificate = std::unique_ptr<X509, decltype(&X509_free)>;
parsed_certificate parse_leaf(const certificate_chain& chain);
void recycle_leaf(parsed_certificate leaf, const buffer& der) noexcept;
bool verify_handshake_signature(X509* leaf, signature scheme, bytes message, bytes proof, bool tls12);

struct provider_access
{
    /// Adds the shared platform roots to an OpenSSL store, such as a libssl context's.
    static void add_system_roots(X509_STORE* target);

    static void verify_server(
        const trust_store& trust,
        X509* leaf,
        const certificate_chain& chain,
        std::string_view name,
        bytes stapled_ocsp
    );
};
} // namespace pace::crypto::detail
