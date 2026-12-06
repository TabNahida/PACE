#include "quic/native/wire.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace pace::quic::wire
{
bytes reader::take(std::uint64_t length)
{
    if (length > rest.size())
    {
        throw error(7, "truncated QUIC field");
    }
    const auto result = rest.first(static_cast<std::size_t>(length));
    rest = rest.subspan(result.size());
    return result;
}

std::uint64_t reader::integer(unsigned width)
{
    std::uint64_t value{};
    for (auto byte : take(width))
    {
        value = (value << 8) | as_uint(byte);
    }
    return value;
}

std::uint64_t reader::varint()
{
    const auto first = integer(1);
    const unsigned width = 1U << (first >> 6);
    return ((first & 63) << (8 * (width - 1))) | integer(width - 1);
}

void integer(buffer& out, unsigned width, std::uint64_t value)
{
    while (width)
    {
        --width;
        out.push_back(static_cast<std::byte>(value >> (8 * width)));
    }
}

void varint(buffer& out, std::uint64_t value)
{
    if (value > maximum)
    {
        throw std::length_error("QUIC integer exceeds 62 bits");
    }
    const auto width = varint_width(value);
    const auto tag = std::countr_zero(width);
    const auto pos = out.size();
    integer(out, width, value);
    out[pos] |= static_cast<std::byte>(tag << 6);
}

void append(buffer& out, bytes value)
{
    out.insert(out.end(), value.begin(), value.end());
}

void vector(buffer& out, bytes value)
{
    varint(out, value.size());
    append(out, value);
}

header inspect(bytes datagram, std::size_t short_cid_size)
{
    reader r{datagram};
    const auto flags = r.integer(1);
    header h;
    h.size = datagram.size();
    if (!(flags & 128))
    {
        h.type = kind::application;
        h.destination = r.take(short_cid_size);
    }
    else
    {
        h.version = static_cast<std::uint32_t>(r.integer(4));
        h.destination = r.take(r.integer(1));
        h.source = r.take(r.integer(1));
        if (h.version != v1 && h.version != v2)
        {
            h.type = h.version ? kind::unknown : kind::negotiation;
            h.token = r.rest;
            return h;
        }
        if (std::max(h.destination.size(), h.source.size()) > 20)
        {
            throw error(7, "invalid QUIC CID length");
        }
        h.type = static_cast<kind>(((flags >> 4) + (h.version == v2 ? 3 : 0)) & 3);
        if (h.type == kind::retry)
        {
            if (r.rest.size() <= 16)
            {
                throw error(7, "empty QUIC Retry");
            }
            h.token = r.take(r.rest.size() - 16);
            return h;
        }
        if (h.type == kind::initial)
        {
            h.token = r.vector();
        }
        const auto length = r.varint();
        if (length > r.rest.size())
        {
            throw error(7, "truncated long-header QUIC packet");
        }
        h.size -= r.rest.size() - static_cast<std::size_t>(length);
    }
    h.number_offset = datagram.size() - r.rest.size();
    return h;
}

buffer prefix(kind type, std::uint32_t version, bytes destination, bytes source, std::size_t tail_capacity, buffer out)
{
    if (destination.size() > 255 || source.size() > 255)
    {
        throw std::invalid_argument("invalid CID length");
    }
    out.clear();
    if (type == kind::application)
    {
        out.reserve(1 + destination.size() + tail_capacity);
        out.push_back(std::byte{0x40});
        append(out, destination);
        return out;
    }
    const auto code = (static_cast<unsigned>(type) + (version == v2 ? 1 : 0)) & 3;
    out.reserve(7 + destination.size() + source.size() + tail_capacity);
    out.push_back(static_cast<std::byte>(0xc0 | (code << 4)));
    integer(out, 4, version);
    integer(out, 1, destination.size());
    append(out, destination);
    integer(out, 1, source.size());
    append(out, source);
    return out;
}

std::uint64_t recover_number(std::uint64_t expected, std::uint32_t truncated, unsigned width)
{
    const auto window = std::uint64_t{1} << (width * 8);
    const auto candidate = (expected & ~(window - 1)) | truncated;
    if (candidate + window / 2 <= expected && candidate <= maximum - window)
    {
        return candidate + window;
    }
    if (candidate > expected + window / 2 && candidate >= window)
    {
        return candidate - window;
    }
    return candidate;
}
} // namespace pace::quic::wire
