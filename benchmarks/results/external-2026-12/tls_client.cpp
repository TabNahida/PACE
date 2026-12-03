#include <openssl/err.h>
#include <openssl/ssl.h>

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
using clock_type = std::chrono::steady_clock;
using session_ptr = std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>;

void check(bool ok, const char* operation)
{
    if (!ok)
    {
        ERR_print_errors_fp(stderr);
        throw std::runtime_error(operation);
    }
}

struct socket_handle
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ~socket_handle()
    {
        if (fd >= 0)
        {
            close(fd);
        }
    }
};

int save_ticket(SSL* ssl, SSL_SESSION* session)
{
    auto& ticket = *static_cast<session_ptr*>(SSL_get_app_data(ssl));
    SSL_SESSION_up_ref(session);
    ticket.reset(session);
    return 0;
}

std::chrono::nanoseconds exchange(
    SSL_CTX* context,
    const sockaddr_in& address,
    int version,
    std::string_view cipher,
    const char* group,
    session_ptr& ticket,
    bool resume
)
{
    const auto start = clock_type::now();
    socket_handle socket;
    check(socket.fd >= 0, "socket");
    const int one = 1;
    const timeval timeout{5, 0};
    check(setsockopt(socket.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0, "TCP_NODELAY");
    check(setsockopt(socket.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0, "receive timeout");
    check(connect(socket.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0, "connect");

    std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(context), SSL_free);
    check(ssl != nullptr, "SSL_new");
    SSL_set_app_data(ssl.get(), &ticket);
    check(SSL_set_fd(ssl.get(), socket.fd) == 1, "SSL_set_fd");
    check(SSL_set_tlsext_host_name(ssl.get(), "localhost") == 1, "SNI");
    check(SSL_set1_host(ssl.get(), "localhost") == 1, "verify host");
    if (resume)
    {
        check(ticket && SSL_set_session(ssl.get(), ticket.get()) == 1, "use the previous ticket");
    }
    check(SSL_connect(ssl.get()) == 1, "SSL_connect");
    const auto elapsed = clock_type::now() - start;
    check(static_cast<bool>(SSL_session_reused(ssl.get())) == resume, "unexpected session reuse state");
    check(SSL_get_verify_result(ssl.get()) == X509_V_OK, "certificate verification");
    check(SSL_version(ssl.get()) == version && SSL_get_cipher_name(ssl.get()) == cipher, "negotiated cipher/version");
    const auto* selected = SSL_group_to_name(ssl.get(), SSL_get_negotiated_group(ssl.get()));
    const auto* canonical = std::string_view(group) == "P-256" ? "secp256r1" : "x25519";
    check(selected && (strcasecmp(selected, group) == 0 || strcasecmp(selected, canonical) == 0),
          selected ? selected : "no key exchange group");
    auto closed = SSL_shutdown(ssl.get());
    if (closed == 0)
    {
        closed = SSL_shutdown(ssl.get());
    }
    check(closed == 1, "close_notify");
    return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        check(argc == 8, "use PORT CA.pem 12|13 GROUP full|resumed ecdsa|rsa COUNT");
        std::signal(SIGPIPE, SIG_IGN);
        const bool tls13 = std::string_view(argv[3]) == "13";
        const int version = tls13 ? TLS1_3_VERSION : TLS1_2_VERSION;
        const char* group = argv[4];
        const bool resume = std::string_view(argv[5]) == "resumed";
        const char* cipher = tls13 ? "TLS_AES_128_GCM_SHA256"
                                   : (std::string_view(argv[6]) == "ecdsa" ? "ECDHE-ECDSA-AES128-GCM-SHA256"
                                                                          : "ECDHE-RSA-AES128-GCM-SHA256");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<std::uint16_t>(std::stoul(argv[1])));

        std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
        check(context != nullptr, "SSL_CTX_new");
        check(SSL_CTX_load_verify_locations(context.get(), argv[2], nullptr) == 1, "load CA");
        SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
        check(SSL_CTX_set_min_proto_version(context.get(), version) == 1, "min version");
        check(SSL_CTX_set_max_proto_version(context.get(), version) == 1, "max version");
        const auto* offered = !tls13 && std::string_view(group) == "X25519" && std::string_view(argv[6]) == "ecdsa"
                                  ? "X25519:P-256"
                                  : group;
        check(SSL_CTX_set1_groups_list(context.get(), offered) == 1, "group configuration");
        check(
            (tls13 ? SSL_CTX_set_ciphersuites(context.get(), cipher) : SSL_CTX_set_cipher_list(context.get(), cipher))
                == 1,
            "cipher configuration"
        );
        if (resume)
        {
            SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
            SSL_CTX_sess_set_new_cb(context.get(), save_ticket);
        }
        session_ptr ticket(nullptr, SSL_SESSION_free);
        exchange(context.get(), address, version, cipher, group, ticket, false);
        std::cout << "nanoseconds\n";
        for (auto count = std::stoul(argv[7]); count > 0; --count)
        {
            std::cout << exchange(context.get(), address, version, cipher, group, ticket, resume).count() << '\n';
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
