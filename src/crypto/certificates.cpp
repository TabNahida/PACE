#include <pace/crypto/certificates.hpp>
#include "crypto/cleanse.hpp"
#include "crypto/provider_access.hpp"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>

#ifdef __APPLE__
#include <Security/Security.h>
#elif defined(_WIN32)
#include <windows.h>

#include <wincrypt.h>
#endif

namespace pace::crypto
{
namespace
{
template <auto release, typename T>
auto own(T* ptr)
{
    if (!ptr)
    {
        throw std::runtime_error("invalid certificate, key or provider context");
    }
    return std::unique_ptr<T, decltype(release)>(ptr, release);
}

void check(bool ok)
{
    if (!ok)
    {
        throw std::runtime_error("X.509 or signature operation failed");
    }
}

template <auto parse, auto release>
auto decode(bytes input)
{
    if (input.empty() || input.size() > LONG_MAX)
    {
        throw std::invalid_argument("invalid DER size");
    }
    const auto* ptr = input.data();
    auto result = own<release>(parse(nullptr, &ptr, static_cast<long>(input.size())));
    check(ptr == input.data() + input.size());
    return result;
}

auto cert(bytes input)
{
    return decode<d2i_X509, X509_free>(input);
}

buffer der(X509* certificate)
{
    const int size = i2d_X509(certificate, nullptr);
    check(size > 0);
    buffer output(static_cast<std::size_t>(size));
    auto* ptr = output.data();
    check(i2d_X509(certificate, &ptr) == size);
    return output;
}

// An encrypted PEM key needs `password`; without one, loading fails instead of prompting on a terminal.
auto load_private(bytes input, const std::string* password = nullptr)
{
    constexpr std::string_view prefix = "-----BEGIN ";
    if (input.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), input.begin()))
    {
        check(input.size() <= INT_MAX);
        auto bio = own<BIO_free>(BIO_new_mem_buf(input.data(), static_cast<int>(input.size())));
        auto supply = [](char* output, int size, int, void* data) -> int
        {
            const auto* secret = static_cast<const std::string*>(data);
            if (!secret || secret->size() > static_cast<std::size_t>(size))
            {
                return 0;
            }
            std::copy_n(secret->data(), secret->size(), output); // A length-delimited password, not a C string.
            return static_cast<int>(secret->size());
        };
        return own<EVP_PKEY_free>(
            PEM_read_bio_PrivateKey(bio.get(), nullptr, supply, const_cast<std::string*>(password))
        );
    }
    return decode<d2i_AutoPrivateKey, EVP_PKEY_free>(input);
}

struct signature_parameters
{
    const EVP_MD* digest;
    int key_type;
    int curve;
    bool pss;
};

signature_parameters parameters(signature scheme, bool tls12 = false)
{
    switch (scheme)
    {
        case signature::ecdsa_p256_sha256:
            return {EVP_sha256(), EVP_PKEY_EC, tls12 ? 0 : NID_X9_62_prime256v1, false};
        case signature::ecdsa_p384_sha384:
            return {EVP_sha384(), EVP_PKEY_EC, tls12 ? 0 : NID_secp384r1, false};
        case signature::ed25519:
            return {nullptr, EVP_PKEY_ED25519, 0, false};
        case signature::rsa_pkcs1_sha256:
            return {EVP_sha256(), EVP_PKEY_RSA, 0, false};
        case signature::rsa_pkcs1_sha384:
            return {EVP_sha384(), EVP_PKEY_RSA, 0, false};
        case signature::rsa_pss_rsae_sha256:
            return {EVP_sha256(), EVP_PKEY_RSA, 0, true};
        case signature::rsa_pss_rsae_sha384:
            return {EVP_sha384(), EVP_PKEY_RSA, 0, true};
        case signature::rsa_pss_pss_sha256:
            return {EVP_sha256(), EVP_PKEY_RSA_PSS, 0, true};
        case signature::rsa_pss_pss_sha384:
            return {EVP_sha384(), EVP_PKEY_RSA_PSS, 0, true};
    }
    throw std::invalid_argument("unsupported TLS signature scheme");
}

