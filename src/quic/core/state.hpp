#pragma once
#include <pace/quic/connection.hpp>
#include "quic/core/body_slice.hpp"
#include "quic/core/datagram_queue.hpp"
#include "quic/core/packet_counts.hpp"
#include "quic/core/qlog.hpp"
#include "quic/core/sent_history.hpp"
#include "quic/core/stream_chunk.hpp"
#include "quic/core/stream_index.hpp"
#include "quic/core/stream_reference.hpp"
#include "quic/core/stream_signals.hpp"
#include "quic/native/frames.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

// The QUIC protocol core: connections and the endpoint that routes datagrams to them, as state machines without I/O.
// They take datagrams with their path, ECN mark and arrival address, timer expiries and application commands, and
// produce datagrams in the transmit queue of a local port, timer deadlines and events. Everything else (sockets,
// packet transforms, timers, coroutine wake-ups and the clock) belongs to the core_host that drives them:
// the transport engine (src/quic/transport) with sockets and an io_context, or a test simulator with a virtual clock.
namespace pace::quic::detail
{
using wire::as_uint;
using wire::buffer;
using wire::buffer_of;
using wire::bytes;
using wire::kind;
using wire::octets;
using clock = cc::clock;
using micros = std::chrono::microseconds;
using stamp = clock::time_point;
constexpr auto never = stamp::max();
// Reserve the longest CID for frames that can remain queued across a CID rotation.
constexpr std::size_t short_header_budget = 1 + 20 + 4 + 16;
constexpr std::size_t stream_frame_budget = 1 + 3 * 8;
constexpr std::uint32_t max_additional_paths = 8;
constexpr std::size_t base_mtu = 1200, segment = 960;
// The max_ack_delay this endpoint advertises, in milliseconds (RFC 9000's default).
constexpr std::uint64_t max_ack_delay = 25;

constexpr std::size_t ethernet_payload = 1472; // Largest UDP payload in a 1500-byte IPv4 packet.
constexpr std::size_t pacing_burst = 10 * base_mtu;
constexpr std::size_t pacing_batch_packets = 64;
constexpr std::uint64_t nanos_per_second = 1'000'000'000;

inline std::chrono::nanoseconds pacing_interval(std::size_t size, std::uint64_t rate)
{
    const auto scaled = size * nanos_per_second;
    return std::chrono::nanoseconds(scaled / rate + (scaled % rate != 0));
}

// A batch-capable writer can spend up to one timer tick of earned credit (RFC 9002, Section 7.7).
// Keep at most one native batch behind a stalled writer. The congestion window is checked separately.
inline std::size_t pacing_batch(std::uint64_t rate, std::uint64_t delivered, std::size_t mtu)
{
    return static_cast<std::size_t>(std::clamp<std::uint64_t>(
        std::min(rate / 1000, delivered),
        pacing_burst,
        pacing_batch_packets * std::min(mtu, ethernet_payload)
    ));
}

struct packet_pacing
{
    stamp next_send{};
    std::chrono::nanoseconds charge{};
};

inline packet_pacing pace_packet(
    stamp next,
    stamp now,
    std::size_t size,
    std::uint64_t rate,
    std::size_t burst = pacing_burst
)
{
    // A large window at a short RTT can put several datagrams in one nanosecond. Each packet still
    // costs at least one tick. Use the same resolution for idle credit, or a faster path earns a
    // smaller burst. Count small packets conservatively as a base MTU when bounding that credit.
    rate = std::clamp<std::uint64_t>(rate, 1, std::max(size, base_mtu) * nanos_per_second);
    const auto credit = std::chrono::nanoseconds((burst - std::min(size, burst)) * nanos_per_second / rate);
    // Above the cap the rounded-up interval was already one tick. Record
    // exactly the charge added here so a rejected packet can refund it.
    const auto charge = pacing_interval(size, rate);
    return {std::max(next, now - credit) + charge, charge};
}

struct packet_route;

// A pacing turn, its port queue and the writer run on one reactor.
// The backend borrows only bytes and addresses. Each slot can pin
// the route independently, including across partial sends and suspension.
class route_pin
{
    packet_route* value_{};

public:
    route_pin() = default;
    route_pin(const route_pin& other) noexcept;

    route_pin(route_pin&& other) noexcept
        : value_(std::exchange(other.value_, nullptr))
    {
    }

    ~route_pin();

    route_pin& operator=(const route_pin& other) noexcept
    {
        return *this = route_pin(other);
    }

    route_pin& operator=(route_pin&& other) noexcept
    {
        route_pin moved(std::move(other));
        std::swap(value_, moved.value_);
        return *this;
    }

    template <class... Args>
    static route_pin make(Args&&... args);

    const packet_route* operator->() const noexcept
    {
        return value_;
    }

    explicit operator bool() const noexcept
    {
        return value_ != nullptr;
    }

    std::size_t use_count() const noexcept;

    bool operator==(const route_pin&) const noexcept = default;
};

// One flush uses a single eligibility time. Only reuse the arithmetic:
// the controller is read after every send and the exact charge remains
// refundable on rejection, including for short and resized packets.
struct pacing_turn
{
    stamp time;
    std::size_t size{};
    std::uint64_t rate{};
    std::size_t burst{};
    packet_pacing earliest{};
    route_pin route{};
    std::size_t payload_limit = std::numeric_limits<std::size_t>::max();

    packet_pacing pace(stamp next, std::size_t length, std::uint64_t new_rate, std::size_t budget)
    {
        if (length != size || new_rate != rate || budget != burst)
        {
            size = length;
            rate = new_rate;
            burst = budget;
            earliest = pace_packet(stamp::min(), time, size, rate, burst);
        }
        return {std::max(next + earliest.charge, earliest.next_send), earliest.charge};
    }
};

enum class packet_probe : std::uint8_t
{
    none,
    mtu,
    pto,
    validation
};

struct mtu_discovery
{
    enum class phase
    {
        idle,
        base,
        search,
        complete
    };
    phase state = phase::idle;
    bool waiting_initial_flight{};
    std::size_t current = base_mtu, target = base_mtu, upper{}, ceiling{}, first_probe{}, ethernet{ethernet_payload};
    static constexpr unsigned max_probes = 3;
    std::optional<std::uint64_t> packet_number;
    std::size_t smallest_loss{};
    unsigned attempts{}, large_losses{};
    std::chrono::nanoseconds pacing_charge{};
    stamp due = never;
};

enum class role
{
    client,
    server
};

struct token_store
{
    using cache_key = std::tuple<std::string, std::uint16_t, std::uint32_t, std::string, std::uint32_t>;
    std::mutex mutex;
    std::map<cache_key, buffer> cached_tokens;

    buffer take_token(const cache_key&);
    void save_token(cache_key, bytes);
};

struct configuration
{
    tls::config settings;
    role mode;
    std::vector<std::uint32_t> versions;
    std::uint32_t initial_version;
    std::size_t datagram_limit, assumed_peer_datagram_limit;
    std::size_t max_queued_datagrams, max_queued_datagram_bytes;
    datagram_overflow receive_overflow;
    std::uint64_t initial_bidi_streams = 64, initial_uni_streams = 64;
    // Receive windows: their initial sizes, which also bound the send buffers, and how far auto-tuning grows them.
    std::uint64_t connection_window = std::uint64_t{4} * 1024 * 1024, stream_window = std::uint64_t{256} * 1024,
                  max_connection_window = std::uint64_t{16} * 1024 * 1024,
                  max_stream_window = std::uint64_t{1024} * 1024;
    // The advertised min_ack_delay; empty without ACK Frequency support.
    std::optional<std::chrono::microseconds> min_ack_delay;
    bool request_ack_frequency{};
    std::optional<std::uint32_t> initial_max_path_id;
    bool retry, disable_migration;
    std::optional<trace::qlog> log_destination;
    // Zero advertises no idle timeout.
    std::chrono::milliseconds idle_timeout;
    std::optional<std::chrono::milliseconds> keep_alive;
    std::optional<std::chrono::milliseconds> handshake_timeout;
    // Null keeps no address-validation tokens.
    std::shared_ptr<token_store> tokens;

    configuration(tls::config cfg, role value, const transport_options& options = {});
};

struct guard
{
    bool& flag;

    explicit guard(bool& value)
        : flag(value)
    {
        if (std::exchange(flag, true))
        {
            throw std::logic_error("overlapping QUIC operation");
        }
    }

    ~guard()
    {
        flag = false;
    }

    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;
};

// Out-of-order bytes wait here until the gap before them fills. Data that continues a waiting fragment extends it,
// so a loss leaves one fragment per gap rather than one per packet behind it. Each fragment costs a map node and a
// heap buffer beyond its payload, so their number is bounded as well as the bytes, which flow control bounds.
struct assembler
{
    std::map<std::uint64_t, buffer> parts;
    std::uint64_t next{};
    // Fragments counted against `limit`: the streams of one connection share a count, so a peer cannot multiply the
    // bound by its stream limit; a CRYPTO level counts its own.
    std::shared_ptr<std::size_t> shared;
    std::size_t limit = 8192;
    std::uint64_t error = 1;

    assembler() = default;
    assembler(const assembler&) = delete;
    assembler& operator=(const assembler&) = delete;
    assembler(assembler&&) = delete;
    assembler& operator=(assembler&&) = delete;

    ~assembler()
    {
        clear();
    }

    void insert(std::uint64_t offset, bytes data);
    buffer pop();
    void clear();
};

struct receive_window
{
    std::uint64_t size{}, limit{}, consumed{};
    // When the limit last moved; set when the window opens.
    stamp updated{};
    bool advance(std::uint64_t amount, micros rtt, std::uint64_t cap, stamp now);
    bool release_credit(std::uint64_t blocked_limit);
};

struct transmission;
using item = std::shared_ptr<transmission>;

// A private queue never enters recovery. A run represents consecutive
// full frames from the same immutable write, with a common payload size.
// Its first frame carries the FIN of the last one. Only the final rotation
// can move it to the ready queue with FIN set.
struct stream_backlog final
{
    // A bulk stream can repeatedly fill and drain its ready slots. Reuse
    // only the raw queue storage on this worker, never a frame or its pin.
    using storage = send_allocator<stream_backlog, 64>;

    static void* operator new(std::size_t)
    {
        return storage{}.allocate(1);
    }

    static void operator delete(void* p) noexcept
    {
        storage{}.deallocate(static_cast<stream_backlog*>(p), 1);
    }

    struct run
    {
        item first;
        std::size_t count{};
    };

    // Common file writes need only a few runs. Keep the first runs in
    // the queue allocation and lazily add a deque for sustained writers.
    // A deque still releases its old blocks as a large transfer drains.
    struct run_queue
    {
        std::array<run, 8> local;
        std::unique_ptr<std::deque<run>> overflow;
        std::size_t head{}, count{};

        std::size_t size() const noexcept
        {
            return count + (overflow ? overflow->size() : 0);
        }

        run& operator[](std::size_t index) noexcept
        {
            return index < count ? local[(head + index) % local.size()] : (*overflow)[index - count];
        }

        const run& front() const noexcept
        {
            return count ? local[head] : overflow->front();
        }

        run& back() noexcept
        {
            return overflow ? overflow->back() : local[(head + count - 1) % local.size()];
        }

        void push_back(run entry);
        item take_front();
        void pop_back();
    };

    run_queue runs;
    std::size_t frames{};

    bool empty() const noexcept
    {
        return !frames;
    }

