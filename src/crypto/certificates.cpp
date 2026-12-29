#include <pace/crypto/certificates.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "crypto/provider_access.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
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
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509v3.h>

#ifdef __APPLE__
#include <Security/Security.h>
#include <TargetConditionals.h>
#if TARGET_OS_OSX
// macOS exposes its anchors and trust settings, so system roots load into PACE's own store.
#define PACE_TRUST_KEYCHAIN_ROOTS 1
#else
// iOS, tvOS, visionOS and Mac Catalyst expose only trust evaluation, so system roots stay in the platform.
#define PACE_TRUST_PLATFORM_EVALUATION 1
#endif
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <wincrypt.h>
#endif

#ifdef _WIN32
#include <fcntl.h>

#include <io.h>
#include <share.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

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

// Whether the current time lies inside the certificate's validity period. Both checks reject a time that is not in
// RFC 5280 form. OpenSSL 4.0 deprecates X509_cmp_current_time, and AWS-LC lacks X509_check_certificate_times.
bool currently_valid(const X509* certificate)
{
#if defined(OPENSSL_IS_AWSLC) || OPENSSL_VERSION_MAJOR < 4
    return X509_cmp_current_time(X509_get0_notBefore(certificate)) < 0
           && X509_cmp_current_time(X509_get0_notAfter(certificate)) > 0;
#else
    int error = 0;
    const bool valid = X509_check_certificate_times(nullptr, certificate, &error) == 1;
    ERR_clear_error();
    return valid;
#endif
}

template <auto parse, auto release>
auto decode(bytes input)
{
    if (input.empty() || input.size() > LONG_MAX)
    {
        throw std::invalid_argument("invalid DER size");
    }
    const auto* ptr = raw(input.data());
    ERR_clear_error();
    auto* decoded = parse(nullptr, &ptr, static_cast<long>(input.size()));
    if (!decoded && ERR_GET_REASON(ERR_peek_last_error()) == ERR_R_MALLOC_FAILURE)
    {
        throw std::bad_alloc();
    }
    // The DER comes from the caller (credentials, roots, inspection), so malformed input is a bad argument.
    if (!decoded || ptr != raw(input.data()) + input.size())
    {
        release(decoded);
        throw std::invalid_argument("invalid DER encoding");
    }
    return std::unique_ptr<std::remove_pointer_t<decltype(decoded)>, decltype(release)>(decoded, release);
}

auto cert(bytes input)
{
    return decode<d2i_X509, X509_free>(input);
}

void require_certificate(bool accepted, const char* reason)
{
    if (!accepted)
    {
        throw detail::certificate_rejected(reason);
    }
}

template <auto parse, auto release>
auto decode_peer(bytes input)
{
    require_certificate(!input.empty() && input.size() <= LONG_MAX, "invalid certificate or OCSP DER size");
    const auto* ptr = raw(input.data());
    ERR_clear_error();
    auto* decoded = parse(nullptr, &ptr, static_cast<long>(input.size()));
    if (!decoded && ERR_GET_REASON(ERR_peek_last_error()) == ERR_R_MALLOC_FAILURE)
    {
        throw std::bad_alloc();
    }
    require_certificate(decoded != nullptr, "invalid certificate or OCSP DER");
    auto result = own<release>(decoded);
    require_certificate(ptr == raw(input.data()) + input.size(), "trailing certificate or OCSP DER data");
    return result;
}

buffer der(X509* certificate)
{
    const int size = i2d_X509(certificate, nullptr);
    check(size > 0);
    buffer output(static_cast<std::size_t>(size));
    auto* ptr = raw(output.data());
    check(i2d_X509(certificate, &ptr) == size);
    return output;
}

