#include <pace/runtime/task_group.hpp>
#include <pace/tls/client_hello.hpp>
#include <pace/tls/stream.hpp>
#include "crypto/provider_access.hpp"
#include "net/client_operation.hpp"
#include "net/proxy_protocol.hpp"
#include "net/socket_ops.hpp"
#include "runtime/reactor_signal.hpp"
#include "tls/protocol_driver.hpp"
#include "tls/wire.hpp"

#ifdef PACE_HAS_TLS
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

namespace pace::tls
{
namespace
{
[[noreturn]] void tls_error(const char* operation, SSL* ssl = nullptr)
{
    std::string message(operation);
    const bool bad_certificate = ssl && SSL_get_verify_result(ssl) != X509_V_OK;
    if (bad_certificate)
    {
        message += ": ";
        message += X509_verify_cert_error_string(SSL_get_verify_result(ssl));
    }
    for (unsigned long code; (code = ERR_get_error()) != 0;)
    {
        char text[256]{};
        ERR_error_string_n(code, text, sizeof(text));
        message += ": ";
        message += text;
    }
    if (bad_certificate)
    {
        wire::reject(message.c_str(), wire::alert_description::bad_certificate);
    }
    throw std::system_error(std::make_error_code(std::errc::protocol_error), message);
}

void check_path(const std::string& path)
{
    if (path.empty() || path.find('\0') != std::string::npos)
    {
        throw std::invalid_argument("TLS PEM path must be nonempty without NUL bytes");
    }
}

std::string dns_name(std::string_view value)
{
    if (value.ends_with('.'))
    {
        value.remove_suffix(1);
    }
    if (value.empty() || value.size() > 253)
    {
        throw std::invalid_argument("TLS SNI requires an ASCII DNS name");
    }
    std::string result(value);
    std::size_t label = 0;
    char previous = '\0';
    for (auto& c : result)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c + ('a' - 'A'));
        }
        if (c == '.')
        {
            if (label == 0 || label > 63 || previous == '-')
            {
                throw std::invalid_argument("invalid TLS SNI DNS label");
            }
            label = 0;
        }
        else
        {
            if (((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-') || (label == 0 && c == '-'))
            {
                throw std::invalid_argument("invalid TLS SNI DNS name");
            }
            ++label;
        }
        previous = c;
    }
    unsigned char address[16];
    if (label == 0 || label > 63 || result.back() == '-' || ::inet_pton(AF_INET, result.c_str(), address) == 1)
    {
        throw std::invalid_argument("TLS SNI requires a DNS name, not an IP address");
    }
    return result;
}

enum class verification
{
    ca,
    certificate_pin,
    spki_pin,
    callback,
    insecure
};

struct peer_identity
{
    std::string name;
    bool ip = false;
};

int check_identity(X509* certificate, const peer_identity& identity)
{
    if (identity.name.empty())
    {
        return X509_V_OK;
    }
    if (identity.ip)
    {
        return X509_check_ip_asc(certificate, identity.name.c_str(), 0) == 1 ? X509_V_OK
                                                                             : X509_V_ERR_IP_ADDRESS_MISMATCH;
    }
    return X509_check_host(
               certificate,
               identity.name.data(),
               identity.name.size(),
               X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS,
               nullptr
           ) == 1
               ? X509_V_OK
               : X509_V_ERR_HOSTNAME_MISMATCH;
}

bool matches_pin(X509* certificate, verification mode, const sha256_digest& pin)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned size = 0;
    if (mode == verification::certificate_pin)
    {
        if (X509_digest(certificate, EVP_sha256(), digest.data(), &size) != 1)
        {
            return false;
        }
    }
    else
    {
        unsigned char* der = nullptr;
        const int length = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(certificate), &der);
        const auto release = [](unsigned char* bytes) { OPENSSL_free(bytes); };
        const std::unique_ptr<unsigned char, decltype(release)> encoded(der, release);
        if (length <= 0
            || EVP_Digest(encoded.get(), static_cast<std::size_t>(length), digest.data(), &size, EVP_sha256(), nullptr)
                   != 1)
        {
            return false;
        }
    }
    return size == pin.size() && CRYPTO_memcmp(digest.data(), pin.data(), size) == 0;
}

std::string certificate_der(X509* certificate)
{
    const int size = i2d_X509(certificate, nullptr);
    if (size <= 0)
    {
        tls_error("encode TLS peer certificate");
    }
    std::string der(static_cast<std::size_t>(size), '\0');
    auto* output = reinterpret_cast<unsigned char*>(der.data());
    if (i2d_X509(certificate, &output) != size)
    {
        tls_error("encode TLS peer certificate");
    }
    return der;
}

struct hello_state
{
    std::string message;
    bool observed = false;
    bool override_sni = false;
    bool handoff = false;
};

bool socket_interrupted() noexcept
{
#ifdef _WIN32
    return ::WSAGetLastError() == WSAEINTR;
#else
    return errno == EINTR;
#endif
}

bool socket_would_block() noexcept
{
#ifdef _WIN32
    return ::WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

int socket_read(tcp::stream& stream, char* bytes, int size)
{
    int result;
    do
    {
        result = static_cast<int>(::recv(stream.native_handle(), bytes, size, 0));
    } while (result < 0 && socket_interrupted());
    return result;
}

int socket_write(tcp::stream& stream, const char* bytes, int size)
{
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    int result;
    do
    {
        result = static_cast<int>(::send(stream.native_handle(), bytes, size, flags));
    } while (result < 0 && socket_interrupted());
    return result;
}

// Only [begin, end) of bytes is read. make_unique value-initializes the owning
// ciphertext_buffers; a member initializer would add a second 64 KiB clear.
// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): bytes is deliberately left to the owner
struct ciphertext_buffer
{
    std::array<char, std::size_t{64} * 1024> bytes;
    std::size_t begin = 0, end = 0;

    std::size_t size() const noexcept
    {
        return end - begin;
    }

    std::size_t available() const noexcept
    {
        return bytes.size() - size();
    }

    void consume(std::size_t count) noexcept
    {
        begin += count;
        if (begin == end)
        {
            begin = end = 0;
        }
    }

    void compact() noexcept
    {
        if (begin)
        {
            std::memmove(bytes.data(), bytes.data() + begin, size());
            end -= begin;
            begin = 0;
        }
    }
};

struct ciphertext_buffers
{
    ciphertext_buffer input, output;
};
struct shutdown_writer;

struct transport_bio
{
    tcp::stream* socket;
    std::string prefix;
    std::size_t prefix_offset = 0;
    // Buffered I/O for asynchronous transports, TCP multiplexing and handoff.
    // Input stays with the stream across operations, including prefetched close_notify.
    std::unique_ptr<ciphertext_buffers> buffers{};
    int socket_failure = 0;
    bool multiplexing = false, input_eof = false;
    shutdown_writer* writer = nullptr;
    std::optional<std::string> hello_reads{};
    bool relay_buffered = false;

    void stop_capturing_hello() noexcept
    {
        hello_reads.reset();
        if (prefix_offset == prefix.size())
        {
            std::string{}.swap(prefix);
            prefix_offset = 0;
        }
    }
};

// Only the physical transport writes concurrently during a shutdown exchange.
struct shutdown_writer
{
    transport_bio& bio;
    task_group& group;
    std::optional<join_handle<void>> pending;

    shutdown_writer(transport_bio& state, task_group& tasks)
        : bio(state)
        , group(tasks)
    {
        bio.writer = this;
    }

    ~shutdown_writer()
    {
        bio.writer = nullptr;
    }

    task<void> drain()
    {
        if (pending)
        {
            co_await *pending;
            pending.reset();
        }
    }
};

// OpenSSL's stock socket BIO takes an int descriptor. A custom BIO preserves
// the full Winsock handle and uses SIGPIPE-safe sends on POSIX.
int bio_read(BIO* bio, char* bytes, int size)
{
    BIO_clear_retry_flags(bio);
    if (!bytes || size <= 0)
    {
        return 0;
    }
    auto& state = *static_cast<transport_bio*>(BIO_get_data(bio));
    if (state.prefix_offset < state.prefix.size())
    {
        const auto count = std::min<std::size_t>(size, state.prefix.size() - state.prefix_offset);
        std::copy_n(state.prefix.data() + state.prefix_offset, count, bytes);
        state.prefix_offset += count;
        if (state.prefix_offset == state.prefix.size() && !state.hello_reads)
        {
            std::string{}.swap(state.prefix);
            state.prefix_offset = 0;
        }
        return static_cast<int>(count);
    }
    if (state.buffers && state.buffers->input.size())
    {
        auto& input = state.buffers->input;
        const auto count = std::min<std::size_t>(size, input.size());
        std::memcpy(bytes, input.bytes.data() + input.begin, count);
        input.consume(count);
        return static_cast<int>(count);
    }
    if (state.input_eof)
    {
        return 0;
    }
    if (!state.socket || state.hello_reads || state.relay_buffered)
    {
        BIO_set_retry_read(bio);
        return -1;
    }
    const int result = socket_read(*state.socket, bytes, size);
    if (result < 0)
    {
        const int error = net::last_socket_error();
        if (net::would_block(error))
        {
            BIO_set_retry_read(bio);
        }
        else
        {
            state.socket_failure = error;
        }
    }
    return result;
}

int bio_write(BIO* bio, const char* bytes, int size)
{
    BIO_clear_retry_flags(bio);
    if (!bytes || size <= 0)
    {
        return 0;
    }
    auto& state = *static_cast<transport_bio*>(BIO_get_data(bio));
    if (state.socket && !state.multiplexing && !state.writer && !state.relay_buffered)
    {
        const int result = socket_write(*state.socket, bytes, size);
        if (result < 0)
        {
            const int error = net::last_socket_error();
            if (net::would_block(error))
            {
                BIO_set_retry_write(bio);
            }
            else
            {
                state.socket_failure = error;
            }
        }
        return result;
    }
    auto& output = state.buffers->output;
    int sent = 0;
    if (state.socket && !state.writer && !state.relay_buffered && !output.size())
    {
        sent = socket_write(*state.socket, bytes, size);
        if (sent == size)
        {
            return size; // No copy on the usual writable path.
        }
        if (sent < 0)
        {
            if (!socket_would_block())
            {
                return sent;
            }
            sent = 0;
        }
    }
    output.compact();
    const auto copied = std::min<std::size_t>(size - sent, output.available());
    std::memcpy(output.bytes.data() + output.end, bytes + sent, copied);
    output.end += copied;
    if (!sent && !copied)
    {
        BIO_set_retry_write(bio);
        return -1;
    }
    return sent + static_cast<int>(copied);
}

BIO_METHOD* transport_method()
{
    static const auto method = []
    {
        std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)> result(
            BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(), "PACE TLS transport"),
            BIO_meth_free
        );
        if (!result || !BIO_meth_set_read(result.get(), bio_read) || !BIO_meth_set_write(result.get(), bio_write)
            || !BIO_meth_set_create(
                result.get(),
                [](BIO* bio)
                {
                    BIO_set_init(bio, 1);
                    return 1;
                }
            )
            || !BIO_meth_set_destroy(result.get(), [](BIO*) { return 1; })
            || !BIO_meth_set_ctrl(
                result.get(),
                [](BIO* bio, int command, long, void*) -> long
                {
                    const auto* state = static_cast<transport_bio*>(BIO_get_data(bio));
                    if (command == BIO_CTRL_FLUSH)
                    {
                        return 1;
                    }
                    if (state)
                    {
                        const auto prefix = state->prefix.size() - state->prefix_offset;
                        const auto buffered = state->buffers ? state->buffers->input.size() : 0;
                        if (command == BIO_CTRL_PENDING)
                        {
                            const auto max_prefix = static_cast<std::size_t>(LONG_MAX) - buffered;
                            return static_cast<long>(std::min(prefix, max_prefix) + buffered);
                        }
                        if (command == BIO_CTRL_WPENDING && state->buffers)
                        {
                            return static_cast<long>(state->buffers->output.size());
                        }
                        if (command == BIO_CTRL_EOF)
                        {
                            return state->input_eof && !prefix && !buffered;
                        }
                    }
                    return 0;
                }
            ))
        {
            tls_error("create TLS transport BIO method");
        }
        return result;
    }();
    return method.get();
}
} // namespace

