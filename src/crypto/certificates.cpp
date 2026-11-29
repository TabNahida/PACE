#include <pace/crypto/certificates.hpp>
#include "crypto/provider_access.hpp"

#include <climits>
#include <stdexcept>
#include <string>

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
template <auto Free, typename T>
auto own(T* ptr)
{
    if (!ptr)
    {
        throw std::runtime_error("invalid certificate, key or provider context");
    }
    return std::unique_ptr<T, decltype(Free)>(ptr, Free);
}

void check(bool ok)
{
    if (!ok)
    {
        throw std::runtime_error("X.509 or signature operation failed");
    }
}

template <auto Decode, auto Free>
auto decode(bytes input)
{
    if (input.empty() || input.size() > LONG_MAX)
    {
        throw std::invalid_argument("invalid DER size");
    }
    auto ptr = input.data();
    auto result = own<Free>(Decode(nullptr, &ptr, static_cast<long>(input.size())));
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

auto load_private(bytes input)
{
    constexpr std::string_view prefix = "-----BEGIN ";
    if (input.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), input.begin()))
    {
        check(input.size() <= INT_MAX);
        auto bio = own<BIO_free>(BIO_new_mem_buf(input.data(), static_cast<int>(input.size())));
        auto password = [](char*, int, int, void*) { return 0; };
        return own<EVP_PKEY_free>(PEM_read_bio_PrivateKey(bio.get(), nullptr, password, nullptr));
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

signature_parameters parameters(signature scheme)
{
    switch (scheme)
    {
        case signature::ecdsa_p256_sha256:
            return {EVP_sha256(), EVP_PKEY_EC, NID_X9_62_prime256v1, false};
        case signature::ecdsa_p384_sha384:
            return {EVP_sha384(), EVP_PKEY_EC, NID_secp384r1, false};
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

void system_trust(X509_STORE* store)
{
#ifdef __APPLE__
    CFArrayRef roots = nullptr;
    check(SecTrustCopyAnchorCertificates(&roots) == errSecSuccess && roots);
    auto release_roots = own<CFRelease>(roots);
    for (CFIndex i = 0; i < CFArrayGetCount(roots); ++i)
    {
        auto certificate = static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(roots, i)));
        auto data = own<CFRelease>(SecCertificateCopyData(certificate));
        auto x509 = cert({CFDataGetBytePtr(data.get()), static_cast<std::size_t>(CFDataGetLength(data.get()))});
        insert_root(store, x509.get());
    }
#elif defined(_WIN32)
    auto close = [](void* handle) { CertCloseStore(handle, 0); };
    std::unique_ptr<void, decltype(close)> roots(CertOpenSystemStoreW(0, L"ROOT"), close);
    check(roots != nullptr);
    PCCERT_CONTEXT item = nullptr;
    try
    {
        while ((item = CertEnumCertificatesInStore(roots.get(), item)) != nullptr)
        {
            auto certificate = cert({item->pbCertEncoded, item->cbCertEncoded});
            insert_root(store, certificate.get());
        }
        check(GetLastError() == static_cast<DWORD>(CRYPT_E_NOT_FOUND));
    }
    catch (...)
    {
        CertFreeCertificateContext(item);
        throw;
    }
#else
    check(X509_STORE_set_default_paths(store) == 1);
#endif
}

void verify_ocsp(X509_STORE* store, STACK_OF(X509) * chain, bytes encoded)
{
    auto response = decode<d2i_OCSP_RESPONSE, OCSP_RESPONSE_free>(encoded);
    check(OCSP_response_status(response.get()) == OCSP_RESPONSE_STATUS_SUCCESSFUL);
    auto basic = own<OCSP_BASICRESP_free>(OCSP_response_get1_basic(response.get()));
    check(sk_X509_num(chain) >= 2 && OCSP_basic_verify(basic.get(), chain, store, 0) == 1);
    // Responders generally identify certificates with SHA-1, independently of the response signature.
    for (auto* md : {EVP_sha1(), EVP_sha256(), EVP_sha384(), EVP_sha512()})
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
} // namespace

certificate_chain certificates_from_pem(std::string_view pem)
{
    certificate_chain result;
    constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----", end = "-----END CERTIFICATE-----";
    while (true)
    {
        auto first = pem.find_first_not_of(" \r\n\t");
        if (first == std::string_view::npos)
        {
            break;
        }
        pem.remove_prefix(first);
        auto last = pem.find(end);
        check(pem.starts_with(begin) && last != std::string_view::npos && last + end.size() <= INT_MAX);
        auto block = pem.substr(0, last + end.size());
        auto bio = own<BIO_free>(BIO_new_mem_buf(block.data(), static_cast<int>(block.size())));
        auto certificate = own<X509_free>(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
        result.push_back(der(certificate.get()));
        pem.remove_prefix(block.size());
    }
    check(!result.empty());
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

    implementation(certificate_chain certificates, bytes private_key)
        : chain(std::move(certificates))
        , key(load_private(private_key))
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

credentials::credentials(certificate_chain chain, signing_callback sign)
    : impl_(std::make_unique<implementation>(std::move(chain), std::move(sign)))
{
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
    auto params = parameters(scheme);
    check(compatible(impl_->key.get(), params));
    if (impl_->external)
    {
        auto proof = impl_->external(scheme, message);
        if (!verify_signature(impl_->chain.front(), scheme, message, proof))
        {
            throw std::runtime_error("external TLS signer returned an invalid signature");
        }
        return proof;
    }
    auto ctx = signature_context(impl_->key.get(), params, true);
    std::size_t size{};
    check(EVP_DigestSign(ctx.get(), nullptr, &size, message.data(), message.size()) == 1);
    buffer output(size);
    check(EVP_DigestSign(ctx.get(), output.data(), &size, message.data(), message.size()) == 1);
    output.resize(size);
    return output;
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

bool detail::verify_handshake_signature(X509* leaf, signature scheme, bytes message, bytes signature_bytes, bool tls12)
{
    if ((X509_get_key_usage(leaf) & KU_DIGITAL_SIGNATURE) == 0)
    {
        return false;
    }
    auto key = own<EVP_PKEY_free>(X509_get_pubkey(leaf));
    auto params = parameters(scheme);
    // TLS 1.2 negotiates an ECDSA hash independently of the certificate curve (RFC 5246).
    if (tls12 && params.key_type == EVP_PKEY_EC)
    {
        params.curve = 0;
    }
    if (!compatible(key.get(), params))
    {
        return false;
    }
    auto ctx = signature_context(key.get(), params, false);
    return EVP_DigestVerify(ctx.get(), signature_bytes.data(), signature_bytes.size(), message.data(), message.size())
           == 1;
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
    bool system = false;
    certificate_chain added;
    std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store = own<X509_STORE_free>(X509_STORE_new());
};

trust_store::trust_store(bool system_roots)
    : impl_(std::make_unique<implementation>())
{
    impl_->system = system_roots;
    if (system_roots)
    {
        system_trust(impl_->store.get());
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

std::shared_ptr<const trust_store> trust_store::with_roots(const certificate_chain& additional) const
{
    auto store = std::make_shared<trust_store>(impl_->system);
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
    check(leaf && !chain.empty() && !peer_name.empty() && peer_name.find('\0') == std::string_view::npos);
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
        intermediate.release();
    }
    auto ctx = own<X509_STORE_CTX_free>(X509_STORE_CTX_new());
    check(X509_STORE_CTX_init(ctx.get(), trust.impl_->store.get(), leaf, untrusted.get()) == 1);
    check(X509_STORE_CTX_set_default(ctx.get(), "ssl_server") == 1);
    auto* params = X509_STORE_CTX_get0_param(ctx.get());
    auto name = std::string(peer_name);
    if (X509_VERIFY_PARAM_set1_ip_asc(params, name.c_str()) != 1)
    {
        ERR_clear_error();
        X509_VERIFY_PARAM_set_hostflags(params, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        check(X509_VERIFY_PARAM_set1_host(params, name.c_str(), name.size()) == 1);
    }
    check(X509_verify_cert(ctx.get()) == 1);
    if (!stapled_ocsp.empty())
    {
        verify_ocsp(trust.impl_->store.get(), X509_STORE_CTX_get0_chain(ctx.get()), stapled_ocsp);
    }
}

} // namespace pace::crypto