    std::size_t size() const noexcept
    {
        return frames;
    }

    const item& front() const noexcept
    {
        return runs.front().first;
    }

    item take();
    item take_aligned(std::size_t room);

private:
    void consume_prefix(std::size_t length);
};

struct stream_buffer : stream_end_flags
{
    // Keep the end flags and the peer codes inspected together on receive
    // near each other, before the reassembly and send queues.
    bool finish{}, reset{}, read_stopped{}, early{}, released{}, announced{};
    // Released without ending it (driver::park): no RESET_STREAM or STOP_SENDING, later input is discarded.
    bool parked{};
    std::optional<std::uint64_t> peer_reset, peer_stop, final_size;
    std::uint64_t id{}, total{}, acknowledged{}, send_limit{}, highest{}, delivered{};
    assembler fragments;

    // In order, and with a single gap, stream ACKs need no tree. Only
    // disjoint later intervals spill, keeping worst-case lookup logarithmic.
    struct ack_ranges
    {
        using node = std::pair<const std::uint64_t, std::uint64_t>;
        using tree = std::map<std::uint64_t, std::uint64_t, std::less<>, send_allocator<node, 128>>;

        std::uint64_t first{}, last{};
        std::unique_ptr<tree> multiple;

        bool empty() const noexcept
        {
            return !multiple && first == last;
        }

        void merge(std::uint64_t offset, std::uint64_t end, std::uint64_t& prefix);
    } acknowledged_ranges;

    void acknowledge(std::uint64_t offset, std::size_t length)
    {
        if (!length)
        {
            return;
        }
        const auto end = offset + length;
        if (offset == acknowledged && acknowledged_ranges.empty())
        {
            acknowledged = end;
            return;
        }
        acknowledged_ranges.merge(offset, end, acknowledged);
    }

    // Most request streams only have one contiguous chunk waiting to be read.
    buffer ready;

    // A short, complete stream and a queue of unread fragments are
    // mutually exclusive. Use spare space in larger deque representations
    // up to the point where receive_stream can retain a 64-byte payload.
    using chunks = std::deque<buffer>;

    struct small_input
    {
        static constexpr auto capacity = std::clamp<std::size_t>(sizeof(chunks) - 1, 48, 63);
        std::array<std::byte, capacity> data;
        std::uint8_t size;
    };

    std::variant<std::monostate, chunks, small_input> extra;

    const chunks* later() const noexcept
    {
        return std::get_if<chunks>(&extra);
    }

    void push_ready(bytes part);
    void push_ready(buffer part);
    void pop_ready();
    void clear_receive();
    std::size_t position{};
    // Bytes of this stream's STREAM frames that are queued or in flight and not yet acknowledged: its share of
    // connection_state::buffered_send.
    std::uint64_t unsettled{};
    // A small ready prefix preserves packet batching. Only bulk writers need a private queue.
    static constexpr unsigned ready_limit = 8;
    [[nodiscard]] static std::size_t retained_send_buffers() noexcept;
    std::unique_ptr<stream_backlog> backlog;
    unsigned ready_frames{};
    // A RESET_STREAM_AT arrived: from then on a reset may not change its error code.
    bool reset_at_received{};
    // draft-ietf-quic-reliable-stream-reset. Sending: after a reset, the bytes still delivered (0 for RESET_STREAM)
    // and the reset's error code. Receiving: the smallest Reliable Size of the peer's RESET_STREAM_AT and its code,
    // while the application has not read that far; the reset then reaches it as peer_reset.
    std::uint64_t reliable_size{}, reset_code{};

    struct deferred_reset
    {
        std::uint64_t size, code;
    };

    std::optional<deferred_reset> reset_at;
    // Set from the configuration as the stream opens.
    receive_window window{std::uint64_t{256} * 1024, std::uint64_t{256} * 1024};
    // A zero limit can block the very first write. Only a value above
    // the QUIC integer range represents "not reported yet".
    std::uint64_t blocked_at = wire::maximum + 1;

    stream_buffer() = default;
    stream_buffer(const stream_buffer&) = delete;
    stream_buffer& operator=(const stream_buffer&) = delete;
    stream_buffer(stream_buffer&&) = delete;
    stream_buffer& operator=(stream_buffer&&) = delete;

    ~stream_buffer()
    {
        // Invalidate all copies before releasing the backlog. A later stream
        // can reuse this address or ID without adopting any of these frames.
        if (sender_.slot_)
        {
            sender_.slot_->stream = nullptr;
        }
    }

    const stream_reference& observe()
    {
        if (!sender_.slot_)
        {
            using record = stream_reference::record;
            sender_.slot_ = std::construct_at(send_allocator<record>{}.allocate(1), record{this, 1});
        }
        return sender_;
    }

private:
    void store_ready(bytes part, buffer* owner);
    stream_reference sender_;
};

struct transmission
{
    buffer data{};
    stream_reference stream{};
    std::size_t bytes{};
    std::uint64_t offset{};
    bool fin{}, done{}, queued = true, unreliable{}, scheduled{}, datagram{};
    // How often this frame was declared lost, up to 255 (see first_loss).
    std::uint8_t losses{};
    std::uint8_t shared_header_size{}; // Used only while shared_payload owns the STREAM bytes.
    // A packet number is at most 62 bits. Keep the not-yet-sent state
    // in the same word, including for frames first sent in packet zero.
    std::uint64_t latest_packet = wire::maximum + 1;
    // connection_state::frames_queued when the frame was queued, which tells whether its stream may have been reset
    // since (connection_state::abandon_output).
    std::uint64_t order{};
    // A bundle carries several queued frames in one packet. Its parts are acknowledged and
    // retransmitted individually. Only a rebuilt PTO probe materializes the concatenation.
    std::vector<std::shared_ptr<transmission>> parts{};
    // When this frame was first declared lost: each time the peer acknowledged later packets but no copy of it
    // (connection_state::retransmitted). Parts split from it keep this and `losses`.
    stamp first_loss{};

    // With an immutable STREAM tail, data stores a copy of the caller's temporary prefix.
    // The header covers both spans and is encoded at packetization.
    // Recovery can still build the exact frame after its stream expires.
    std::uint64_t shared_stream_id{};
    body_slice shared_payload{};

    bool transmitted() const noexcept
    {
        return latest_packet <= wire::maximum;
    }

    std::size_t encoded_size() const noexcept
    {
        return shared_payload ? shared_header_size + bytes : data.size();
    }

    std::span<const std::byte> payload_tail() const noexcept
    {
        return {shared_payload.get(), shared_payload ? bytes - data.size() : 0};
    }

    void append_stream_data(buffer& output) const
    {
        if (shared_payload)
        {
            if (!data.empty())
            {
                wire::append(output, data);
            }
            wire::append(output, payload_tail());
        }
        else
        {
            wire::append(output, std::span(data).last(bytes));
        }
    }

    void append_to(buffer& output) const
    {
        if (!shared_payload)
        {
            wire::append(output, data);
            return;
        }
        wire::stream_frame::write_header(output, shared_stream_id, offset, bytes, fin);
        append_stream_data(output);
    }

    std::size_t frame_size() const
    {
        auto size = encoded_size();
        if (!size)
        {
            for (const auto& part : parts)
            {
                size += part->encoded_size();
            }
        }
        return size;
    }

    bool carries_stream_data() const
    {
        return bytes || fin || std::ranges::any_of(parts, [](const auto& part) { return part->carries_stream_data(); });
    }

    // A STREAM frame whose stream has been reset: no STREAM frame follows RESET_STREAM, not even a retransmission
    // (RFC 9000, Section 3.3), except below the Reliable Size of a RESET_STREAM_AT. A stream closes with frames still
    // outstanding only after a reset.
    bool abandoned() const
    {
        if (!bytes && !fin)
        {
            return false;
        }
        if (const auto* owner = stream.get())
        {
            return owner->send_reset && offset >= owner->reliable_size;
        }
        // Expired rather than never bound: a frame built without a stream (a test's) has no owner to lose.
        return stream.expired();
    }
};

// Closes a connection whose peer keeps it alive but acknowledges no copy of a frame (connection_state::retransmitted),
// or nothing at all (connection_state::ack_deadline): with NO_ERROR on the wire, and std::errc::timed_out for its
// operations, as an idle timeout would if the peer had gone silent.
struct unacknowledged : std::system_error
{
    explicit unacknowledged(const char* reason)
        : std::system_error(std::make_error_code(std::errc::timed_out), reason)
    {
    }
};

struct sent_packet
{
    item content{};
    stamp time{};
    // The writer bounds each packet by its total queue capacity. Keep its length and flags together.
    std::uint32_t size{};
    bool limited{};
    bool phase{};
    bool ect0 : 1 = false;
    bool filtered : 1 = false;
    kind packet_type = kind::initial;
    std::uint64_t delivered{};
    stamp delivery_time{}, delivery_sent{};
    std::uint64_t send_order{}, route_id{};
    std::chrono::nanoseconds pacing_charge{};
    // One past the largest number its piggybacked ACK frame acknowledged, or 0 without one: once this packet is
    // acknowledged, the peer has that ACK (packet_space::ack_confirmed_through).
    std::uint64_t ack_through{};
};

/// Track ack-eliciting sends across all packet number spaces after the first RTT sample.
struct loss_history
{
    enum class outcome
    {
        pending,
        acknowledged,
        lost,
        rejected,
        retimed
    };

    // sent_packet already owns the send time until resolution. Store
    // additional entries only for disjoint gaps or retimed packets.
    struct entry
    {
        stamp sent{};
        outcome result = outcome::pending;
    };

    std::unique_ptr<std::deque<entry>> deferred;
    std::optional<stamp> start;
    std::uint64_t base = 1, next = 1;
    // Bit i covers order base + 1 + i. A farther contiguous ACK range
    // can follow these bits. Neither representation overlaps deferred.
    std::uint64_t ack_mask{}, first_ack{}, end_ack{};

    std::uint64_t sent() noexcept
    {
        return next++;
    }

    bool empty() const noexcept
    {
        return next == base;
    }

    // An ordered ACK ends any run of losses. Acknowledgements ahead of
    // it can be retired together, without retaining the packet times.
    bool try_acknowledge(std::uint64_t order) noexcept
    {
        if (order < base || order >= next || (deferred && !deferred->empty()))
        {
            return false;
        }
        if (order == base)
        {
            start.reset();
            advance();
            return true;
        }
        if (order == end_ack)
        {
            ++end_ack;
            return true;
        }
        const auto gap = order - base - 1;
        if (gap < 64 && (!first_ack || order < first_ack))
        {
            ack_mask |= std::uint64_t{1} << gap;
            return true;
        }
        if (!first_ack)
        {
            first_ack = order;
            end_ack = order + 1;
            return true;
        }
        return false;
    }

    void retime(const sent_packet& packet);
    bool resolve(std::uint64_t order, stamp sent_at, outcome result, micros duration);

private:
    entry& defer(std::uint64_t order);