struct context::implementation
{
    static bool client_hello_overrides_sni(SSL* ssl) noexcept;
    static int inspect_client_hello(SSL* ssl, int* alert, void*) noexcept;
    role mode;
    std::mutex mutex;
    bool frozen = false;
    bool hybrid = true;
    std::vector<unsigned char> alpn;
    std::map<std::string, std::shared_ptr<implementation>, std::less<>> names;
    sni_policy missing = sni_policy::use_default;
    sni_policy unrecognized = sni_policy::use_default;
    verification verify = verification::ca;
    sha256_digest pin{};
    verification_callback verifier;
    client_hello_callback on_client_hello;
    std::function<void(std::string_view)> key_log;
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> handle{nullptr, SSL_CTX_free};

    explicit implementation(role value, trust_source trust)
        : mode(value)
    {
        if (mode != role::client && mode != role::server)
        {
            throw std::invalid_argument("invalid TLS context role");
        }
        if (trust != trust_source::system && trust != trust_source::application)
        {
            throw std::invalid_argument("invalid TLS trust source");
        }
        ERR_clear_error();
        handle.reset(SSL_CTX_new(mode == role::client ? TLS_client_method() : TLS_server_method()));
        if (!handle || SSL_CTX_set_min_proto_version(handle.get(), TLS1_2_VERSION) != 1)
        {
            tls_error("create TLS 1.2+ context");
        }
        SSL_CTX_set_options(handle.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
        if (SSL_CTX_set_cipher_list(
                handle.get(),
                "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
                "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
                "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305"
            )
            != 1)
        {
            tls_error("configure TLS 1.2 AEAD suites");
        }
        configure_groups(true);
        if (mode == role::server)
        {
            SSL_CTX_set_options(handle.get(), SSL_OP_CIPHER_SERVER_PREFERENCE);
        }
        SSL_CTX_set_mode(handle.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);
        // Loading an encrypted key must fail instead of prompting on stdin.
        SSL_CTX_set_default_passwd_cb(handle.get(), [](char*, int, int, void*) { return 0; });
        if (mode == role::client)
        {
            SSL_CTX_set_verify(handle.get(), SSL_VERIFY_PEER, nullptr);
            if (trust == trust_source::system)
            {
                // The packaged OpenSSL's default paths point into its install prefix, which has no roots.
                crypto::detail::provider_access::add_system_roots(SSL_CTX_get_cert_store(handle.get()));
            }
        }
    }

    void configure_groups(bool hybrid)
    {
#ifdef OPENSSL_IS_AWSLC
        const char* groups = hybrid ? "X25519MLKEM768:X25519:P-256:P-384" : "X25519:P-256:P-384";
#else
        const char* groups = hybrid ? "*X25519MLKEM768:*X25519:P-256:P-384" : "*X25519:P-256:P-384";
#endif
        if (SSL_CTX_set1_groups_list(handle.get(), groups) != 1)
        {
            tls_error("configure TLS key exchange groups");
        }
    }

    void check_mutable() const
    {
        if (frozen)
        {
            throw std::logic_error("TLS configuration is frozen");
        }
    }

    void freeze()
    {
        std::scoped_lock lock(mutex);
        frozen = true;
    }

    void check_client_verification_mutable() const
    {
        check_mutable();
        if (mode != role::client)
        {
            throw std::invalid_argument("TLS verification policy requires a client context");
        }
    }

    void set_verification(verification policy)
    {
        verify = policy;
        SSL_CTX_set_verify(handle.get(), verify == verification::insecure ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_cert_verify_callback(handle.get(), uses_custom_verification() ? verify_certificate : nullptr, this);
    }

    bool uses_custom_verification() const noexcept
    {
        return verify != verification::ca && verify != verification::insecure;
    }

    static int verify_certificate(X509_STORE_CTX* store, void* argument) noexcept
    {
        const auto& config = *static_cast<const implementation*>(argument);
        auto* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
        const auto* identity = ssl ? static_cast<const peer_identity*>(SSL_get_app_data(ssl)) : nullptr;
        auto* leaf = X509_STORE_CTX_get0_cert(store);
        int error = X509_V_ERR_APPLICATION_VERIFICATION;
        if (leaf && identity)
        {
            error = check_identity(leaf, *identity);
            if (error == X509_V_OK)
            {
                try
                {
                    bool accepted;
                    if (config.verify == verification::callback)
                    {
                        const auto* supplied = X509_STORE_CTX_get0_untrusted(store);
                        const int count = supplied ? sk_X509_num(supplied) : 0;
                        std::vector<std::string> chain;
                        chain.reserve(static_cast<std::size_t>(count) + 1);
                        chain.push_back(certificate_der(leaf));
                        for (int i = 0; i < count; ++i)
                        {
                            auto* certificate = sk_X509_value(supplied, i);
                            if (i != 0 || X509_cmp(leaf, certificate) != 0)
                            {
                                chain.push_back(certificate_der(certificate));
                            }
                        }
                        accepted = config.verifier(std::span<const std::string>(chain));
                    }
                    else
                    {
                        accepted = matches_pin(leaf, config.verify, config.pin);
                    }
                    if (!accepted)
                    {
                        error = X509_V_ERR_APPLICATION_VERIFICATION;
                    }
                }
                catch (...)
                {
                    // Exceptions cannot cross the OpenSSL callback boundary.
                    error = X509_V_ERR_APPLICATION_VERIFICATION;
                }
            }
        }
        X509_STORE_CTX_set_error(store, error);
        return error == X509_V_OK;
    }

    void disable_routing_resumption()
    {
        // Each connection makes an independent certificate selection.
        SSL_CTX_set_session_cache_mode(handle.get(), SSL_SESS_CACHE_OFF);
        SSL_CTX_set_options(handle.get(), SSL_OP_NO_TICKET);
        if (SSL_CTX_set_num_tickets(handle.get(), 0) != 1)
        {
            tls_error("disable TLS routing session tickets");
        }
    }

    void enable_sni()
    {
        // The servername callback runs after session resumption.
        disable_routing_resumption();
        SSL_CTX_set_tlsext_servername_arg(handle.get(), this);
        // OpenSSL casts this callback inside a macro. Keep the lambda outside
        // that expansion so MSVC parses its parameter list and body correctly.
        const auto callback = +[](SSL* ssl, int* alert, void* argument) noexcept -> int
        {
            const auto& config = *static_cast<implementation*>(argument);
            if (client_hello_overrides_sni(ssl))
            {
                return SSL_TLSEXT_ERR_NOACK;
            }
            try
            {
                const char* requested = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
                if (requested)
                {
                    const auto name = dns_name(requested);
                    auto found = config.names.find(name);
                    for (auto dot = name.find('.'); found == config.names.end() && dot != std::string::npos;
                         dot = name.find('.', dot + 1))
                    {
                        found = config.names.find("*" + name.substr(dot));
                    }
                    if (found != config.names.end())
                    {
                        if (!SSL_set_SSL_CTX(ssl, found->second->handle.get()))
                        {
                            *alert = SSL_AD_INTERNAL_ERROR;
                            return SSL_TLSEXT_ERR_ALERT_FATAL;
                        }
                        return SSL_TLSEXT_ERR_OK;
                    }
                }
                if ((requested ? config.unrecognized : config.missing) == sni_policy::reject)
                {
                    *alert = SSL_AD_UNRECOGNIZED_NAME;
                    return SSL_TLSEXT_ERR_ALERT_FATAL;
                }
                return SSL_TLSEXT_ERR_NOACK;
            }
            catch (...)
            {
                // No C++ exception may cross OpenSSL's callback boundary.
                *alert = SSL_AD_UNRECOGNIZED_NAME;
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
        };
        SSL_CTX_set_tlsext_servername_callback(handle.get(), callback);
    }
};

context::context(role mode, trust_source trust)
    : impl_(std::make_shared<implementation>(mode, trust))
{
}

context::~context() = default;
context::context(context&&) noexcept = default;
context& context::operator=(context&&) noexcept = default;

void context::load_verify_file(const std::string& file)
{
    check_path(file);
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    ERR_clear_error();
    if (SSL_CTX_load_verify_locations(impl_->handle.get(), file.c_str(), nullptr) != 1)
    {
        tls_error("load TLS trust file");
    }
}

void context::load_verify_pem(std::string_view certificates)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    std::vector<std::unique_ptr<X509, decltype(&X509_free)>> parsed;
    constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view end = "-----END CERTIFICATE-----";
    while (!certificates.empty())
    {
        const auto first = certificates.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos)
        {
            break;
        }
        certificates.remove_prefix(first);
        const auto last = certificates.find(end);
        if (!certificates.starts_with(begin) || last == std::string_view::npos || last + end.size() > INT_MAX)
        {
            throw std::invalid_argument("TLS trust PEM must contain only complete CERTIFICATE blocks");
        }
        const auto block = certificates.substr(0, last + end.size());
        ERR_clear_error();
        std::unique_ptr<BIO, decltype(&BIO_free)> input(
            BIO_new_mem_buf(block.data(), static_cast<int>(block.size())),
            BIO_free
        );
        if (!input)
        {
            tls_error("create TLS trust PEM input");
        }
        std::unique_ptr<X509, decltype(&X509_free)> cert(
            PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr),
            X509_free
        );
        if (!cert)
        {
            tls_error("parse TLS trust PEM");
        }
        parsed.push_back(std::move(cert));
        certificates.remove_prefix(block.size());
    }
    if (parsed.empty())
    {
        throw std::invalid_argument("TLS trust PEM contains no certificates");
    }
    // Parse the entire bundle before changing the store. The store takes its own
    // X509 references, with no application memory or mutable native handle kept.
    auto* store = SSL_CTX_get_cert_store(impl_->handle.get());
    for (const auto& cert : parsed)
    {
        ERR_clear_error();
        if (X509_STORE_add_cert(store, cert.get()) != 1)
        {
            const auto error = ERR_peek_last_error();
            if (ERR_GET_LIB(error) != ERR_LIB_X509 || ERR_GET_REASON(error) != X509_R_CERT_ALREADY_IN_HASH_TABLE)
            {
                tls_error("add TLS trust certificate");
            }
            ERR_clear_error();
        }
    }
}

