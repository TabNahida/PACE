// Per-operation cost through the same crypto API used by the native TLS engine.
#include <pace/crypto.hpp>

#include <array>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;

std::string pem(const char* name)
{
    std::ifstream in(std::string("tests/certs/") + name);
    if (!in)
    {
        throw std::runtime_error("cannot open benchmark certificate");
    }
    return {std::istreambuf_iterator<char>(in), {}};
}

template <class F>
void measure(const char* operation, int count, F perform)
{
    for (int i = 0; i < 20; ++i)
    {
        perform();
    }
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < count; ++i)
    {
        perform();
    }
    std::cout << operation << ','
              << std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / count
              << '\n';
}
} // namespace

int main()
{
    auto key = pem("localhost-key.pem");
    auto chain = certificates_from_pem(pem("localhost.pem"));
    credentials identity(chain, {reinterpret_cast<const std::byte*>(key.data()), key.size()});
    trust_store roots(trust_roots::none);
    roots.add_root(certificates_from_pem(pem("ca.pem")).front());
    const buffer message(64, std::byte{42});
    constexpr auto scheme = signature_scheme::ecdsa_p256_sha256;
    auto proof = identity.sign(scheme, message);
    std::cout << std::fixed << std::setprecision(3);
    for (auto group_id : {named_group::x25519, named_group::x25519_mlkem768})
    {
        measure(
            group_id == named_group::x25519 ? "x25519_exchange" : "hybrid_exchange",
            3000,
            [&]
            {
                key_exchange client(group_id);
                auto response = key_exchange::accept(group_id, client.offer());
                if (client.finish(response.share) != response.secret)
                {
                    throw std::runtime_error("shared secret mismatch");
                }
            }
        );
    }
    measure("sign_p256", 4000, [&] { (void)identity.sign(scheme, message); });
    measure(
        "verify_signature_p256",
        4000,
        [&]
        {
            if (!verify_signature(chain.front(), scheme, message, proof))
            {
                throw std::runtime_error("signature rejected");
            }
        }
    );
    measure("verify_chain_and_name", 4000, [&] { roots.verify_server(chain, "localhost"); });
    measure(
        "hkdf_expand_sha256_32",
        50000,
        [&] { (void)hkdf_expand(hash::sha256, bytes(message).first(32), message, 32); }
    );
    const buffer hp_key(16, std::byte{0x5a});
    std::array<std::byte, 16> sample{};
    measure("quic_header_mask_one_off", 200000, [&] { (void)header_mask(cipher::aes_128_gcm, hp_key, sample); });
    header_protection protector(cipher::aes_128_gcm, hp_key);
    measure("quic_header_mask_reused", 200000, [&] { (void)protector.mask(sample); });
}