bool compatible(EVP_PKEY* key, const signature_parameters& params)
{
    if (EVP_PKEY_id(key) != params.key_type)
    {
        return false;
    }
    if (!params.curve)
    {
        return true;
    }
#ifdef OPENSSL_IS_AWSLC
    return EC_GROUP_get_curve_name(EC_KEY_get0_group(EVP_PKEY_get0_EC_KEY(key))) == params.curve;
#else
    char name[80]{};
    return EVP_PKEY_get_group_name(key, name, sizeof(name), nullptr) == 1 && OBJ_txt2nid(name) == params.curve;
#endif
}

auto signature_context(EVP_PKEY* key, const signature_parameters& params, bool sign)
{
    auto result = own<EVP_MD_CTX_free>(EVP_MD_CTX_new());
    EVP_PKEY_CTX* ctx = nullptr;
    auto init = sign ? EVP_DigestSignInit : EVP_DigestVerifyInit;
    check(init(result.get(), &ctx, params.digest, nullptr, key) == 1);
    if (params.pss)
    {
        check(EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PSS_PADDING) == 1);
        check(EVP_PKEY_CTX_set_rsa_pss_saltlen(ctx, EVP_MD_size(params.digest)) == 1);
        check(EVP_PKEY_CTX_set_rsa_mgf1_md(ctx, params.digest) == 1);
    }
    return result;
}

void insert_root(X509_STORE* store, X509* certificate)
{
    if (X509_STORE_add_cert(store, certificate) != 1)
    {
        auto code = ERR_peek_last_error();
        check(ERR_GET_LIB(code) == ERR_LIB_X509 && ERR_GET_REASON(code) == X509_R_CERT_ALREADY_IN_HASH_TABLE);
        ERR_clear_error();
    }
}

using root_list = std::vector<std::unique_ptr<X509, decltype(&X509_free)>>;

#if defined(__APPLE__) || defined(_WIN32)
// One unparsable or unusual platform root must not take every other root with it.
void keep_root(root_list& roots, const unsigned char* data, std::size_t size)
{
    if (size == 0 || size > LONG_MAX)
    {
        return;
    }
    const auto* ptr = data;
    if (auto* parsed = d2i_X509(nullptr, &ptr, static_cast<long>(size)); parsed && ptr == data + size)
    {
        roots.emplace_back(parsed, X509_free);
    }
    else
    {
        X509_free(parsed);
    }
    ERR_clear_error();
}
#endif

#if !defined(__APPLE__) && !defined(_WIN32)
void keep_pem_file(root_list& roots, const std::filesystem::path& file)
{
    std::ifstream input(file, std::ios::binary);
    if (!input)
    {
        return;
    }
    const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (text.empty() || text.size() > INT_MAX)
    {
        return;
    }
    auto bio = own<BIO_free>(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())));
    while (auto* parsed = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr))
    {
        roots.emplace_back(parsed, X509_free);
    }
    ERR_clear_error();
}

void keep_directory(root_list& roots, const std::filesystem::path& directory)
{
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(directory, error))
    {
        if (entry.is_regular_file(error))
        {
            keep_pem_file(roots, entry.path());
        }
    }
}
#endif

#ifdef __APPLE__
// Result of the user and admin trust settings for a certificate: nullopt when the settings say nothing.
std::optional<bool> trusted_as_root(SecCertificateRef certificate, SecTrustSettingsDomain domain)
{
    CFArrayRef settings = nullptr;
    if (SecTrustSettingsCopyTrustSettings(certificate, domain, &settings) != errSecSuccess || !settings)
    {
        return std::nullopt;
    }
    auto release = own<CFRelease>(settings);
    if (CFArrayGetCount(settings) == 0)
    {
        return true; // An empty array means "always trust as root".
    }
    std::optional<bool> verdict;
    for (CFIndex i = 0; i < CFArrayGetCount(settings); ++i)
    {
        const auto* entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(settings, i));
        auto* policy =
            static_cast<SecPolicyRef>(const_cast<void*>(CFDictionaryGetValue(entry, kSecTrustSettingsPolicy)));
        if (policy)
        {
            auto properties = own<CFRelease>(SecPolicyCopyProperties(policy));
            const auto* oid = static_cast<CFStringRef>(CFDictionaryGetValue(properties.get(), kSecPolicyOid));
            if (!oid || CFStringCompare(oid, kSecPolicyAppleSSL, 0) != kCFCompareEqualTo)
            {
                continue; // Settings for other uses (code signing, S/MIME) do not apply to TLS.
            }
        }
        SInt32 result = kSecTrustSettingsResultTrustRoot;
        if (const auto* number = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, kSecTrustSettingsResult)))
        {
            CFNumberGetValue(number, kCFNumberSInt32Type, &result);
        }
        if (result == kSecTrustSettingsResultDeny)
        {
            return false;
        }
        if (result == kSecTrustSettingsResultTrustRoot || result == kSecTrustSettingsResultTrustAsRoot)
        {
            verdict = true;
        }
    }
    return verdict;
}