void context::set_verify_pin(pin_type type, sha256_digest digest)
{
    if (type != pin_type::leaf_certificate && type != pin_type::subject_public_key_info)
    {
        throw std::invalid_argument("invalid TLS pin type");
    }
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_client_verification_mutable();
    impl_->pin = digest;
    impl_->verifier = {};
    impl_->set_verification(
        type == pin_type::leaf_certificate ? verification::certificate_pin : verification::spki_pin
    );
}

void context::set_verify_callback(verification_callback verifier)
{
    if (!verifier)
    {
        throw std::invalid_argument("empty TLS verification callback");
    }
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_client_verification_mutable();
    impl_->verifier = std::move(verifier);
    impl_->set_verification(verification::callback);
}

bool context::verifies_peer() const noexcept
{
    return impl_ && impl_->verify != verification::insecure;
}

void context::insecure_skip_verify()
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_client_verification_mutable();
    impl_->verifier = {};
    impl_->set_verification(verification::insecure);
}

void context::use_certificate_chain(const std::string& certificate_chain_file, const std::string& private_key_file)
{
    check_path(certificate_chain_file);
    check_path(private_key_file);
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    ERR_clear_error();
    // Stage the entire pair before touching the live configuration. In
    // particular, a failed key load must not replace a previously valid leaf.
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> staged(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    if (!staged)
    {
        tls_error("create TLS certificate staging context");
    }
    SSL_CTX_set_default_passwd_cb(staged.get(), [](char*, int, int, void*) { return 0; });
    if (SSL_CTX_use_certificate_chain_file(staged.get(), certificate_chain_file.c_str()) != 1
        || SSL_CTX_use_PrivateKey_file(staged.get(), private_key_file.c_str(), SSL_FILETYPE_PEM) != 1
        || SSL_CTX_check_private_key(staged.get()) != 1)
    {
        tls_error("load TLS certificate/private key");
    }
    STACK_OF(X509)* chain = nullptr;
    // NOLINTNEXTLINE(bugprone-multi-level-implicit-pointer-conversion): the libssl macro takes a STACK_OF(X509)**
    SSL_CTX_get0_chain_certs(staged.get(), &chain);
    if (SSL_CTX_use_cert_and_key(
            impl_->handle.get(),
            SSL_CTX_get0_certificate(staged.get()),
            SSL_CTX_get0_privatekey(staged.get()),
            chain,
            1
        )
        != 1)
    {
        tls_error("install TLS certificate/private key");
    }
}

#ifdef PACE_HAS_NATIVE_TLS
std::optional<config> tls_driver::client_settings(const context& source)
{
    if (!source.impl_)
    {
        return {};
    }
    auto& tcp = *source.impl_;
    const std::scoped_lock lock(tcp.mutex);
    const auto maximum = SSL_CTX_get_max_proto_version(tcp.handle.get());
    const auto minimum = SSL_CTX_get_min_proto_version(tcp.handle.get());
    // A client certificate configured in libssl cannot be inherited by a native handshake.
    if (tcp.mode != role::client || SSL_CTX_get0_certificate(tcp.handle.get()) || (maximum && maximum < TLS1_3_VERSION)
        || minimum > TLS1_3_VERSION)
    {
        return {};
    }
    tcp.frozen = true;
    config result;
    result.hybrid = tcp.hybrid;
    result.key_log = tcp.key_log;
    std::array<std::uint8_t, 32> pin{};
    std::ranges::transform(tcp.pin, pin.begin(), [](std::byte value) { return std::to_integer<std::uint8_t>(value); });
    switch (tcp.verify)
    {
        case verification::ca:
            result.trust =
                crypto::detail::provider_access::retain_trust_store(SSL_CTX_get_cert_store(tcp.handle.get()));
            break;
        case verification::certificate_pin:
            result.certificate_pin = pin;
            break;
        case verification::spki_pin:
            result.spki_pin = pin;
            break;
        case verification::callback:
            result.verify_peer = [verify = tcp.verifier](const crypto::certificate_chain& certificates)
            {
                std::vector<std::string> chain;
                chain.reserve(certificates.size());
                for (const auto& certificate : certificates)
                {
                    chain.emplace_back(certificate.begin(), certificate.end());
                }
                return verify(chain);
            };
            break;
        case verification::insecure:
            result.insecure_skip_verify = true;
            break;
    }
    return result;
}

void tls_driver::require_client_certificate_for_testing(context& target)
{
    auto* handle = target.impl_->handle.get();
    SSL_CTX_set_verify(handle, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    if (SSL_CTX_set_purpose(handle, X509_PURPOSE_ANY) != 1)
    {
        tls_error("set test certificate purpose");
    }
}

void tls_driver::configure_client(context& target, const config& settings)
{
    auto* handle = target.impl_->handle.get();
    if (settings.version != protocol_version::automatic)
    {
        const int version = settings.version == protocol_version::tls12 ? TLS1_2_VERSION : TLS1_3_VERSION;
        if (SSL_CTX_set_min_proto_version(handle, version) != 1 || SSL_CTX_set_max_proto_version(handle, version) != 1)
        {
            tls_error("configure TLS version");
        }
    }
    if (const auto& identity = settings.identity)
    {
        auto* key = crypto::detail::provider_access::private_key(*identity);
        if (!key)
        {
            throw std::invalid_argument("this TLS adapter requires a client private key");
        }
        auto leaf = crypto::detail::parse_leaf(identity->chain());
        if (SSL_CTX_use_certificate(handle, leaf.get()) != 1 || SSL_CTX_use_PrivateKey(handle, key) != 1
            || SSL_CTX_check_private_key(handle) != 1)
        {
            tls_error("install TLS client identity");
        }
        for (auto entry = std::next(identity->chain().begin()); entry != identity->chain().end(); ++entry)
        {
            auto certificate = crypto::detail::parse_leaf({*entry});
            if (SSL_CTX_add1_chain_cert(handle, certificate.get()) != 1)
            {
                tls_error("install TLS client chain");
            }
        }
    }
}
#endif

void context::set_hybrid_key_exchange(bool enabled)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    impl_->configure_groups(enabled);
    impl_->hybrid = enabled;
}

void context::set_key_log_callback(std::function<void(std::string_view)> callback)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    if (SSL_CTX_set_app_data(impl_->handle.get(), impl_.get()) != 1)
    {
        tls_error("set TLS key log state");
    }
    impl_->key_log = std::move(callback);
    auto sink = +[](const SSL* ssl, const char* line) noexcept
    {
        const auto* config = static_cast<const implementation*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl)));
        if (config && config->key_log)
        {
            try
            {
                config->key_log(line);
            }
            catch (...) // NOLINT(bugprone-empty-catch): diagnostic sinks cannot unwind through libssl.
            {
            }
        }
    };
    SSL_CTX_set_keylog_callback(impl_->handle.get(), impl_->key_log ? sink : nullptr);
}

