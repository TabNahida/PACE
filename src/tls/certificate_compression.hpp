#pragma once
#include "tls/handshake_fields.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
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

inline constexpr std::size_t certificate_compression_limit = handshake_size_limit;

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

// compressed_certificate through a small process-wide cache, so that a server compresses each Certificate body
// once rather than on every handshake a client asks for.
buffer cached_compressed_certificate(std::uint16_t codec, bytes body);
// How many compressions cached_compressed_certificate has performed, for tests.
std::uint64_t certificate_compression_count() noexcept;

#ifdef PACE_TLS_BROTLI
// Bounds what a Brotli decoder allocates (RFC 8879 section 4). The decoder sizes its ring buffer from the lengths
// a stream declares, up to a 16 MiB window, before producing any output, and its Huffman tables from the declared
// tree counts. A certificate of `size` bytes needs a ring buffer of at most bit_ceil(size), held twice while it
// grows, plus the tables, so allocations beyond that budget fail and the decoder reports an error.
class brotli_budget
{
public:
    static constexpr std::size_t table_allowance = std::size_t{3} * 1024 * 1024;

    explicit brotli_budget(std::size_t size) noexcept
        : limit_(2 * std::bit_ceil(std::max<std::size_t>(size, 1024)) + table_allowance)
    {
    }

    [[nodiscard]] std::size_t peak() const noexcept
    {
        return peak_;
    }

    [[nodiscard]] std::size_t limit() const noexcept
    {
        return limit_;
    }

    static void* allocate(void* opaque, std::size_t size) noexcept
    {
        auto& budget = *static_cast<brotli_budget*>(opaque);
        if (size > budget.limit_ - budget.used_ || header > budget.limit_ - budget.used_ - size)
        {
            return nullptr;
        }
        auto* block = static_cast<std::byte*>(std::malloc(header + size)); // NOLINT(cppcoreguidelines-no-malloc)
        if (!block)
        {
            return nullptr;
        }
        *reinterpret_cast<std::size_t*>(block) = size;
        budget.used_ += header + size;
        budget.peak_ = std::max(budget.peak_, budget.used_);
        return block + header;
    }

    static void release(void* opaque, void* address) noexcept
    {
        if (!address)
        {
            return;
        }
        auto* block = static_cast<std::byte*>(address) - header;
        static_cast<brotli_budget*>(opaque)->used_ -= header + *reinterpret_cast<std::size_t*>(block);
        std::free(block); // NOLINT(cppcoreguidelines-no-malloc)
    }

private:
    // Keeps the returned block aligned like malloc's.
    static constexpr std::size_t header = alignof(std::max_align_t);
    std::size_t limit_, used_ = 0, peak_ = 0;
};

// Decodes a whole Brotli stream into `output`, which it must fill exactly, within `budget`.
inline bool brotli_decompress(bytes compressed, std::span<std::byte> output, brotli_budget& budget)
{
    auto decoder = std::unique_ptr<BrotliDecoderState, decltype(&BrotliDecoderDestroyInstance)>(
        BrotliDecoderCreateInstance(&brotli_budget::allocate, &brotli_budget::release, &budget),
        BrotliDecoderDestroyInstance
    );
    if (!decoder)
    {
        return false;
    }
    auto input_size = compressed.size();
    auto output_size = output.size();
    const auto* src = raw(compressed.data());
    auto* dst = raw(output.data());
    return BrotliDecoderDecompressStream(decoder.get(), &input_size, &src, &output_size, &dst, nullptr)
               == BROTLI_DECODER_RESULT_SUCCESS
           && !input_size && !output_size;
}
#endif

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
            // zlib's inflate state and window total about 40 KiB whatever the stream declares.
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
            brotli_budget budget(size);
            if (!brotli_decompress(compressed, result, budget))
            {
                reject("invalid Brotli certificate", alert_description::bad_certificate);
            }
            break;
        }
#endif
#ifdef PACE_TLS_ZSTD
        case zstd_certificate:
        {
            // One-shot decoding uses the output buffer as its window, so a frame's declared window allocates
            // nothing beyond the fixed-size decompression context.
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