    void advance() noexcept
    {
        ++base;
        if (ack_mask)
        {
            const auto count = static_cast<unsigned>(std::countr_one(ack_mask));
            if (count)
            {
                start.reset();
                base += count;
            }
            ack_mask = count < 63 ? ack_mask >> (count + 1) : 0;
        }
        if (base == first_ack)
        {
            start.reset();
            base = end_ack;
            first_ack = end_ack = 0;
        }
    }
};

using ecn_counts = std::array<std::uint64_t, 3>; // ACK_ECN order: ECT(0), ECT(1), CE.

bool insert_number(std::map<std::uint64_t, std::uint64_t>& ranges, std::uint64_t n);

struct packet_space
{
    std::map<std::uint64_t, std::uint64_t> received;
    sent_history<sent_packet> sent;
    std::deque<item> pending;
    item pop_pending(std::size_t frame_budget = 0);
    // Enqueue-time recovery accounts for these numbers before the writer can submit them.
    std::vector<std::uint64_t> awaiting_send;
    static constexpr std::size_t max_skipped_ranges = 256;
    std::map<std::uint64_t, std::uint64_t> skipped;
    std::uint64_t skipped_floor{};
    std::uint64_t next{}, floor{}, rx_phase_start{}, rx_phase_floor{};
    std::optional<std::uint64_t> largest_ack;
    stamp ack_at = never, largest_time{}, last_sent{}, loss_at = never;
    unsigned eliciting{};
    ecn_counts received_ecn{};
    // The largest number the last ACK frame sent from this space acknowledged, and whether one was sent; whether the
    // last ack-eliciting packet was CE-marked (draft-ietf-quic-ack-frequency, Section 6).
    std::uint64_t largest_reported{};
    bool reported{}, last_ce{};
    bool remember(std::uint64_t number, stamp now, unsigned ecn = 0);
    // An ACK frame of this space left at `now`: the delayed-ACK state starts over.
    void sent_ack(stamp now);
    // One past the largest ack-eliciting number received, and one past the largest number an ACK frame of ours
    // acknowledged that the peer is known to have (RFC 9000, Section 13.2.4); when an ACK frame of this space last
    // left.
    std::uint64_t eliciting_through{}, ack_confirmed_through{};
    stamp ack_sent{};

    // A pending ACK can ride on outgoing data. Repeat an unconfirmed ACK at
    // most once per interval. Test repeats at the start of a paced batch,
    // before the writer can submit its first packet. A new ACK never waits
    // for that interval. Sample the actual clock for every ACK Delay.
    bool may_piggyback(micros interval, const pacing_turn* turn) const
    {
        return !received.empty()
               && (ack_at != never
                   || (eliciting_through > ack_confirmed_through && (!turn || turn->time - ack_sent >= interval)));
    }

    template <class Now>
    std::optional<stamp> piggyback_time(Now now, micros interval, const pacing_turn* turn = nullptr) const
    {
        if (!may_piggyback(interval, turn))
        {
            return std::nullopt;
        }
        const auto at = now();
        if (ack_at == never && at - ack_sent < interval)
        {
            return std::nullopt;
        }
        return at;
    }

    // Whether ack-eliciting packet `number`, already remembered, reveals reordering of at least `threshold` packets
    // that the last ACK sent has not reported (draft-ietf-quic-ack-frequency, Section 6.2).
    bool reordered(std::uint64_t number, std::uint64_t threshold) const;
    void skip(std::uint64_t number);
    bool take_awaiting(std::uint64_t number);
    item outstanding_payload(kind level) const;
    // With `delay_field`, the ACK Delay takes two bytes, at the offset it receives, so that the frame can be stamped
    // again when its packet is handed to the socket (endpoint::live).
    buffer ack_frame(
        stamp now,
        std::optional<std::uint32_t> path_id = {},
        std::size_t limit = std::numeric_limits<std::size_t>::max(),
        std::size_t* delay_field = nullptr
    ) const;

    // A nonempty ACK needs a type, count, largest number, delay
    // and first range, plus at least two bytes for every other range.
    // Excludes an optional path ID. Without a delay sample, allow
    // the shortest possible delay encoding.
    std::size_t minimum_ack_size(std::uint64_t delay = 0) const
    {
        if (received.empty())
        {
            return 0;
        }
        const auto [first, last] = *received.rbegin();
        auto minimum = 2 * received.size() + wire::varint_width(last) + wire::varint_width(delay)
                       + wire::varint_width(last - first);
        if (received_ecn != ecn_counts{})
        {
            for (const auto count : received_ecn)
            {
                minimum += wire::varint_width(count);
            }
        }
        return minimum;
    }

    // Application data carries either the complete ACK or none of it.
    buffer piggyback_ack(stamp now, bool multipath, std::size_t room) const;
    // Numbers handed to the socket whose write has not completed, and those of them an ACK named in the meantime:
    // their acknowledgement waits for the write's result (RFC 9000, Section 13.1). Asynchronous writes only; a
    // synchronous one completes before an ACK can arrive.
    std::vector<std::uint64_t> submitting, acked_submitting;
    // The write of `number` completed; true if an ACK named it while it was in progress.
    bool complete_submission(std::uint64_t number);

    std::uint64_t expected() const
    {
        return received.empty() ? 0 : received.rbegin()->second + 1;
    }
};

struct epoch
{
    // Out-of-order CRYPTO fragments per encryption level. With adjacent data coalesced each fragment is a gap, and a
    // handshake flight never leaves 256 open; they cost about 25 KB.
    static constexpr std::size_t max_fragments = 256;
    std::optional<wire::protection> tx, rx;
    assembler fragments;
    buffer messages;
    std::uint64_t offset{};

    epoch()
    {
        fragments.limit = max_fragments;
        fragments.error = 0xd; // CRYPTO_BUFFER_EXCEEDED
    }
};

struct peer_cid
{
    buffer id, token, reset_index;
};

struct local_port;
struct endpoint;
struct connection_state;
using port_ref = std::shared_ptr<local_port>;

// A route a client left without path validation (connection_base::switch_route). Until `deadline` its socket still
// takes the packets of `peer`, the server address and port the route led to, and answers a PATH_CHALLENGE from it with
// the peer's connection ID that the route used (sequence `cid`), so that no connection ID links two routes (RFC 9000,
// Section 9.5); the client retires that ID only when the route closes. The socket may be the active one, when only
// the server port changed.
struct lingering_route
{
    port_ref socket;
    udp::endpoint peer;
    std::uint64_t cid{};
    stamp deadline = never;
    std::weak_ptr<connection_state> connection;
};

struct terminal_route
{
    port_ref socket;
    udp::endpoint peer;
    udp::packet_info source;
    buffer response;
    stamp next_response{}, expires{};
    micros interval{1000};
};

inline bool same_endpoint(const udp::endpoint& a, const udp::endpoint& b)
{
    return a.address == b.address && a.port == b.port && a.scope_id == b.scope_id;
}

struct path_view
{
    const port_ref& socket;
    const udp::endpoint& peer;
    unsigned ecn{};
    std::uint32_t path_id{};
    /// The local address the peer sends this tuple to, when the socket is bound to a wildcard
    /// address. Replies must leave from it, or a multihomed host may answer from another one.
    const udp::packet_info* source{};
};

// What the frames of one authenticated packet tell connection_state::frames(), which acknowledges and accounts for
// the packet once they are handled.
struct frame_context
{
    kind level{};
    // Where the packet arrived; null for a frame handled outside a packet.
    const path_view* route{};
    // The packet's plaintext while the frame being handled ends it, else null: a STREAM frame may keep the buffer.
    buffer* payload{};
    bool eliciting{}, nonprobing{};
    // The Initial packet repeats data the server already received: the client may still wait for the server's.
    bool initial_probe{};
    // Only the last PATH_CHALLENGE of a packet is answered.
    std::optional<wire::path_challenge_frame> challenge{};
    // The packet carried IMMEDIATE_ACK.
    bool immediate_ack{};
    // A complete response FIN may allow the peer to return stream credit.
    bool credit_fin{};
    // A PING is the only ack-eliciting frame seen so far, if any.
    bool probe_only = true;

    template <class T>
    void count(const T&)
    {
        if constexpr (T::ack_eliciting && !std::is_same_v<T, wire::ping_frame>)
        {
            probe_only = false;
        }
        eliciting |= T::ack_eliciting;
        nonprobing |= !T::probing;
    }

    // A PATH_ACK that reaches here names another path than 0, and leaves this packet's ACK and probing status as it
    // is, as in 1.0.
    void count(const wire::path_ack_frame&)
    {
    }
};

struct path_validation
{
    port_ref socket;
    udp::endpoint peer;
    udp::packet_info source;
    std::uint64_t id{}, cid{}, received{}, sent{};
    buffer incoming_cid;
    stamp retry_at = never, deadline = never;

    struct probe
    {
        std::array<std::byte, 8> token{};
        bool padded{};
        stamp sent;
    };

    std::vector<probe> probes;
    bool initiated{}, migrating{}, reachable{}, validated{}, completed{};

    bool matches(path_view route) const
    {
        return socket == route.socket && same_endpoint(peer, route.peer);
    }
};

struct issued_path_cid
{
    buffer id;
    item announcement;
};

struct pto_round
{
    kind level{};
    std::uint64_t generation{};
    std::array<std::pair<kind, item>, 2> probes;
    unsigned count{}, next{};
    bool admitted{};
};

// RFC 9002 Section 6.1. Only late acknowledgements of actual 1-RTT sends can
// open this window. Never retain payloads or settle a declared loss twice.
struct reordering_window
{
    static constexpr std::uint64_t initial = 3;
    static constexpr auto lifetime = std::chrono::seconds(2);
    std::map<std::uint64_t, stamp> losses;
    std::uint64_t threshold = initial;
    stamp until{};

    void lost(std::uint64_t number, stamp now);
    void feedback(const wire::ack_frame&, std::uint64_t previous, stamp now);
    void observe(std::uint64_t number, std::uint64_t previous, stamp now);
};

struct path_recovery
{
    reordering_window reordering;
    packet_counts traffic;
    // Only ack-eliciting 1-RTT traffic is marked. Peer counters, like the
    // application PN space, span migrations; the validation trial is per tuple.
    ecn_state ecn = ecn_state::idle;
    stamp ecn_deadline = never;
    unsigned trial_packets{}, marked_losses{};
    // Keep recent declared losses until a late ACK or the bounded history expires.
    std::map<std::uint64_t, stamp> lost_ect0;
    std::uint64_t sent_ect0{}, route_start_pn{}, accounted_before_path{};
    ecn_counts peer_ecn{}, ecn_baseline{}, validated_ecn{};
    mtu_discovery pmtu;

    std::uint64_t in_flight() const
    {
        return flight + (pmtu.packet_number ? pmtu.target : 0);
    }