namespace
{
template <class Protocols>
std::vector<unsigned char> encode_alpn(const Protocols& protocols)
{
    std::vector<unsigned char> encoded;
    for (const auto& protocol : protocols)
    {
        if (protocol.empty() || protocol.size() > 255 || encoded.size() + protocol.size() + 1 > 65535)
        {
            throw std::invalid_argument("invalid TLS ALPN protocol list");
        }
        encoded.push_back(static_cast<unsigned char>(protocol.size()));
        encoded.insert(encoded.end(), protocol.begin(), protocol.end());
    }
    return encoded;
}
} // namespace

void context::set_alpn_protocols(const std::vector<std::string>& protocols)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    auto encoded = encode_alpn(protocols);
    ERR_clear_error();
    if (impl_->mode == role::client)
    {
        if (SSL_CTX_set_alpn_protos(impl_->handle.get(), encoded.data(), static_cast<unsigned>(encoded.size())) != 0)
        {
            tls_error("configure TLS client ALPN");
        }
    }
    else
    {
        SSL_CTX_set_alpn_select_cb(
            impl_->handle.get(),
            encoded.empty() ? nullptr
                            : +[](SSL*,
                                  const unsigned char** output,
                                  unsigned char* output_length,
                                  const unsigned char* input,
                                  unsigned input_length,
                                  void* argument) -> int
            {
                const auto& supported = static_cast<implementation*>(argument)->alpn;
                unsigned char* selected = nullptr;
                const int result = SSL_select_next_proto(
                    &selected,
                    output_length,
                    supported.data(),
                    static_cast<unsigned>(supported.size()),
                    input,
                    input_length
                );
                if (result != OPENSSL_NPN_NEGOTIATED)
                {
                    return SSL_TLSEXT_ERR_ALERT_FATAL;
                }
                *output = selected;
                return SSL_TLSEXT_ERR_OK;
            },
            impl_.get()
        );
    }
    impl_->alpn = std::move(encoded);
}

