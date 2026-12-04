#pragma once

#include <pace/crypto/provider.hpp>

#ifdef PACE_HAS_CRYPTO
#include <functional>
#include <string>

namespace pace::crypto
{
namespace detail
{
struct provider_access;
} // namespace detail

enum class signature : std::uint16_t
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

using certificate_chain = std::vector<std::vector<std::byte>>;
certificate_chain certificates_from_pem(std::string_view pem);

// The chain is leaf first, in DER. The private key may be unencrypted PEM or DER.
class credentials
{
public:
    credentials(certificate_chain chain, std::span<const std::byte> private_key);
    /// Loads a PEM chain and its unencrypted PEM private key from files.
    /// Throws std::system_error(protocol_error) for unreadable files, invalid PEM or mismatched keys.
    static std::shared_ptr<const credentials> from_pem_files(const std::string& chain, const std::string& key);
    // An encrypted PEM private key (for example PKCS#8 with PBES2). The password is erased after loading.
    credentials(certificate_chain chain, std::span<const std::byte> private_key, std::string password);
    // Delegate signing to an external key. The callback signs the supplied message with the selected TLS scheme.
    using signing_callback = std::function<std::vector<std::byte>(signature, std::span<const std::byte>)>;
    credentials(certificate_chain chain, signing_callback sign);
    ~credentials();
    const certificate_chain& chain() const noexcept;
    bool supports(signature scheme) const;
    std::vector<std::byte> sign(signature scheme, std::span<const std::byte> message) const;

private:
    friend struct detail::provider_access;
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

bool matches_identity(std::span<const std::byte> certificate, std::string_view name);
std::vector<std::byte> public_key_digest(std::span<const std::byte> certificate);
[[nodiscard]] bool verify_signature(
    std::span<const std::byte> certificate,
    signature scheme,
    std::span<const std::byte> message,
    std::span<const std::byte> signature_bytes
);

class trust_store
{
public:
    // Read-only platform roots, loaded on first successful use and shared across clients.
    static std::shared_ptr<const trust_store> system_default();
    explicit trust_store(bool system_roots = true);
    ~trust_store();
    void add_root(std::span<const std::byte> certificate);
    // Return an independent store including these additional anchors.
    std::shared_ptr<const trust_store> with_roots(const certificate_chain& additional) const;
    /// Returns an independent store including the PEM certificates in the file.
    /// Throws std::system_error(protocol_error) for an unreadable file or invalid PEM.
    std::shared_ptr<const trust_store> with_roots_from_pem_file(const std::string& path) const;
    // Throws on invalid chain, identity mismatch or an invalid supplied OCSP response.
    void verify_server(
        const certificate_chain& chain,
        std::string_view peer_name,
        std::span<const std::byte> stapled_ocsp = {}
    ) const;

private:
    friend struct detail::provider_access;
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::crypto
#endif
