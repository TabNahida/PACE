#include "quic/native/frames.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace pace::quic::wire
{
namespace
{
void check_end(std::uint64_t offset, bytes data, const char* reason)
{
    if (data.size() > maximum - offset)
    {
        throw error(7, reason);
    }
}
} // namespace

padding_frame padding_frame::read(reader& r, std::uint64_t)
{
    // PADDING often fills the rest of a datagram. Skip whole zero blocks,
    // then stop at the exact byte of the next frame, even on unaligned input.
    constexpr std::array<std::byte, 32> zero{};
    const auto size = r.rest.size();
    while (r.rest.size() >= zero.size() && std::memcmp(r.rest.data(), zero.data(), zero.size()) == 0)
    {
        r.rest = r.rest.subspan(zero.size());
    }
    const auto end = std::ranges::find_if(r.rest, [](auto b) { return b != std::byte{0}; });
    r.rest = r.rest.subspan(static_cast<std::size_t>(end - r.rest.begin()));
    return {1 + (size - r.rest.size())};
}

void padding_frame::write(buffer& out) const
{
    out.insert(out.end(), length, std::byte{0});
}

ping_frame ping_frame::read(reader&, std::uint64_t)
{
    return {};
}

void ping_frame::write(buffer& out) const
{
    varint(out, first);
}

void ack_frame::read_body(reader& r, bool with_ecn)
{
    auto largest = r.varint();
    delay = r.varint();
    const auto count = r.varint();
    for (std::uint64_t i = 0;; ++i)
    {
        const auto length = r.varint();
        if (length > largest)
        {
            throw error(7, "QUIC ACK range underflow");
        }
        const auto first = largest - length;
        ranges.push_back({first, largest});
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
    if (with_ecn)
    {
        ecn_counts counts{};
        for (auto& value : counts)
        {
            value = r.varint();
        }
        ecn = counts;
    }
}

void ack_frame::write_body(buffer& out) const
{
    varint(out, ranges.front().last);
    varint(out, delay);
    varint(out, ranges.size() - 1);
    varint(out, ranges.front().last - ranges.front().first);
    for (std::size_t i = 1; i < ranges.size(); ++i)
    {
        varint(out, ranges[i - 1].first - ranges[i].last - 2);
        varint(out, ranges[i].last - ranges[i].first);
    }
    if (ecn)
    {
        for (auto count : *ecn)
        {
            varint(out, count);
        }
    }
}

ack_frame ack_frame::read(reader& r, std::uint64_t type)
{
    ack_frame f;
    f.read_body(r, type == last);
    return f;
}

void ack_frame::write(buffer& out) const
{
    varint(out, ecn ? last : first);
    write_body(out);
}

reset_stream_frame reset_stream_frame::read(reader& r, std::uint64_t)
{
    reset_stream_frame f;
    f.stream_id = r.varint();
    f.error = r.varint();
    f.final_size = r.varint();
    return f;
}

void reset_stream_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, stream_id);
    varint(out, error);
    varint(out, final_size);
}

stop_sending_frame stop_sending_frame::read(reader& r, std::uint64_t)
{
    stop_sending_frame f;
    f.stream_id = r.varint();
    f.error = r.varint();
    return f;
}

void stop_sending_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, stream_id);
    varint(out, error);
}

crypto_frame crypto_frame::read(reader& r, std::uint64_t)
{
    crypto_frame f;
    f.offset = r.varint();
    f.data = r.vector();
    check_end(f.offset, f.data, "QUIC CRYPTO offset overflow");
    return f;
}

void crypto_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, offset);
    vector(out, data);
}

new_token_frame new_token_frame::read(reader& r, std::uint64_t)
{
    new_token_frame f{r.vector()};
    if (f.token.empty())
    {
        throw error(7, "empty NEW_TOKEN");
    }
    return f;
}

void new_token_frame::write(buffer& out) const
{
    varint(out, first);
    vector(out, token);
}

stream_frame stream_frame::read(reader& r, std::uint64_t type)
{
    stream_frame f;
    f.stream_id = r.varint();
    f.fin = (type & 1) != 0;
    f.offset = (type & 4) != 0 ? r.varint() : 0;
    f.data = (type & 2) != 0 ? r.vector() : r.take(r.rest.size());
    check_end(f.offset, f.data, "QUIC stream offset overflow");
    return f;
}