buffer certificate_bytes(SecCertificateRef certificate)
{
    auto data = own<CFRelease>(SecCertificateCopyData(certificate));
    const auto* begin = CFDataGetBytePtr(data.get());
    return {begin, begin + CFDataGetLength(data.get())};
}
#endif

root_list system_roots()
{
    root_list roots;
#ifdef __APPLE__
    // Built-in anchors, then the admin and user trust settings, which can add roots or distrust anchors.
    std::vector<buffer> denied;
    std::vector<buffer> added;
    for (auto domain : {kSecTrustSettingsDomainAdmin, kSecTrustSettingsDomainUser})
    {
        CFArrayRef certificates = nullptr;
        if (SecTrustSettingsCopyCertificates(domain, &certificates) != errSecSuccess || !certificates)
        {
            continue;
        }
        auto release = own<CFRelease>(certificates);
        for (CFIndex i = 0; i < CFArrayGetCount(certificates); ++i)
        {
            auto* certificate =
                static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(certificates, i)));
            if (auto verdict = trusted_as_root(certificate, domain))
            {
                (*verdict ? added : denied).push_back(certificate_bytes(certificate));
            }
        }
    }
    auto is_denied = [&](const buffer& der) { return std::ranges::find(denied, der) != denied.end(); };
    CFArrayRef anchors = nullptr;
    if (SecTrustCopyAnchorCertificates(&anchors) == errSecSuccess && anchors)
    {
        auto release = own<CFRelease>(anchors);
        for (CFIndex i = 0; i < CFArrayGetCount(anchors); ++i)
        {
            auto der = certificate_bytes(
                static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(anchors, i)))
            );
            if (!is_denied(der))
            {
                keep_root(roots, der.data(), der.size());
            }
        }
    }
    for (const auto& der : added)
    {
        if (!is_denied(der))
        {
            keep_root(roots, der.data(), der.size());
        }
    }
#elif defined(_WIN32)
    auto close = [](void* handle) { CertCloseStore(handle, 0); };
    std::unique_ptr<void, decltype(close)> store(CertOpenSystemStoreW(0, L"ROOT"), close);
    check(store != nullptr);
    PCCERT_CONTEXT item = nullptr;
    while ((item = CertEnumCertificatesInStore(store.get(), item)) != nullptr)
    {
        keep_root(roots, item->pbCertEncoded, item->cbCertEncoded);
    }
#else
    // A packaged OpenSSL's built-in directory is its install prefix, which holds no roots, so look where
    // distributions put them. SSL_CERT_FILE and SSL_CERT_DIR override the search, as for OpenSSL.
    const char* file = std::getenv("SSL_CERT_FILE");
    const char* directory = std::getenv("SSL_CERT_DIR");
    if (file || directory)
    {
        if (file)
        {
            keep_pem_file(roots, file);
        }
        if (directory)
        {
            keep_directory(roots, directory);
        }
    }
    else
    {
        static constexpr const char* bundles[] = {
            "/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Arch, Gentoo
            "/etc/pki/tls/certs/ca-bundle.crt",                  // Fedora, RHEL
            "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // RHEL 7 and later, CentOS
            "/etc/ssl/ca-bundle.pem",                            // openSUSE
            "/etc/ssl/cert.pem",                                 // Alpine, FreeBSD, OpenBSD
            "/usr/local/etc/ssl/cert.pem",                       // FreeBSD ports
            "/usr/local/share/certs/ca-root-nss.crt",            // FreeBSD ca_root_nss
        };
        for (const char* bundle : bundles)
        {
            keep_pem_file(roots, bundle);
            if (!roots.empty())
            {
                break;
            }
        }
        if (roots.empty())
        {
            for (const char* candidate : {"/etc/ssl/certs", "/etc/pki/tls/certs", "/system/etc/security/cacerts"})
            {
                keep_directory(roots, candidate);
                if (!roots.empty())
                {
                    break;
                }
            }
        }
    }