    loss_history history;
    std::uint64_t flight{}, delivered{};
    // Set when the path's recovery starts.
    stamp last_delivery{}, last_delivery_sent{}, next_send{};
    micros srtt{333000}, variance{166500}, minimum = micros::max(), latest{333000};
    std::size_t queued_bytes{};
    // Since when the socket writer has been waiting to write this path's datagrams (core_host reports it through
    // output_deferred), or never. Meanwhile the probe timer stops: its datagrams have not left yet. On a multipath
    // connection a stall of three probe timeouts fails the path when another one is usable
    // (connection_state::stall_limit); on its only path a connection waits, bounded by its idle timeout.
    stamp stalled_since = never;
    // Stalls so far (see queued_packet::stalls).
    std::uint32_t stalls{};
    bool batch_blocked{};
    std::shared_ptr<local_port> output_blocked;
    unsigned backoff{};
    // Probe timeouts since the last new acknowledgment after which the peer sent packets of its own, and when the last
    // probe timeout ran (connection_state::ack_deadline).
    unsigned unanswered_probes{};
    stamp last_probe_round{};
    std::unique_ptr<pto_round> pending_pto;
    bool backup{}, local_backup{};
    // Rounds of writer rejections on this path that followed one another at the retry cadence. Each doubles the
    // retry delay, from 1 ms to 128 ms; a rejection that comes later than that cadence starts over.
    // size_rejections counts the rounds in which the socket refused a datagram of at most 1200 bytes as too large.
    unsigned send_rejections{}, size_rejections{};
    stamp last_send_rejection{}, rejection_retry{};
    micros rejection_backoff(stamp now, bool undersized);
    std::optional<std::size_t> qlog_tuple;
    std::optional<std::uint64_t> status_sequence;
    std::uint64_t next_status_sequence{};
};

struct multipath_route
{
    path_validation validation;
    path_recovery recovery;
    path_binding controller{};
    packet_space packets;
    std::map<std::uint64_t, peer_cid> peer_ids;
    std::map<std::uint64_t, issued_path_cid> local_ids;
    std::map<std::uint64_t, item> peer_retirements;
    std::uint64_t next_id{}, retire_before{};
    bool requested_peer_cid{};
    bool abandoned{};
};

// An ACK-only 1-RTT packet, whose ACK Delay must count the time it waits for the socket (RFC 9000, Section 13.2.5).
// Queued behind other datagrams or a busy writer it stays unsealed: endpoint::live() writes its ACK Delay and seals it
// as the socket takes it. Sealed at once into an idle queue, it is dropped and sent anew if the writer then stalls
// (queued_packet::stalls).
// An ACK-only payload from packet_space::ack_frame(): the offset of its two-byte ACK Delay, or SIZE_MAX for a
// minimal one, and when the largest packet it acknowledges arrived, in the space that frame acknowledges.
struct ack_delay_slot
{
    std::size_t offset = std::numeric_limits<std::size_t>::max();
    stamp largest_time{};
};

struct ack_stamp
{
    // When the largest acknowledged packet arrived, and the keys the packet was built for.
    stamp largest_time{};
    std::uint64_t keys{};
    // The packet's header size, and where its two-byte ACK Delay starts. The field holds at most 16383 units of
    // 8 microseconds, about 131 ms: a longer wait drops the packet, and its ACK is built anew.
    std::uint32_t header_size{}, delay_field{};
};

struct queued_packet
{
    kind level{};
    packet_probe purpose{};
    bool paced{}, candidate{}, congestion_limited{};
    // A path validation packet that answers a PATH_CHALLENGE: the only packet a retired port still sends.
    bool response{}, datagram{};
    bool needs_stamp{}; // Delayed ACK, not yet sealed by the writer.
    std::uint64_t number{}, generation{}, route_id{};
    // A stall makes an ACK sealed before it stale (path_recovery::stalls).
    std::uint32_t stalls{};
    decltype(sent_packet::size) size{}; // Original packet charge, independent of a UDP transform.
    std::optional<std::uint32_t> ack_path{};
};

enum class output_result
{
    sent,
    invalidated,
    failed,
    too_large,
    interrupted
};

struct send_slab
{
    std::array<std::byte, 65536> data{};
    std::size_t used{};
    const local_port* writer{}; // Identity only while queued slices keep the block alive.

    std::span<std::byte> append(std::size_t size)
    {
        auto region = std::span(data).subspan(used, size);
        used += size;
        return region;
    }
};

struct send_slice
{
    std::shared_ptr<send_slab> slab{};
    std::span<std::byte> bytes{};
};

// Neighbors in one pacing turn pin one immutable route, storage block and
// header context. The socket may accept only a prefix, or keep one packet
// across suspension. Each packet independently keeps the snapshot alive.
struct packet_route
{
private:
    friend class route_pin;
    std::size_t references_ = 1;

public:
    udp::endpoint peer;
    std::optional<udp::packet_info> source;
    std::weak_ptr<connection_state> connection;

    std::shared_ptr<send_slab> slab;
    std::shared_ptr<crypto::header_protection> header_key;
    // A delayed ACK always gets a private snapshot. Other packets do not
    // have to carry its timestamp and offsets through the writer queue.
    std::optional<ack_stamp> delay{};

    packet_route(
        udp::endpoint to,
        const udp::packet_info* from,
        std::weak_ptr<connection_state> owner,
        std::shared_ptr<send_slab> block = {},
        std::shared_ptr<crypto::header_protection> key = {},
        std::optional<ack_stamp> delayed_ack = {}
    )
        : peer(std::move(to))
        , connection(std::move(owner))
        , slab(std::move(block))
        , header_key(std::move(key))
        , delay(delayed_ack)
    {
        if (from && !from->local_address.empty())
        {
            source.emplace(*from);
        }
    }

    bool matches(const udp::endpoint& to, const udp::packet_info* from) const
    {
        if (peer.family != to.family || !same_endpoint(peer, to))
        {
            return false;
        }
        if (!from)
        {
            return !source;
        }
        // Original-destination records are rare. Take a fresh snapshot.
        return source && !source->original_destination && !from->original_destination
               && source->local_address == from->local_address && source->interface_index == from->interface_index
               && source->ecn == from->ecn && source->segment_size == from->segment_size;
    }
};

template <class... Args>
route_pin route_pin::make(Args&&... args)
{
    route_pin pin;
    auto* slot = send_allocator<packet_route>{}.allocate(1);
    try
    {
        pin.value_ = std::construct_at(slot, std::forward<Args>(args)...);
    }
    catch (...)
    {
        send_allocator<packet_route>{}.deallocate(slot, 1);
        throw;
    }
    return pin;
}

inline route_pin::route_pin(const route_pin& other) noexcept
    : value_(other.value_)
{
    if (value_)
    {
        ++value_->references_;
    }
}

inline std::size_t route_pin::use_count() const noexcept
{
    return value_ ? value_->references_ : 0;
}

inline route_pin::~route_pin()
{
    if (value_ && !--value_->references_)
    {
        std::destroy_at(value_);
        send_allocator<packet_route>{}.deallocate(value_, 1);
    }
}

struct outgoing_packet
{
    route_pin route;
    buffer data;
    bool candidate_path : 1 = false;
    bool ect0 : 1 = false;
    bool path_mtu_limited : 1 = false;
    std::uint8_t number_offset{}; // Nonzero until the short header has been protected.
    std::uint16_t extra_slots{};
    std::uint32_t path_id{};
    std::optional<queued_packet> quic;
    std::span<std::byte> region{};

    bytes payload() const
    {
        return region.empty() ? bytes(data) : bytes(region);
    }
};

// libstdc++ and MSVC give a datagram of this size its own deque block.
// Group the slots so one allocation and one map entry serve a short burst.
// The slots stay put while the writer borrows addresses for sendmmsg.
class packet_queue
{
    // Amortize a page over a transmit burst, with the same 512-slot worker budget.
    static constexpr std::size_t width = 16;
    static_assert(width <= std::numeric_limits<std::uint8_t>::max());

    struct page final
    {
        // A deque may keep spare blocks at either end. Give it only handles so
        // even a port that goes completely idle gives its packet storage back.
        using storage = send_allocator<page, 512 / width>;

        // The live slots always form one contiguous interval. Track it once
        // per page instead of initializing and inspecting a tag on every slot.
        // Each append publishes a slot only after construction succeeds.
        union slot
        {
            outgoing_packet value;

            slot() noexcept
            {
            }

            slot(const slot&) = delete;
            slot& operator=(const slot&) = delete;

            ~slot()
            {
            }
        };

        std::array<slot, width> slots;
        std::uint8_t first{};
        std::uint8_t last{};

        template <class... Args>
        outgoing_packet& append(Args&&... args)
        {
            auto* added = std::construct_at(&slots[last].value, std::forward<Args>(args)...);
            ++last;
            return *added;
        }

        void release(std::size_t end) noexcept
        {
            for (std::size_t i = first; i < end; ++i)
            {
                std::destroy_at(&slots[i].value);
            }
            first = static_cast<std::uint8_t>(end);
        }

        page(const page&) = delete;
        page& operator=(const page&) = delete;

        ~page()
        {
            release(last);
        }

        static void* operator new(std::size_t)
        {
            return storage{}.allocate(1);
        }

        static void operator delete(void* p) noexcept
        {
            storage{}.deallocate(static_cast<page*>(p), 1);
        }

        // Construct the first packet before publishing a new page. A failed
        // construction leaves the existing queue and all slot indices intact.
        template <class... Args>
        explicit page(std::in_place_t, Args&&... args)
        {
            append(std::forward<Args>(args)...);
        }
    };

    std::deque<std::unique_ptr<page>> pages_;
    std::size_t first_{};
    std::size_t count_{};

    template <class Self>
    static auto& at(Self& self, std::size_t offset) noexcept
    {
        if (offset >= self.count_)
        {
            std::terminate();
        }
        const auto i = self.first_ + offset;
        return self.pages_[i / width]->slots[i % width].value;
    }

public:
    [[nodiscard]] static std::size_t retained_pages() noexcept
    {
        return page::storage::retained();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return count_;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return !count_;
    }

    outgoing_packet& operator[](std::size_t i) noexcept
    {
        return at(*this, i);
    }

    const outgoing_packet& operator[](std::size_t offset) const noexcept
    {
        return at(*this, offset);
    }

    outgoing_packet& front() noexcept
    {
        return (*this)[0];
    }

    const outgoing_packet& front() const noexcept
    {
        return (*this)[0];
    }

    outgoing_packet& back() noexcept
    {
        return (*this)[count_ - 1];
    }

    const outgoing_packet& back() const noexcept
    {
        return (*this)[count_ - 1];
    }

    template <class... Args>
    outgoing_packet& emplace_back(Args&&... args)
    {
        if (!count_ || pages_.back()->last == width)
        {
            pages_.push_back(std::make_unique<page>(std::in_place, std::forward<Args>(args)...));
            ++count_;
            return pages_.back()->slots.front().value;
        }
        auto& packet = pages_.back()->append(std::forward<Args>(args)...);
        ++count_;
        return packet;
    }

    void pop_front() noexcept
    {
        pages_.front()->release(first_ + 1);
        --count_;
        if (++first_ == width || !count_)
        {
            pages_.pop_front();
            first_ = 0;
        }
    }

    // Dispose of a fully accepted page with its contained packets. A prefix
    // ending in the middle of a page releases only the accepted slots.
    template <class Accept>
    void consume_front(std::size_t limit, Accept&& accept) noexcept
    {
        static_assert(std::is_nothrow_invocable_r_v<bool, Accept&, outgoing_packet&>);
        limit = std::min(limit, count_);
        while (limit)
        {
            auto& slots = pages_.front()->slots;
            const auto end = std::min(width, first_ + limit);
            auto i = first_;
            for (; i < end; ++i)
            {
                if (!accept(slots[i].value))
                {
                    break;
                }
            }
            const auto taken = i - first_;
            count_ -= taken;
            limit -= taken;
            if (i == width || !count_)
            {
                pages_.pop_front();
                first_ = 0;
            }
            else
            {
                pages_.front()->release(i);
                first_ = i;
            }
            if (i != end)
            {
                return;
            }
        }
    }

    void clear() noexcept
    {
        pages_.clear();
        first_ = count_ = 0;
    }
};

struct cid_less
{
    using is_transparent = void;