void stream_frame::write_header(
    buffer& out,
    std::uint64_t stream_id,
    std::uint64_t offset,
    std::uint64_t length,
    bool fin
)
{
    varint(out, fin ? 0x0f : 0x0e);
    varint(out, stream_id);
    varint(out, offset);
    varint(out, length);
}

void stream_frame::write_header(
    std::span<std::byte> out,
    std::uint64_t stream_id,
    std::uint64_t offset,
    std::uint64_t length,
    bool fin
)
{
    if ((stream_id | offset | length) > maximum || out.size() != header_size(stream_id, offset, length))
    {
        throw std::length_error("invalid QUIC STREAM header size");
    }
    auto next = out.begin();
    *next++ = fin ? std::byte{0x0f} : std::byte{0x0e};
    const auto put = [&](std::uint64_t value)
    {
        // A constant byte count lets each width compile to one unaligned
        // network-order store, without revisiting the first byte for the tag.
        const auto emit = [&](auto tagged)
        {
            for (auto i = sizeof(tagged); i; --i)
            {
                *next++ = static_cast<std::byte>(tagged >> (8 * (i - 1)));
            }
        };
        switch (varint_width(value))
        {
            case 1:
                emit(static_cast<std::uint8_t>(value));
                break;
            case 2:
                emit(static_cast<std::uint16_t>(value | 0x4000));
                break;
            case 4:
                emit(static_cast<std::uint32_t>(value | 0x80000000U));
                break;
            default:
                emit(value | (std::uint64_t{3} << 62));
                break;
        }
    };
    put(stream_id);
    put(offset);
    put(length);
}

void stream_frame::write(buffer& out) const
{
    write_header(out, stream_id, offset, data.size(), fin);
    append(out, data);
}

max_data_frame max_data_frame::read(reader& r, std::uint64_t)
{
    return {r.varint()};
}

void max_data_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, maximum);
}

max_stream_data_frame max_stream_data_frame::read(reader& r, std::uint64_t)
{
    max_stream_data_frame f;
    f.stream_id = r.varint();
    f.maximum = r.varint();
    return f;
}

void max_stream_data_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, stream_id);
    varint(out, maximum);
}

max_streams_frame max_streams_frame::read(reader& r, std::uint64_t type)
{
    return {r.varint(), type == last};
}

void max_streams_frame::write(buffer& out) const
{
    varint(out, unidirectional ? last : first);
    varint(out, maximum);
}

data_blocked_frame data_blocked_frame::read(reader& r, std::uint64_t)
{
    return {r.varint()};
}

void data_blocked_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, limit);
}

stream_data_blocked_frame stream_data_blocked_frame::read(reader& r, std::uint64_t)
{
    stream_data_blocked_frame f;
    f.stream_id = r.varint();
    f.limit = r.varint();
    return f;
}

void stream_data_blocked_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, stream_id);
    varint(out, limit);
}

streams_blocked_frame streams_blocked_frame::read(reader& r, std::uint64_t type)
{
    return {r.varint(), type == last};
}

void streams_blocked_frame::write(buffer& out) const
{
    varint(out, unidirectional ? last : first);
    varint(out, limit);
}

void new_connection_id_frame::read_body(reader& r)
{
    sequence = r.varint();
    retire_prior_to = r.varint();
    connection_id = r.take(r.integer(1));
    reset_token = r.take(16);
    if (connection_id.empty() || connection_id.size() > 20)
    {
        throw error(7, "invalid NEW_CONNECTION_ID length");
    }
    if (retire_prior_to > sequence)
    {
        throw error(7, "invalid retire_prior_to"); // RFC 9000, Section 19.15: FRAME_ENCODING_ERROR
    }
}

void new_connection_id_frame::write_body(buffer& out) const
{
    varint(out, sequence);
    varint(out, retire_prior_to);
    integer(out, 1, connection_id.size());
    append(out, connection_id);
    append(out, reset_token);
}

new_connection_id_frame new_connection_id_frame::read(reader& r, std::uint64_t)
{
    new_connection_id_frame f;
    f.read_body(r);
    return f;
}

void new_connection_id_frame::write(buffer& out) const
{
    varint(out, first);
    write_body(out);
}