void context::add_server_name(std::string name, const context& configuration)
{
    if (!impl_ || !configuration.impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    if (impl_ == configuration.impl_)
    {
        throw std::invalid_argument("TLS SNI target cannot be itself");
    }
    name = name.starts_with("*.") ? "*." + dns_name(std::string_view(name).substr(2)) : dns_name(name);
    std::scoped_lock lock(impl_->mutex, configuration.impl_->mutex);
    impl_->check_mutable();
    if (impl_->mode != role::server || configuration.impl_->mode != role::server)
    {
        throw std::invalid_argument("TLS SNI requires server contexts");
    }
    if (!configuration.impl_->names.empty())
    {
        throw std::invalid_argument("TLS SNI target cannot contain another routing table");
    }
    if (impl_->names.contains(name))
    {
        throw std::invalid_argument("duplicate TLS SNI name");
    }
    impl_->enable_sni();
    impl_->names.emplace(std::move(name), configuration.impl_);
    configuration.impl_->frozen = true;
}

void context::set_server_name_policy(sni_policy missing, sni_policy unrecognized)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    if ((missing != sni_policy::use_default && missing != sni_policy::reject)
        || (unrecognized != sni_policy::use_default && unrecognized != sni_policy::reject))
    {
        throw std::invalid_argument("invalid TLS SNI policy");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    if (impl_->mode != role::server)
    {
        throw std::invalid_argument("TLS SNI requires a server context");
    }
    impl_->enable_sni();
    impl_->missing = missing;
    impl_->unrecognized = unrecognized;
}

void context::set_client_hello_callback(client_hello_callback callback)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    if (!callback)
    {
        throw std::invalid_argument("empty TLS ClientHello callback");
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->check_mutable();
    if (impl_->mode != role::server)
    {
        throw std::invalid_argument("TLS ClientHello inspection requires a server context");
    }
    impl_->disable_routing_resumption();
#ifdef OPENSSL_IS_AWSLC
    SSL_CTX_set_select_certificate_cb(
        impl_->handle.get(),
        [](const SSL_CLIENT_HELLO* hello)
        {
            int alert = SSL_AD_INTERNAL_ERROR;
            const auto decision = implementation::inspect_client_hello(hello->ssl, &alert, nullptr);
            if (decision == SSL_CLIENT_HELLO_RETRY)
            {
                return ssl_select_cert_retry;
            }
            return decision == SSL_CLIENT_HELLO_SUCCESS ? ssl_select_cert_success : ssl_select_cert_error;
        }
    );
#else
    SSL_CTX_set_client_hello_cb(impl_->handle.get(), implementation::inspect_client_hello, nullptr);
#endif
    impl_->on_client_hello = std::move(callback);
}

client_hello_action client_hello_action::select(const context& configuration)
{
    if (!configuration.impl_)
    {
        throw std::logic_error("moved-from TLS context");
    }
    if (configuration.impl_->mode != role::server)
    {
        throw std::invalid_argument("TLS ClientHello selection requires a server context");
    }
    configuration.impl_->freeze();
    client_hello_action result(kind::select);
    result.configuration_ = configuration.impl_;
    return result;
}

struct stream::implementation
{
    std::optional<tcp::stream> socket;
    std::unique_ptr<tls_transport> transport;
    transport_bio bio_state;
    std::shared_ptr<tls::context::implementation> configuration;
    std::shared_ptr<tls::context::implementation> hello_configuration;
    peer_identity identity;
    hello_state hello;
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};
    std::unique_ptr<record_io> records;
    bool active = false, reading = false, writing = false;
    bool handshaken = false;
    bool eof = false;

    implementation(tcp::stream stream, std::shared_ptr<tls::context::implementation> config, std::string_view pre_read)
        : socket(std::move(stream))
        , bio_state{&*socket, std::string(pre_read)}
        , configuration(std::move(config))
    {
        initialize();
    }

    implementation(
        std::unique_ptr<tls_transport> stream,
        std::shared_ptr<tls::context::implementation> config,
        std::string_view pre_read
    )
        : transport(std::move(stream))
        , bio_state{nullptr, std::string(pre_read), 0, std::make_unique<ciphertext_buffers>()}
        , configuration(std::move(config))
    {
        initialize();
    }

    void initialize()
    {
        if (!configuration)
        {
            throw std::logic_error("moved-from TLS context");
        }
        configuration->freeze();
        ERR_clear_error();
        ssl.reset(SSL_new(configuration->handle.get()));
        if (!ssl)
        {
            tls_error("create TLS session");
        }
        // The client can start writing as soon as it sends its Finished. If
        // the server is still writing TLS 1.3 tickets, a bounded transport
        // can fill in both directions while neither side is reading.
#ifdef OPENSSL_IS_AWSLC
        if (transport && configuration->mode == role::server)
        {
            SSL_set_options(ssl.get(), SSL_OP_NO_TICKET);
        }
#else
        if (transport && configuration->mode == role::server && SSL_set_num_tickets(ssl.get(), 0) != 1)
        {
            tls_error("disable TLS session tickets for asynchronous transport");
        }
#endif
        if (configuration->uses_custom_verification() && SSL_set_app_data(ssl.get(), &identity) != 1)
        {
            tls_error("set TLS peer identity state");
        }
        auto* bio = BIO_new(transport_method());
        if (!bio)
        {
            tls_error("create TLS transport BIO");
        }
        BIO_set_data(bio, &bio_state);
        SSL_set_bio(ssl.get(), bio, bio);
        if (configuration->mode == role::client)
        {
            SSL_set_connect_state(ssl.get());
        }
        else
        {
            SSL_set_accept_state(ssl.get());
            if (configuration->on_client_hello)
            {
                enable_client_hello();
            }
        }
    }

    void enable_client_hello()
    {
        if (SSL_set_app_data(ssl.get(), this) != 1)
        {
            tls_error("set TLS ClientHello state");
        }
        SSL_set_msg_callback_arg(ssl.get(), &hello);
        SSL_set_msg_callback(
            ssl.get(),
            [](int outgoing, int, int type, const void* data, std::size_t size, SSL*, void* argument) noexcept
            {
                const auto* bytes = static_cast<const char*>(data);
                if (outgoing || type != SSL3_RT_HANDSHAKE || !size || bytes[0] != SSL3_MT_CLIENT_HELLO)
                {
                    return;
                }
                auto& state = *static_cast<hello_state*>(argument);
                try
                {
                    state.message.assign(bytes, size);
                }
                catch (...) // NOLINT(bugprone-empty-catch): the handshake fails later without the message
                {
                    // An absent message fails the handshake in inspect_client_hello.
                }
            }
        );
    }

    int inspect_client_hello(int* alert) noexcept
    {
        if (hello.observed)
        {
            return SSL_CLIENT_HELLO_SUCCESS;
        }
        hello.observed = true;
        SSL_set_msg_callback(ssl.get(), nullptr);
        const auto message = std::move(hello.message);
        *alert = SSL_AD_INTERNAL_ERROR;
        if (message.empty())
        {
            return SSL_CLIENT_HELLO_ERROR;
        }
        client_hello parsed{};
        try
        {
            parsed = parse_client_hello(message);
        }
        catch (const std::invalid_argument&)
        {
            *alert = SSL_AD_DECODE_ERROR;
            return SSL_CLIENT_HELLO_ERROR;
        }
        catch (...)
        {
            return SSL_CLIENT_HELLO_ERROR;
        }
        try
        {
            auto decision = configuration->on_client_hello(parsed);
            // Application OpenSSL calls must not affect SSL_get_error() for
            // this handshake step.
            ERR_clear_error();
            switch (decision.kind_)
            {
                case client_hello_action::kind::proceed:
                    break;
                case client_hello_action::kind::select:
                    if (!decision.configuration_ || !SSL_set_SSL_CTX(ssl.get(), decision.configuration_->handle.get()))
                    {
                        return SSL_CLIENT_HELLO_ERROR;
                    }
                    hello_configuration = std::move(decision.configuration_);
                    hello.override_sni = true;
                    break;
                case client_hello_action::kind::reject:
                    *alert = SSL_AD_HANDSHAKE_FAILURE;
                    return SSL_CLIENT_HELLO_ERROR;
                case client_hello_action::kind::handoff:
                    hello.handoff = true;
                    return SSL_CLIENT_HELLO_RETRY;
            }
            bio_state.stop_capturing_hello();
            return SSL_CLIENT_HELLO_SUCCESS;
        }
        catch (...)
        {
            return SSL_CLIENT_HELLO_ERROR;
        }
    }

    io_context& context() const noexcept
    {
        return socket ? socket->context() : transport->context();
    }

    bool is_open() const noexcept
    {
        return socket ? socket->is_open() : transport->is_open();
    }

    void close() noexcept
    {
        if (socket)
        {
            socket->close();
        }
        else
        {
            transport->close();
        }
    }

    void check(bool require_handshake = false) const
    {
        if (context().stopped())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (!is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::bad_file_descriptor));
        }
        if (io_context::current() != &context())
        {
            throw std::logic_error("TLS operation must execute on its owning io_context");
        }
        if (require_handshake && !handshaken)
        {
            throw std::logic_error("TLS handshake has not completed");
        }
    }

    void prepare_handshake(std::string peer_name, const std::optional<std::string>& server_name)
    {
        if (handshaken)
        {
            throw std::logic_error("TLS handshake already completed");
        }
        if (configuration->mode == role::server)
        {
            if (!peer_name.empty() || server_name)
            {
                throw std::invalid_argument("TLS server handshake does not take a peer or SNI name");
            }
            return;
        }
        if (peer_name.find('\0') != std::string::npos)
        {
            throw std::invalid_argument("TLS peer name contains NUL");
        }
        if (peer_name.empty() && configuration->verify == verification::ca)
        {
            throw std::invalid_argument(
                "TLS client requires a nonempty peer DNS name or IP address for CA verification"
            );
        }
        unsigned char address[16];
        const bool ip = ::inet_pton(AF_INET, peer_name.c_str(), address) == 1
                        || ::inet_pton(AF_INET6, peer_name.c_str(), address) == 1;
        ERR_clear_error();
        if (configuration->verify == verification::ca)
        {
            auto* parameters = SSL_get0_param(ssl.get());
            X509_VERIFY_PARAM_set_hostflags(parameters, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            if (ip)
            {
                if (X509_VERIFY_PARAM_set1_ip_asc(parameters, peer_name.c_str()) != 1)
                {
                    tls_error("set TLS peer IP verification");
                }
            }
            else if (X509_VERIFY_PARAM_set1_host(parameters, peer_name.data(), peer_name.size()) != 1)
            {
                tls_error("set TLS peer name verification");
            }
        }
        if (server_name && !server_name->empty())
        {
            dns_name(*server_name);
        }
        const char* sni = server_name ? server_name->c_str() : (ip ? "" : peer_name.c_str());
        if (*sni && SSL_set_tlsext_host_name(ssl.get(), sni) != 1)
        {
            tls_error("set TLS SNI");
        }
        if (configuration->uses_custom_verification())
        {
            identity = {std::move(peer_name), ip};
        }
    }

    struct operation
    {
        implementation& state;

        explicit operation(implementation& value)
            : state(value)
        {
            if (state.active || state.reading || state.writing)
            {
                throw std::logic_error("TLS stream allows only one active operation");
            }
            state.active = true;
        }

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;

        ~operation()
        {
            state.active = false;
        }
    };

    bool has_output() const noexcept
    {
        return (transport || bio_state.writer) && bio_state.buffers->output.size() != 0;
    }

    task<void> flush_output()
    {
        auto& output = bio_state.buffers->output;
        const std::string_view bytes(output.bytes.data() + output.begin, output.size());
        if (auto* writer = bio_state.writer)
        {
            // Keep wire order if reading the peer's records generates control traffic.
            co_await writer->drain();
            writer->pending.emplace(writer->group.spawn(
                [this, owned = std::string(bytes)]() -> task<void>
                {
                    try
                    {
                        if (!is_open() || context().stopped())
                        {
                            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
                        }
                        if (socket)
                        {
                            co_await socket->write_all(as_bytes(owned));
                        }
                        else
                        {
                            co_await transport->write_all(as_bytes(owned));
                        }
                    }
                    catch (...)
                    {
                        close();
                        throw;
                    }
                }
            ));
        }
        else
        {
            co_await transport->write_all(as_bytes(bytes));
        }
        output.consume(bytes.size());
    }

    task<void> fail(const char* message)
    {
        if (!has_output())
        {
            tls_error(message, ssl.get());
        }
        std::exception_ptr error;
        // Preserve this SSL call's error queue before the transport can suspend.
        try
        {
            tls_error(message, ssl.get());
        }
        catch (...)
        {
            error = std::current_exception();
        }
        try
        {
            co_await flush_output();
        }
        catch (...) // NOLINT(bugprone-empty-catch): best-effort alert; the original error is rethrown
        {
            // Send the alert if the transport is still usable; the original error wins.
        }
        std::rethrow_exception(error);
    }

    task<void> read_ciphertext()
    {
        if (!is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (bio_state.input_eof)
        {
            tls_error("TLS transport reached unclean EOF", ssl.get());
        }
        auto& input = bio_state.buffers->input;
        input.compact();
        auto available = std::span(input.bytes).subspan(input.end);
        if (available.empty())
        {
            throw std::logic_error("TLS transport input buffer is full");
        }
        auto read = socket ? socket->read_some(as_writable_bytes(available))
                           : transport->read_some(as_writable_bytes(available));
        const auto count = co_await std::move(read);
        if (count > available.size())
        {
            throw std::logic_error("TLS transport read exceeded its buffer");
        }
        if (auto& reads = bio_state.hello_reads; reads && count)
        {
            // Bound read-ahead storage even if the peer keeps sending records
            // that do not complete the ClientHello.
            constexpr std::size_t capture_limit = std::size_t{1024} * 1024;
            if (count > capture_limit - reads->size())
            {
                tls_error("TLS ClientHello exceeded the handoff capture limit");
            }
            reads->append(available.data(), count);
        }
        input.end += count;
        bio_state.input_eof = count == 0;
    }

    implementation& wire_layer() noexcept
    {
        auto* layer = this;
        while (layer->transport)
        {
            auto* nested = layer->transport->nested_stream();
            if (!nested)
            {
                break;
            }
            layer = nested->impl_.get();
        }
        return *layer;
    }

    task<void> exchange_close_notify(implementation& wire)
    {
        if (!wire.bio_state.buffers)
        {
            wire.bio_state.buffers = std::make_unique<ciphertext_buffers>();
        }
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                shutdown_writer writer(wire.bio_state, group);
                try
                {
                    // Encrypt through the nested sessions first. Only the final wire
                    // write stays pending while those same sessions decode peer data.
                    co_await flush_output();
                    for (;;)
                    {
                        if (!is_open() || context().stopped())
                        {
                            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
                        }
                        ERR_clear_error();
                        const int result = SSL_shutdown(ssl.get());
                        if (result == 1)
                        {
                            break;
                        }
                        if (result < 0 && SSL_get_error(ssl.get(), result) != SSL_ERROR_WANT_READ)
                        {
                            tls_error("TLS shutdown failed", ssl.get());
                        }
                        co_await read_ciphertext();
                    }
                    co_await writer.drain();
                }
                catch (...)
                {
                    close();
                    throw;
                }
            }
        );
    }

    task<void> wait(int error)
    {
        if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
        {
            co_await fail("TLS operation failed (possibly unclean EOF)");
        }
        else if (socket && (error != SSL_ERROR_WANT_READ || !bio_state.hello_reads))
        {
            // The socket is set at construction and never reset, so it outlives the flush.
            auto& tcp_socket = *socket;
            if (has_output())
            {
                co_await flush_output();
            }
            if (error == SSL_ERROR_WANT_READ)
            {
                co_await context().wait_readable(tcp_socket.native_handle());
            }
            else if (!bio_state.writer)
            {
                co_await context().wait_writable(tcp_socket.native_handle());
            }
        }
        else
        {
            if (has_output())
            {
                co_await flush_output();
            }
            if (error == SSL_ERROR_WANT_READ)
            {
                co_await read_ciphertext();
            }
        }
    }
};

// One session per TLS layer. OpenSSL only touches the bounded BIO buffers on the reactor.
// At most one ciphertext read and one ciphertext write can be suspended on the transport.
struct stream::record_io
{
    enum class action
    {
        read,
        write,
        finish
    };

    stream::implementation& tls;
    reactor_signal changed;
    std::optional<action> retry;
    bool receiving = false, sending = false;
    std::string outgoing;