// An encrypted PEM key needs `password`; without one, loading fails instead of prompting on a terminal.
auto load_private(bytes input, const std::string* password = nullptr)
{
    constexpr std::string_view prefix = "-----BEGIN ";
    if (detail::chars(input).starts_with(prefix))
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

signature_parameters parameters(signature_scheme scheme, bool tls12 = false)
{
    switch (scheme)
    {
        case signature_scheme::ecdsa_p256_sha256:
            return {EVP_sha256(), EVP_PKEY_EC, tls12 ? 0 : NID_X9_62_prime256v1, false};
        case signature_scheme::ecdsa_p384_sha384:
            return {EVP_sha384(), EVP_PKEY_EC, tls12 ? 0 : NID_secp384r1, false};
        case signature_scheme::ed25519:
            return {nullptr, EVP_PKEY_ED25519, 0, false};
        case signature_scheme::rsa_pkcs1_sha256:
            return {EVP_sha256(), EVP_PKEY_RSA, 0, false};
        case signature_scheme::rsa_pkcs1_sha384:
            return {EVP_sha384(), EVP_PKEY_RSA, 0, false};
        case signature_scheme::rsa_pss_rsae_sha256:
            return {EVP_sha256(), EVP_PKEY_RSA, 0, true};
        case signature_scheme::rsa_pss_rsae_sha384:
            return {EVP_sha384(), EVP_PKEY_RSA, 0, true};
        case signature_scheme::rsa_pss_pss_sha256:
            return {EVP_sha256(), EVP_PKEY_RSA_PSS, 0, true};
        case signature_scheme::rsa_pss_pss_sha384:
            return {EVP_sha384(), EVP_PKEY_RSA_PSS, 0, true};
    }
    throw std::invalid_argument("unsupported TLS signature_scheme scheme");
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

#if defined(PACE_TRUST_KEYCHAIN_ROOTS) || defined(_WIN32)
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

#ifdef __APPLE__
buffer certificate_bytes(SecCertificateRef certificate)
{
    auto data = own<CFRelease>(SecCertificateCopyData(certificate));
    const auto* begin = reinterpret_cast<const std::byte*>(CFDataGetBytePtr(data.get()));
    return {begin, begin + CFDataGetLength(data.get())};
}

std::string describe(CFErrorRef error)
{
    std::string message = "certificate rejected by platform trust evaluation";
    if (!error)
    {
        return message;
    }
    const std::unique_ptr<const void, decltype(&CFRelease)> text(CFErrorCopyDescription(error), CFRelease);
    char buffer[512]{};
    if (text && CFStringGetCString(static_cast<CFStringRef>(text.get()), buffer, sizeof(buffer), kCFStringEncodingUTF8))
    {
        message += ": ";
        message += buffer;
    }
    return message;
}

// The Security framework builds and checks the path to a platform anchor, leaf first and anchor last.
// PACE still checks the peer name, key strength, validity and the stapled OCSP response on that path.
// Tests replace the platform anchors with `anchors`; an empty list keeps the platform's own.
root_list platform_path(const certificate_chain& chain, std::string_view peer_name, const certificate_chain& anchors)
{
    auto certificates = [](const certificate_chain& list)
    {
        auto array =
            own<CFRelease>(CFArrayCreateMutable(nullptr, static_cast<CFIndex>(list.size()), &kCFTypeArrayCallBacks));
        for (const auto& entry : list)
        {
            require_certificate(entry.size() <= LONG_MAX, "invalid certificate DER size");
            auto data = own<CFRelease>(CFDataCreate(nullptr, raw(entry.data()), static_cast<CFIndex>(entry.size())));
            const std::unique_ptr<const void, decltype(&CFRelease)> certificate(
                SecCertificateCreateWithData(nullptr, data.get()),
                CFRelease
            );
            require_certificate(certificate != nullptr, "certificate rejected by platform trust evaluation");
            CFArrayAppendValue(array.get(), certificate.get());
        }
        return array;
    };
    auto presented = certificates(chain);
    // An IP literal is matched by PACE below; the platform SSL policy checks DNS names itself as well.
    std::unique_ptr<const void, decltype(&CFRelease)> host(nullptr, CFRelease);
    const std::string name(peer_name);
    if (auto* ip = a2i_IPADDRESS(name.c_str()))
    {
        ASN1_OCTET_STRING_free(ip);
    }
    else if (!name.empty())
    {
        host.reset(CFStringCreateWithBytes(
            nullptr,
            reinterpret_cast<const UInt8*>(name.data()),
            static_cast<CFIndex>(name.size()),
            kCFStringEncodingUTF8,
            false
        ));
        check(host != nullptr);
    }
    ERR_clear_error();
    auto policy = own<CFRelease>(SecPolicyCreateSSL(!name.empty(), static_cast<CFStringRef>(host.get())));
    SecTrustRef created = nullptr;
    check(SecTrustCreateWithCertificates(presented.get(), policy.get(), &created) == errSecSuccess);
    auto trust = own<CFRelease>(created);
    if (!anchors.empty())
    {
        check(SecTrustSetAnchorCertificates(trust.get(), certificates(anchors).get()) == errSecSuccess);
    }
    // Evaluate from local data only, so a handshake never blocks its event loop on revocation or AIA fetches.
    check(SecTrustSetNetworkFetchAllowed(trust.get(), false) == errSecSuccess);
    CFErrorRef error = nullptr;
    if (!SecTrustEvaluateWithError(trust.get(), &error))
    {
        const std::unique_ptr<const void, decltype(&CFRelease)> release(error, CFRelease);
        throw detail::certificate_rejected(describe(error));
    }
    auto path = own<CFRelease>(SecTrustCopyCertificateChain(trust.get()));
    root_list roots;
    for (CFIndex i = 0; i < CFArrayGetCount(path.get()); ++i)
    {
        const auto encoded =
            certificate_bytes(static_cast<SecCertificateRef>(const_cast<void*>(CFArrayGetValueAtIndex(path.get(), i))));
        roots.push_back(decode_peer<d2i_X509, X509_free>(encoded));
    }
    require_certificate(!roots.empty(), "empty platform certificate path");
    return roots;
}
#endif

#ifdef PACE_TRUST_KEYCHAIN_ROOTS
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
#endif

#ifndef PACE_TRUST_PLATFORM_EVALUATION
root_list system_roots()
{
    root_list roots;
#ifdef PACE_TRUST_KEYCHAIN_ROOTS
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
                keep_root(roots, raw(der.data()), der.size());
            }
        }
    }
    for (const auto& der : added)
    {
        if (!is_denied(der))
        {
            keep_root(roots, raw(der.data()), der.size());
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
#ifdef __ANDROID__
        // Android 14 and later update the roots through the Conscrypt APEX; earlier releases keep them in /system.
        std::error_code error;
        std::filesystem::path system = "/apex/com.android.conscrypt/cacerts";
        if (!std::filesystem::is_directory(system, error) || std::filesystem::is_empty(system, error))
        {
            system = "/system/etc/security/cacerts";
        }
        // System CAs the user disabled live under the Android user id, which is the application uid / 100000.
        // As Android does for applications targeting API level 24 and later, user-installed CAs are not trusted.
        const auto user = std::filesystem::path("/data/misc/user") / std::to_string(::getuid() / 100000);
        roots = detail::android_roots(system, {}, user / "cacerts-removed");
#else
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
            for (const char* candidate : {"/etc/ssl/certs", "/etc/pki/tls/certs"})
            {
                keep_directory(roots, candidate);
                if (!roots.empty())
                {
                    break;
                }
            }
        }
#endif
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
#endif

bool strong_certificate(X509* certificate, bool anchor)
{
    auto* key = X509_get0_pubkey(certificate);
    if (!key)
    {
        return false;
    }
    const int bits = EVP_PKEY_bits(key);
    switch (EVP_PKEY_id(key))
    {
        case EVP_PKEY_RSA:
        case EVP_PKEY_RSA_PSS:
        case EVP_PKEY_DSA:
        case EVP_PKEY_DH:
            if (bits < 2048)
            {
                return false;
            }
            break;
        case EVP_PKEY_EC:
            if (bits < 224)
            {
                return false;
            }
            break;
        default:
            break;
    }
    int security_bits = 0;
    return anchor
           || (X509_get_signature_info(certificate, nullptr, nullptr, &security_bits, nullptr) == 1
               && security_bits >= 112);
}

std::optional<std::chrono::sys_seconds> certificate_time(const ASN1_TIME* time)
{
    using namespace std::chrono;
    std::tm converted{};
    if (ASN1_TIME_to_tm(time, &converted) != 1)
    {
        return {};
    }
    return sys_days{year{converted.tm_year + 1900} / (converted.tm_mon + 1) / converted.tm_mday}
           + hours{converted.tm_hour} + minutes{converted.tm_min} + seconds{converted.tm_sec};
}

bool add_validity(X509* certificate, detail::verification_period& period)
{
    auto from = certificate_time(X509_get0_notBefore(certificate));
    auto until = certificate_time(X509_get0_notAfter(certificate));
    if (!from || !until)
    {
        return false;
    }
    period.not_before = std::max(period.not_before, *from);
    period.not_after = std::min(period.not_after, *until);
    return true;
}

void check_chain_policy(STACK_OF(X509) * chain, detail::verification_period* period)
{
    using index_type = decltype(sk_X509_num(chain));
    const auto count = sk_X509_num(chain);
    for (index_type i = 0; i < count; ++i)
    {
        auto* certificate = sk_X509_value(chain, i);
        require_certificate(strong_certificate(certificate, i == count - 1), "weak X.509 certificate key or signature");
        if (period)
        {
            require_certificate(add_validity(certificate, *period), "invalid X.509 certificate validity");
        }
    }
}

int ocsp_period_index()
{
    static const int index = X509_STORE_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

int check_ocsp_signer(int ok, X509_STORE_CTX* context)
{
    if (ok != 1)
    {
        return ok;
    }
    auto* certificate = X509_STORE_CTX_get_current_cert(context);
    auto* path = X509_STORE_CTX_get0_chain(context);
    auto* store = X509_STORE_CTX_get0_store(context);
    auto* period = static_cast<detail::verification_period*>(X509_STORE_get_ex_data(store, ocsp_period_index()));
    const int depth = X509_STORE_CTX_get_error_depth(context);
    const bool anchor =
        depth >= 0 && static_cast<std::size_t>(depth) + 1 == static_cast<std::size_t>(sk_X509_num(path));
    if (!strong_certificate(certificate, anchor) || (period && !add_validity(certificate, *period)))
    {
        X509_STORE_CTX_set_error(context, X509_V_ERR_CA_MD_TOO_WEAK);
        return 0;
    }
    return 1;
}

void verify_ocsp(X509* leaf, X509* issuer, bytes encoded, detail::verification_period* period)
{
    auto response = decode_peer<d2i_OCSP_RESPONSE, OCSP_RESPONSE_free>(encoded);
    require_certificate(
        OCSP_response_status(response.get()) == OCSP_RESPONSE_STATUS_SUCCESSFUL,
        "unsuccessful OCSP response"
    );
    std::unique_ptr<OCSP_BASICRESP, decltype(&OCSP_BASICRESP_free)> basic(
        OCSP_response_get1_basic(response.get()),
        OCSP_BASICRESP_free
    );
    require_certificate(basic != nullptr, "invalid OCSP response");

    // The verified leaf issuer is the only authority for this response. The provider also
    // checks the OCSP signing EKU and delegation when a different certificate signs it.
    auto store = own<X509_STORE_free>(X509_STORE_new());
    check(X509_STORE_add_cert(store.get(), issuer) == 1);
    check(X509_STORE_set_flags(store.get(), X509_V_FLAG_PARTIAL_CHAIN) == 1);
#ifndef OPENSSL_IS_AWSLC
    auto params = own<X509_VERIFY_PARAM_free>(X509_VERIFY_PARAM_new());
    X509_VERIFY_PARAM_set_auth_level(params.get(), 2);
    check(X509_STORE_set1_param(store.get(), params.get()) == 1);
#endif
    check(ocsp_period_index() >= 0 && X509_STORE_set_ex_data(store.get(), ocsp_period_index(), period) == 1);
    X509_STORE_set_verify_cb(store.get(), check_ocsp_signer);
    auto free_stack = [](STACK_OF(X509) * stack) { sk_X509_free(stack); };
    auto extra = own<+free_stack>(sk_X509_new_null());
    check(sk_X509_push(extra.get(), issuer) > 0);
    ERR_clear_error();
    const int verified = OCSP_basic_verify(basic.get(), extra.get(), store.get(), OCSP_NOEXPLICIT);
    if (verified < 0 && ERR_GET_REASON(ERR_peek_last_error()) == ERR_R_MALLOC_FAILURE)
    {
        throw std::bad_alloc();
    }
    require_certificate(verified == 1, "untrusted OCSP responder or invalid response signature");

    for (const auto* md : {EVP_sha1(), EVP_sha256()})
    {
        // The CertID hash identifies the issuer. The response signature is verified above.
        auto id = own<OCSP_CERTID_free>(OCSP_cert_to_id(md, leaf, issuer));
        int status = 0;
        ASN1_GENERALIZEDTIME* start = nullptr;
        ASN1_GENERALIZEDTIME* end = nullptr;
        if (OCSP_resp_find_status(basic.get(), id.get(), &status, nullptr, nullptr, &start, &end) == 1)
        {
            require_certificate(status == V_OCSP_CERTSTATUS_GOOD, "OCSP status is not good");
            require_certificate(OCSP_check_validity(start, end, 300, end ? -1 : 86400) == 1, "stale OCSP response");
            if (period)
            {
                const auto from = certificate_time(start);
                if (!from)
                {
                    throw detail::certificate_rejected("invalid OCSP freshness interval");
                }
                const auto until = end ? certificate_time(end) : std::optional(*from + std::chrono::days(1));
                if (!until)
                {
                    throw detail::certificate_rejected("invalid OCSP freshness interval");
                }
                period->not_before = std::max(period->not_before, *from);
                period->not_after = std::min(period->not_after, *until);
            }
            return;
        }
    }
    throw detail::certificate_rejected("OCSP staple does not identify the peer certificate");
}

// Key strength, validity and the stapled OCSP response of a verified path, leaf first and anchor last.
void accept_path(STACK_OF(X509) * path, X509* leaf, bytes stapled_ocsp, detail::verification_period* validity)
{
    check_chain_policy(path, validity);
    if (!stapled_ocsp.empty())
    {
        auto* issuer = sk_X509_value(path, 1);
        require_certificate(issuer != nullptr, "missing issuer for OCSP staple");
        verify_ocsp(leaf, issuer, stapled_ocsp, validity);
    }
}

#ifdef __APPLE__
// Verification errors meaning that no root in PACE's store anchors the chain.
bool missing_anchor(int error)
{
    return error == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT || error == X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY
           || error == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT || error == X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN
           || error == X509_V_ERR_CERT_UNTRUSTED;
}
#endif

// Host names match subjectAltName dNSName entries only (RFC 9110 section 4.3.4, RFC 9525 section 6.3): the
// subject's common name is never consulted, which both providers do by default for a certificate without DNS
// names, and a wildcard stands for one whole left-most label.
constexpr unsigned host_flags =
    unsigned{X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS} | unsigned{X509_CHECK_FLAG_NEVER_CHECK_SUBJECT};

// A name a certificate can be verified for. OpenSSL and AWS-LC read a reference name with a leading dot as "any
// subdomain of it", and OpenSSL 3 matches a reference name with `*` literally against the same pattern in a
// certificate. PACE rejects both, so a peer name always names one host with every provider.
bool verifiable_name(std::string_view name) noexcept
{
    return !name.empty() && name.front() != '.' && name.find('\0') == std::string_view::npos
           && name.find('*') == std::string_view::npos;
}

// An open file, read without a user-space buffer.
struct file_descriptor
{
    int value = -1;

    file_descriptor() = default;
    file_descriptor(const file_descriptor&) = delete;
    file_descriptor& operator=(const file_descriptor&) = delete;

    ~file_descriptor()
    {
        if (value >= 0)
        {
#ifdef _WIN32
            _close(value);
#else
            ::close(value);
#endif
        }
    }

    // The bytes read into `into`, 0 at the end of the file or -1 with errno set.
    std::ptrdiff_t read(std::span<char> into) const noexcept
    {
#ifdef _WIN32
        return _read(value, into.data(), static_cast<unsigned>(into.size()));
#else
        for (;;)
        {
            const auto count = ::read(value, into.data(), into.size());
            if (count >= 0 || errno != EINTR)
            {
                return count;
            }
        }
#endif
    }
};

// An unreadable file reports the operating system's reason, as std::system_error.
buffer read_pem_file(const std::filesystem::path& path)
{
    std::error_code status;
    const auto kind = std::filesystem::status(path, status).type();
    if (!status && kind == std::filesystem::file_type::directory)
    {
        status = std::make_error_code(std::errc::is_a_directory);
    }
    // The file may hold a private key, so it is read with the operating system's own calls: a stream would keep a
    // copy in a buffer that it frees without wiping.
    file_descriptor file;
    if (!status)
    {
#ifdef _WIN32
        if (_wsopen_s(&file.value, path.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYNO, 0) != 0)
        {
            file.value = -1;
        }
#else
        file.value = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
#endif
        if (file.value < 0)
        {
            status = std::error_code(errno, std::generic_category());
        }
    }
    if (status)
    {
        throw std::system_error(status, "PEM file " + path.string());
    }
    // Reserve the file's size so that reading does not reallocate, and wipe the old storage when a file that grew,
    // or has no size, makes the buffer grow anyway.
    buffer output;
    std::error_code unsized;
    const auto expected = std::filesystem::file_size(path, unsized);
    std::array<char, 4096> chunk{};
    const cleanse wipe(std::as_writable_bytes(std::span(chunk)));
    output.reserve(unsized || expected > output.max_size() - 1 ? chunk.size() : static_cast<std::size_t>(expected) + 1);
    for (;;)
    {
        const auto count = file.read(chunk);
        if (count < 0)
        {
            const std::error_code failure(errno, std::generic_category());
            erase(output);
            throw std::system_error(failure, "PEM file " + path.string());
        }
        if (count == 0)
        {
            break;
        }
        const auto part = detail::text({chunk.data(), static_cast<std::size_t>(count)});
        if (output.capacity() - output.size() < part.size())
        {
            buffer grown;
            grown.reserve(std::max(output.capacity() * 2, output.size() + part.size()));
            grown.assign(output.begin(), output.end());
            erase(output);
            output = std::move(grown);
        }
        detail::append(output, part);
    }
    return output;
}

certificate_chain read_certificates(const std::filesystem::path& path)
{
    const auto pem = read_pem_file(path);
    try
    {
        return certificates_from_pem(detail::chars(pem));
    }
    catch (const std::invalid_argument& error)
    {
        throw std::invalid_argument("PEM file " + path.string() + ": " + error.what());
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
        ERR_clear_error();
        auto* parsed = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr);
        if (!parsed && ERR_GET_REASON(ERR_peek_last_error()) == ERR_R_MALLOC_FAILURE)
        {
            throw std::bad_alloc();
        }
        ERR_clear_error();
        if (!parsed)
        {
            throw std::invalid_argument("TLS PEM contains an invalid CERTIFICATE block");
        }
        auto certificate = own<X509_free>(parsed);
        result.push_back(der(certificate.get()));
        pem.remove_prefix(block.size());
    }
    if (result.empty())
    {
        throw std::invalid_argument("TLS PEM contains no certificates");
    }
    return result;
}

namespace
{
bytes asn1_bytes(const ASN1_STRING* value)
{
    const auto size = ASN1_STRING_length(value);
    if (size <= 0)
    {
        throw std::invalid_argument("empty X.509 field");
    }
    return std::as_bytes(std::span(ASN1_STRING_get0_data(value), static_cast<std::size_t>(size)));
}

// Decode the entire extension value. An absent extension is distinct from a duplicate or malformed one.
template <auto parse, auto release>
auto certificate_extension(X509* certificate, int nid)
{
    const int index = X509_get_ext_by_NID(certificate, nid, -1);
    if (index < 0)
    {
        return decltype(decode<parse, release>({})){nullptr, release};
    }
    if (X509_get_ext_by_NID(certificate, nid, index) >= 0)
    {
        throw std::invalid_argument("duplicate X.509 extension");
    }
    auto* extension = X509_get_ext(certificate, index);
    return decode<parse, release>(asn1_bytes(X509_EXTENSION_get_data(extension)));
}

// OpenSSL 4 returns const names. AWS-LC takes a mutable name to cache the DER encoding.
void inspect_name(auto* name, std::string& display, buffer& encoded)
{
    const unsigned char* data = nullptr;
    std::size_t size = 0;
    auto text = own<BIO_free>(BIO_new(BIO_s_mem()));
    // RFC 2253 escaping keeps control bytes and non-ASCII octets visible, including embedded NULs.
    if (X509_NAME_get0_der(name, &data, &size) != 1 || X509_NAME_print_ex(text.get(), name, 0, XN_FLAG_RFC2253) < 0)
    {
        throw std::invalid_argument("invalid X.509 distinguished name");
    }
    encoded = detail::copy(std::as_bytes(std::span(data, size)));
    char* rendered = nullptr;
    const auto length = BIO_get_mem_data(text.get(), &rendered);
    if (length > 0)
    {
        display.assign(rendered, static_cast<std::size_t>(length));
    }
}

std::string alternative_text(const ASN1_IA5STRING* value)
{
    const auto text = detail::chars(asn1_bytes(value));
    if (!std::ranges::all_of(text, [](unsigned char c) { return c >= 0x20 && c <= 0x7e; }))
    {
        throw std::invalid_argument("invalid X.509 subject alternative name");
    }
    return std::string(text);
}

void inspect_names(certificate_info& result, const GENERAL_NAMES* names)
{
    using index_type = decltype(sk_GENERAL_NAME_num(names));
    const auto count = sk_GENERAL_NAME_num(names);
    if (count == 0)
    {
        throw std::invalid_argument("empty X.509 subject alternative names");
    }
    for (index_type i = 0; i < count; ++i)
    {
        const auto* name = sk_GENERAL_NAME_value(names, i);
        switch (name->type)
        {
            case GEN_DNS:
                result.dns_names.push_back(alternative_text(name->d.dNSName));
                break;
            case GEN_EMAIL:
                result.email_addresses.push_back(alternative_text(name->d.rfc822Name));
                break;
            case GEN_URI:
                result.uris.push_back(alternative_text(name->d.uniformResourceIdentifier));
                break;
            case GEN_IPADD:
            {
                const auto address = asn1_bytes(name->d.iPAddress);
                if (address.size() != 4 && address.size() != 16)
                {
                    throw std::invalid_argument("invalid X.509 IP address length");
                }
                result.ip_addresses.push_back(detail::copy(address));
                break;
            }
            default:
                break;
        }
    }
}

std::string dotted_oid(const ASN1_OBJECT* identifier)
{
    const int size = OBJ_obj2txt(nullptr, 0, identifier, 1);
    if (size <= 0 || size == INT_MAX)
    {
        throw std::invalid_argument("invalid X.509 extended key usage");
    }
    std::string oid(static_cast<std::size_t>(size), '\0');
    check(OBJ_obj2txt(oid.data(), size + 1, identifier, 1) == size);
    return oid;
}
} // namespace

certificate_info inspect_certificate(bytes certificate)
{
    auto parsed = cert(certificate);
    auto* leaf = parsed.get();
    const auto* serial = X509_get0_serialNumber(leaf);
    const auto from = certificate_time(X509_get0_notBefore(leaf));
    const auto until = certificate_time(X509_get0_notAfter(leaf));
    if (!from || !until || ASN1_STRING_type(serial) != V_ASN1_INTEGER)
    {
        throw std::invalid_argument("invalid X.509 validity or serial number");
    }
    certificate_info result;
    result.not_before = *from;
    result.not_after = *until;
    result.serial_number = detail::copy(asn1_bytes(serial));
    inspect_name(X509_get_subject_name(leaf), result.subject, result.subject_der);
    inspect_name(X509_get_issuer_name(leaf), result.issuer, result.issuer_der);
    if (const auto names = certificate_extension<d2i_GENERAL_NAMES, GENERAL_NAMES_free>(leaf, NID_subject_alt_name))
    {
        inspect_names(result, names.get());
    }
    if (const auto constraints =
            certificate_extension<d2i_BASIC_CONSTRAINTS, BASIC_CONSTRAINTS_free>(leaf, NID_basic_constraints))
    {
        result.is_ca = constraints->ca != 0;
    }
    if (const auto usage =
            certificate_extension<d2i_EXTENDED_KEY_USAGE, EXTENDED_KEY_USAGE_free>(leaf, NID_ext_key_usage))
    {
        using index_type = decltype(sk_ASN1_OBJECT_num(usage.get()));
        const auto count = sk_ASN1_OBJECT_num(usage.get());
        if (count == 0)
        {
            throw std::invalid_argument("empty X.509 extended key usage");
        }
        for (index_type i = 0; i < count; ++i)
        {
            result.extended_key_usages.push_back(dotted_oid(sk_ASN1_OBJECT_value(usage.get(), i)));
        }
    }
    return result;
}

struct credentials::implementation
{
    certificate_chain chain;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key;

    signing_callback external;

    implementation(buffer leaf, decltype(key) signing_key)
        : key(std::move(signing_key))
    {
        chain.push_back(std::move(leaf));
    }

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

namespace
{
// Unparsable or mismatched certificates and keys are bad arguments, whatever the provider reported.
[[noreturn]] void invalid_credentials()
{
    try
    {
        throw;
    }
    catch (const std::runtime_error& error)
    {
        throw std::invalid_argument(std::string("invalid TLS credentials: ") + error.what());
    }
}
} // namespace

credentials::credentials(certificate_chain chain, bytes private_key)
{
    try
    {
        impl_ = std::make_unique<implementation>(std::move(chain), private_key);
    }
    catch (...)
    {
        invalid_credentials();
    }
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
        invalid_credentials();
    }
    OPENSSL_cleanse(password.data(), password.size());
}

credentials::credentials(certificate_chain chain, signing_callback sign)
{
    try
    {
        impl_ = std::make_unique<implementation>(std::move(chain), std::move(sign));
    }
    catch (...)
    {
        invalid_credentials();
    }
}

std::shared_ptr<const credentials> credentials::from_pem_files(
    const std::filesystem::path& chain,
    const std::filesystem::path& key
)
{
    auto pem = read_pem_file(key);
    const cleanse wipe(pem);
    auto certificates = read_certificates(chain);
    if (pem.empty())
    {
        throw std::invalid_argument("empty PEM key file " + key.string());
    }
    return std::make_shared<credentials>(std::move(certificates), pem);
}

credentials::credentials(std::unique_ptr<implementation> identity)
    : impl_(std::move(identity))
{
}

std::shared_ptr<const credentials> credentials::self_signed_p256()
{
    auto context = own<EVP_PKEY_CTX_free>(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr));
    check(EVP_PKEY_keygen_init(context.get()) == 1);
    check(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) == 1);
    EVP_PKEY* generated = nullptr;
    check(EVP_PKEY_keygen(context.get(), &generated) == 1);
    auto key = own<EVP_PKEY_free>(generated);
    auto certificate = own<X509_free>(X509_new());
    auto* leaf = certificate.get();
    check(X509_set_version(leaf, 2) == 1);
    // Each issuer key signs exactly one certificate.
    check(ASN1_INTEGER_set(X509_get_serialNumber(leaf), 1) == 1);
    check(X509_gmtime_adj(X509_getm_notBefore(leaf), -60) != nullptr);
    check(X509_gmtime_adj(X509_getm_notAfter(leaf), 86400) != nullptr);
    // OpenSSL 4 exposes a read-only subject. Build the name independently
    // and let the certificate own copies for both subject and issuer.
    auto subject = own<X509_NAME_free>(X509_NAME_new());
    static constexpr unsigned char name[] = "WebRTC";
    check(X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC, name, -1, -1, 0) == 1);
    check(X509_set_subject_name(leaf, subject.get()) == 1);
    check(X509_set_issuer_name(leaf, subject.get()) == 1);
    check(X509_set_pubkey(leaf, key.get()) == 1);
    check(X509_sign(leaf, key.get(), EVP_sha256()) > 0);
    return std::shared_ptr<const credentials>(
        new credentials(std::make_unique<implementation>(der(leaf), std::move(key)))
    );
}

