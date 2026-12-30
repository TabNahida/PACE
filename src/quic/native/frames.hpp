#pragma once
#include "quic/native/wire.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

// QUIC frames, one type per frame (RFC 9000 Section 19, RFC 9221 DATAGRAM, RFC 10069 multipath,
// draft-ietf-quic-ack-frequency, draft-ietf-quic-reliable-stream-reset).
//
// Each frame type T provides:
//   static constexpr std::uint64_t first, last   the frame type codes it covers;
//   static constexpr bool ack_eliciting          whether it elicits an ACK (RFC 9002, Section 2);
//   static constexpr bool probing                whether it is a probing frame (RFC 9000, Section 9.1);
//   static bool permitted(kind, std::uint64_t)   whether it may appear in a packet of that kind (RFC 9000, Table 3);
//   static T read(reader&, std::uint64_t type)   its fields, after the frame type;
//   void write(buffer&) const                    the whole frame, frame type included.
// Adding a frame type means adding such a type to `frame` below and a handler for it to the connection; the parser,
// the encoder and the dispatch need no change.
namespace pace::quic::wire
{
using ecn_counts = std::array<std::uint64_t, 3>; // ACK_ECN order: ECT(0), ECT(1), CE.

namespace levels
{
// PADDING, PING and the transport CONNECTION_CLOSE: every packet type.
constexpr bool any(kind, std::uint64_t)
{
    return true;
}

// ACK and CRYPTO: Initial, Handshake and 1-RTT.
constexpr bool not_early(kind level, std::uint64_t)
{
    return level != kind::early;
}

// Stream, flow-control and connection-ID frames: 0-RTT and 1-RTT.
constexpr bool zero_or_one_rtt(kind level, std::uint64_t)
{
    return level == kind::application || level == kind::early;
}

// NEW_TOKEN, PATH_RESPONSE, HANDSHAKE_DONE and the multipath frames: 1-RTT only.
constexpr bool one_rtt(kind level, std::uint64_t)
{
    return level == kind::application;
}
} // namespace levels

struct padding_frame
{
    static constexpr std::uint64_t first = 0x00, last = 0x00;
    static constexpr bool ack_eliciting = false, probing = true;
    // A run of PADDING frames, read as one: the zero bytes, the first frame type included.
    std::size_t length = 1;

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::any(level, type);
    }

    static padding_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct ping_frame
{
    static constexpr std::uint64_t first = 0x01, last = 0x01;
    static constexpr bool ack_eliciting = true, probing = false;

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::any(level, type);
    }

