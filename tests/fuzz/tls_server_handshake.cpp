// Fuzz input: the TLS records a client sends to a server session: ClientHello (versions, groups and key shares,
// signature algorithms, ALPN, SNI, PSK identities and binders, early data, cookies, ECH, record size limit), a second
// ClientHello after HelloRetryRequest, alerts and change_cipher_spec. The server holds a certificate, ticket keys,
// an ECH key and accepts early data, so each of those code paths parses its extension.

#include <pace/crypto/certificates.hpp>
#include <pace/tls/ech.hpp>
#include <pace/tls/session.hpp>
#include <pace/tls/ticket.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>

namespace
{
pace::tls::config server_configuration()
{
    const auto certs = std::filesystem::path(__FILE__).parent_path().parent_path() / "certs";
    pace::tls::config result;
    result.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    result.alpn = {"h2", "http/1.1"};
    result.tickets = std::make_shared<pace::tls::ticket_keys>();
    result.max_early_data = 16384;
    std::array<std::byte, 32> ech_private{};
    ech_private[0] = std::byte{1};
    result.decryption_keys = {std::make_shared<pace::tls::ech_key>(7, "public.example", 32, ech_private)};
    return result;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const auto configuration = server_configuration();
    try
    {
        auto server = pace::tls::session::server(configuration);
        // Feed the input in two parts so record reassembly across reads is covered too.
        const std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
        const auto split = size ? std::to_integer<std::size_t>(input.front()) % (size + 1) : 0;
        (void)server.receive(input.first(split));
        (void)server.receive(input.subspan(split));
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