credentials::~credentials() = default;

const certificate_chain& credentials::chain() const noexcept
{
    return impl_->chain;
}

bool credentials::supports(signature_scheme scheme) const
{
    return compatible(impl_->key.get(), parameters(scheme));
}

buffer credentials::sign(signature_scheme scheme, bytes message) const
{
    return provider_access::sign(*this, scheme, message, false);
}

buffer provider_access::sign(const credentials& identity, signature_scheme scheme, bytes message, bool tls12)
{
    const auto& impl = *identity.impl_;
    auto params = parameters(scheme, tls12);
    if (!compatible(impl.key.get(), params))
    {
        throw std::invalid_argument("TLS credentials cannot sign with this scheme");
    }
    if (impl.external)
    {
        auto proof = impl.external(scheme, message);
        auto leaf = cert(impl.chain.front());
        if (!detail::verify_handshake_signature(leaf.get(), scheme, message, proof, tls12))
        {
            throw std::runtime_error("external TLS signer returned an invalid signature");
        }
        return proof;
    }
    auto ctx = signature_context(impl.key.get(), params, true);
    std::size_t size{};
    check(EVP_DigestSign(ctx.get(), nullptr, &size, raw(message.data()), message.size()) == 1);
    buffer output(size);
    check(EVP_DigestSign(ctx.get(), raw(output.data()), &size, raw(message.data()), message.size()) == 1);
    output.resize(size);
    return output;
}

