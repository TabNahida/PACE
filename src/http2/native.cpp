#include "http2/native.hpp"

namespace pace::http2::wire
{
std::size_t output_batch::buffers(std::size_t offset, std::span<std::string_view> parts) const
{
    std::size_t count = 0;
    const auto append = [&](std::string_view part)
    {
        if (offset >= part.size())
        {
            offset -= part.size();
        }
        else if (count < parts.size())
        {
            parts[count++] = part.substr(std::exchange(offset, 0));
        }
    };
    const std::string_view headers(bytes);
    std::size_t pos = 0;
    auto it = bodies.begin();
    if (offset && !bodies.empty())
    {
        it = std::upper_bound(
            bodies.begin(),
            bodies.end(),
            offset,
            [](std::size_t n, const body& piece) { return n < piece.wire_end; }
        );
        if (it != bodies.begin())
        {
            const auto& last = *std::prev(it);
            pos = last.header_end;
            offset -= last.wire_end;
        }
        if (it != bodies.end() && !it->pinned && !it->borrowed)
        {
            // finish_borrow retained just the unsent suffix of a split
            // frame. Retry offsets still refer to the original wire image.
            offset -= std::min(offset, it->length - it->payload.size());
        }
    }
    for (; it != bodies.end(); ++it)
    {
        const auto& body = *it;
        append(headers.substr(pos, body.header_end - pos));
        append(body.bytes());
        pos = body.header_end;
        if (count == parts.size())
        {
            break;
        }
    }
    append(headers.substr(pos));
    return count;
}
} // namespace pace::http2::wire