    explicit record_io(implementation& owner)
        : tls(owner)
        , changed(owner.context())
    {
        tls.check(true);
        if (!tls.bio_state.buffers)
        {
            tls.bio_state.buffers = std::make_unique<ciphertext_buffers>();
        }
    }

    void notify_closed() noexcept
    {
        changed.notify();
    }

    // A waiter always retries its SSL operation after the in-flight read completes. It must not
    // start another read first: the first read may already have supplied the record it needs.
    task<void> fill()
    {
        if (receiving)
        {
            while (receiving)
            {
                tls.check(true);
                co_await changed.wait();
            }
            co_return;
        }
        auto& bio = tls.bio_state;
        auto& input = bio.buffers->input;
        if (input.size() || bio.prefix_offset < bio.prefix.size())
        {
            co_return;
        }
        if (bio.input_eof)
        {
            tls_error("TLS transport reached unclean EOF", tls.ssl.get());
        }
        receiving = true;
        auto bytes = as_writable_bytes(std::span(input.bytes));
        auto read = tls.socket ? tls.socket->read_some(bytes) : tls.transport->read_some(bytes);
        std::size_t count;
        try
        {
            count = co_await std::move(read);
        }
        catch (...)
        {
            receiving = false;
            changed.notify();
            throw;
        }
        if (count > bytes.size())
        {
            throw std::logic_error("TLS transport read exceeded its buffer");
        }
        input.begin = 0;
        input.end = count;
        bio.input_eof = !count;
        receiving = false;
        changed.notify();
    }

    task<void> flush()
    {
        while (sending)
        {
            tls.check(true);
            co_await changed.wait();
        }
        auto& output = tls.bio_state.buffers->output;
        sending = true;
        while (output.size())
        {
            // Release the BIO storage before suspending: a concurrent SSL_read may generate control traffic.
            try
            {
                outgoing.assign(output.bytes.data() + output.begin, output.size());
                output.consume(outgoing.size());
                const auto bytes = as_bytes(outgoing);
                if (tls.socket)
                {
                    co_await tls.socket->write_all(bytes);
                }
                else
                {
                    co_await tls.transport->write_all(bytes);
                }
            }
            catch (...)
            {
                tls.close();
                sending = false;
                changed.notify();
                throw;
            }
        }
        sending = false;
        changed.notify();
    }

    task<std::size_t> transfer(
        action op,
        std::span<std::byte> input,
        std::span<const std::byte> output,
        bool* waiting_for_input = nullptr
    )
    {
        auto* ssl = tls.ssl.get();
        for (;;)
        {
            while (retry && *retry != op)
            {
                tls.check(true);
                co_await changed.wait();
            }
            tls.check(true);
            if (op == action::read && (tls.eof || input.empty()))
            {
                co_return 0;
            }
            std::size_t count = 0;
            ERR_clear_error();
            int result = 0;
            switch (op)
            {
                case action::read:
                    result = SSL_read_ex(ssl, input.data(), input.size(), &count);
                    break;
                case action::write:
                    result = SSL_write_ex(ssl, output.data(), output.size(), &count);
                    break;
                case action::finish:
                    result = SSL_shutdown(ssl);
                    break;
            }
            // SSL_shutdown returning zero means our close_notify was sent. Waiting for the peer
            // belongs to the read pump and would discard application data still in flight.
            const bool success = result > 0 || (op == action::finish && result == 0);
            const int error = success ? SSL_ERROR_NONE : SSL_get_error(ssl, result);
            const bool eof = op == action::read && error == SSL_ERROR_ZERO_RETURN;
            const bool sent_alert =
                op == action::finish && error == SSL_ERROR_WANT_READ && (SSL_get_shutdown(ssl) & SSL_SENT_SHUTDOWN);
            const bool done = success || eof || sent_alert;
            if (!done && error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
            {
                std::exception_ptr failure;
                try
                {
                    tls_error("TLS record operation failed", ssl);
                }
                catch (...)
                {
                    failure = std::current_exception();
                }
                if (tls.bio_state.buffers->output.size())
                {
                    try
                    {
                        co_await flush();
                    }
                    catch (...) // NOLINT(bugprone-empty-catch): preserve the SSL failure after a best-effort alert.
                    {
                    }
                }
                std::rethrow_exception(failure);
            }
            // A read parked on WANT_READ permits writes. Preserve the exact operation and buffer across
            // every write retry, including a read that needs to finish sending a TLS control record.
            if (!done && (op != action::read || error == SSL_ERROR_WANT_WRITE))
            {
                retry = op;
            }
            else if (retry)
            {
                retry.reset();
                changed.notify();
            }
            tls.eof |= eof;
            if (tls.bio_state.buffers->output.size()
                && !(op == action::read && sending && error != SSL_ERROR_WANT_WRITE))
            {
                co_await flush();
            }
            if (done)
            {
                co_return count;
            }
            if (error == SSL_ERROR_WANT_READ)
            {
                if (waiting_for_input)
                {
                    *waiting_for_input = !retry;
                }
                co_await fill();
                if (waiting_for_input)
                {
                    *waiting_for_input = false;
                }
            }
        }
    }

    static bool duplex(const implementation& layer) noexcept
    {
        if (layer.bio_state.writer)
        {
            return false;
        }
        if (layer.socket)
        {
            return true;
        }
        if (auto* inner = layer.transport->nested_stream())
        {
            return duplex(*inner->impl_);
        }
        return layer.transport->supports_concurrent_io();
    }

    struct operation
    {
        implementation& tls;
        bool& direction;

        operation(implementation& owner, bool read)
            : tls(owner)
            , direction(read ? owner.reading : owner.writing)
        {
            if (tls.active || direction)
            {
                throw std::logic_error("TLS operation is already pending in this direction");
            }
            if (!tls.records)
            {
                tls.records = std::make_unique<record_io>(tls);
            }
            tls.bio_state.relay_buffered = true;
            direction = true;
        }

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;

        ~operation()
        {
            direction = false;
            if (!tls.reading && !tls.writing)
            {
                tls.bio_state.relay_buffered = false;
            }
        }
    };

    task<void> write_all(std::span<const std::byte> bytes)
    {
        while (!bytes.empty())
        {
            const auto record = bytes.first(std::min<std::size_t>(bytes.size(), 16384));
            const auto count = co_await transfer(action::write, {}, record);
            bytes = bytes.subspan(count);
        }
    }
};

stream::relay_view::relay_view(stream& owner)
{
    if (!owner.impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& tls = *owner.impl_;
    if (tls.active || tls.reading || tls.writing)
    {
        throw std::logic_error("TLS operation is already pending");
    }
    if (!record_io::duplex(tls))
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    state_ = std::make_unique<record_io>(tls);
    tls.bio_state.relay_buffered = true;
    tls.active = true;
}

stream::relay_view::~relay_view()
{
    state_->tls.bio_state.relay_buffered = false;
    state_->tls.active = false;
}

task<std::size_t> stream::relay_view::read_some(std::span<std::byte> bytes)
{
    return state_->transfer(record_io::action::read, bytes, {});
}

task<void> stream::relay_view::write_all(std::span<const std::byte> bytes)
{
    return state_->write_all(bytes);
}

task<void> stream::relay_view::shutdown_write()
{
    (void)co_await state_->transfer(record_io::action::finish, {}, {});
}

io_context& stream::relay_view::context() const noexcept
{
    return state_->tls.context();
}

void stream::relay_view::close() noexcept
{
    state_->tls.close();
    state_->notify_closed();
}

bool context::implementation::client_hello_overrides_sni(SSL* ssl) noexcept
{
    const auto* state = static_cast<const stream::implementation*>(SSL_get_app_data(ssl));
    return state && state->hello.override_sni;
}

int context::implementation::inspect_client_hello(SSL* ssl, int* alert, void*) noexcept
{
    auto* state = static_cast<stream::implementation*>(SSL_get_app_data(ssl));
    if (state)
    {
        return state->inspect_client_hello(alert);
    }
    *alert = SSL_AD_INTERNAL_ERROR;
    return SSL_CLIENT_HELLO_ERROR;
}

stream::stream(io_context& io, const tls::context& config)
    : stream(tcp::stream(io), config)
{
}

stream::stream(tcp::stream transport, const tls::context& config)
    : stream(std::move(transport), config, {})
{
}

stream::stream(tcp::stream transport, const tls::context& config, std::string_view pre_read)
    : impl_(std::make_unique<implementation>(std::move(transport), config.impl_, pre_read))
    , context_(&impl_->context())
{
}

stream::stream(std::unique_ptr<tls_transport> transport, const tls::context& config, std::string_view pre_read)
    : impl_(std::make_unique<implementation>(std::move(transport), config.impl_, pre_read))
    , context_(&impl_->context())
{
}

stream::~stream() = default;
stream::stream(stream&&) noexcept = default;
stream& stream::operator=(stream&&) noexcept = default;

io_context& stream::context() const noexcept
{
    return *context_;
}

bool stream::is_open() const noexcept
{
    return impl_ && impl_->is_open();
}

bool stream::supports_concurrent_io() const noexcept
{
    return impl_ && record_io::duplex(*impl_);
}

void stream::close() noexcept
{
    if (impl_)
    {
        impl_->close();
        if (impl_->records)
        {
            impl_->records->notify_closed();
        }
    }
}

void stream::set_no_delay(bool enabled)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    if (!impl_->socket)
    {
        throw std::logic_error("TCP_NODELAY requires a TCP-backed TLS stream");
    }
    impl_->socket->set_no_delay(enabled);
}

std::string stream::selected_protocol() const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    const unsigned char* protocol = nullptr;
    unsigned length = 0;
    SSL_get0_alpn_selected(impl_->ssl.get(), &protocol, &length);
    return length ? std::string(reinterpret_cast<const char*>(protocol), length) : std::string{};
}