bool provider_access::can_sign(const credentials& identity, signature_scheme scheme, bool tls12)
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

bool provider_access::allows_client_signing(const credentials& identity)
{
    auto leaf = cert(identity.chain().front());
    return (X509_get_key_usage(leaf.get()) & KU_DIGITAL_SIGNATURE) != 0
           && X509_check_purpose(leaf.get(), X509_PURPOSE_SSL_CLIENT, 0) == 1;
}

bool provider_access::accepts_chain_signatures(const credentials& identity, std::span<const std::uint16_t> algorithms)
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
    if (!verifiable_name(name))
    {
        return false;
    }
    return provider_access::matches_identity(cert(certificate).get(), name);
}

bool provider_access::matches_identity(X509* leaf, std::string_view name)
{
    if (!verifiable_name(name))
    {
        return false;
    }
    std::string host(name);
    auto* ip = a2i_IPADDRESS(host.c_str());
    if (ip)
    {
        ASN1_OCTET_STRING_free(ip);
        return X509_check_ip_asc(leaf, host.c_str(), 0) == 1;
    }
    return X509_check_host(leaf, host.data(), host.size(), host_flags, nullptr) == 1;
}

std::array<std::byte, 32> spki_sha256(bytes certificate)
{
    auto parsed = cert(certificate);
    try
    {
        return provider_access::spki_sha256(parsed.get());
    }
    catch (const detail::certificate_rejected& error)
    {
        throw std::invalid_argument(error.what());
    }
}