    bool operator()(bytes left, bytes right) const
    {
        return std::lexicographical_compare(left.begin(), left.end(), right.begin(), right.end());
    }
};

// A local UDP port as the protocol core sees it: its address, what the socket behind it can do, and the queue of
// datagrams the core has produced for it. The core_host owns the socket and drains the queue.
struct local_port : std::enable_shared_from_this<local_port>
{
    static constexpr std::size_t max_cached_buffers = 64;

    explicit local_port(std::size_t cache_limit = max_cached_buffers)
        : cached_limit(std::min(cache_limit, max_cached_buffers))
    {
    }

    // The bound address, with the port the system chose.
    udp::endpoint local;
    // The socket sets the don't-fragment bit, so lost oversized probes measure the path MTU.
    bool can_probe_mtu{};
    // The host writes this queue in native UDP batches: pacing may release a batch quantum at once.
    bool batched{};
    // The host applies a packet transform or tracer to each datagram (core_host::encode).
    bool transformed{};
    // The native writer's per-message segmentation bound. Zero disables this handoff hint.
    std::uint16_t segment_payload_limit{};
    // The port's connection ID and ECN policies, from its socket binding.
    std::shared_ptr<void> policy;
    std::vector<std::byte> (*issue_cid)(void*){};
    bool (*marks_ecn)(void*){};
    // The host's socket behind the port. The core keeps it alive with the port and never uses it.
    std::shared_ptr<void> io;

    std::vector<std::byte> cid() const
    {
        return issue_cid(policy.get());
    }

    bool can_mark() const
    {
        return marks_ecn(policy.get());
    }

    // The transmit queue: datagrams in send order, each with what the core needs to settle it when it leaves.
    static constexpr std::size_t limit = 4096;
#if defined(_LIBCPP_VERSION)
    // libc++ already groups at least 16 of these per block.
    std::deque<outgoing_packet, send_allocator<outgoing_packet>> packets;
#else
    packet_queue packets;
#endif
    std::size_t jumbo_slots{};

    static std::size_t extra_slots(std::size_t size)
    {
        return size > ethernet_payload ? (size - 1) / ethernet_payload : 0;
    }

    bool has_room(std::size_t size) const
    {
        return packets.size() + jumbo_slots + extra_slots(size) < limit;
    }

    // Connections that found the queue full, by path; available() reschedules them.
    std::map<std::pair<const connection_state*, std::uint32_t>, std::weak_ptr<connection_state>> waiters;
    // Packets ever queued, and ever finished (sent, failed or discarded); both count in queue order.
    std::uint64_t queued{}, finished{};
    // Owned by the host: a writer is draining the queue.
    bool writing{};

    // Completed writes own no references into these buffers. Bound storage independently of the path MTU.
    static constexpr std::size_t cached_capacity = 2048;
    std::array<buffer, max_cached_buffers> sent_buffers{};
    const std::size_t cached_limit;
    std::size_t cached{};

    buffer take_buffer(std::size_t size)
    {
        if (!cached || size > cached_capacity)
        {
            return {};
        }
        return std::move(sent_buffers[--cached]);
    }

    void recycle(buffer& data)
    {
        if (cached < cached_limit && data.capacity() && data.capacity() <= cached_capacity)
        {
            sent_buffers[cached++] = std::move(data);
        }
    }

    // Borrow only until the next operation on the port or worker cache.
    // Pin the selected block before appending any bytes.
    const std::shared_ptr<send_slab>& select_slab(std::size_t size) const;

    // An overflow block is owned by the queued flight, outside the idle pool.
    std::uint64_t last_flight_block{};
    std::shared_ptr<send_slab> flight_block(std::size_t size);

    send_slice acquire_slice(std::size_t size)
    {
        const auto& block = select_slab(size);
        return block ? send_slice{block, block->append(size)} : send_slice{};
    }

    // Finish the same-key prefix before exposing any packet bytes to a UDP writer.
    void protect_front(std::size_t offset = 0);
    std::size_t complete_application_prefix(std::size_t count);
    void available();
    // Drops every queued datagram and waiter.
    void clear();
};

// What the protocol core asks of whatever drives it. Every effect outside the core's own state goes through here:
// the transport engine implements it with sockets and an io_context, the test simulator with a virtual network.
class core_host
{
public:
    core_host() = default;
    core_host(const core_host&) = delete;
    core_host& operator=(const core_host&) = delete;
    virtual ~core_host() = default;

    // The current time. The core reads it as it builds each packet, so that send times measure RTT.
    virtual stamp now() const = 0;
    // The calendar time, for the reference time of a qlog trace.
    virtual std::chrono::system_clock::time_point wall_clock() const = 0;
    // Whether the host still runs: false once its event loop has stopped. Nothing the core asks for then happens.
    virtual bool running() const = 0;
    // Whether the caller runs on the host, the thread and loop that own the core.
    virtual bool on_host() const = 0;

    // The connections of a server endpoint, created as Initials arrive.
    virtual std::shared_ptr<connection_state> make_connection(std::shared_ptr<endpoint>) = 0;
    // Run connection_state::run_scheduled() after the current input; false if it cannot run.
    virtual bool defer(connection_state&) = 0;
    // Run connection_state::on_timer() at `deadline`, replacing the connection's earlier alarm.
    virtual void arm(connection_state&, stamp deadline) = 0;
    virtual void disarm(connection_state&) = 0;
    // The connection made progress the application may wait for; `incoming_stream` when the peer opened a stream.
    virtual void notify(connection_state&, bool incoming_stream = false) = 0;
    // A server connection completed its handshake and waits in endpoint::pending.
    virtual void accept_ready() = 0;
    // Run endpoint::on_timer() at `deadline`.
    virtual void arm_endpoint(stamp deadline) = 0;

    // Run endpoint::on_timer() at `deadline` instead of at any earlier time armed before; never disarms it.
    virtual void rearm_endpoint(stamp deadline) = 0;

    // Applies the port's packet transform to an outgoing datagram; false drops it. Called only for transformed ports.
    virtual bool encode(const local_port&, buffer&) = 0;
    // The port's queue has datagrams to send.
    virtual void transmit(local_port&) = 0;
    // The core no longer uses the port: its socket can close unless the endpoint still holds it.
    virtual void release(const port_ref&) = 0;
    // The MTU of the interface that reaches `peer` from the port, if the host can tell.
    virtual std::optional<std::size_t> interface_mtu(
        const local_port&,
        const udp::endpoint& peer,
        const udp::packet_info*
    ) = 0;

    // A short header packet from `peer` matched no connection and none of their reset tokens. It may still be a
    // stateless reset, ending in `token`, for a connection of another endpoint that shares the port.
    virtual void unmatched_reset(bytes token, const udp::endpoint& peer) = 0;
};

// A QUIC endpoint without its I/O: the connection ID routes to its connections, the closing state of finished ones,
// address validation and the stateless replies that need no connection (Version Negotiation, Retry, stateless
// reset, CONNECTION_REFUSED). A datagram enters through receive().
struct endpoint : std::enable_shared_from_this<endpoint>
{
    core_host* host{};
    std::shared_ptr<configuration> config;
    // A new path's congestion controller, path policy and scheduler.
    path_binding (*make_path)();
    // The ports the connections use; the host owns their sockets. `port` is the first one and the server's port.
    port_ref port, alternate, draining_socket, preferred_port;
    // A server's further ports (listener_base::add_port): they accept new handshakes like `port`.
    std::vector<port_ref> extra_ports;
    std::map<std::uint32_t, port_ref> path_sockets;
    wire::preferred_address advertised;
    std::map<buffer, std::weak_ptr<connection_state>, cid_less> routes;
    std::map<buffer, std::shared_ptr<terminal_route>, cid_less> terminal;
    // When each closing route expires, earliest first.
    std::multimap<stamp, std::pair<std::vector<buffer>, std::shared_ptr<terminal_route>>> terminal_expiry;
    std::map<buffer, std::weak_ptr<connection_state>> reset_routes;
    // A server runs every handshake inside the endpoint (`handshakes`, in arrival order) and queues a connection for
    // accept() (`pending`) only once its handshake completes, so a peer that never finishes holds no place in the
    // accept queue and cannot delay the connections behind it (RFC 9000, Sections 8 and 21.1.1.1).
    // backlog_limit: completed connections the application has not accepted yet.
    // handshake_limit: handshakes in progress. Each holds connection and TLS state until it completes or its
    //   handshake timeout, which runs from the first Initial, expires.
    // unvalidated_limit: handshakes in progress from addresses not yet validated. Such an Initial costs a sender one
    //   datagram it may spoof, so beyond this share new clients are answered with a stateless Retry instead: a real
    //   client returns with a token and continues, a spoofed source never does.
    static constexpr std::size_t backlog_limit = 256, handshake_limit = 256, unvalidated_limit = 64;
    std::deque<std::shared_ptr<connection_state>> pending, handshakes;
    std::size_t connection_count{};
    // Closing and draining connections (RFC 9000, Section 10.2), each kept for three probe timeouts. Past
    // terminal_limit a closing connection keeps no state and its peer is answered with stateless resets.
    static constexpr std::size_t terminal_limit = 4096;
    std::size_t terminal_routes{};
    // A Retry token returns within one handshake. A NEW_TOKEN serves a later connection from the same address
    // and validates one handshake: `new_tokens` also remembers the tokens already used, at most 65536 of them.
    static constexpr std::chrono::seconds retry_token_lifetime{30};
    static constexpr std::chrono::hours new_token_lifetime{2};
    tls::ticket_keys tokens{retry_token_lifetime}, new_tokens{new_token_lifetime};
    // The keys in use: these, or the ones the workers of a listener group share.
    tls::ticket_keys* retry_keys = &tokens;
    tls::ticket_keys* new_token_keys = &new_tokens;
    std::array<std::byte, 32> reset_key{};
    std::size_t cid_length{};
    bool open = true;

    endpoint(core_host&, port_ref, std::shared_ptr<configuration>, path_binding (*path_factory)());
    endpoint(const endpoint&) = delete;
    endpoint& operator=(const endpoint&) = delete;
    virtual ~endpoint();

    stamp now() const
    {
        return host->now();
    }

    // Open and its host still running.
    bool live() const
    {
        return open && host->running();
    }

    // Throws unless the endpoint is open and the caller runs on its host.
    void check() const;
    // Stops every connection and forgets the routes. A host that owns sockets closes them too.
    virtual void close();
    // close() without the sockets: stops the connections and clears the tables.
    void stop_connections();

    bool holds(const local_port& s) const
    {
        const auto same_port = [&](const port_ref& p) { return p.get() == &s; };
        return same_port(port) || same_port(preferred_port) || same_port(draining_socket) || same_port(alternate)
               || std::ranges::any_of(path_sockets, [&](const auto& entry) { return same_port(entry.second); })
               || std::ranges::any_of(extra_ports, same_port) || lingers(s);
    }

    // The port a stateless reply to a datagram that arrived on `ingress` leaves from: null for `port`.
    local_port* reply_port(const port_ref& ingress) const
    {
        return std::ranges::find(extra_ports, ingress) != extra_ports.end() ? ingress.get() : nullptr;
    }

    // Routes a client left without path validation, until each closes: its connection ID is retired then, and its
    // socket, unless still in use, retires.
    std::vector<lingering_route> lingering_routes;
    // Keeps a route the client has just left; one whose deadline has passed closes at once.
    void linger(lingering_route route);
    // Closes the lingering routes whose deadline has passed, or with `stopped`, every route of that connection, whose
    // connection IDs no longer matter.
    void close_lingering(const connection_state* stopped = nullptr);
    // When on_timer() has work next: a terminal route, a lingering route or a retiring port expires.
    stamp next_alarm() const;

