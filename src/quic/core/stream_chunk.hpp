#pragma once
#include <cstddef>
#include <span>
#include <vector>

namespace pace::quic::detail
{
// A driver owns a full receive buffer or borrows its scratch space while parsing
// a partial read or a short, inline final chunk.
struct stream_chunk
{
    stream_chunk() = default;
    ~stream_chunk() = default;
    stream_chunk(const stream_chunk&) = delete;
    stream_chunk& operator=(const stream_chunk&) = delete;

    std::vector<std::byte> storage;
    std::span<const std::byte> bytes;
    bool fin = false;
};
} // namespace pace::quic::detail
