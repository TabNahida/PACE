#pragma once
#include "tls/wire.hpp"

#include <memory>

#ifdef PACE_TLS_ZLIB
#include <zlib.h>
#elif defined(PACE_TLS_BROTLI)
#include <brotli/decode.h>
#include <brotli/encode.h>
#endif

namespace pace::tls::wire
{
#if defined(PACE_TLS_ZLIB) || defined(PACE_TLS_BROTLI)
#ifdef PACE_TLS_ZLIB
inline constexpr std::uint16_t certificate_encoding = 1;
#else
inline constexpr std::uint16_t certificate_encoding = 2;
#endif
inline buffer compressed_certificate(bytes body)
{
    if (body.empty() || body.size() > 2 * 1024 * 1024)
    {
        reject("certificate exceeds compression limit");
    }
#ifdef PACE_TLS_ZLIB
    uLongf size = compressBound(body.size());
    buffer compressed(size);
    if (compress2(compressed.data(), &size, body.data(), body.size(), Z_DEFAULT_COMPRESSION) != Z_OK)
    {
        reject("certificate compression failed");
    }
#else
    auto size = BrotliEncoderMaxCompressedSize(body.size());
    buffer compressed(size);
    if (!BrotliEncoderCompress(
            5,
            BROTLI_DEFAULT_WINDOW,
            BROTLI_MODE_GENERIC,
            body.size(),
            body.data(),
            &size,
            compressed.data()
        ))
    {
        reject("certificate compression failed");
    }
#endif
    buffer result;
    integer(result, 2, certificate_encoding);
    integer(result, 3, body.size());
    vector(result, 3, bytes(compressed).first(size));
    return result;
}

inline buffer decompress_certificate(reader& message)
{
    if (message.integer(2) != certificate_encoding)
    {
        reject("unsupported certificate compression");
    }
    auto size = message.integer(3);
    auto compressed = message.vector(3);
    message.end();
    if (!size || size > 2 * 1024 * 1024 || compressed.empty())
    {
        reject("invalid compressed certificate length");
    }
    buffer result(size);
#ifdef PACE_TLS_ZLIB
    uLongf output_size = size;
    uLong input_size = compressed.size();
    if (uncompress2(result.data(), &output_size, compressed.data(), &input_size) != Z_OK || output_size != size
        || input_size != compressed.size())
    {
        reject("invalid zlib certificate");
    }
#else
    auto decoder = std::unique_ptr<BrotliDecoderState, decltype(&BrotliDecoderDestroyInstance)>(
        BrotliDecoderCreateInstance(nullptr, nullptr, nullptr),
        BrotliDecoderDestroyInstance
    );
    if (!decoder)
    {
        throw std::bad_alloc();
    }
    auto input_size = compressed.size(), output_size = result.size();
    auto* src = compressed.data();
    auto* dst = result.data();
    if (BrotliDecoderDecompressStream(decoder.get(), &input_size, &src, &output_size, &dst, nullptr)
            != BROTLI_DECODER_RESULT_SUCCESS
        || input_size || output_size)
    {
        reject("invalid Brotli certificate");
    }
#endif
    return result;
}
#endif
} // namespace pace::tls::wire