std::array<std::byte, 32> provider_access::spki_sha256(X509* leaf)
{
    // A peer's leaf reaches this through a SPKI pin, so a key that does not encode rejects the certificate.
    auto* key = X509_get_X509_PUBKEY(leaf);
    auto size = key ? i2d_X509_PUBKEY(key, nullptr) : 0;
    require_certificate(size > 0, "unencodable X.509 SubjectPublicKeyInfo");
    buffer encoded(static_cast<std::size_t>(size));
    auto* p = raw(encoded.data());
    require_certificate(i2d_X509_PUBKEY(key, &p) == size, "unencodable X.509 SubjectPublicKeyInfo");
    const auto hashed = digest(hash::sha256, encoded);
    std::array<std::byte, 32> result{};
    std::ranges::copy(hashed, result.begin());
    return result;
}

namespace
{
bool verify_with_key(EVP_PKEY* key, signature_scheme scheme, bytes message, bytes signature_bytes, bool tls12)
{
    auto params = parameters(scheme, tls12);
    if (!compatible(key, params))
    {
        return false;
    }
    // The key may be a peer's: one the provider cannot set up for this scheme, such as an RSA-PSS key whose
    // parameters forbid the scheme's hash or salt length, verifies nothing.
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(nullptr, EVP_MD_CTX_free);
    try
    {
        ctx = signature_context(key, params, false);
    }
    catch (const std::runtime_error&)
    {
        ERR_clear_error();
        return false;
    }
    const bool valid = EVP_DigestVerify(
                           ctx.get(),
                           raw(signature_bytes.data()),
                           signature_bytes.size(),
                           raw(message.data()),
                           message.size()
                       )
                       == 1;
    ERR_clear_error();
    return valid;
}
} // namespace