#endif
    if (roots.empty())
    {
        throw std::system_error(
            std::make_error_code(std::errc::no_such_file_or_directory),
            "no system trust roots found; install CA certificates or set SSL_CERT_FILE"
        );
    }
    return roots;
}

// RSA and DSA below 2048 bits and elliptic curves below 224 bits are too weak to authenticate a server.
void check_key_strength(STACK_OF(X509) * chain)
{
    for (int i = 0; i < sk_X509_num(chain); ++i)
    {
        auto* key = X509_get0_pubkey(sk_X509_value(chain, i));
        check(key != nullptr);
        const int bits = EVP_PKEY_bits(key);
        switch (EVP_PKEY_id(key))
        {
            case EVP_PKEY_RSA:
            case EVP_PKEY_RSA_PSS:
            case EVP_PKEY_DSA:
                check(bits >= 2048);
                break;
            case EVP_PKEY_EC:
                check(bits >= 224);
                break;
            default:
                break;
        }
    }
}

void verify_ocsp(X509_STORE* store, STACK_OF(X509) * chain, bytes encoded)
{
    auto response = decode<d2i_OCSP_RESPONSE, OCSP_RESPONSE_free>(encoded);
    check(OCSP_response_status(response.get()) == OCSP_RESPONSE_STATUS_SUCCESSFUL);
    auto basic = own<OCSP_BASICRESP_free>(OCSP_response_get1_basic(response.get()));
    check(sk_X509_num(chain) >= 2 && OCSP_basic_verify(basic.get(), chain, store, 0) == 1);
    // Responders generally identify certificates with SHA-1, independently of the response signature.
    for (const auto* md : {EVP_sha1(), EVP_sha256(), EVP_sha384(), EVP_sha512()})
    {
        auto id = own<OCSP_CERTID_free>(OCSP_cert_to_id(md, sk_X509_value(chain, 0), sk_X509_value(chain, 1)));
        int status{};
        ASN1_GENERALIZEDTIME* start = nullptr;
        ASN1_GENERALIZEDTIME* end = nullptr;
        if (OCSP_resp_find_status(basic.get(), id.get(), &status, nullptr, nullptr, &start, &end) == 1)
        {
            check(status == V_OCSP_CERTSTATUS_GOOD && OCSP_check_validity(start, end, 300, end ? -1 : 86400) == 1);
            return;
        }
    }
    throw std::runtime_error("OCSP staple does not identify the peer certificate");
}

buffer read_pem_file(const std::string& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "TLS credential file: " + path);
    }
    return {std::istreambuf_iterator<char>(file), {}};
}

certificate_chain read_certificates(const std::string& path)
{
    const auto pem = read_pem_file(path);
    try
    {
        return certificates_from_pem({reinterpret_cast<const char*>(pem.data()), pem.size()});
    }
    catch (const std::exception& error)
    {
        throw std::system_error(
            std::make_error_code(std::errc::protocol_error),
            "TLS certificate file: " + path + ": " + error.what()
        );
    }
}
} // namespace

