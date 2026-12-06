#include "quic/native/wire.hpp"

#include <algorithm>

namespace pace::quic::wire
{
namespace
{
void read_ack(reader& r, frame& f)
{
    auto largest = r.varint();
    f.value = r.varint();
    const auto count = r.varint();
    for (std::uint64_t i = 0;; ++i)
    {
        const auto length = r.varint();
        if (length > largest)
        {
            throw error(7, "QUIC ACK range underflow");
        }
        const auto first = largest - length;
        f.ranges.push_back({first, largest});
        if (i == count)
        {
            break;
        }
        const auto gap = r.varint();
        if (first < 2 || gap > first - 2)
        {
            throw error(7, "QUIC ACK gap underflow");
        }
        largest = first - gap - 2;
    }
    if (f.type == 3 || f.type == path_ack_ecn)
    {
        for (auto& value : f.ecn)
        {
            value = r.varint();
        }
    }
}

bool permitted(std::uint64_t type, kind level)
{
    if (level == kind::application || type == 0 || type == 1 || type == 0x1c)
    {
        return true;
    }
    if (level == kind::early)
    {
        return !multipath_frame(type) && type != 2 && type != 3 && type != 6 && type != 7 && type != 0x1b
               && type != 0x1e;
    }
    return type == 2 || type == 3 || type == 6;
}
} // namespace

frame read_frame(reader& r, kind level)
{
    frame f;
    const auto before = r.rest.size();
    f.type = r.varint();
    const auto width = before - r.rest.size();
    if (width != (f.type < 64 ? 1U : f.type < 16384 ? 2U : f.type < (1U << 30) ? 4U : 8U))
    {
        throw error(7, "nonminimal QUIC frame type");
    }
    if (!permitted(f.type, level))
    {
        throw error(10, "QUIC frame at invalid level");
    }
    if (f.type >= 8 && f.type <= 15)
    {
        f.id = r.varint();
        f.fin = (f.type & 1) != 0;
        f.offset = f.type & 4 ? r.varint() : 0;
        f.data = f.type & 2 ? r.vector() : r.take(r.rest.size());
        if (f.data.size() > maximum - f.offset)
        {
            throw error(7, "QUIC stream offset overflow");
        }
        return f;
    }
    if (multipath_frame(f.type))
    {
        f.path_id = r.varint();
    }
    switch (f.type)
    {
        case 0:
        {
            const auto end = std::ranges::find_if(r.rest, [](auto b) { return b != std::byte{0}; });
            r.rest = r.rest.subspan(static_cast<std::size_t>(end - r.rest.begin()));
            break;
        }
        case 1:
        case max_path_id:
        case paths_blocked:
        case 0x1e:
            break;
        case path_ack:
        case path_ack_ecn:
        case 2:
        case 3:
            read_ack(r, f);
            break;
        case 4:
            f.id = r.varint();
            f.value = r.varint();
            f.offset = r.varint();
            break;
        case 5:
        case 0x11:
        case 0x15:
            f.id = r.varint();
            f.value = r.varint();
            break;
        case 6:
            f.offset = r.varint();
            f.data = r.vector();
            if (f.data.size() > maximum - f.offset)
            {
                throw error(7, "QUIC CRYPTO offset overflow");
            }
            break;
        case 7:
            f.token = r.vector();
            if (f.token.empty())
            {
                throw error(7, "empty NEW_TOKEN");
            }
            break;
        case 0x10:
        case 0x12:
        case 0x13:
        case 0x14:
        case 0x16:
        case 0x17:
        case path_cids_blocked:
        case path_status_available:
        case path_status_backup:
        case path_abandon:
        case path_retire_cid:
        case 0x19:
            f.value = r.varint();
            break;
        case path_new_cid:
        case 0x18:
            f.id = r.varint();
            f.value = r.varint();
            f.data = r.take(r.integer(1));
            f.token = r.take(16);
            if (f.data.empty() || f.data.size() > 20)
            {
                throw error(7, "invalid NEW_CONNECTION_ID length");
            }
            if (f.value > f.id)
            {
                throw error(7, "invalid retire_prior_to"); // RFC 9000, Section 19.15: FRAME_ENCODING_ERROR
            }
            break;
        case 0x30:
        case 0x31:
        {
            auto before = r.rest.size();
            f.data = f.type == 0x31 ? r.vector() : r.take(before);
            f.value = 1 + before - r.rest.size(); // Entire frame, including the encoded length.
            break;
        }
        case 0x1a:
        case 0x1b:
            f.data = r.take(8);
            break;
        case 0x1c:
        case 0x1d:
            f.value = r.varint();
            if (f.type == 0x1c)
            {
                f.id = r.varint();
            }
            f.data = r.vector();
            break;
        default:
            throw error(7, "unknown QUIC frame type");
    }
    return f;
}
} // namespace pace::quic::wire