retire_connection_id_frame retire_connection_id_frame::read(reader& r, std::uint64_t)
{
    return {r.varint()};
}

void retire_connection_id_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, sequence);
}

path_challenge_frame path_challenge_frame::read(reader& r, std::uint64_t)
{
    return {r.take(8)};
}

void path_challenge_frame::write(buffer& out) const
{
    varint(out, first);
    append(out, data);
}

path_response_frame path_response_frame::read(reader& r, std::uint64_t)
{
    return {r.take(8)};
}

void path_response_frame::write(buffer& out) const
{
    varint(out, first);
    append(out, data);
}

connection_close_frame connection_close_frame::read(reader& r, std::uint64_t type)
{
    connection_close_frame f;
    f.application = type == last;
    f.error = r.varint();
    if (!f.application)
    {
        f.frame_type = r.varint();
    }
    f.reason = r.vector();
    return f;
}

void connection_close_frame::write(buffer& out) const
{
    varint(out, application ? last : first);
    varint(out, error);
    if (!application)
    {
        varint(out, frame_type);
    }
    vector(out, reason);
}

handshake_done_frame handshake_done_frame::read(reader&, std::uint64_t)
{
    return {};
}

void handshake_done_frame::write(buffer& out) const
{
    varint(out, first);
}

datagram_frame datagram_frame::read(reader& r, std::uint64_t type)
{
    datagram_frame f;
    f.length = type == last;
    const auto before = r.rest.size();
    f.data = f.length ? r.vector() : r.take(before);
    f.size = 1 + before - r.rest.size();
    return f;
}

void datagram_frame::write(buffer& out) const
{
    varint(out, length ? last : first);
    if (length)
    {
        vector(out, data);
    }
    else
    {
        append(out, data);
    }
}

path_ack_frame path_ack_frame::read(reader& r, std::uint64_t type)
{
    path_ack_frame f;
    f.path_id = r.varint();
    f.ack.read_body(r, type == last);
    return f;
}

void path_ack_frame::write(buffer& out) const
{
    varint(out, ack.ecn ? last : first);
    varint(out, path_id);
    ack.write_body(out);
}

path_abandon_frame path_abandon_frame::read(reader& r, std::uint64_t)
{
    path_abandon_frame f;
    f.path_id = r.varint();
    f.error = r.varint();
    return f;
}

void path_abandon_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, path_id);
    varint(out, error);
}

path_status_frame path_status_frame::read(reader& r, std::uint64_t type)
{
    path_status_frame f;
    f.path_id = r.varint();
    f.sequence = r.varint();
    f.backup = type == path_status_backup;
    return f;
}

void path_status_frame::write(buffer& out) const
{
    varint(out, backup ? path_status_backup : path_status_available);
    varint(out, path_id);
    varint(out, sequence);
}

path_new_connection_id_frame path_new_connection_id_frame::read(reader& r, std::uint64_t)
{
    path_new_connection_id_frame f;
    f.path_id = r.varint();
    f.id.read_body(r);
    return f;
}

void path_new_connection_id_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, path_id);
    id.write_body(out);
}

path_retire_connection_id_frame path_retire_connection_id_frame::read(reader& r, std::uint64_t)
{
    path_retire_connection_id_frame f;
    f.path_id = r.varint();
    f.retire.sequence = r.varint();
    return f;
}

void path_retire_connection_id_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, path_id);
    varint(out, retire.sequence);
}

max_path_id_frame max_path_id_frame::read(reader& r, std::uint64_t)
{
    return {r.varint()};
}

void max_path_id_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, maximum);
}

paths_blocked_frame paths_blocked_frame::read(reader& r, std::uint64_t)
{
    return {r.varint()};
}

void paths_blocked_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, maximum);
}

path_cids_blocked_frame path_cids_blocked_frame::read(reader& r, std::uint64_t)
{
    path_cids_blocked_frame f;
    f.path_id = r.varint();
    f.next_sequence = r.varint();
    return f;
}

void path_cids_blocked_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, path_id);
    varint(out, next_sequence);
}

reset_stream_at_frame reset_stream_at_frame::read(reader& r, std::uint64_t)
{
    reset_stream_at_frame f;
    f.stream_id = r.varint();
    f.error = r.varint();
    f.final_size = r.varint();
    f.reliable_size = r.varint();
    if (f.reliable_size > f.final_size)
    {
        throw wire::error(7, "QUIC RESET_STREAM_AT reliable size beyond its final size");
    }
    return f;
}

