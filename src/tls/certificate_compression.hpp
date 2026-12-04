#pragma once
#include "tls/handshake_fields.hpp"

#include <array>
#include <memory>
#include <span>

#ifdef PACE_TLS_ZLIB
#include <zlib.h>
#endif
#ifdef PACE_TLS_BROTLI
#include <brotli/decode.h>
#include <brotli/encode.h>
#endif
#ifdef PACE_TLS_ZSTD
#include <zstd.h>
#endif

namespace pace::tls::wire
{
using crypto::detail::raw;

// RFC 8879 algorithm IDs.
inline constexpr std::uint16_t zlib_certificate = 1, brotli_certificate = 2, zstd_certificate = 3;

// The codecs of the certificate_compression build option, in the server's order of preference.
#ifdef PACE_TLS_CERTIFICATE_CODECS
inline constexpr auto certificate_codec_ids = std::to_array<std::uint16_t>({PACE_TLS_CERTIFICATE_CODECS});
inline constexpr std::span<const std::uint16_t> certificate_codecs = certificate_codec_ids;
#else
inline constexpr std::span<const std::uint16_t> certificate_codecs{};
#endif

inline constexpr std::size_t certificate_compression_limit = std::size_t{2} * 1024 * 1024;

inline const char* certificate_codec_name(std::uint16_t codec) noexcept
{
    switch (codec)
    {
        case zlib_certificate:
            return "zlib";
        case brotli_certificate:
            return "brotli";
        case zstd_certificate:
            return "zstd";
        default:
            return nullptr;
    }
}

inline bool decodes_certificate(std::uint16_t codec) noexcept
{
    return contains(certificate_codecs, codec);
}

// A CompressedCertificate body for a Certificate body with a compiled codec.
inline buffer compressed_certificate(std::uint16_t codec, bytes body)
{
    if (body.empty() || body.size() > certificate_compression_limit)
    {
        reject("certificate exceeds compression limit", alert_description::internal_error);
    }
    buffer compressed;
    std::size_t size = 0;
    switch (codec)
    {
#ifdef PACE_TLS_ZLIB
        case zlib_certificate:
        {
            uLongf bound = compressBound(body.size());
            compressed.resize(bound);
            if (compress2(raw(compressed.data()), &bound, raw(body.data()), body.size(), Z_DEFAULT_COMPRESSION) != Z_OK)
            {
                reject("certificate compression failed", alert_description::internal_error);
            }
            size = bound;
            break;
        }
#endif
#ifdef PACE_TLS_BROTLI
        case brotli_certificate:
        {
            size = BrotliEncoderMaxCompressedSize(body.size());
            compressed.resize(size);
            if (!BrotliEncoderCompress(
                    5,
                    BROTLI_DEFAULT_WINDOW,
                    BROTLI_MODE_GENERIC,
                    body.size(),
                    raw(body.data()),
                    &size,
                    raw(compressed.data())
                ))
            {
                reject("certificate compression failed", alert_description::internal_error);
            }
            break;
        }
#endif
#ifdef PACE_TLS_ZSTD
        case zstd_certificate:
        {
            compressed.resize(ZSTD_compressBound(body.size()));
            size = ZSTD_compress(compressed.data(), compressed.size(), body.data(), body.size(), 3);
            if (ZSTD_isError(size))
            {
                reject("certificate compression failed", alert_description::internal_error);
            }
            break;
        }
#endif
        default:
            throw std::logic_error("certificate compression codec not compiled");
    }
    buffer result;
    integer(result, 2, codec);
    integer(result, 3, body.size());
    vector(result, 3, bytes(compressed).first(size));
    return result;
}

// The Certificate body of a CompressedCertificate whose algorithm the receiver offered.
inline buffer decompress_certificate(reader& message, std::span<const std::uint16_t> offered)
{
    const auto codec = static_cast<std::uint16_t>(message.integer(2));
    if (!contains(offered, codec))
    {
        reject("unoffered certificate compression algorithm", alert_description::illegal_parameter);
    }
    auto size = message.integer(3);
    auto compressed = message.vector(3);
    message.end();
    if (!size || size > certificate_compression_limit || compressed.empty())
    {
        reject("invalid compressed certificate length", alert_description::bad_certificate);
    }
    buffer result(size);
    switch (codec)
    {
#ifdef PACE_TLS_ZLIB
        case zlib_certificate:
        {
            uLongf output_size = size;
            uLong input_size = compressed.size();
            if (uncompress2(raw(result.data()), &output_size, raw(compressed.data()), &input_size) != Z_OK
                || output_size != size || input_size != compressed.size())
            {
                reject("invalid zlib certificate", alert_description::bad_certificate);
            }
            break;
        }
#endif
#ifdef PACE_TLS_BROTLI
        case brotli_certificate:
        {
            auto decoder = std::unique_ptr<BrotliDecoderState, decltype(&BrotliDecoderDestroyInstance)>(
                BrotliDecoderCreateInstance(nullptr, nullptr, nullptr),
                BrotliDecoderDestroyInstance
            );
            if (!decoder)
            {
                throw std::bad_alloc();
            }
            auto input_size = compressed.size();
            auto output_size = result.size();
            const auto* src = raw(compressed.data());
            auto* dst = raw(result.data());
            if (BrotliDecoderDecompressStream(decoder.get(), &input_size, &src, &output_size, &dst, nullptr)
                    != BROTLI_DECODER_RESULT_SUCCESS
                || input_size || output_size)
            {
                reject("invalid Brotli certificate", alert_description::bad_certificate);
            }
            break;
        }
#endif
#ifdef PACE_TLS_ZSTD
        case zstd_certificate:
        {
            // The output buffer bounds the window, so a frame cannot make the decoder allocate more.
            const auto written = ZSTD_decompress(result.data(), result.size(), compressed.data(), compressed.size());
            if (ZSTD_isError(written) || written != size)
            {
                reject("invalid zstd certificate", alert_description::bad_certificate);
            }
            break;
        }
#endif
        default:
            // prepare_fingerprint keeps a client from offering a codec that was not compiled.
            reject("unsupported certificate compression", alert_description::internal_error);
    }
    return result;
}
} // namespace pace::tls::wire