certificate_chain certificates_from_pem(std::string_view pem)
{
    certificate_chain result;
    constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view end = "-----END CERTIFICATE-----";
    while (true)
    {
        auto first = pem.find_first_not_of(" \r\n\t");
        if (first == std::string_view::npos)
        {
            break;
        }
        pem.remove_prefix(first);
        auto last = pem.find(end);
        if (!pem.starts_with(begin) || last == std::string_view::npos || last + end.size() > INT_MAX)
        {
            throw std::invalid_argument("TLS PEM must contain only complete CERTIFICATE blocks");
        }
        auto block = pem.substr(0, last + end.size());
        auto bio = own<BIO_free>(BIO_new_mem_buf(block.data(), static_cast<int>(block.size())));
        auto certificate = own<X509_free>(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
        result.push_back(der(certificate.get()));
        pem.remove_prefix(block.size());
    }
    if (result.empty())
    {
        throw std::invalid_argument("TLS PEM contains no certificates");
    }
    return result;
}

struct credentials::implementation
{
    certificate_chain chain;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key;

    signing_callback external;

    implementation(certificate_chain certificates, signing_callback callback)
        : chain(std::move(certificates))
        , key(nullptr, EVP_PKEY_free)
        , external(std::move(callback))
    {
        if (!external || chain.empty())
        {
            throw std::invalid_argument("missing TLS certificate or signing callback");
        }
        for (const auto& entry : chain)
        {
            auto x509 = cert(entry);
            if (&entry == &chain.front())
            {
                key = own<EVP_PKEY_free>(X509_get_pubkey(x509.get()));
            }
        }
    }

    implementation(certificate_chain certificates, bytes private_key, const std::string* password = nullptr)
        : chain(std::move(certificates))
        , key(load_private(private_key, password))
    {
        check(!chain.empty());
        for (const auto& entry : chain)
        {
            auto certificate = cert(entry);
            if (&entry == &chain.front())
            {
                check(X509_check_private_key(certificate.get(), key.get()) == 1);
            }
        }
    }
};

credentials::credentials(certificate_chain chain, bytes private_key)
    : impl_(std::make_unique<implementation>(std::move(chain), private_key))
{
}

credentials::credentials(certificate_chain chain, bytes private_key, std::string password)
{
    try
    {
        impl_ = std::make_unique<implementation>(std::move(chain), private_key, &password);
    }
    catch (...)
    {
        OPENSSL_cleanse(password.data(), password.size());
        throw;
    }
    OPENSSL_cleanse(password.data(), password.size());
}

credentials::credentials(certificate_chain chain, signing_callback sign)
    : impl_(std::make_unique<implementation>(std::move(chain), std::move(sign)))
{
}

std::shared_ptr<const credentials> credentials::from_pem_files(const std::string& chain, const std::string& key)
{
    auto pem = read_pem_file(key);
    const cleanse wipe(pem);
    auto certificates = read_certificates(chain);
    if (pem.empty())
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "empty TLS key file: " + key);
    }
    try
    {
        return std::make_shared<credentials>(std::move(certificates), pem);
    }
    catch (const std::runtime_error& error)
    {
        throw std::system_error(
            std::make_error_code(std::errc::protocol_error),
            "TLS key file: " + key + ": " + error.what()
        );
    }
}

credentials::~credentials() = default;

const certificate_chain& credentials::chain() const noexcept
{
    return impl_->chain;
}

bool credentials::supports(signature scheme) const
{
    return compatible(impl_->key.get(), parameters(scheme));
}

buffer credentials::sign(signature scheme, bytes message) const
{
    return detail::provider_access::sign(*this, scheme, message, false);
}

buffer detail::provider_access::sign(const credentials& identity, signature scheme, bytes message, bool tls12)
{
    const auto& impl = *identity.impl_;
    auto params = parameters(scheme, tls12);
    check(compatible(impl.key.get(), params));
    if (impl.external)
    {
        auto proof = impl.external(scheme, message);
        auto leaf = cert(impl.chain.front());
        if (!verify_handshake_signature(leaf.get(), scheme, message, proof, tls12))
        {
            throw std::runtime_error("external TLS signer returned an invalid signature");
        }
        return proof;
    }
    auto ctx = signature_context(impl.key.get(), params, true);
    std::size_t size{};
    check(EVP_DigestSign(ctx.get(), nullptr, &size, message.data(), message.size()) == 1);
    buffer output(size);
    check(EVP_DigestSign(ctx.get(), output.data(), &size, message.data(), message.size()) == 1);
    output.resize(size);
    return output;
}