bool detail::verify_handshake_signature(
    X509* leaf,
    signature_scheme scheme,
    bytes message,
    bytes signature_bytes,
    bool tls12
)
{
    if ((X509_get_key_usage(leaf) & KU_DIGITAL_SIGNATURE) == 0)
    {
        return false;
    }
    // A certificate parses even when its public key does not decode; such a key verifies nothing.
    auto* key = X509_get0_pubkey(leaf);
    ERR_clear_error();
    return key && verify_with_key(key, scheme, message, signature_bytes, tls12);
}

bool detail::verify_spki_signature(bytes spki, signature_scheme scheme, bytes message, bytes proof)
{
    auto key = decode<d2i_PUBKEY, EVP_PKEY_free>(spki);
    return verify_with_key(key.get(), scheme, message, proof, false);
}

bool detail::verify_peer_spki_signature(bytes spki, signature_scheme scheme, bytes message, bytes proof)
{
    EVP_PKEY* parsed = nullptr;
    if (!spki.empty() && spki.size() <= LONG_MAX)
    {
        const auto* ptr = raw(spki.data());
        ERR_clear_error();
        parsed = d2i_PUBKEY(nullptr, &ptr, static_cast<long>(spki.size()));
        if (!parsed && ERR_GET_REASON(ERR_peek_last_error()) == ERR_R_MALLOC_FAILURE)
        {
            throw std::bad_alloc();
        }
        ERR_clear_error();
        if (parsed && ptr != raw(spki.data()) + spki.size())
        {
            EVP_PKEY_free(parsed);
            parsed = nullptr;
        }
    }
    if (!parsed)
    {
        return false;
    }
    const auto key = own<EVP_PKEY_free>(parsed);
    const int bits = EVP_PKEY_bits(key.get());
    const auto type = EVP_PKEY_id(key.get());
    if (((type == EVP_PKEY_RSA || type == EVP_PKEY_RSA_PSS) && bits < 2048) || (type == EVP_PKEY_EC && bits < 224))
    {
        return false;
    }
    return verify_with_key(key.get(), scheme, message, proof, false);
}