    static ping_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct ack_frame
{
    static constexpr std::uint64_t first = 0x02, last = 0x03;
    static constexpr bool ack_eliciting = false, probing = false;
    // ACK Delay, in units of 2^ack_delay_exponent microseconds.
    std::uint64_t delay{};
    // Acknowledged packet numbers, largest range first.
    std::vector<range> ranges{};
    // The counts of an ACK frame with ECN counts (0x03).
    std::optional<ecn_counts> ecn{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::not_early(level, type);
    }

    static ack_frame read(reader&, std::uint64_t);
    void write(buffer&) const;

    std::uint64_t largest() const
    {
        return ranges.front().last;
    }

    // The fields after the frame type, which PATH_ACK shares.
    void read_body(reader&, bool with_ecn);
    void write_body(buffer&) const;
};

struct reset_stream_frame
{
    static constexpr std::uint64_t first = 0x04, last = 0x04;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t stream_id{}, error{}, final_size{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static reset_stream_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct stop_sending_frame
{
    static constexpr std::uint64_t first = 0x05, last = 0x05;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t stream_id{}, error{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static stop_sending_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct crypto_frame
{
    static constexpr std::uint64_t first = 0x06, last = 0x06;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t offset{};
    bytes data{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::not_early(level, type);
    }

    static crypto_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct new_token_frame
{
    static constexpr std::uint64_t first = 0x07, last = 0x07;
    static constexpr bool ack_eliciting = true, probing = false;
    bytes token{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static new_token_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct stream_frame
{
    static constexpr std::uint64_t first = 0x08, last = 0x0f;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t stream_id{}, offset{};
    bytes data{};
    bool fin{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static stream_frame read(reader&, std::uint64_t);
    // Always with the Offset and Length fields, so that frames of one stream have predictable sizes.
    void write(buffer&) const;

    static constexpr std::uint8_t header_size(std::uint64_t stream_id, std::uint64_t offset, std::uint64_t length)
    {
        return static_cast<std::uint8_t>(1 + varint_width(stream_id) + varint_width(offset) + varint_width(length));
    }

    // The fixed-size destination is exactly the space reserved for this header in a packet.
    static void write_header(
        std::span<std::byte> out,
        std::uint64_t stream_id,
        std::uint64_t offset,
        std::uint64_t length,
        bool fin
    );
    // The frame up to its data, for a STREAM frame of `length` bytes.
    static void write_header(buffer&, std::uint64_t stream_id, std::uint64_t offset, std::uint64_t length, bool fin);
};

struct max_data_frame
{
    static constexpr std::uint64_t first = 0x10, last = 0x10;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t maximum{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static max_data_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct max_stream_data_frame
{
    static constexpr std::uint64_t first = 0x11, last = 0x11;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t stream_id{}, maximum{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static max_stream_data_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct max_streams_frame
{
    static constexpr std::uint64_t first = 0x12, last = 0x13;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t maximum{};
    bool unidirectional{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static max_streams_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct data_blocked_frame
{
    static constexpr std::uint64_t first = 0x14, last = 0x14;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t limit{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static data_blocked_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct stream_data_blocked_frame
{
    static constexpr std::uint64_t first = 0x15, last = 0x15;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t stream_id{}, limit{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static stream_data_blocked_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct streams_blocked_frame
{
    static constexpr std::uint64_t first = 0x16, last = 0x17;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t limit{};
    bool unidirectional{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static streams_blocked_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct new_connection_id_frame
{
    static constexpr std::uint64_t first = 0x18, last = 0x18;
    static constexpr bool ack_eliciting = true, probing = true;
    std::uint64_t sequence{}, retire_prior_to{};
    bytes connection_id{}, reset_token{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static new_connection_id_frame read(reader&, std::uint64_t);
    void write(buffer&) const;

    // The fields after the frame type, which PATH_NEW_CONNECTION_ID shares.
    void read_body(reader&);
    void write_body(buffer&) const;
};

struct retire_connection_id_frame
{
    static constexpr std::uint64_t first = 0x19, last = 0x19;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t sequence{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static retire_connection_id_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct path_challenge_frame
{
    static constexpr std::uint64_t first = 0x1a, last = 0x1a;
    static constexpr bool ack_eliciting = true, probing = true;
    bytes data{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static path_challenge_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct path_response_frame
{
    static constexpr std::uint64_t first = 0x1b, last = 0x1b;
    static constexpr bool ack_eliciting = true, probing = true;
    bytes data{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_response_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct connection_close_frame
{
    static constexpr std::uint64_t first = 0x1c, last = 0x1d;
    static constexpr bool ack_eliciting = false, probing = false;
    std::uint64_t error{};
    // The frame type that caused the error; transport closes only.
    std::uint64_t frame_type{};
    bytes reason{};
    // An application close (0x1d) rather than a transport one (0x1c).
    bool application{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return type == 0x1c ? levels::any(level, type) : levels::zero_or_one_rtt(level, type);
    }

    static connection_close_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct handshake_done_frame
{
    static constexpr std::uint64_t first = 0x1e, last = 0x1e;
    static constexpr bool ack_eliciting = true, probing = false;

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static handshake_done_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

// RFC 9221.
struct datagram_frame
{
    static constexpr std::uint64_t first = 0x30, last = 0x31;
    static constexpr bool ack_eliciting = true, probing = false;
    bytes data{};
    // Whether the frame carries a Length field (0x31); without one it runs to the end of the packet.
    bool length{};
    // The whole frame, frame type and Length included, as max_datagram_frame_size counts it.
    std::uint64_t size{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static datagram_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

constexpr std::uint64_t path_ack = 0x3e, path_ack_ecn = 0x3f, path_abandon = 0x3e75, path_status_backup = 0x3e76,
                        path_status_available = 0x3e77, path_new_cid = 0x3e78, path_retire_cid = 0x3e79,
                        max_path_id = 0x3e7a, paths_blocked = 0x3e7b, path_cids_blocked = 0x3e7c;

constexpr bool multipath_frame(std::uint64_t type)
{
    return type == path_ack || type == path_ack_ecn || (type >= path_abandon && type <= path_cids_blocked);
}

// RFC 10069. A frame that names a path carries `path_id`; path ID 0 is the path the handshake used.
struct path_ack_frame
{
    static constexpr std::uint64_t first = path_ack, last = path_ack_ecn;
    static constexpr bool ack_eliciting = false, probing = false;
    std::uint64_t path_id{};
    ack_frame ack{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_ack_frame read(reader&, std::uint64_t);
    void write(buffer&) const;

    // The frame that means the same for path 0.
    const ack_frame& single_path() const
    {
        return ack;
    }
};

struct path_abandon_frame
{
    static constexpr std::uint64_t first = path_abandon, last = path_abandon;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t path_id{}, error{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_abandon_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

// PATH_STATUS_BACKUP and PATH_STATUS_AVAILABLE.
struct path_status_frame
{
    static constexpr std::uint64_t first = path_status_backup, last = path_status_available;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t path_id{}, sequence{};
    bool backup{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_status_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct path_new_connection_id_frame
{
    static constexpr std::uint64_t first = path_new_cid, last = path_new_cid;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t path_id{};
    new_connection_id_frame id{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_new_connection_id_frame read(reader&, std::uint64_t);
    void write(buffer&) const;

    // The frame that means the same for path 0.
    const new_connection_id_frame& single_path() const
    {
        return id;
    }
};

struct path_retire_connection_id_frame
{
    static constexpr std::uint64_t first = path_retire_cid, last = path_retire_cid;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t path_id{};
    retire_connection_id_frame retire{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_retire_connection_id_frame read(reader&, std::uint64_t);
    void write(buffer&) const;

    // The frame that means the same for path 0.
    const retire_connection_id_frame& single_path() const
    {
        return retire;
    }
};

struct max_path_id_frame
{
    static constexpr std::uint64_t first = max_path_id, last = max_path_id;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t maximum{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static max_path_id_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct paths_blocked_frame
{
    static constexpr std::uint64_t first = paths_blocked, last = paths_blocked;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t maximum{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static paths_blocked_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

struct path_cids_blocked_frame
{
    static constexpr std::uint64_t first = path_cids_blocked, last = path_cids_blocked;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t path_id{}, next_sequence{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static path_cids_blocked_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

// draft-ietf-quic-reliable-stream-reset-11, Section 4: RESET_STREAM that still delivers the first `reliable_size`
// bytes. A Reliable Size above the Final Size is a FRAME_ENCODING_ERROR.
struct reset_stream_at_frame
{
    static constexpr std::uint64_t first = 0x24, last = 0x24;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t stream_id{}, error{}, final_size{}, reliable_size{};

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::zero_or_one_rtt(level, type);
    }

    static reset_stream_at_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

// draft-ietf-quic-ack-frequency-14, Section 4: asks the peer to change how often it acknowledges. Its frame type is
// still provisional.
struct ack_frequency_frame
{
    static constexpr std::uint64_t first = 0xaf, last = 0xaf;
    static constexpr bool ack_eliciting = true, probing = false;
    std::uint64_t sequence{};
    // The peer acknowledges once it holds more unacknowledged ack-eliciting packets than this.
    std::uint64_t threshold{};
    // Requested Max Ack Delay, in microseconds.
    std::uint64_t max_delay{};
    // The out-of-order distance that triggers an immediate acknowledgement; 0 never does.
    std::uint64_t reordering{};

    // Not in 0-RTT (Section 4); a handshake packet cannot carry it either.
    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static ack_frequency_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

// draft-ietf-quic-ack-frequency-14, Section 5: asks the peer to acknowledge at once.
struct immediate_ack_frame
{
    static constexpr std::uint64_t first = 0x1f, last = 0x1f;
    static constexpr bool ack_eliciting = true, probing = false;

    static constexpr bool permitted(kind level, std::uint64_t type)
    {
        return levels::one_rtt(level, type);
    }

    static immediate_ack_frame read(reader&, std::uint64_t);
    void write(buffer&) const;
};

using frame = std::variant<
    padding_frame,
    ping_frame,
    ack_frame,
    reset_stream_frame,
    stop_sending_frame,
    crypto_frame,
    new_token_frame,
    stream_frame,
    max_data_frame,
    max_stream_data_frame,
    max_streams_frame,
    data_blocked_frame,
    stream_data_blocked_frame,
    streams_blocked_frame,
    new_connection_id_frame,
    retire_connection_id_frame,
    path_challenge_frame,
    path_response_frame,
    connection_close_frame,
    handshake_done_frame,
    datagram_frame,
    path_ack_frame,
    path_abandon_frame,
    path_status_frame,
    path_new_connection_id_frame,
    path_retire_connection_id_frame,
    max_path_id_frame,
    paths_blocked_frame,
    path_cids_blocked_frame,
    ack_frequency_frame,
    immediate_ack_frame,
    reset_stream_at_frame>;

// One frame from a packet of kind `level`. Throws wire::error with FRAME_ENCODING_ERROR for a malformed or unknown
// frame and PROTOCOL_VIOLATION for a frame the packet type does not allow.
frame read_frame(reader&, kind level);

template <class T>
concept frame_type = requires(const T& f, buffer& out) {
    { T::first } -> std::convertible_to<std::uint64_t>;
    f.write(out);
};

// The RFC 10069 frame types.
template <class T>
constexpr bool is_multipath = multipath_frame(T::first);

template <frame_type T>
buffer encode(const T& f)
{
    buffer out;
    f.write(out);
    return out;
}

buffer encode(const frame&);
// Whether `type` is a frame type code of the alternative `f` holds.
bool covers(const frame& f, std::uint64_t type);
bool ack_eliciting(const frame&);
bool probing(const frame&);
} // namespace pace::quic::wire