bool detail::provider_access::can_sign(const credentials& identity, signature scheme, bool tls12)
{
    const auto& impl = *identity.impl_;
    auto params = parameters(scheme, tls12);
    if (!compatible(impl.key.get(), params))
    {
        return false;
    }
    if (params.pss)
    {
        try
        {
            // A restricted RSA-PSS key can forbid a requested hash or salt length.
            (void)signature_context(impl.key.get(), params, !impl.external);
        }
        catch (const std::runtime_error&)
        {
            ERR_clear_error();
            return false;
        }
    }
    return true;
}

bool detail::provider_access::allows_client_signing(const credentials& identity)
{
    auto leaf = cert(identity.chain().front());
    return (X509_get_key_usage(leaf.get()) & KU_DIGITAL_SIGNATURE) != 0
           && X509_check_purpose(leaf.get(), X509_PURPOSE_SSL_CLIENT, 0) == 1;
}

bool detail::provider_access::accepts_chain_signatures(
    const credentials& identity,
    std::span<const std::uint16_t> algorithms
)
{
    const auto listed = [&](std::uint16_t code) { return std::ranges::find(algorithms, code) != algorithms.end(); };
    root_list parsed;
    for (const auto& entry : identity.chain())
    {
        parsed.push_back(cert(entry));
    }
    for (std::size_t i = 0; i < parsed.size(); ++i)
    {
        auto* current = parsed[i].get();
        if (X509_NAME_cmp(X509_get_subject_name(current), X509_get_issuer_name(current)) == 0)
        {
            if (X509_verify(current, X509_get0_pubkey(current)) == 1)
            {
                continue;
            }
            ERR_clear_error();
        }
        int md = 0;
        int key = 0;
        if (X509_get_signature_info(current, &md, &key, nullptr, nullptr) != 1)
        {
            return false;
        }
        if (key == NID_ED25519 && listed(0x0807))
        {
            continue;
        }
        const std::uint16_t hash_id = md == NID_sha256 ? 4 : md == NID_sha384 ? 5 : md == NID_sha512 ? 6 : 0;
        if (!hash_id)
        {
            return false;
        }
        if (key == NID_rsassaPss)
        {
            // When the issuer is omitted the signature itself cannot distinguish RSAE from an RSA-PSS key.
            const auto* issuer_key = i + 1 < parsed.size() ? X509_get0_pubkey(parsed[i + 1].get()) : nullptr;
            const int issuer_type = issuer_key ? EVP_PKEY_id(issuer_key) : EVP_PKEY_NONE;
            if ((issuer_type != EVP_PKEY_RSA_PSS && listed(static_cast<std::uint16_t>(0x0800 + hash_id)))
                || (issuer_type != EVP_PKEY_RSA && listed(static_cast<std::uint16_t>(0x0805 + hash_id))))
            {
                continue;
            }
        }
        else if (
            (key == NID_rsaEncryption && listed(static_cast<std::uint16_t>((hash_id << 8) | 1)))
            || (key == NID_X9_62_id_ecPublicKey && listed(static_cast<std::uint16_t>((hash_id << 8) | 3)))
        )
        {
            continue;
        }
        return false;
    }
    return true;
}

bool matches_identity(bytes certificate, std::string_view name)
{
    if (name.empty() || name.find('\0') != std::string_view::npos)
    {
        return false;
    }
    auto leaf = cert(certificate);
    std::string host(name);
    auto* ip = a2i_IPADDRESS(host.c_str());
    if (ip)
    {
        ASN1_OCTET_STRING_free(ip);
        return X509_check_ip_asc(leaf.get(), host.c_str(), 0) == 1;
    }
    return X509_check_host(leaf.get(), host.data(), host.size(), X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS, nullptr) == 1;
}

buffer public_key_digest(bytes certificate)
{
    auto leaf = cert(certificate);
    auto* key = X509_get_X509_PUBKEY(leaf.get());
    auto size = i2d_X509_PUBKEY(key, nullptr);
    check(size > 0);
    buffer encoded(static_cast<std::size_t>(size));
    auto* p = encoded.data();
    check(i2d_X509_PUBKEY(key, &p) == size);
    return digest(hash::sha256, encoded);
}