std::optional<std::chrono::sys_seconds> detail::delegation_not_before(X509* leaf)
{
    const auto usage = own<ASN1_OBJECT_free>(OBJ_txt2obj("1.3.6.1.4.1.44363.44", 1));
    if (X509_get_ext_by_OBJ(leaf, usage.get(), -1) < 0 || (X509_get_extension_flags(leaf) & EXFLAG_KUSAGE) == 0
        || (X509_get_key_usage(leaf) & KU_DIGITAL_SIGNATURE) == 0)
    {
        return std::nullopt;
    }
    return certificate_time(X509_get0_notBefore(leaf));
}

bool verify_signature(bytes certificate, signature_scheme scheme, bytes message, bytes signature)
{
    auto parsed = cert(certificate);
    if (!X509_get0_pubkey(parsed.get()))
    {
        ERR_clear_error();
        throw std::invalid_argument("X.509 certificate public key does not decode");
    }
    return detail::verify_handshake_signature(parsed.get(), scheme, message, signature, false);
}

namespace
{
// Idle objects are confined to their initializing thread. Handshakes borrow them exclusively.
constinit thread_local bool certificate_cache_closed = false;
constexpr std::size_t cached_certificate_limit = std::size_t{128} * 1024;

void free_certificates(STACK_OF(X509) * certificates)
{
    sk_X509_pop_free(certificates, X509_free);
}

using parsed_chain = std::unique_ptr<STACK_OF(X509), decltype(&free_certificates)>;

struct decoded_certificates
{
    buffer leaf_der;
    detail::parsed_certificate leaf{nullptr, X509_free};
    certificate_chain intermediate_der;
    parsed_chain intermediates{nullptr, free_certificates};

    ~decoded_certificates()
    {
        certificate_cache_closed = true;
    }
};

thread_local decoded_certificates idle_certificates;

parsed_chain parse_intermediates(const certificate_chain& chain)
{
    parsed_chain certificates(nullptr, free_certificates);
    if (chain.size() <= 1)
    {
        return certificates;
    }
    if (!certificate_cache_closed && idle_certificates.intermediates
        && std::ranges::equal(idle_certificates.intermediate_der, std::span(chain).subspan(1)))
    {
        return std::move(idle_certificates.intermediates);
    }
    certificates = own<free_certificates>(sk_X509_new_null());
    for (const auto& entry : std::span(chain).subspan(1))
    {
        auto parsed = decode_peer<d2i_X509, X509_free>(entry);
        check(sk_X509_push(certificates.get(), parsed.get()) > 0);
        std::ignore = parsed.release();
    }
    return certificates;
}

void recycle_intermediates(parsed_chain parsed, const certificate_chain& chain)
{
    if (!parsed || certificate_cache_closed)
    {
        return;
    }
    auto entries = std::span(chain).subspan(1);
    std::size_t size = 0;
    for (const auto& entry : entries)
    {
        if (entry.size() > cached_certificate_limit - size)
        {
            return;
        }
        size += entry.size();
    }
    if (!std::ranges::equal(idle_certificates.intermediate_der, entries))
    {
        try
        {
            certificate_chain copy(entries.begin(), entries.end());
            idle_certificates.intermediate_der = std::move(copy);
        }
        catch (const std::bad_alloc&)
        {
            return;
        }
    }
    idle_certificates.intermediates = std::move(parsed);
}

} // namespace

detail::parsed_certificate detail::parse_leaf(const certificate_chain& chain)
{
    require_certificate(!chain.empty(), "empty TLS certificate chain");
    if (!certificate_cache_closed && idle_certificates.leaf && idle_certificates.leaf_der == chain.front())
    {
        return std::move(idle_certificates.leaf);
    }
    return decode_peer<d2i_X509, X509_free>(chain.front());
}

void detail::recycle_leaf(parsed_certificate leaf, const buffer& der) noexcept
{
    if (!certificate_cache_closed && der.size() <= cached_certificate_limit)
    {
        if (idle_certificates.leaf_der != der)
        {
            try
            {
                idle_certificates.leaf_der = der;
            }
            catch (const std::bad_alloc&)
            {
                return;
            }
        }
        idle_certificates.leaf = std::move(leaf);
    }
}