    // The lingering route on which a datagram from `peer` arrives at `s`, or null.
    const lingering_route* lingering(const local_port& s, const udp::endpoint& peer) const
    {
        const auto it = std::ranges::find_if(
            lingering_routes,
            [&](const auto& route) { return route.socket.get() == &s && same_endpoint(route.peer, peer); }
        );
        return it == lingering_routes.end() ? nullptr : &*it;
    }

    bool lingers(const local_port& s) const
    {
        return std::ranges::any_of(lingering_routes, [&](const auto& route) { return route.socket.get() == &s; });
    }

    bool retires(const local_port& s) const
    {
        return std::ranges::any_of(retiring, [&](const auto& entry) { return entry.first.get() == &s; });
    }

    // Ports no connection uses any more whose writer may still hold a PATH_RESPONSE: the response, and nothing else,
    // leaves on the tuple its challenge arrived on (RFC 9000, Section 8.2.2) before the host releases the port, once
    // its queue has emptied after the response or at the latest by the deadline beside it.
    std::vector<std::pair<port_ref, stamp>> retiring;
    // Releases a port the connections no longer use: at once when its writer is idle and holds no PATH_RESPONSE,
    // else when its writer has finished its queue (release_retired), or at `deadline`.
    void retire_port(port_ref, stamp deadline);
    // Releases the retiring ports that hold no PATH_RESPONSE and whose writers are idle or have emptied their queue,
    // and those whose deadline has passed. Each finished packet of a connection calls it while a port retires.
    void release_retired();

    // One received datagram, its ECN codepoint and, on a wildcard-bound port, the local address it reached.
    template <bool tracing>
    void receive(
        const port_ref&,
        const udp::endpoint& peer,
        bytes,
        unsigned ecn,
        const udp::packet_info* arrival = nullptr
    );
    // Terminal routes that expire.
    void on_timer();
    // The socket of `port` failed with `reason`: the connections that need it give it up or fail.
    void port_failed(const port_ref&, const std::error_code& reason);
    // Queues a datagram on `via` (the endpoint's port by default); false if the queue is full or the transform
    // dropped it (then `*filtered`). A `reserved` datagram, a connection's one CONNECTION_CLOSE, joins a full queue.
    bool send(
        udp::endpoint,
        buffer,
        local_port* via = nullptr,
        bool candidate_path = false,
        bool ect0 = false,
        std::weak_ptr<connection_state> connection = {},
        std::uint32_t path_id = 0,
        const udp::packet_info* source = nullptr,
        bool path_mtu_limited = false,
        const std::optional<queued_packet>& quic = {},
        bool* filtered = nullptr,
        send_slice slice = {},
        bool reserved = false
    );
    // A prepared packet already owns its route snapshot and its bytes. Move
    // those straight into the queue, after the same admission checks as send().
    bool enqueue_packet(
        route_pin&&,
        buffer&&,
        local_port* via,
        bool candidate_path,
        bool ect0,
        std::uint32_t path_id,
        bool path_mtu_limited,
        const std::optional<queued_packet>& quic,
        bool* filtered,
        std::span<std::byte> region,
        std::uint8_t number_offset,
        bool reserved
    );

    // Whether a queued datagram may still leave: its connection and path are open and its keys and route current.
    // With `submit` the connection accounts for it as submitted.
    // A deferred ACK Delay is stamped and its packet sealed here, as the socket takes it.
    bool live(outgoing_packet& packet, const local_port& socket, bool submit = false) const
    {
        std::shared_ptr<connection_state> owner;
        return live(packet, socket, owner, submit);
    }

    // The native writer may retain one owner while preparing a synchronous batch.
    bool live(outgoing_packet&, const local_port&, std::shared_ptr<connection_state>&, bool submit = false) const;
    // A queued datagram left the queue with `result`.
    static void finish(const outgoing_packet&, output_result result);
    template <bool tracing>
    void dispatch(const port_ref&, const udp::endpoint&, bytes, unsigned, const udp::packet_info* arrival);
    void stateless_reset(
        bytes id,
        std::size_t packet_size,
        const udp::endpoint&,
        local_port& via,
        const udp::packet_info* arrival
    );
    /// Closes the endpoint; its open connections report `reason`.
    void fail(const std::error_code& reason);
    enum class admission
    {
        start,
        retry,
        refuse
    };
    // Whether to start a handshake for a client from `source`. A client `validated` by a NEW_TOKEN passes the token
    // and its expiry: the token is spent only if the handshake is admitted, and if it can no longer be spent the
    // client is unvalidated after all, and `validated` is cleared.
    admission admit(const std::string& source, bool& validated, bytes new_token = {}, stamp new_token_expires = {});
    void refuse(const wire::header&, const udp::endpoint&, const udp::packet_info*, local_port* via = nullptr);
    void handshake_complete(const std::shared_ptr<connection_state>&);
    buffer cid();
    buffer new_token(const udp::endpoint&, std::uint32_t version);
    void retain_terminal(const connection_state&, buffer);
    void forget_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>&);
    void expire_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>&);
    bool handle_reset(bytes token, const udp::endpoint&);
    buffer register_reset(bytes token, const std::shared_ptr<connection_state>&);
    buffer reset_token(bytes id) const;
    // Seconds on the clock, for address validation tokens.
    std::uint64_t seconds_now() const;
    // Gives a path's port back: released to the host unless the endpoint still holds it.
    void release_path_port(std::uint32_t id);
};

// draft-ietf-quic-ack-frequency-14 on path zero's application space: what the peer asked of this endpoint's
// acknowledgements, and what this endpoint last asked of the peer's.
struct ack_frequency
{
    // Receiving: the peer's latest ACK_FREQUENCY, or the RFC 9000 behaviour before one arrives.
    std::optional<std::uint64_t> received_sequence;
    std::uint64_t threshold = 1, reordering = 1;
    micros max_delay = std::chrono::milliseconds(max_ack_delay);
    // Sending: the next sequence number and the values last requested, when.
    std::uint64_t next_sequence{}, requested_threshold = 1, requested_reordering = 1;
    micros requested_delay{};
    stamp requested_at{};

    // The sender has asked the peer to acknowledge less often than RFC 9000 does.
    bool reduced() const
    {
        return requested_threshold > 1;
    }
};

