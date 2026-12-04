#include "tls/authentication.hpp"

#include <array>
#include <chrono>
#include <stdexcept>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::crypto;
    try
    {
        const auto* bytes = reinterpret_cast<const std::byte*>(data);
        pace::tls::wire::reader input({bytes, size});
        certificate_chain chain;
        std::vector<std::byte> staple;
        std::vector<std::byte> delegation;
        constexpr std::array<std::uint16_t, 1> ignored{0xca34};
        pace::tls::wire::read_certificate_message(input, {true, true, true, true, ignored}, chain, staple, &delegation);
        if (!chain.empty() && !delegation.empty())
        {
            constexpr std::array<std::uint16_t, 2> schemes{0x0403, 0x0804};
            constexpr std::array supported{signature_scheme::ecdsa_p256_sha256, signature_scheme::rsa_pss_rsae_sha256};
            auto leaf = pace::tls::parse_peer_leaf(chain);
            (void)pace::tls::verify_delegated_credential(
                delegation,
                leaf.get(),
                chain.front(),
                schemes,
                schemes,
                supported,
                std::chrono::system_clock::now()
            );
        }
        if (!chain.empty())
        {
            trust_store roots(trust_roots::none);
            roots.verify_server(chain, "localhost", staple);
        }
    }
    catch (const std::runtime_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
    try
    {
        trust_store trust(trust_roots::none);
        const auto* bytes = reinterpret_cast<const std::byte*>(data);
        trust.verify_server({std::vector<std::byte>(bytes, bytes + size)}, "localhost");
    }
    catch (const std::runtime_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