std::string stream::server_name() const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    const auto* name = SSL_get_servername(impl_->ssl.get(), TLSEXT_NAMETYPE_host_name);
    return name ? std::string(name) : std::string{};
}

tcp::endpoint stream::remote_endpoint() const
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS remote endpoint requires a TCP transport");
    }
    return impl_->socket->remote_endpoint();
}

tcp::endpoint stream::local_endpoint() const
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS local endpoint requires a TCP transport");
    }
    return impl_->socket->local_endpoint();
}

std::shared_ptr<const proxy_protocol::header> stream::proxy_header() const noexcept
{
    return impl_ && impl_->socket ? impl_->socket->proxy_header() : nullptr;
}

void stream::require_tcp_handoff() const
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS handoff requires the original transport type");
    }
}

bool stream::handoff_requested() const noexcept
{
    return impl_->hello.handoff;
}

tls_transport* stream::generic_transport() const noexcept
{
    return impl_ ? impl_->transport.get() : nullptr;
}

client_hello_handoff<tcp::stream> stream::release_tcp()
{
    auto state = std::move(impl_);
    // handshake_impl captures the ClientHello whenever a handoff can be requested.
    auto& reads = state->bio_state.hello_reads;
    auto& tcp_socket = state->socket;
    if (!reads || !tcp_socket)
    {
        throw std::logic_error("TLS handoff requires a captured ClientHello on a TCP stream");
    }
    state->bio_state.prefix += *reads;
    return {std::move(*tcp_socket), std::move(state->bio_state.prefix)};
}

client_hello_handoff<std::unique_ptr<tls_transport>> stream::release_generic()
{
    auto state = std::move(impl_);
    // handshake_impl captures the ClientHello whenever a handoff can be requested.
    auto& reads = state->bio_state.hello_reads;
    if (!reads)
    {
        throw std::logic_error("TLS handoff requires a captured ClientHello");
    }
    state->bio_state.prefix += *reads;
    return {std::move(state->transport), std::move(state->bio_state.prefix)};
}

task<bool> stream::perform_handshake()
{
    auto& p = *impl_;
    for (;;)
    {
        p.check();
        ERR_clear_error();
        const int result = SSL_do_handshake(p.ssl.get());
        if (result == 1)
        {
            if (SSL_version(p.ssl.get()) == TLS1_2_VERSION && SSL_get_extms_support(p.ssl.get()) != 1)
            {
                tls_error("TLS 1.2 extended master secret required");
            }
            if (p.configuration->mode == role::client && p.configuration->verify != verification::insecure
                && SSL_get_verify_result(p.ssl.get()) != X509_V_OK)
            {
                tls_error("TLS peer verification failed", p.ssl.get());
            }
            if (p.has_output())
            {
                co_await p.flush_output();
            }
            if (p.socket && p.bio_state.buffers && !p.bio_state.buffers->input.size())
            {
                p.bio_state.buffers.reset();
            }
            p.handshaken = true;
            co_return true;
        }
        const int error = SSL_get_error(p.ssl.get(), result);
#ifdef OPENSSL_IS_AWSLC
        constexpr int paused_hello = SSL_ERROR_PENDING_CERTIFICATE;
#else
        constexpr int paused_hello = SSL_ERROR_WANT_CLIENT_HELLO_CB;
#endif
        if (error == paused_hello && p.hello.handoff)
        {
            co_return false;
        }
        co_await p.wait(error);
    }
}

task<void> stream::connect(tcp::endpoint endpoint, std::string peer_name)
{
    return connect_impl(std::move(endpoint), std::move(peer_name), std::nullopt);
}

task<void> stream::connect(tcp::endpoint endpoint, std::string peer_name, std::string server_name)
{
    return connect_impl(std::move(endpoint), std::move(peer_name), std::move(server_name));
}

task<void> stream::connect_impl(
    tcp::endpoint endpoint,
    std::string peer_name,
    std::optional<std::string> server_name,
    tcp::connect_options transport
)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    if (!impl_->socket)
    {
        throw std::logic_error("TLS connect requires a TCP-backed stream");
    }
    auto& tcp_socket = *impl_->socket;
    implementation::operation operation(*impl_);
    try
    {
        impl_->check();
        if (impl_->configuration->mode != role::client)
        {
            throw std::logic_error("TLS connect requires a client context");
        }
        impl_->prepare_handshake(std::move(peer_name), server_name);
        co_await tcp_socket.connect(std::move(endpoint), std::move(transport));
        co_await perform_handshake();
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options)
{
    auto handshake = [&]() -> task<stream>
    {
        std::optional<context> system_trust;
        const auto& config = options.tls ? *options.tls : system_trust.emplace();
        stream connection(this_context(), config);
        co_await connection
            .connect_impl(std::move(peer), std::move(expected_name), std::nullopt, std::move(options.transport));
        co_return std::move(connection);
    };
    co_return co_await net::client_operation(options, handshake());
}

task<std::string> async_exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::string request,
    std::size_t reply_size,
    client_options options
)
{
    auto connection = connect(
        std::move(peer),
        std::move(expected_name),
        {.tls = options.tls, .transport = std::move(options.transport)}
    );
    auto work = net::exchange_bytes(
        std::move(connection),
        std::move(request),
        reply_size,
        options.max_reply_size.value_or(std::size_t{1024} * 1024)
    );
    co_return co_await net::client_operation(options, std::move(work));
}

std::string exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::string request,
    std::size_t reply_size,
    client_options options
)
{
    auto budget = net::take_blocking_budget(options);
    return blocking_call(
        [&]
        {
            return async_exchange(
                std::move(peer),
                std::move(expected_name),
                std::move(request),
                reply_size,
                std::move(options)
            );
        },
        std::move(budget)
    );
}

task<void> stream::handshake(std::string peer_name)
{
    return handshake_impl(std::move(peer_name), std::nullopt, false);
}

task<void> stream::handshake(std::string peer_name, std::string server_name)
{
    return handshake_impl(std::move(peer_name), std::move(server_name), false);
}

