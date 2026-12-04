// Fuzz input: the TLS records a server sends to a client session after its ClientHello: ServerHello or
// HelloRetryRequest (version, cipher suite, key share, cookie, PSK and ECH acceptance), then whatever follows in the
// clear (alerts, change_cipher_spec) and encrypted records the client cannot decrypt. Covers the client's
// ServerHello and HelloRetryRequest checks; the encrypted flight is out of reach without the server's secret.
//
// The client's legacy_session_id is empty, so the seeds' ServerHellos echo an empty one.

#include <pace/crypto/certificates.hpp>
#include <pace/tls/session.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stdexcept>

namespace
{
pace::tls::config client_configuration()
{
    const auto certs = std::filesystem::path(__FILE__).parent_path().parent_path() / "certs";
    pace::tls::config result;
    result.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    result.alpn = {"h2", "http/1.1"};
    return result;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const auto configuration = client_configuration();
    try
    {
        auto client = pace::tls::session::client(configuration, "localhost");
        (void)client.start();
        (void)client.receive({reinterpret_cast<const std::byte*>(data), size});
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