namespace
{
bool verify_with_key(EVP_PKEY* key, signature scheme, bytes message, bytes signature_bytes, bool tls12)
{
    auto params = parameters(scheme, tls12);
    if (!compatible(key, params))
    {
        return false;
    }
    auto ctx = signature_context(key, params, false);
    const bool valid =
        EVP_DigestVerify(ctx.get(), signature_bytes.data(), signature_bytes.size(), message.data(), message.size())
        == 1;
    ERR_clear_error();
    return valid;
}
} // namespace

bool detail::verify_handshake_signature(X509* leaf, signature scheme, bytes message, bytes signature_bytes, bool tls12)
{
    if ((X509_get_key_usage(leaf) & KU_DIGITAL_SIGNATURE) == 0)
    {
        return false;
    }
    auto key = own<EVP_PKEY_free>(X509_get_pubkey(leaf));
    return verify_with_key(key.get(), scheme, message, signature_bytes, tls12);
}

bool detail::verify_spki_signature(bytes spki, signature scheme, bytes message, bytes proof)
{
    auto key = decode<d2i_PUBKEY, EVP_PKEY_free>(spki);
    return verify_with_key(key.get(), scheme, message, proof, false);
}

bool verify_signature(bytes certificate, signature scheme, bytes message, bytes signature_bytes)
{
    return detail::verify_handshake_signature(cert(certificate).get(), scheme, message, signature_bytes, false);
}

#ifdef OPENSSL_IS_AWSLC
namespace
{
// Only idle objects live here. A handshake takes exclusive ownership, even if it
// later finishes on another thread. The cache contains no verification result.
// A later thread-local destructor can still call into the TLS client.
constinit thread_local bool leaf_cache_closed = false;

struct decoded_leaf_slot
{
    buffer der;
    detail::parsed_certificate leaf{nullptr, X509_free};

    ~decoded_leaf_slot()
    {
        leaf_cache_closed = true;
    }
};

thread_local decoded_leaf_slot idle_leaf;
} // namespace
#endif

detail::parsed_certificate detail::parse_leaf(const certificate_chain& chain)
{
    check(!chain.empty());
#ifdef OPENSSL_IS_AWSLC
    if (!leaf_cache_closed && idle_leaf.leaf && idle_leaf.der == chain.front())
    {
        return std::move(idle_leaf.leaf);
    }
#endif
    return cert(chain.front());
}

void detail::recycle_leaf(parsed_certificate leaf, const buffer& der) noexcept
{
#ifdef OPENSSL_IS_AWSLC
    // Bound retained DER per thread. OpenSSL decodes against the caller's library
    // context and property settings, so its objects keep their connection lifetime.
    if (!leaf_cache_closed && der.size() <= 16 * 1024)
    {
        if (idle_leaf.der != der)
        {
            try
            {
                idle_leaf.der = der;
            }
            catch (const std::bad_alloc&)
            {
                return;
            }
        }
        idle_leaf.leaf = std::move(leaf);
    }
#else
    (void)leaf;
    (void)der;
#endif
}

struct trust_store::implementation
{
    root_list system;
    certificate_chain added;
    std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store = own<X509_STORE_free>(X509_STORE_new());

    void use_system(const root_list& roots)
    {
        for (const auto& root : roots)
        {
            insert_root(store.get(), root.get());
            X509_up_ref(root.get());
            system.emplace_back(root.get(), X509_free);
        }
    }
};

trust_store::trust_store(bool system_roots)
    : impl_(std::make_unique<implementation>())
{
    if (system_roots)
    {
        impl_->use_system(crypto::system_roots());
    }
}

std::shared_ptr<const trust_store> trust_store::system_default()
{
    static const auto roots = std::make_shared<const trust_store>();
    return roots;
}

trust_store::~trust_store() = default;

void trust_store::add_root(bytes certificate)
{
    auto root = cert(certificate);
    impl_->added.emplace_back(certificate.begin(), certificate.end());
    try
    {
        insert_root(impl_->store.get(), root.get());
    }
    catch (...)
    {
        impl_->added.pop_back();
        throw;
    }
}