// NOLINTNEXTLINE(misc-multiple-inheritance): path zero's recovery state is the connection's own
struct connection_state
    : std::enable_shared_from_this<connection_state>
    , path_recovery
{
    std::shared_ptr<endpoint> owner;
    path_binding path;
    std::shared_ptr<path_validation> candidate;
    std::optional<std::uint64_t> latest_nonprobing;
    buffer active_dcid;
    std::uint64_t used_peer_id{}, active_route_id{}, next_route_id{};
    bool migrating{}, hopping{};
    std::map<std::uint32_t, multipath_route> paths;
    std::map<buffer, std::uint32_t, cid_less> path_cids;
    std::uint32_t peer_path_limit{}, local_path_limit{};
    std::optional<std::uint32_t> reported_path_limit;

    bool zero_abandoned{};
    std::uint32_t selected_path{};
    stamp application_send_at = never;
    bool has_validated_extra() const;
    bool validating_extra() const;
    bool usable(std::uint32_t) const;
    bool has_alternative(std::uint32_t) const;

    path_recovery& recovery_for(std::uint32_t id)
    {
        return id ? paths.at(id).recovery : static_cast<path_recovery&>(*this);
    }

    const path_recovery& recovery_for(std::uint32_t id) const
    {
        return id ? paths.at(id).recovery : static_cast<const path_recovery&>(*this);
    }

    path_statistics statistics_for(std::uint32_t id) const;

    const path_binding& controller_for(std::uint32_t id) const
    {
        return id ? paths.at(id).controller : path;
    }

    packet_space& application_space(std::uint32_t id)
    {
        return id ? paths.at(id).packets : spaces[2];
    }

    path_view route_for(std::uint32_t id) const;
    sched::path_candidate select_path(std::size_t budget, stamp now, bool indivisible = false);
    void switch_path(std::uint32_t id, std::string_view reason);
    void retire_data_path(std::uint32_t id, std::string_view reason);
    void evacuate(std::uint32_t id);
    template <bool tracing>
    bool send_on(
        std::uint32_t id,
        bytes payload,
        item content = {},
        packet_probe purpose = packet_probe::none,
        std::optional<std::uint32_t> ack_path = {}
    );

    bool multipath() const
    {
        return parameters_set && local.initial_max_path_id && remote.initial_max_path_id;
    }

    // The path's entry, created with its recovery started now.
    multipath_route& path_entry(std::uint32_t id);
    void provision_paths();
    void issue_path_id(std::uint32_t id);
    void path_abandon(const wire::path_abandon_frame&);
    void path_status(const wire::path_status_frame&);
    void path_new_connection_id(const wire::path_new_connection_id_frame&);
    void path_retire_connection_id(const wire::path_retire_connection_id_frame&);
    void path_cids_blocked(const wire::path_cids_blocked_frame&);
    void observe_extra(path_view, std::size_t);
    void extra_challenge(path_view, bytes data);
    void extra_response(path_view, bytes data);
    void abandon_extra(std::uint32_t);
    void advertise_backup(std::uint32_t, bool);
    void release_extra_sockets();
    void extra_event(std::uint32_t, std::string_view);

    bool using_preferred_port{};
    // A server connection whose active path uses one of the endpoint's extra ports (listener_base::add_port).
    port_ref home_port;

    const port_ref& primary_port() const
    {
        if (using_preferred_port && owner->preferred_port)
        {
            return owner->preferred_port;
        }
        return home_port ? home_port : owner->port;
    }

    const udp::packet_info* primary_source(const port_ref& socket) const
    {
        return !local_source.local_address.empty() && (socket == owner->port || (home_port && socket == home_port))
                   ? &local_source
                   : nullptr;
    }

    bool active(path_view r) const
    {
        return !r.path_id && r.socket == primary_port() && same_endpoint(peer, r.peer);
    }

    bool allow(path_view, kind) const;
    bool observe(path_view, std::size_t, const wire::plaintext&);
    void path_challenge(path_view, bytes data);
    void path_response(bytes data);
    void finish_observation(path_view, std::uint64_t, bool);
    bool probe_path(path_validation&, std::uint32_t id = 0, bytes response = {});
    void abandon_path();
    // Makes the validated candidate the active path. The client's previous socket retires, and its previous
    // connection ID with it, or with `linger_until` the route it left lingers until then (switch_route).
    void activate_path(std::optional<stamp> linger_until = std::nullopt);
    void clear_output_waiter(std::uint32_t id = 0);
    std::size_t send_probe(path_view, bytes, bool response = false);
    void path_event(const path_validation&, std::string_view) const;
    void restart_recovery();

    bool responding_to_migration() const
    {
        // RFC 9000 section 9.6.2 keeps non-probing traffic on the original
        // server address until the preferred path has passed validation.
        return candidate && !candidate->initiated && candidate->migrating
               && (!owner->preferred_port || using_preferred_port || candidate->socket != owner->preferred_port
                   || candidate->validated);
    }

    std::uint64_t output_route_id() const
    {
        return responding_to_migration() ? candidate->id : active_route_id;
    }

    // Application commands that move the connection: start validating `socket` towards `remote` for a migration,
    // or for the additional path `id`. The caller waits for the outcome.
    std::shared_ptr<path_validation> start_migration(port_ref socket, const udp::endpoint& remote);
    // A client command that moves path zero to `socket` and `remote` at once, without validating the route
    // (connection_base::switch_route), with a fresh connection ID of the peer's when one is spare. The route it left
    // lingers until `linger_until`.
    void switch_route(port_ref socket, const udp::endpoint& remote, stamp linger_until);
    void start_path(std::uint32_t id, port_ref socket, const udp::endpoint& remote);
    // The ID of an unused path whose CIDs both sides hold, or zero while one is still on its way. Throws when no
    // path ID is left.
    std::uint32_t claim_path();
    void retire_peer_id(std::uint64_t);
    // RETIRE_CONNECTION_ID (or PATH_RETIRE_CONNECTION_ID) frames for peer CIDs that await acknowledgement, by
    // sequence number, on path zero; each multipath_route keeps its own. A sequence number is retired once while its
    // frame is outstanding (RFC 9000, Section 19.15), and when a peer makes more than
    // max_unacknowledged_retirements of them outstanding on one path the connection closes with
    // CONNECTION_ID_LIMIT_ERROR (RFC 9000, Section 5.1.2). 32 is eight complete replacements of the four CIDs this
    // endpoint accepts (active_connection_id_limit 4): a peer that rotates CIDs every round trip leaves a handful
    // unacknowledged, while one that withholds ACKs or replays stale NEW_CONNECTION_ID frames reaches it quickly.
    std::map<std::uint64_t, item> peer_retirements;
    static constexpr std::size_t max_unacknowledged_retirements = 32;
    // `from_peer` applies the limit to retirements a peer's frames force; local ones stay unlimited.
    void retire_peer_cid(std::uint32_t path_id, std::uint64_t sequence, bool from_peer);
    std::unique_ptr<qlog_trace> log;
    udp::endpoint peer;
    // Path zero's local address on a wildcard-bound server port (see path_view::source).
    udp::packet_info local_source;
    std::optional<tls::handshake13> tls;
    std::array<epoch, 4> keys;
    std::array<packet_space, 3> spaces;
    void start_ecn(std::uint32_t id = 0);
    void set_ecn(std::uint32_t id, ecn_state, std::string_view);
    micros ecn_trial_duration(std::uint32_t id) const;
    void check_ecn_timer(std::uint32_t id, stamp);
    bool mark_ecn(std::uint32_t id, const local_port&);
    void sent_marked(std::uint32_t id = 0);
    void validate_ecn(std::uint32_t id, packet_space&, const wire::ack_frame&, stamp);
    void start_mtu(std::uint32_t id = 0, bool same_path = false, bool base_validated = false);
    template <bool tracing>
    void probe_mtu(std::uint32_t id, stamp now);
    void ack_mtu(std::uint32_t id, const wire::ack_frame&, stamp);
    void reject_mtu(std::uint32_t id, stamp now, bool too_large);
    void lost_large_packet(std::uint32_t id, std::size_t);
    void log_mtu(std::uint32_t id, std::optional<std::size_t> old) const;
    stamp mtu_deadline(std::uint32_t id) const;

    std::size_t send_mtu(std::uint32_t id) const
    {
        return !id && responding_to_migration() ? base_mtu : recovery_for(id).pmtu.current;
    }

    std::size_t packetization_mtu(std::uint32_t id) const
    {
        const auto mtu = send_mtu(id);
        if (mtu <= ethernet_payload)
        {
            return mtu;
        }
        const auto& cc = controller_for(id);
        return std::min<std::uint64_t>(mtu, std::max<std::uint64_t>(base_mtu, cc.window(cc.controller)));
    }

    std::size_t largest_send_mtu() const;

    std::uint64_t peer_datagram_limit() const noexcept
    {
        // Keep the assumption out of 0-RTT, saved transport parameters and HTTP/3 negotiation.
        return remote.max_datagram_frame_size.value_or(parameters_set ? owner->config->assumed_peer_datagram_limit : 0);
    }

    std::size_t pending_packet_size(kind, const item&, std::size_t known_size = 0) const;
    std::size_t initial_payload_limit() const;
    void fit_initial_frame(packet_space&, const item&);
    void select_pto(kind, std::uint32_t id, bool ping_only);
    template <bool tracing>
    void send_pending_pto(std::uint32_t id);

    bool fit_application_frame(packet_space&, const item&, std::size_t mtu);
    // A contiguous primary-path bundle can keep its references in pending.
    // A nonzero returned length means send_bundle must transfer them on success.
    std::pair<item, std::size_t> bundle(
        const packet_space&,
        std::size_t room,
        std::size_t* ready_bytes = nullptr
    ) const;
    void settle(const item&);
    // A reset stream gives back its share of the send buffer at once. Its frames are dropped as they come up, from the
    // queue or for retransmission, rather than looked for in every queued and in-flight packet: frames queued before
    // abandon_floor are checked as they are sent, and frames chosen for retransmission or a probe always.
    void abandon_output(stream_buffer&);
    std::uint64_t frames_queued{}, abandon_floor{};

    // Whether a frame at the head of the queue belongs to a reset stream; it is then settled as done.
    bool drop_abandoned(transmission& content) const
    {
        if (content.order >= abandon_floor || !content.abandoned())
        {
            return false;
        }
        content.done = true;
        return true;
    }

    wire::parameters local, remote;
    buffer original, source, destination, first_peer, retry_id, token;
    std::map<std::uint64_t, peer_cid> peer_ids;
    std::map<std::uint64_t, buffer> local_ids;
    // The NEW_CONNECTION_ID frame of each live local CID issued after the handshake, by sequence number. A peer may
    // retire only a CID whose frame has left (RFC 9000, Section 19.16), and each retirement is replaced one for one,
    // so it gains at most one new CID per live CID per round trip, and every one of them is sent before it can be
    // retired again: the queue cannot outgrow the live set, whose size this endpoint chooses.
    std::map<std::uint64_t, item> id_announcements;
    std::uint64_t current_id{}, retire_before{}, next_id = 1;
    std::uint32_t version{}, chosen{}, negotiated_retry{};
    std::string peer_name;

    token_store::cache_key token_key() const
    {
        return {peer.address, peer.port, peer.scope_id, peer_name, version};
    }

    buffer close_packet, packet_destination;
    // Where our CONNECTION_CLOSE was queued, and its place in that queue.
    std::shared_ptr<local_port> close_output;
    std::uint64_t close_sequence{};
    bool version_locked{}, peer_validated{};
    // Only socket workers can donate empty stream windows after a burst.
    bool reuse_stream_windows{};
    // One opportunity to return a FIN ACK for each reported bidirectional limit.
    bool awaiting_bidi_credit{};
    std::optional<wire::protection> original_rx;
    stream_index<stream_buffer> streams;
    // Out-of-order STREAM fragments held across all streams. 8192 fragments cost under 1 MB of overhead per
    // connection. With adjacent data coalesced a fragment marks a gap, and only a peer sending tiny frames at
    // scattered offsets, or a loss pattern no real path shows, leaves thousands of gaps open in one window.
    std::shared_ptr<std::size_t> stream_fragments = std::make_shared<std::size_t>();
    static constexpr std::size_t max_stream_fragments = 8192;
    std::deque<std::shared_ptr<stream_buffer>> incoming;
    std::array<std::uint64_t, 2> opened{};
    // Highest stream count used by the peer and closed slots awaiting a MAX_STREAMS update, by direction.
    std::array<std::uint64_t, 2> peer_opened{}, released_slots{};

    // Stream IDs never repeat. Above every FIN ACK or reset seen so far,
    // attached streams still have clear end flags. This is a conservative
    // bound across all four ID spaces, never a consumable notification.
    std::uint64_t signalled_end{};

    void note_end_signal(const stream_buffer& stream) noexcept
    {
        signalled_end = std::max(signalled_end, stream.id + 1);
    }

    void advertise_stream_credit(bool uni, bool blocked = false);
    // A fresh grant may wait one dispatch turn only while the previous limit still has spare slots.
    std::uint64_t credit_turn_limit{};
    bool yield_stream_credit();
    std::array<std::map<std::uint64_t, std::uint64_t>, 4> closed_streams;
    std::uint64_t buffered_send{};

    // Bound retention independently of stream credit: a single lost frame
    // may be the last reference to an otherwise unneeded file.
    std::unique_ptr<body_slice::pins> pinned_bodies;
    body_slice pin_body(const std::shared_ptr<const std::string>& body);
    void enqueue_datagram(item frame);
    void release_datagram(const transmission& frame);
    datagram_queue datagrams;
    datagram_statistics datagram_counts;
    std::size_t queued_datagrams{}, queued_datagram_bytes{};
    bool reading_datagram{};
    std::optional<std::uint64_t> blocked_at;
    std::array<std::optional<std::uint64_t>, 2> streams_blocked_at;
    std::vector<std::vector<std::byte>> early_requests;
    std::size_t early_stream_count{};
    bool finish_early_requests{};
    unsigned early_initial_retries{};
    std::uint64_t total_sent{};
    std::uint64_t total_received{};
    // Set from the configuration as the connection starts.
    receive_window window{std::uint64_t{4} * 1024 * 1024, std::uint64_t{4} * 1024 * 1024};
    // idle_since starts with the connection.
    stamp idle_since{}, expiry = never, armed_expiry = never;
    // A frame declared lost this many times, over at least retransmission_period() since its first loss, closes the
    // connection: the peer keeps acknowledging the packets around it but never one that carries it. On a lossy path
    // a frame lost that often in a row is improbable, and over that long all but impossible, as loss detection
    // retransmits it within a round trip or two.
    static constexpr unsigned retransmission_limit = 16;
    micros retransmission_period() const;
    // Counts a loss of `frame`; true once it is past the limit. The caller throws unacknowledged when it is done
    // with the packets it declared lost.
    bool retransmitted(transmission& frame, stamp now) const;
    // Retry invalidates writes but only version negotiation restarts packet numbering.
    std::uint64_t send_generation{}, send_space_generation{};
    stamp send_retry_at = never;
    unsigned initial_size_rejections{};
    // A path that refuses datagrams of at most 1200 bytes as too large for this many retry rounds (about 1.3 s)
    // cannot carry QUIC: it is retired when another path is usable, and otherwise the connection closes with
    // NO_VIABLE_PATH.
    static constexpr unsigned max_size_rejections = 16;
    // Writes the ACK Delay of an unsealed ACK-only packet as the socket takes it and seals the packet; false drops it
    // when its keys changed since. A dropped ACK is sent again.
    bool stamp_ack(outgoing_packet&);
    void output_submitted(const queued_packet&, std::uint32_t id);
    // The writer of a path resumes after a stall: what waited leaves now, so pacing, the probe timer and the send
    // times of the waiting packets start from now.
    void resume_output(packet_space&, std::uint32_t id, stamp now);
    // When a stall of path `id` fails it: three probe timeouts after it began, or never.
    stamp stall_limit(std::uint32_t id) const;
    void output_deferred(const queued_packet&, std::uint32_t id);
    void output_finished(const queued_packet&, std::uint32_t id, output_result);
    std::uint64_t received_bytes{}, sent_bytes{};
    bool open = true, queued{}, address_valid{}, connected{}, confirmed{}, early_sent{}, parameters_set{},
         authenticated_packet{};
    bool connecting{}, opening{}, accepting{}, idle_restart{}, sent_phase{}, received_phase{}, phase_acked{}, closing{};
    std::uint64_t tx_generation_count{};
    // Key updates of the sending keys so far: an unsealed queued packet is sealed only with the keys it was built for.
    std::uint64_t key_epoch{};
    std::array<std::uint8_t, 8> fixed_bit_random{};
    unsigned fixed_bit_remaining{};
    crypto::secret_buffer tx_secret, rx_secret, next_secret;
    std::optional<wire::protection> previous_rx, next_rx;
    stamp previous_expiry = never, early_expiry = never;
    std::uint64_t authentication_failures{};
    stamp idle_deadline() const;
    // When to close a connection whose peer keeps sending packets of its own but acknowledges none of ours: once a
    // path has run, since its last new acknowledgment, unanswered_probe_limit probe timeouts that the peer followed
    // with packets of its own (path_recovery::unanswered_probes; probes into silence neither count nor end the run, and
    // the backoff keeps rounds at most a minute apart), and retransmission_period() has passed since the oldest packet
    // outstanding or the last new acknowledgment. Never while nothing is outstanding or the writer waits, nor while the
    // peer is quiet: that is the idle timeout's case, or an outage the application chose to wait out without one.
    stamp ack_deadline() const;
    static constexpr unsigned unanswered_probe_limit = 10;
    // When the peer's last packet was processed, and when one of ours was last newly acknowledged.
    stamp last_received{}, last_acknowledged{};
    stamp validation_deadline() const;
    // When to send a keep-alive PING (transport_options::keep_alive): a keep-alive period after the peer's last
    // packet, once per such silence. Never without keep-alive, before the handshake completes or while closing.
    stamp keep_alive_deadline() const;
    bool keep_alive_sent{};
    // A server bounds each handshake from its first Initial (transport_options::handshake_timeout).
    stamp handshake_deadline = never;
    // The address group a server admits this client's handshake under (see endpoint::admit).
    std::string handshake_source;
    std::exception_ptr failure;
    // The error code of the CONNECTION_CLOSE the peer sent, by frame type (0x1c or 0x1d).
    std::optional<std::uint64_t> peer_transport_error, peer_application_error;
    explicit connection_state(std::shared_ptr<endpoint>);
    connection_state(const connection_state&) = delete;
    connection_state& operator=(const connection_state&) = delete;
    virtual ~connection_state();

    stamp now() const
    {
        return owner->now();
    }

    // Tells the host the application may have progress to collect.
    void notify(bool incoming_stream = false)
    {
        owner->host->notify(*this, incoming_stream);
    }

    // The input the host owes after schedule(): `assemble` builds and queues what the connection can send (a host
    // may also write it out), then the application hears of the progress.
    template <class Assemble>
    void run_scheduled(Assemble&& assemble)
    {
        if (open && owner->open && std::exchange(queued, false))
        {
            try
            {
                if (credit_turn_limit && yield_stream_credit())
                {
                    return;
                }
                assemble();
                notify();
            }
            catch (...)
            {
                fail(std::current_exception());
            }
        }
    }

    void run_scheduled();
    // The host's alarm for the deadline that refresh() last armed.
    void on_timer();
    // Assembles and queues what can be sent now, with or without qlog.
    void flush_now();

    tls::handshake13& handshake_engine()
    {
        if (!tls)
        {
            throw std::logic_error("QUIC TLS handshake has not started");
        }
        return *tls;
    }

    bool server() const
    {
        return owner->config->mode == role::server;
    }

    void check(bool established = true) const;
    void stop();
    void finish_log(
        std::string_view side,
        std::string_view trigger,
        std::optional<std::uint64_t> code = {},
        bool app = false
    );
    void drain();
    /// Stops without a CONNECTION_CLOSE; pending and later operations report `reason`.
    void abort(const std::error_code& reason);
    // `trigger`: the qlog trigger of the close, when not the one `application` implies.
    void close(std::uint64_t code, bool application, std::string_view trigger = {});
    void fail(const std::exception_ptr&);
    void schedule();
    template <bool tracing>
    void flush();
    stamp batch_deadline(const packet_space& packets) const;
    void refresh();
    template <bool tracing>
    void timeout();
    void start(std::string name);
    void initial_keys(bytes dcid);
    void install(kind level, crypto::direction dir);
    void receive_crypto(kind level, const wire::crypto_frame&);
    void sync();
    void apply_parameters(bytes encoded);
    void submit(const tls::handshake_message&);
    template <bool tracing>
    void receive(const wire::header&, bytes, path_view);
    template <bool tracing>
    void frames(kind, wire::plaintext, std::size_t packet_size, path_view);
    template <bool tracing, class T>
    void receive_frame(frame_context&, const T&);
    // One handler per frame type (frame_handlers.cpp).
    template <bool tracing>
    void on_frame(frame_context&, const wire::padding_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::ping_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::ack_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::reset_stream_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::stop_sending_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::crypto_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::new_token_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::stream_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::max_data_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::max_stream_data_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::max_streams_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::data_blocked_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::stream_data_blocked_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::streams_blocked_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::new_connection_id_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::retire_connection_id_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_challenge_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_response_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::connection_close_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::handshake_done_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::datagram_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_ack_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_abandon_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_status_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_new_connection_id_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_retire_connection_id_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::max_path_id_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::paths_blocked_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::path_cids_blocked_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::ack_frequency_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::immediate_ack_frame&);
    template <bool tracing>
    void on_frame(frame_context&, const wire::reset_stream_at_frame&);
    // Resets the sending part of `s` with `code`, still delivering its first `reliable` bytes: RESET_STREAM_AT when
    // `reliable` is not 0, else RESET_STREAM (draft-ietf-quic-reliable-stream-reset-11, Section 5). A later call may
    // only lower `reliable`.
    void reset_sending(stream_buffer& s, std::uint64_t code, std::uint64_t reliable);
    // Settles the queued and in-flight STREAM frames of `s` from offset `reliable` on, and returns their bytes to the
    // send buffer. Only a RESET_STREAM_AT pays for this walk; a RESET_STREAM drops frames as they come up.
    void abandon_beyond(stream_buffer& s, std::uint64_t reliable);
    // The peer's reset of `s` reaches the application: reads fail from now on.
    void reset_received(stream_buffer& s, std::uint64_t code);
    ack_frequency ack_rate;
    // Whether ack-eliciting packet `number` of application space `s` on path zero needs an ACK at once.
    bool acknowledge_now(packet_space& s, std::uint64_t number, std::uint64_t expected, unsigned ecn, bool requested);
    // The sender policy of request_ack_frequency, after an ACK on path zero: may queue an ACK_FREQUENCY frame.
    void update_ack_frequency(stamp now);
    // A PTO probe that asks the peer to acknowledge at once, once it was asked to acknowledge less often.
    item immediate_probe(const item& probe) const;

    // `ack_delay` marks an ACK-only 1-RTT payload (see ack_delay_slot and ack_stamp).
    // With a nonzero ready budget, take the full STREAM at the front only
    // once admitted, returning the slot to the scheduler on the same turn.
    template <bool tracing>
    bool send_packet(
        kind,
        bytes,
        item = {},
        const path_view* probe = nullptr,
        bytes probe_cid = {},
        packet_probe purpose = packet_probe::none,
        pacing_turn* turn = nullptr,
        std::optional<std::uint32_t> ack_path = {},
        std::optional<ack_delay_slot> ack_delay = {},
        std::size_t ready_budget = 0
    );
    bool send_stream_run(packet_space&, pacing_turn&, std::size_t);
    bool send_bundle(item, pacing_turn&, std::size_t count, std::size_t size, std::size_t frame_budget);
    template <bool tracing, class Options>
    bool assemble_packet(const Options&, bytes, item&, pacing_turn*, std::size_t);
    item enqueue(kind, buffer);
    template <bool tracing>
    void ack(kind, const wire::ack_frame&, bool on_active_path, std::uint32_t id = 0);
    // One acknowledged packet of `s`: recovery, the congestion controller and its frames.
    void acknowledge_sent(
        kind,
        packet_space& s,
        sent_history<sent_packet>::const_iterator it,
        std::uint32_t id,
        bool on_active_path,
        stamp now,
        bool fresh_rtt
    );
    template <bool tracing>
    void detect_loss(packet_space&, stamp, std::uint32_t id = 0);
    void resolve(const sent_packet&, loss_history::outcome, stamp, std::uint32_t id = 0);
    void discard(kind);
    micros pto(bool app, std::uint32_t id = 0) const;
    void change_keys(bool peer_update = false);
    void issue_id();
    void issue_spare_ids();
    void rotate();
    std::shared_ptr<stream_buffer> stream_for(std::uint64_t, bool defer_announcement = false);
    std::shared_ptr<stream_buffer> new_stream(stream_type);
    // STREAM data, or with `reset` a RESET_STREAM whose final size is `offset`.
    // True for a complete response when our next bidirectional opener is waiting for credit.
    bool receive_stream(
        std::uint64_t id,
        std::uint64_t offset,
        bytes data,
        bool fin,
        std::optional<std::uint64_t> reset,
        bool early,
        buffer* single_frame = nullptr,
        std::optional<std::uint64_t> reliable = {}
    );
    void consumed(stream_buffer&, std::uint64_t);
    void release(stream_buffer&);
    bool stream_closed(std::uint64_t id) const;
    void send_stream(
        const std::shared_ptr<stream_buffer>&,
        bytes,
        bool fin,
        kind level = kind::application,
        bytes tail = {},
        const body_slice& backing = {},
        std::size_t stride = 0
    );

    epoch& key(kind k)
    {
        return keys[k == kind::application ? 3 : static_cast<std::size_t>(k)];
    }

    const epoch& key(kind k) const
    {
        return keys[k == kind::application ? 3 : static_cast<std::size_t>(k)];
    }

    packet_space& space(kind k)
    {
        return spaces[k == kind::initial ? 0 : k == kind::handshake ? 1 : 2];
    }
};