struct trust_store::implementation
{
    root_list system;
    certificate_chain added;
    // Chains that no root in `store` anchors are evaluated against the platform's own anchors (Apple only).
    bool platform = false;
    certificate_chain platform_anchors; // Replaces the platform's anchors in tests.
    std::atomic<std::uint64_t> version{0};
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

trust_store::trust_store(trust_roots initial)
    : impl_(std::make_unique<implementation>())
{
    if (initial == trust_roots::system)
    {
#ifdef PACE_TRUST_PLATFORM_EVALUATION
        impl_->platform = true;
#else
        impl_->use_system(crypto::system_roots());
#endif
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
        impl_->version.fetch_add(1, std::memory_order_release);
    }
    catch (const std::runtime_error& error)
    {
        // The store refuses only certificates it cannot index, which the caller supplied.
        impl_->added.pop_back();
        throw std::invalid_argument(std::string("invalid trust anchor: ") + error.what());
    }
    catch (...)
    {
        impl_->added.pop_back();
        throw;
    }
}

std::shared_ptr<const trust_store> trust_store::with_roots_from_pem_file(const std::filesystem::path& path) const
{
    return with_roots(read_certificates(path));
}

std::shared_ptr<const trust_store> trust_store::with_roots(const certificate_chain& additional) const
{
    // Reuse the already parsed platform roots: a derived store reflects this store, not a fresh import.
    auto store = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
    store->impl_->platform = impl_->platform;
    store->impl_->platform_anchors = impl_->platform_anchors;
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
    provider_access::verify_server(*this, leaf.get(), chain, peer_name, stapled_ocsp);
    detail::recycle_leaf(std::move(leaf), chain.front());
}

void provider_access::verify_server(
    const trust_store& trust,
    X509* leaf,
    const certificate_chain& chain,
    std::string_view peer_name,
    bytes stapled_ocsp,
    detail::verification_period* validity
)
{
    if (!verifiable_name(peer_name))
    {
        throw std::invalid_argument("invalid certificate verification name");
    }
    verify_chain(trust, leaf, chain, peer_name, stapled_ocsp, validity);
}

void provider_access::verify_client(const trust_store& trust, X509* leaf, const certificate_chain& chain)
{
    verify_chain(trust, leaf, chain, {}, {}, nullptr);
}

void provider_access::verify_chain(
    const trust_store& trust,
    X509* leaf,
    const certificate_chain& chain,
    std::string_view peer_name,
    bytes stapled_ocsp,
    detail::verification_period* validity
)
{
    check(leaf && !chain.empty());
    auto untrusted = parse_intermediates(chain);
    auto ctx = own<X509_STORE_CTX_free>(X509_STORE_CTX_new());
    check(X509_STORE_CTX_init(ctx.get(), trust.impl_->store.get(), leaf, untrusted.get()) == 1);
    check(X509_STORE_CTX_set_default(ctx.get(), peer_name.empty() ? "ssl_client" : "ssl_server") == 1);
    auto* params = X509_STORE_CTX_get0_param(ctx.get());
#ifndef OPENSSL_IS_AWSLC
    X509_VERIFY_PARAM_set_auth_level(params, 2);
#endif
    // OpenSSL 4 refuses some host names in the verification parameters that its own X509_check_host still matches,
    // such as a one-character label or a trailing dot. The chain is then verified without a name, and the name is
    // checked on the leaf afterwards, as on the platform path.
    bool match_leaf = false;
    if (!peer_name.empty())
    {
        auto name = std::string(peer_name);
        if (X509_VERIFY_PARAM_set1_ip_asc(params, name.c_str()) != 1)
        {
            ERR_clear_error();
            X509_VERIFY_PARAM_set_hostflags(params, host_flags);
            match_leaf = X509_VERIFY_PARAM_set1_host(params, name.c_str(), name.size()) != 1;
            ERR_clear_error();
        }
    }
    const int verified = X509_verify_cert(ctx.get());
    const int error = X509_STORE_CTX_get_error(ctx.get());
    check(verified >= 0 && error != X509_V_ERR_OUT_OF_MEM);
#ifdef __APPLE__
    if (verified != 1 && trust.impl_->platform && missing_anchor(error))
    {
        ctx.reset();
        recycle_intermediates(std::move(untrusted), chain);
        auto roots = platform_path(chain, peer_name, trust.impl_->platform_anchors);
        require_certificate(
            peer_name.empty() || matches_identity(leaf, peer_name),
            "certificate does not match the peer name"
        );
        auto release = [](STACK_OF(X509) * stack) { sk_X509_free(stack); };
        auto path = own<+release>(sk_X509_new_null());
        for (const auto& root : roots)
        {
            check(sk_X509_push(path.get(), root.get()) > 0);
        }
        accept_path(path.get(), leaf, stapled_ocsp, validity);
        return;
    }
#endif
    require_certificate(verified == 1, X509_verify_cert_error_string(error));
    require_certificate(!match_leaf || matches_identity(leaf, peer_name), "certificate does not match the peer name");
    accept_path(X509_STORE_CTX_get0_chain(ctx.get()), leaf, stapled_ocsp, validity);
    ctx.reset();
    recycle_intermediates(std::move(untrusted), chain);
}

std::uint64_t provider_access::trust_version(const trust_store& trust) noexcept
{
    return trust.impl_->version.load(std::memory_order_acquire);
}

bool provider_access::uses_system_roots(const trust_store& trust) noexcept
{
    return trust.impl_->platform || !trust.impl_->system.empty();
}

void provider_access::verify_current(X509* leaf)
{
    require_certificate(currently_valid(leaf), "expired or not yet valid X.509 certificate");
}

void provider_access::verify_presented_strength(
    X509* leaf,
    const certificate_chain& chain,
    detail::verification_period* validity
)
{
    auto intermediates = parse_intermediates(chain);
    auto check_presented = [&](X509* entry, bool final)
    {
        require_certificate(
            strong_certificate(entry, false)
                || (final && strong_certificate(entry, true) && X509_check_issued(entry, entry) == X509_V_OK
                    && X509_verify(entry, X509_get0_pubkey(entry)) == 1),
            "weak X.509 certificate key or signature"
        );
        if (validity)
        {
            require_certificate(add_validity(entry, *validity), "invalid X.509 certificate validity");
        }
    };
    check_presented(leaf, chain.size() == 1);
    for (std::size_t i = 1; i < chain.size(); ++i)
    {
        check_presented(sk_X509_value(intermediates.get(), static_cast<int>(i - 1)), i + 1 == chain.size());
    }
    recycle_intermediates(std::move(intermediates), chain);
}

void provider_access::verify_presented_ocsp(
    X509* leaf,
    const certificate_chain& chain,
    bytes staple,
    detail::verification_period* validity
)
{
    for (std::size_t i = 1; i < chain.size(); ++i)
    {
        auto issuer = decode_peer<d2i_X509, X509_free>(chain[i]);
        auto* public_key = X509_get0_pubkey(issuer.get());
        if (public_key && X509_check_issued(issuer.get(), leaf) == X509_V_OK && X509_verify(leaf, public_key) == 1)
        {
            require_certificate(
                strong_certificate(leaf, false) && strong_certificate(issuer.get(), true),
                "weak OCSP issuer key or leaf signature"
            );
            require_certificate(currently_valid(issuer.get()), "OCSP issuer is outside its validity period");
            verify_ocsp(leaf, issuer.get(), staple, validity);
            return;
        }
    }
    throw detail::certificate_rejected("missing presented issuer for OCSP staple");
}

std::shared_ptr<const trust_store> provider_access::retain_trust_store(X509_STORE* source)
{
    auto trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
    check(X509_STORE_up_ref(source) == 1);
    trust->impl_->store.reset(source);
    return trust;
}

EVP_PKEY* provider_access::private_key(const credentials& identity)
{
    return identity.impl_->external ? nullptr : identity.impl_->key.get();
}

#ifdef __APPLE__
std::shared_ptr<const trust_store> provider_access::platform_trust_store(certificate_chain anchors)
{
    auto trust = std::make_shared<trust_store>(pace::crypto::trust_roots::none);
    trust->impl_->platform = true;
    trust->impl_->platform_anchors = std::move(anchors);
    return trust;
}
#endif

std::vector<detail::parsed_certificate> detail::android_roots(
    const std::filesystem::path& system,
    const std::filesystem::path& added,
    const std::filesystem::path& removed
)
{
    // Removal markers are copies of the system roots the user disabled in Settings.
    root_list disabled;
    keep_directory(disabled, removed);
    std::vector<buffer> denied;
    denied.reserve(disabled.size());
    for (const auto& root : disabled)
    {
        denied.push_back(der(root.get()));
    }
    root_list roots;
    keep_directory(roots, system);
    std::erase_if(roots, [&](const auto& root) { return std::ranges::find(denied, der(root.get())) != denied.end(); });
    keep_directory(roots, added);
    return roots;
}

void provider_access::add_system_roots(X509_STORE* target)
{
    for (const auto& root : trust_store::system_default()->impl_->system)
    {
        insert_root(target, root.get());
    }
}
} // namespace pace::crypto
