// Fuzz input: one selector byte, then key material from a peer or a configuration file: a TLS or IKEv2 key share
// (X25519, P-256, P-384, X25519MLKEM768, MODP and ECP groups), a PEM certificate bundle, a PEM or DER private key
// with or without a password, or a DER certificate checked for a host name and its public key.

#include <pace/crypto/certificates.hpp>
#include <pace/crypto/key_exchange.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
using pace::crypto::ike_group;
using pace::crypto::named_group;

const pace::crypto::certificate_chain& leaf()
{
    static const auto chain = []
    {
        const auto certs = std::filesystem::path(__FILE__).parent_path().parent_path() / "certs";
        std::ifstream input(certs / "localhost.pem", std::ios::binary);
        return pace::crypto::certificates_from_pem(std::string(std::istreambuf_iterator<char>(input), {}));
    }();
    return chain;
}

void key_share(std::uint8_t selector, std::span<const std::byte> share)
{
    constexpr std::array
        groups{named_group::x25519, named_group::p256, named_group::p384, named_group::x25519_mlkem768};
    constexpr std::array ike_groups{ike_group::modp2048, ike_group::ecp256, ike_group::ecp384};
    try
    {
        if (selector < 4)
        {
            const auto group = groups[selector];
            const auto accepted = pace::crypto::key_exchange::accept(group, share);
            if (accepted.share.empty())
            {
                std::abort();
            }
        }
        else if (selector < 8)
        {
            const pace::crypto::key_exchange local(groups[selector - 4]);
            (void)local.finish(share);
        }
        else
        {
            const pace::crypto::ike_key_exchange local(ike_groups[(selector - 8) % ike_groups.size()]);
            (void)local.finish(share);
        }
    }
    catch (const std::system_error&)
    {
    }
}

void pem_bundle(std::string_view text)
{
    try
    {
        const auto chain = pace::crypto::certificates_from_pem(text);
        if (chain.empty())
        {
            std::abort();
        }
    }
    catch (const std::invalid_argument&)
    {
    }
}

void private_key(bool with_password, std::span<const std::byte> key)
{
    try
    {
        if (with_password)
        {
            const pace::crypto::credentials loaded(leaf(), key, "pace-test-password");
        }
        else
        {
            const pace::crypto::credentials loaded(leaf(), key);
        }
    }
    catch (const std::invalid_argument&)
    {
    }
}

void certificate(std::span<const std::byte> der)
{
    try
    {
        (void)pace::crypto::matches_identity(der, "localhost");
        (void)pace::crypto::matches_identity(der, "127.0.0.1");
        (void)pace::crypto::spki_sha256(der);
        constexpr std::array<std::byte, 4> message{};
        constexpr std::array<std::byte, 64> signature{};
        (void)
            pace::crypto::verify_signature(der, pace::crypto::signature_scheme::ecdsa_p256_sha256, message, signature);
    }
    // These helpers do not document their exceptions; the provider's parse failures are runtime errors.
    catch (const std::runtime_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0)
    {
        return 0;
    }
    const std::span<const std::byte> rest(reinterpret_cast<const std::byte*>(data) + 1, size - 1);
    const auto selector = data[0];
    switch (selector % 4)
    {
        case 0:
            key_share(static_cast<std::uint8_t>((selector / 4) % 11), rest);
            break;
        case 1:
            pem_bundle({reinterpret_cast<const char*>(rest.data()), rest.size()});
            break;
        case 2:
            private_key((selector / 4) % 2 != 0, rest);
            break;
        default:
            certificate(rest);
            break;
    }
    return 0;
}
