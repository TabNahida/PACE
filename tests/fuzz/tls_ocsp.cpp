// Fuzz input: a stapled OCSP response for a valid chain (RFC 6960 BasicOCSPResponse: responder ID, produced and
// update times, single responses, certificate status, extensions, a delegated responder certificate and the
// signature). The chain verifies against its test CA, so every input reaches the staple check.

#include <pace/crypto/certificates.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace
{
std::string read(const char* name)
{
    const auto certs = std::filesystem::path(__FILE__).parent_path().parent_path() / "certs";
    std::ifstream input(certs / name, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

struct anchored_chain
{
    pace::crypto::certificate_chain chain = pace::crypto::certificates_from_pem(read("ocsp-localhost-chain.pem"));
    pace::crypto::trust_store trust{pace::crypto::trust_roots::none};

    anchored_chain()
    {
        trust.add_root(pace::crypto::certificates_from_pem(read("ocsp-ca.pem")).front());
        // Without a staple the chain must verify, or no input would reach the OCSP parser.
        trust.verify_server(chain, "localhost");
    }
};
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const anchored_chain anchored;
    try
    {
        anchored.trust.verify_server(anchored.chain, "localhost", {reinterpret_cast<const std::byte*>(data), size});
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