std::shared_ptr<const trust_store> trust_store::with_roots_from_pem_file(const std::string& path) const
{
    return with_roots(read_certificates(path));
}

std::shared_ptr<const trust_store> trust_store::with_roots(const certificate_chain& additional) const
{
    // Reuse the already parsed platform roots: a derived store reflects this store, not a fresh import.
    auto store = std::make_shared<trust_store>(false);
    store->impl_->use_system(impl_->system);
    for (const auto& root : impl_->added)
    {
        store->add_root(root);
    }
    for (const auto& root : additional)
    {
        store->add_root(root);
    }
    return store;
}

void trust_store::verify_server(const certificate_chain& chain, std::string_view peer_name, bytes stapled_ocsp) const
{
    auto leaf = detail::parse_leaf(chain);
    detail::provider_access::verify_server(*this, leaf.get(), chain, peer_name, stapled_ocsp);
    detail::recycle_leaf(std::move(leaf), chain.front());
}

void detail::provider_access::verify_server(
    const trust_store& trust,
    X509* leaf,
    const certificate_chain& chain,
    std::string_view peer_name,
    bytes stapled_ocsp
)
{
    check(!peer_name.empty() && peer_name.find('\0') == std::string_view::npos);
    verify_chain(trust, leaf, chain, peer_name, stapled_ocsp);
}

void detail::provider_access::verify_client(const trust_store& trust, X509* leaf, const certificate_chain& chain)
{
    verify_chain(trust, leaf, chain, {}, {});
}

void detail::provider_access::verify_chain(
    const trust_store& trust,
    X509* leaf,
    const certificate_chain& chain,
    std::string_view peer_name,
    bytes stapled_ocsp
)
{
    check(leaf && !chain.empty());
    auto free_chain = [](STACK_OF(X509) * stack) { sk_X509_pop_free(stack, X509_free); };
    std::unique_ptr<STACK_OF(X509), decltype(free_chain)> untrusted(nullptr, free_chain);
    if (chain.size() > 1)
    {
        untrusted.reset(sk_X509_new_null());
        check(untrusted != nullptr);
    }
    for (std::size_t i = 1; i < chain.size(); ++i)
    {
        auto intermediate = cert(chain[i]);
        check(sk_X509_push(untrusted.get(), intermediate.get()) > 0);
        std::ignore = intermediate.release(); // The stack owns it now.
    }
    auto ctx = own<X509_STORE_CTX_free>(X509_STORE_CTX_new());
    check(X509_STORE_CTX_init(ctx.get(), trust.impl_->store.get(), leaf, untrusted.get()) == 1);
    check(X509_STORE_CTX_set_default(ctx.get(), peer_name.empty() ? "ssl_client" : "ssl_server") == 1);
    if (!peer_name.empty())
    {
        auto* params = X509_STORE_CTX_get0_param(ctx.get());
        auto name = std::string(peer_name);
        if (X509_VERIFY_PARAM_set1_ip_asc(params, name.c_str()) != 1)
        {
            ERR_clear_error();
            X509_VERIFY_PARAM_set_hostflags(params, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            check(X509_VERIFY_PARAM_set1_host(params, name.c_str(), name.size()) == 1);
        }
    }
    check(X509_verify_cert(ctx.get()) == 1);
    check_key_strength(X509_STORE_CTX_get0_chain(ctx.get()));
    if (!stapled_ocsp.empty())
    {
        verify_ocsp(trust.impl_->store.get(), X509_STORE_CTX_get0_chain(ctx.get()), stapled_ocsp);
    }
}

std::shared_ptr<const trust_store> detail::provider_access::retain_trust_store(X509_STORE* source)
{
    auto trust = std::make_shared<trust_store>(false);
    check(X509_STORE_up_ref(source) == 1);
    trust->impl_->store.reset(source);
    return trust;
}

EVP_PKEY* detail::provider_access::private_key(const credentials& identity)
{
    return identity.impl_->external ? nullptr : identity.impl_->key.get();
}

void detail::provider_access::add_system_roots(X509_STORE* target)
{
    for (const auto& root : trust_store::system_default()->impl_->system)
    {
        insert_root(target, root.get());
    }
}
} // namespace pace::crypto
