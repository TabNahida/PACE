// Single-threaded companion for the rustls native benchmark.
#include <pace/tls/session.hpp>
#ifdef PACE_BENCH_VERIFICATION_TIMING
#include "verification_timing.hpp"
#endif

#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#ifdef PACE_BENCH_DETAIL
#include <openssl/x509.h>

extern "C" int pace_issuer_verify(X509* certificate, EVP_PKEY* key)
{
    verification_timing::timer timer{verification_timing::issuer};
    return X509_verify(certificate, key);
}

namespace
{
verification_timing::clock::time_point identity_start;
} // namespace

extern "C" void pace_identity_begin()
{
    identity_start = verification_timing::clock::now();
}

extern "C" void pace_identity_end()
{
    verification_timing::hostname += verification_timing::clock::now() - identity_start;
}
#endif

namespace pace::tls
{
unsigned benchmark_ech_aead = 0; // Used only by the two temporary benchmark translation units.
} // namespace pace::tls

namespace
{
using namespace pace;
using clock_type = std::chrono::steady_clock;
using phases = std::array<clock_type::duration, 4>;

void require(bool condition)
{
    if (!condition)
    {
        throw std::runtime_error("TLS benchmark invariant failed");
    }
}

std::string pem(const std::string& path)
{
    std::ifstream input(path);
    if (!input)
    {
        throw std::runtime_error(std::string("cannot read ") + path);
    }
    return {std::istreambuf_iterator<char>(input), {}};
}

unsigned octet(const std::vector<std::byte>& b, std::size_t i)
{
    return std::to_integer<unsigned>(b.at(i));
}

unsigned u16(const std::vector<std::byte>& b, std::size_t i)
{
    return (octet(b, i) << 8) | octet(b, i + 1);
}

void check_server_hello(const std::vector<std::byte>& flight, crypto::named_group group)
{
    require(octet(flight, 0) == 22 && octet(flight, 5) == 2);
    std::size_t p = 44 + octet(flight, 43);
    require(u16(flight, p) == 0x1301);
    p += 3;
    const auto end = p + 2 + u16(flight, p);
    bool tls13 = false, share = false;
    for (p += 2; p < end;)
    {
        const auto type = u16(flight, p), len = u16(flight, p + 2);
        p += 4;
        require(p + len <= end);
        if (type == 43)
        {
            tls13 = len == 2 && u16(flight, p) == 0x0304;
        }
        if (type == 51)
        {
            share = len > 4 && u16(flight, p) == static_cast<unsigned>(group);
        }
        p += len;
    }
    require(share && tls13);
}

struct pair_config
{
    tls::config cc, sc;

    std::string name;

    explicit pair_config(crypto::named_group group, std::string peer = "localhost")
        : name(std::move(peer))
    {
        auto roots = std::make_shared<crypto::trust_store>(pace::crypto::trust_roots::none);
        roots->add_root(
            crypto::certificates_from_pem(pem(name == "localhost" ? "tests/certs/ca.pem" : "tests/certs/sni-ca.pem"))
                .front()
        );
        cc.trust = std::move(roots);
        auto key = pem("tests/certs/" + name + "-key.pem");
        sc.identity = std::make_shared<crypto::credentials>(
            crypto::certificates_from_pem(pem("tests/certs/" + name + ".pem")),
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(key.data()), key.size())
        );
        cc.version = sc.version = tls::protocol_version::tls13;
        cc.key_exchange_group = sc.key_exchange_group = group;
        cc.tls13_cipher = sc.tls13_cipher = crypto::cipher::aes_128_gcm;
    }

    phases once(std::vector<std::byte>* first_hello = nullptr) const
    {
        auto start = clock_type::now();
        clock_type::time_point hello_done, server_done, client_done;
        {
            auto client = tls::session::client(cc, name);
            auto server = tls::session::server(sc);
            auto hello = client.start();
            if (first_hello)
            {
                *first_hello = hello;
            }
            hello_done = clock_type::now();
            auto response = server.receive(hello).outbound;
            server_done = clock_type::now();
#ifdef PACE_BENCH_VERIFICATION_TIMING
            verification_timing::client_finish = true;
#endif
            auto finished = client.receive(response).outbound;
#ifdef PACE_BENCH_VERIFICATION_TIMING
            verification_timing::client_finish = false;
#endif
            client_done = clock_type::now();
            require(server.receive(finished).outbound.empty());
            check_server_hello(response, *cc.key_exchange_group);
            require(
                client.connected() && server.connected() && !client.resumed() && !server.resumed()
                && !client.hello_retried() && !server.hello_retried()
            );
        }
        return {
            hello_done - start,
            server_done - hello_done,
            client_done - server_done,
            clock_type::now() - client_done
        };
    }
};
} // namespace

int main(int argc, char** argv)
{
    require(argc == 4 || (argc == 5 && std::string_view(argv[4]) == "rotate"));
    std::string_view group(argv[1]), grease(argv[2]);
    require(group == "x" || group == "hybrid");
    require(grease == "off" || grease == "aes" || grease == "chacha");
    tls::benchmark_ech_aead = grease == "off" ? 0 : (grease == "aes" ? 1 : 3);
    auto count = std::stoi(argv[3]);
    require(count > 0);
    auto selected = group == "x" ? crypto::named_group::x25519 : crypto::named_group::x25519_mlkem768;
    pair_config pair(selected);
    std::optional<pair_config> alternate;
    if (argc == 5)
    {
        alternate.emplace(selected, "a.example");
    }
    auto peer = [&](int i) -> const pair_config& { return alternate && i % 2 ? *alternate : pair; };
    std::vector<std::byte> hello;
    pair.once(&hello);
    for (int i = 1; i < 20; ++i)
    {
        peer(i).once();
    }
#ifdef PACE_BENCH_VERIFICATION_TIMING
    using namespace verification_timing;
    leaf = chain = hostname = issuer = signature = kx = agreement = kem = transcript = {};
#endif
    phases totals{};
    auto start = clock_type::now();
    for (int i = 0; i < count; ++i)
    {
        auto parts = peer(i).once();
        for (size_t j = 0; j < parts.size(); ++j)
        {
            totals[j] += parts[j];
        }
    }
    std::printf("%.3f", count / std::chrono::duration<double>(clock_type::now() - start).count());
    for (auto duration : totals)
    {
        std::printf(",%.5f", std::chrono::duration<double, std::micro>(duration).count() / count);
    }
#ifdef PACE_BENCH_VERIFICATION_TIMING
    for (auto duration : {leaf + chain, signature})
    {
        require(duration > clock_type::duration::zero());
        std::printf(",%.5f", std::chrono::duration<double, std::micro>(duration).count() / count);
    }
#endif
#ifdef PACE_BENCH_DETAIL
    require(
        leaf.count() && chain > hostname + issuer && issuer.count() && hostname.count() && agreement.count()
        && transcript.count()
    );
    require((kem.count() > 0) == (group == "hybrid"));
    for (auto duration : {leaf, chain - hostname, hostname, kx, agreement, kem, transcript, issuer})
    {
        std::printf(",%.5f", std::chrono::duration<double, std::micro>(duration).count() / count);
    }
#endif
    std::putchar(',');
    for (auto byte : hello)
    {
        std::printf("%02x", static_cast<unsigned>(byte));
    }
    std::putchar('\n');
}