task<void> stream::handshake_impl(std::string peer_name, std::optional<std::string> server_name, bool allow_handoff)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& p = *impl_;
    if (allow_handoff && p.configuration->mode != role::server)
    {
        throw std::logic_error("TLS handoff requires a server context");
    }
    implementation::operation operation(p);
    try
    {
        p.check();
        if (p.socket && p.configuration->mode == role::server && net::proxy_policy::pending(*p.socket))
        {
            co_await p.socket->prepare_proxy_header();
        }
        p.prepare_handshake(std::move(peer_name), server_name);
        if (allow_handoff && p.configuration->on_client_hello)
        {
            if (!p.bio_state.buffers)
            {
                p.bio_state.buffers = std::make_unique<ciphertext_buffers>();
            }
            p.bio_state.hello_reads.emplace();
        }
        if (co_await perform_handshake())
        {
            co_return;
        }
        if (!allow_handoff)
        {
            tls_error("TLS ClientHello requested handoff; use handshake_with_handoff");
        }
        p.check();
    }
    catch (...)
    {
        p.bio_state.stop_capturing_hello();
        close();
        throw;
    }
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& p = *impl_;
    if (record_io::duplex(p))
    {
        const record_io::operation operation(p, true);
        bool waiting_for_input = false;
        try
        {
            co_return co_await p.records->transfer(record_io::action::read, buffer, {}, &waiting_for_input);
        }
        catch (const std::system_error& error)
        {
            // A cancelled read parked on WANT_READ leaves the record layer usable for writes.
            if (!waiting_for_input || p.context().stopped() || error.code() != std::errc::operation_canceled)
            {
                close();
            }
            throw;
        }
        catch (...)
        {
            close();
            throw;
        }
    }
    implementation::operation operation(p);
    try
    {
        for (;;)
        {
            p.check(true);
            if (buffer.empty() || p.eof)
            {
                co_return 0;
            }
            std::size_t count = 0;
            ERR_clear_error();
            const int result = SSL_read_ex(p.ssl.get(), buffer.data(), buffer.size(), &count);
            const int error = result == 1 ? SSL_ERROR_NONE : SSL_get_error(p.ssl.get(), result);
            if (result == 1 || error == SSL_ERROR_ZERO_RETURN)
            {
                if (p.has_output())
                {
                    co_await p.flush_output();
                }
                if (error == SSL_ERROR_ZERO_RETURN)
                {
                    p.eof = true;
                    co_return 0;
                }
                co_return count;
            }
            co_await p.wait(error);
        }
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& p = *impl_;
    if (record_io::duplex(p))
    {
        const record_io::operation operation(p, false);
        try
        {
            p.check(true);
            co_await p.records->write_all(bytes);
            co_return;
        }
        catch (...)
        {
            close();
            throw;
        }
    }
    implementation::operation operation(p);
    try
    {
        for (;;)
        {
            p.check(true);
            if (bytes.empty())
            {
                co_return;
            }
            std::size_t count = 0;
            ERR_clear_error();
            const int result = SSL_write_ex(p.ssl.get(), bytes.data(), bytes.size(), &count);
            if (result == 1)
            {
                if (p.has_output())
                {
                    co_await p.flush_output();
                }
                bytes = bytes.subspan(count);
                continue;
            }
            const int error = SSL_get_error(p.ssl.get(), result);
            co_await p.wait(error);
        }
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::shutdown_write()
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& p = *impl_;
    if (record_io::duplex(p))
    {
        const record_io::operation operation(p, false);
        try
        {
            (void)co_await p.records->transfer(record_io::action::finish, {}, {});
            co_return;
        }
        catch (...)
        {
            close();
            throw;
        }
    }
    implementation::operation operation(p);
    try
    {
        p.check(true);
        // One SSL_shutdown call queues close_notify without waiting for the peer's; SSL_read keeps working until
        // the peer's close_notify arrives (TLS allows this half-close).
        ERR_clear_error();
        const int result = SSL_shutdown(p.ssl.get());
        if (result < 0)
        {
            const int error = SSL_get_error(p.ssl.get(), result);
            if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
            {
                tls_error("TLS shutdown failed", p.ssl.get());
            }
        }
        if (p.has_output())
        {
            co_await p.flush_output();
        }
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::shutdown(std::chrono::milliseconds timeout)
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& p = *impl_;
    implementation::operation operation(p);
    bool timed_out = false;
    io_context::timer_handle deadline;
    try
    {
        p.check(true);
        // An asynchronous write can suspend, so a zero bound closes it immediately.
        if (p.transport && timeout <= std::chrono::milliseconds::zero())
        {
            close();
            co_return;
        }
        if (timeout > std::chrono::milliseconds::zero())
        {
            deadline = p.context().call_after(
                timeout,
                [&]
                {
                    timed_out = true;
                    p.close();
                }
            );
        }
        for (;;)
        {
            // Readiness may already have queued this continuation before the
            // deadline closed the fd; in that case the waiter has no cancel code.
            if (timed_out && !p.context().stopped())
            {
                break;
            }
            p.check(true);
            ERR_clear_error();
            p.bio_state.socket_failure = 0;
            int result = SSL_shutdown(p.ssl.get());
            const int error = result < 0 ? SSL_get_error(p.ssl.get(), result) : SSL_ERROR_WANT_READ;
            if (result != 1 && error == SSL_ERROR_WANT_READ && p.has_output())
            {
                auto& wire = p.wire_layer();
                if (wire.socket || wire.transport->supports_concurrent_io())
                {
                    co_await p.exchange_close_notify(wire);
                    result = 1;
                }
            }
            if (result == 1)
            {
                if (p.has_output())
                {
                    co_await p.flush_output();
                }
                if (p.transport)
                {
                    if (timed_out && !p.context().stopped())
                    {
                        break;
                    }
                    p.check(true);
                    co_await p.transport->shutdown(timeout);
                    co_return;
                }
                break;
            }
            if (result == 0 && p.transport)
            {
                // SSL may have already buffered the peer's close_notify. Let it
                // check before reading more from the underlying transport.
                if (p.has_output())
                {
                    co_await p.flush_output();
                }
                continue;
            }
            if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
            {
                if (error == SSL_ERROR_SYSCALL && p.bio_state.socket_failure)
                {
                    throw std::system_error(net::socket_error_code(p.bio_state.socket_failure), "TLS shutdown");
                }
                co_await p.fail("TLS shutdown failed");
            }
            if (timeout <= std::chrono::milliseconds::zero())
            {
                break;
            }
            co_await p.wait(error);
        }
    }
    catch (const std::system_error& error)
    {
        close();
        if (timed_out && error.code() == std::errc::operation_canceled && !p.context().stopped())
        {
            co_return;
        }
        throw;
    }
    catch (...)
    {
        close();
        throw;
    }
    close();
}
} // namespace pace::tls

namespace pace::tls
{
void tls_driver::set_client_alpn(tls::stream& stream, std::initializer_list<std::string_view> protocols)
{
    if (!stream.impl_ || stream.impl_->active || stream.impl_->handshaken
        || stream.impl_->configuration->mode != role::client)
    {
        throw std::logic_error("ALPN requires a TLS client before its handshake");
    }
    const auto encoded = encode_alpn(protocols);
    ERR_clear_error();
    if (SSL_set_alpn_protos(stream.impl_->ssl.get(), encoded.data(), static_cast<unsigned>(encoded.size())) != 0)
    {
        tls_error("configure TLS client ALPN");
    }
}

tls_driver::tls_driver(tls::stream& stream)
    : stream_(stream)
{
    if (!stream_.impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    auto& p = *stream_.impl_;
    if (p.active || p.reading || p.writing)
    {
        throw std::logic_error("another TLS operation is pending");
    }
    if (!p.socket)
    {
        throw std::logic_error("multiplexed TLS driver requires a TCP socket");
    }
    socket_ = &*p.socket;
    p.check(true);
    if (!p.bio_state.buffers)
    {
        p.bio_state.buffers = std::make_unique<tls::ciphertext_buffers>();
    }
    p.bio_state.multiplexing = true;
    p.active = true;
}

tls_driver::~tls_driver()
{
    auto& p = *stream_.impl_;
    // Normal protocol completion includes draining ciphertext. An exceptional
    // exit must not silently drop queued records then attempt a TLS shutdown.
    if (!drained())
    {
        socket_->close();
    }
    p.bio_state.multiplexing = false;
    p.active = false;
}

const tcp::stream* tls_driver::tcp_transport(const tls::stream& stream) noexcept
{
    return stream.impl_ && stream.impl_->socket ? &*stream.impl_->socket : nullptr;
}

native_socket_type tls_driver::native_handle() const noexcept
{
    return socket_->native_handle();
}

bool tls_driver::drained() const noexcept
{
    return !stream_.impl_->bio_state.buffers->output.size() && !write_retry_ && !read_wants_write_;
}

bool tls_driver::write_allowed() const noexcept
{
    return !read_wants_write_ && !stream_.impl_->bio_state.buffers->output.size();
}

bool tls_driver::write_wait() const noexcept
{
    return stream_.impl_->bio_state.buffers->output.size() || read_wants_write_ || (write_retry_ && write_wants_write_);
}

bool tls_driver::either_wait() const noexcept
{
    const auto& bio = stream_.impl_->bio_state;
    const bool ssl_can_read = !write_retry_ && !read_wants_write_;
    return write_wait() && !bio.input_eof && (ssl_can_read || bio.buffers->input.available());
}

bool tls_driver::progress()
{
    auto& p = *stream_.impl_;
    p.check(true);
    auto& bio = p.bio_state;
    auto& output = bio.buffers->output;
    bool changed = false;
    if (output.size())
    {
        const int count =
            tls::socket_write(*socket_, output.bytes.data() + output.begin, static_cast<int>(output.size()));
        if (count > 0)
        {
            output.consume(static_cast<std::size_t>(count));
            changed = true;
        }
        else if (count < 0 && !tls::socket_would_block())
        {
            tls::tls_error("TLS ciphertext write failed");
        }
    }
    // A genuine SSL WANT_WRITE still forbids other SSL I/O. Raw ciphertext
    // reception is independent and can release the peer's TCP send window.
    auto& input = bio.buffers->input;
    if ((write_retry_ || read_wants_write_) && !bio.input_eof && input.available())
    {
        input.compact();
        const int count =
            tls::socket_read(*socket_, input.bytes.data() + input.end, static_cast<int>(input.available()));
        if (count > 0)
        {
            input.end += static_cast<std::size_t>(count);
            changed = true;
        }
        else if (!count)
        {
            bio.input_eof = true;
            changed = true;
        }
        else if (!tls::socket_would_block())
        {
            tls::tls_error("TLS ciphertext read failed");
        }
    }
    return changed;
}

std::optional<std::size_t> tls_driver::read(std::span<char> bytes)
{
    auto& p = *stream_.impl_;
    p.check(true);
    if (!read_allowed())
    {
        return std::nullopt;
    }
    if (p.eof || bytes.empty())
    {
        return 0;
    }
    std::size_t count = 0;
    ERR_clear_error();
    const int result = SSL_read_ex(p.ssl.get(), bytes.data(), bytes.size(), &count);
    if (result == 1)
    {
        read_wants_write_ = false;
        return count;
    }
    const int error = SSL_get_error(p.ssl.get(), result);
    if (error == SSL_ERROR_ZERO_RETURN)
    {
        p.eof = true;
        read_wants_write_ = false;
        return 0;
    }
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
    {
        read_wants_write_ = error == SSL_ERROR_WANT_WRITE;
        return std::nullopt;
    }
    tls::tls_error("TLS protocol driver read failed", p.ssl.get());
}

std::size_t tls_driver::write(std::string_view bytes)
{
    auto& p = *stream_.impl_;
    p.check(true);
    // OpenSSL may have consumed part of the record even when it reports WANT.
    // Neither its input pointer nor length/data may change until retry succeeds.
    if (write_retry_ && (write_data_ != bytes.data() || write_size_ != bytes.size()))
    {
        throw std::logic_error("TLS write retry changed its buffer");
    }
    if (!write_allowed() || bytes.empty())
    {
        return 0;
    }
    std::size_t count = 0;
    ERR_clear_error();
    // Leave room for a full TLS record and control traffic. Partial-write mode
    // is enabled and renegotiation disabled; the handshake completed before this
    // driver was created. Kernel backpressure is then retained by the BIO, so
    // application reads can continue while ciphertext waits for the socket.
    const int result = SSL_write_ex(p.ssl.get(), bytes.data(), std::min<std::size_t>(bytes.size(), 16384), &count);
    if (result == 1)
    {
        write_retry_ = false;
        write_wants_write_ = false;
        return count;
    }
    const int error = SSL_get_error(p.ssl.get(), result);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
    {
        write_retry_ = true;
        write_wants_write_ = error == SSL_ERROR_WANT_WRITE;
        write_data_ = bytes.data();
        write_size_ = bytes.size();
        return 0;
    }
    tls::tls_error("TLS protocol driver write failed", p.ssl.get());
}

static_assert(byte_stream<stream>);
} // namespace pace::tls
#endif // PACE_HAS_TLS