struct stream_state
{
    std::shared_ptr<connection_state> owner;
    std::shared_ptr<stream_buffer> data;
    bool reading{}, writing{};
    stream_state() = default;
    stream_state(const stream_state&) = delete;
    stream_state& operator=(const stream_state&) = delete;
    stream_state(stream_state&&) = delete;
    stream_state& operator=(stream_state&&) = delete;
    // Releases the stream's buffer from its connection: one owner, shared through the handles.
    ~stream_state();
    void check() const;
    std::uint64_t write_capacity() const;
};

// Application commands on one stream. read_stream() copies into `out` (nullopt: no data yet, 0: FIN) or, given
// `chunk`, may hand over a whole receive chunk instead; without `defer_credit` the bytes return their flow-control
// credit at once. write_stream() queues what the flow-control windows allow of `first` then `second`, with FIN after
// the last byte if `fin` and everything fits, and returns the bytes it took.
std::optional<std::size_t> read_stream(
    stream_state&,
    std::span<std::byte> out,
    bool defer_credit = false,
    stream_chunk* chunk = nullptr
);
std::size_t write_stream(
    stream_state&,
    bytes first,
    bytes second = {},
    bool fin = false,
    const std::shared_ptr<const std::string>* backing = nullptr
);

micros probe_interval(const connection_state&);
udp::endpoint canonical(const udp::endpoint&);
bool same(bytes a, bytes b);
} // namespace pace::quic::detail
