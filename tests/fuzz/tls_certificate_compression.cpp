// Fuzz input: the body of a TLS CompressedCertificate message (RFC 8879): algorithm, uncompressed length and the
// compressed Certificate, with every codec the build compiled offered. A body that decompresses is parsed as a
// Certificate message, so decompression bombs, length mismatches and the decoders' input handling are covered.
// Build with --certificate_compression=zlib,brotli,zstd to reach the decoders.

#include "tls/authentication.hpp"
#include "tls/certificate_compression.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    namespace wire = pace::tls::wire;
    constexpr std::array<std::uint16_t, 3> offered{
        wire::zlib_certificate,
        wire::brotli_certificate,
        wire::zstd_certificate
    };
    try
    {
        wire::reader message({reinterpret_cast<const std::byte*>(data), size});
        const auto body = wire::decompress_certificate(message, offered);
        if (body.empty() || body.size() > wire::certificate_compression_limit)
        {
            std::abort();
        }
        wire::reader certificate(body);
        pace::crypto::certificate_chain chain;
        std::vector<std::byte> staple;
        constexpr std::array<std::uint16_t, 1> ignored{0xca34};
        wire::read_certificate_message(certificate, {true, true, true, true, ignored}, chain, staple, nullptr);
    }
    catch (const std::runtime_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
