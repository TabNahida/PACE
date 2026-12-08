#pragma once
#include <cstddef>
#include <span>
#include <vector>

namespace pace::quic::detail
{
// What a protocol driver reads from a stream without copying: a complete receive chunk it holds while parsing it, or
// the part of its own scratch buffer a partial read filled.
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
