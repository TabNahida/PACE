#include "quic/native/wire.hpp"

#include <algorithm>
#include <set>

namespace pace::quic::wire
{
namespace
{
void field(buffer& out, std::uint64_t id, bytes value)
{
    varint(out, id);
    vector(out, value);
}

void number(buffer& out, std::uint64_t id, std::uint64_t value)
{
    buffer data;
    varint(data, value);
    field(out, id, data);
}

std::uint64_t numeric(bytes data)
{
    reader r{data};
    auto n = r.varint();
    if (!r.rest.empty())
    {
        throw error(8, "invalid numeric transport parameter");
    }
    return n;
}

buffer cid(bytes data)
{
    if (data.size() > 20)
    {
        throw error(8, "invalid CID transport parameter");
    }
    return {data.begin(), data.end()};
}
} // namespace

buffer parameters::encode() const
{
    buffer out;
    if (original)
    {
        field(out, 0, *original);
    }
    if (reset)
    {
        field(out, 2, *reset);
    }
    if (initial)
    {
        field(out, 15, *initial);
    }
    if (retry)
    {
        field(out, 16, *retry);
    }
    if (initial_max_path_id)
    {
        number(out, 0x3e, *initial_max_path_id);
    }
    if (preferred)
    {
        buffer data;
        append(data, preferred->ipv4);
        integer(data, 2, preferred->port4);
        append(data, preferred->ipv6);
        integer(data, 2, preferred->port6);
        integer(data, 1, preferred->cid.size());
        append(data, preferred->cid);
        append(data, preferred->token);
        field(out, 13, data);
    }
    number(out, 1, idle);
    number(out, 3, max_udp);
    number(out, 4, max_data);
    number(out, 5, bidi_local);
    number(out, 6, bidi_remote);
    number(out, 7, uni);
    number(out, 8, max_bidi);
    number(out, 9, max_uni);
    number(out, 10, ack_exponent);
    number(out, 11, ack_delay);
    number(out, 14, cid_limit);
    if (max_datagram_frame_size)
    {
        number(out, 0x20, *max_datagram_frame_size);
    }
    if (min_ack_delay)
    {
        number(out, min_ack_delay_parameter, *min_ack_delay);
    }
    if (reset_stream_at)
    {
        field(out, reset_stream_at_parameter, {});
    }
    if (disable_migration)
    {
        field(out, 12, {});
    }
    if (grease)
    {
        field(out, 0x2ab2, {});
    }
    if (chosen)
    {
        buffer info;
        integer(info, 4, chosen);
        for (auto version : versions)
        {
            integer(info, 4, version);
        }
        field(out, 17, info);
    }
    return out;
}

parameters parameters::decode(bytes input, bool from_server)
{
    parameters p;
    std::set<std::uint64_t> seen;
    reader r{input};
    try
    {
        while (!r.rest.empty())
        {
            auto id = r.varint();
            auto data = r.vector();
            if (!seen.insert(id).second || (!from_server && (id == 0 || id == 2 || id == 13 || id == 16)))
            {
                throw error(8, "duplicate or forbidden QUIC transport parameter");
            }
            switch (id)
            {
                case 0:
                    p.original = cid(data);
                    break;
                case 1:
                    p.idle = numeric(data);
                    break;
                case 2:
                    if (data.size() != 16)
                    {
                        throw error(8, "invalid stateless reset token");
                    }
                    p.reset.emplace(data.begin(), data.end());
                    break;
                case 3:
                    p.max_udp = numeric(data);
                    break;
                case 4:
                    p.max_data = numeric(data);
                    break;
                case 5:
                    p.bidi_local = numeric(data);
                    break;
                case 6:
                    p.bidi_remote = numeric(data);
                    break;
                case 7:
                    p.uni = numeric(data);
                    break;
                case 8:
                    p.max_bidi = numeric(data);
                    break;
                case 9:
                    p.max_uni = numeric(data);
                    break;
                case 10:
                    p.ack_exponent = numeric(data);
                    break;
                case 11:
                    p.ack_delay = numeric(data);
                    break;
                case 12:
                case 0x2ab2:
                    if (!data.empty())
                    {
                        throw error(8, "invalid empty transport parameter");
                    }
                    if (id == 0x2ab2)
                    {
                        p.grease = true;
                    }
                    else
                    {
                        p.disable_migration = true;
                    }
                    break;
                case 13:
                {
                    reader address{data};
                    auto& preferred = p.preferred.emplace();
                    std::ranges::copy(address.take(4), preferred.ipv4.begin());
                    preferred.port4 = static_cast<std::uint16_t>(address.integer(2));
                    std::ranges::copy(address.take(16), preferred.ipv6.begin());
                    preferred.port6 = static_cast<std::uint16_t>(address.integer(2));
                    auto length = address.integer(1);
                    if (!length || length > 20 || address.rest.size() != length + 16)
                    {
                        throw error(8, "invalid preferred address");
                    }
                    auto id = address.take(length);
                    preferred.cid.assign(id.begin(), id.end());
                    preferred.token.assign(address.rest.begin(), address.rest.end());
                    break;
                }
                case 14:
                    p.cid_limit = numeric(data);
                    break;
                case 15:
                    p.initial = cid(data);
                    break;
                case 16:
                    p.retry = cid(data);
                    break;
                case 0x3e:
                {
                    auto limit = numeric(data);
                    if (limit > UINT32_MAX)
                    {
                        throw error(8, "invalid initial_max_path_id");
                    }
                    p.initial_max_path_id = static_cast<std::uint32_t>(limit);
                    break;
                }
                case 0x20:
                    p.max_datagram_frame_size = numeric(data);
                    break;
                case min_ack_delay_parameter:
                    p.min_ack_delay = numeric(data);
                    break;
                case reset_stream_at_parameter:
                    if (!data.empty())
                    {
                        throw error(8, "non-empty reset_stream_at transport parameter");
                    }
                    p.reset_stream_at = true;
                    break;
                case 17:
                {
                    reader versions{data};
                    p.chosen = static_cast<std::uint32_t>(versions.integer(4));
                    if (!p.chosen || (!from_server && versions.rest.empty()))
                    {
                        throw error(8, "invalid version information");
                    }
                    while (!versions.rest.empty())
                    {
                        auto version = static_cast<std::uint32_t>(versions.integer(4));
                        if (!version)
                        {
                            throw error(8, "zero available QUIC version");
                        }
                        p.versions.push_back(version);
                    }
                    break;
                }
                default:
                    break;
            }
        }
    }
    catch (const error& e)
    {
        if (e.code == 7)
        {
            throw error(8, "truncated QUIC transport parameter");
        }
        throw;
    }
    if (!from_server && p.chosen && std::ranges::find(p.versions, p.chosen) == p.versions.end())
    {
        throw error(8, "chosen QUIC version missing from available versions");
    }
    if (p.cid_limit < 2 || p.max_udp < 1200 || p.ack_exponent > 20 || p.ack_delay >= 16384
        || p.max_bidi > (std::uint64_t{1} << 60)
        || p.max_uni > (std::uint64_t{1} << 60)
        // draft-ietf-quic-ack-frequency, Section 3: min_ack_delay, in microseconds, at most max_ack_delay.
        || (p.min_ack_delay && *p.min_ack_delay > p.ack_delay * 1000))
    {
        throw error(8, "QUIC transport parameter out of range");
    }
    return p;
}
} // namespace pace::quic::wire