void reset_stream_at_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, stream_id);
    varint(out, error);
    varint(out, final_size);
    varint(out, reliable_size);
}

ack_frequency_frame ack_frequency_frame::read(reader& r, std::uint64_t)
{
    ack_frequency_frame f;
    f.sequence = r.varint();
    f.threshold = r.varint();
    f.max_delay = r.varint();
    f.reordering = r.varint();
    return f;
}

void ack_frequency_frame::write(buffer& out) const
{
    varint(out, first);
    varint(out, sequence);
    varint(out, threshold);
    varint(out, max_delay);
    varint(out, reordering);
}

immediate_ack_frame immediate_ack_frame::read(reader&, std::uint64_t)
{
    return {};
}

void immediate_ack_frame::write(buffer& out) const
{
    varint(out, first);
}

namespace
{
// How read_frame handles one frame type: checked against the packet type, then parsed.
struct frame_reader
{
    bool (*permitted)(kind, std::uint64_t);
    frame (*read)(reader&, std::uint64_t);
};

template <class T>
constexpr frame_reader reader_for{
    &T::permitted,
    [](reader& r, std::uint64_t type) -> frame { return T::read(r, type); }
};

constexpr std::size_t short_types = 64; // Frame types with a one-byte encoding.

template <class T>
constexpr void add_short(std::array<const frame_reader*, short_types>& table)
{
    constexpr auto last = std::min<std::uint64_t>(T::last, short_types - 1);
    for (auto type = T::first; type <= last; ++type)
    {
        table[type] = &reader_for<T>;
    }
}

// The readers of one-byte frame types, indexed by type, built from the alternatives of `frame`.
template <std::size_t... index>
consteval std::array<const frame_reader*, short_types> short_readers(std::index_sequence<index...>)
{
    std::array<const frame_reader*, short_types> table{};
    (add_short<std::variant_alternative_t<index, frame>>(table), ...);
    return table;
}

using frame_indices = std::make_index_sequence<std::variant_size_v<frame>>;
constexpr auto short_table = short_readers(frame_indices{});

template <class T>
bool find_long(std::uint64_t type, const frame_reader*& found)
{
    if (T::last >= short_types && T::first <= type && type <= T::last)
    {
        found = &reader_for<T>;
        return true;
    }
    return false;
}

template <std::size_t... index>
const frame_reader* long_reader(std::uint64_t type, std::index_sequence<index...>)
{
    const frame_reader* found = nullptr;
    (void)(find_long<std::variant_alternative_t<index, frame>>(type, found) || ...);
    return found;
}
} // namespace

frame read_frame(reader& r, kind level)
{
    const auto before = r.rest.size();
    const auto type = r.varint();
    if (before - r.rest.size() != varint_width(type))
    {
        throw error(7, "nonminimal QUIC frame type");
    }
    const auto* entry = type < short_types ? short_table[type] : long_reader(type, frame_indices{});
    if (!entry)
    {
        // Where the packet type admits frames beyond the handshake ones, an unknown type is a FRAME_ENCODING_ERROR.
        if (level == kind::application || level == kind::early)
        {
            throw error(7, "unknown QUIC frame type");
        }
        throw error(10, "QUIC frame at invalid level");
    }
    if (!entry->permitted(level, type))
    {
        throw error(10, "QUIC frame at invalid level");
    }
    return entry->read(r, type);
}

buffer encode(const frame& f)
{
    return std::visit([](const auto& typed) { return encode(typed); }, f);
}

bool covers(const frame& f, std::uint64_t type)
{
    return std::visit(
        [&](const auto& typed)
        {
            using alternative = std::decay_t<decltype(typed)>;
            return alternative::first <= type && type <= alternative::last;
        },
        f
    );
}

bool ack_eliciting(const frame& f)
{
    return std::visit([](const auto& typed) { return std::decay_t<decltype(typed)>::ack_eliciting; }, f);
}

bool probing(const frame& f)
{
    return std::visit([](const auto& typed) { return std::decay_t<decltype(typed)>::probing; }, f);
}
} // namespace pace::quic::wire
