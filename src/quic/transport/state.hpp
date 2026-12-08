#pragma once
#include <pace/quic/connection.hpp>
#include "quic/native/wire.hpp"
#include "quic/transport/packet_counts.hpp"
#include "quic/transport/qlog.hpp"
#include "quic/transport/sent_history.hpp"
#include "runtime/reactor_signal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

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
constexpr std::size_t base_mtu = 1200, segment = 960, stream_window = std::size_t{256} * 1024,
                      connection_window = std::size_t{4} * 1024 * 1024;

constexpr std::size_t ethernet_payload = 1472; // Largest UDP payload in a 1500-byte IPv4 packet.
constexpr std::size_t pacing_burst = 10 * base_mtu;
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
    return static_cast<std::size_t>(
        std::clamp<std::uint64_t>(std::min(rate / 1000, delivered), pacing_burst, 64 * std::min(mtu, ethernet_payload))
    );
}

inline stamp pace_packet(stamp next, stamp now, std::size_t size, std::uint64_t rate, std::size_t burst = pacing_burst)
{
    rate = std::max<std::uint64_t>(1, rate);
    const auto credit = std::chrono::nanoseconds((burst - std::min(size, burst)) * nanos_per_second / rate);
    return std::max(next, now - credit) + pacing_interval(size, rate);
}

enum class packet_probe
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
    std::size_t datagram_limit;
    std::uint64_t initial_bidi_streams = 64, initial_uni_streams = 64;
    std::optional<std::uint32_t> initial_max_path_id;
    bool retry, disable_migration;
    std::optional<trace::qlog> log_destination;
    // Zero advertises no idle timeout.
    std::chrono::milliseconds idle_timeout;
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
    stamp updated = clock::now();
    bool advance(std::uint64_t amount, micros rtt, std::uint64_t cap);
    bool release_credit(std::uint64_t blocked_limit);
};

struct stream_buffer
{
    std::uint64_t id{}, total{}, acknowledged{}, send_limit{}, highest{}, delivered{};
    assembler fragments;
    std::map<std::uint64_t, std::uint64_t> acknowledged_ranges;
    void acknowledge(std::uint64_t offset, std::size_t length);
    // Most request streams only have one contiguous chunk waiting to be read.
    buffer ready;
    std::optional<std::deque<buffer>> later;
    void push_ready(buffer part);
    void pop_ready();
    void clear_receive();
    std::size_t position{};
    receive_window window{stream_window, stream_window};
    std::optional<std::uint64_t> final_size, blocked_at, peer_reset, peer_stop;
    bool finish{}, fin_acked{}, reset{}, send_reset{}, receive_reset{}, read_stopped{}, early{}, released{},
        announced{};
};

struct transmission
{
    buffer data{};
    std::weak_ptr<stream_buffer> stream{};
    std::size_t bytes{};
    std::uint64_t offset{};
    bool fin{}, done{}, queued = true, unreliable{};
    std::optional<std::uint64_t> latest_packet{};
    // A bundle carries several queued frames in one packet. Its parts are acknowledged and
    // retransmitted individually. Only a rebuilt PTO probe materializes the concatenation.
    std::vector<std::shared_ptr<transmission>> parts{};

    std::size_t frame_size() const
    {
        auto size = data.size();
        if (!size)
        {
            for (const auto& part : parts)
            {
                size += part->data.size();
            }
        }
        return size;
    }

    bool carries_stream_data() const
    {
        return bytes || fin || std::ranges::any_of(parts, [](const auto& part) { return part->carries_stream_data(); });
    }
};

using item = std::shared_ptr<transmission>;

struct sent_packet
{
    item content{};
    stamp time{};
    std::size_t size{};
    std::uint64_t delivered{};
    stamp delivery_time{}, delivery_sent{};
    bool limited{}, phase{};
    kind packet_type{};
    std::uint64_t send_order{}, route_id{};
    bool ect0{}, filtered{};
    std::chrono::nanoseconds pacing_charge{};
};

/// Track ack-eliciting sends across all packet number spaces after the first RTT sample.
struct loss_history
{
    enum class outcome
    {
        pending,
        acknowledged,
        lost,
        rejected
    };

    struct entry
    {
        stamp sent;
        outcome result = outcome::pending;
    };

    std::deque<entry> packets;
    std::optional<stamp> start;
    std::uint64_t base = 1;

    std::uint64_t sent(stamp when);
    bool resolve(std::uint64_t order, outcome result, micros duration);
};

using ecn_counts = std::array<std::uint64_t, 3>; // ACK_ECN order: ECT(0), ECT(1), CE.

bool insert_number(std::map<std::uint64_t, std::uint64_t>& ranges, std::uint64_t n);

struct packet_space
{
    std::map<std::uint64_t, std::uint64_t> received;
    sent_history<sent_packet> sent;
    std::deque<item> pending;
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
    bool remember(std::uint64_t number, stamp now, unsigned ecn = 0);
    void skip(std::uint64_t number);
    bool take_awaiting(std::uint64_t number);
    item outstanding_payload(kind level) const;
    buffer ack_frame(
        stamp now,
        std::optional<std::uint32_t> path_id = {},
        std::size_t limit = std::numeric_limits<std::size_t>::max()
    ) const;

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

struct terminal_route
{
    socket_binding socket;
    udp::endpoint peer;
    udp::packet_info source;
    buffer response;
    stamp next_response{}, expires{};
    io_context::timer_handle timer;
    micros interval{1000};
};

inline bool same_endpoint(const udp::endpoint& a, const udp::endpoint& b)
{
    return a.address == b.address && a.port == b.port && a.scope_id == b.scope_id;
}

struct path_view
{
    const socket_binding& socket;
    const udp::endpoint& peer;
    unsigned ecn{};
    std::uint32_t path_id{};
    /// The local address the peer sends this tuple to, when the socket is bound to a wildcard
    /// address. Replies must leave from it, or a multihomed host may answer from another one.
    const udp::packet_info* source{};
};

inline bool probing_frame(std::uint64_t type)
{
    return type == 0 || type == 0x18 || type == 0x1a || type == 0x1b;
}

struct path_validation
{
    socket_binding socket;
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
        return socket.state == route.socket.state && same_endpoint(peer, route.peer);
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

struct path_recovery
{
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
    stamp last_delivery = clock::now(), last_delivery_sent = last_delivery, next_send{};
    micros srtt{333000}, variance{166500}, minimum = micros::max(), latest{333000};
    std::size_t queued_bytes{};
    bool batch_blocked{};
    std::shared_ptr<socket_output> output_blocked;
    unsigned backoff{};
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

struct queued_packet
{
    kind level{};
    std::uint64_t number{}, generation{}, route_id{};
    std::size_t size{};
    std::optional<std::uint32_t> ack_path;
    packet_probe purpose{};
    bool paced{}, candidate{}, congestion_limited{};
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
    const socket_output* writer{}; // Identity only while queued slices keep the block alive.
};

struct send_slice
{
    std::shared_ptr<send_slab> slab{};
    std::span<std::byte> bytes{};
    std::shared_ptr<crypto::header_protection> header_key{};
    std::size_t number_offset{};
};

struct outgoing_packet
{
    udp::endpoint peer;
    std::optional<udp::packet_info> source;
    buffer data;
    bool candidate_path, ect0, path_mtu_limited;
    std::weak_ptr<connection_state> connection;
    std::uint32_t path_id;
    std::optional<queued_packet> quic;
    std::size_t extra_slots{};
    send_slice slice{};

    bytes payload() const
    {
        return slice.slab ? bytes(slice.bytes) : bytes(data);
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

struct socket_output
{
    static constexpr std::size_t limit = 4096;
    std::deque<outgoing_packet, send_allocator<outgoing_packet>> packets;
    std::size_t jumbo_slots{};

    static std::size_t extra_slots(std::size_t size)
    {
        return size > ethernet_payload ? (size - 1) / ethernet_payload : 0;
    }

    bool has_room(std::size_t size) const
    {
        return packets.size() + jumbo_slots + extra_slots(size) < limit;
    }

    std::map<std::pair<const connection_state*, std::uint32_t>, std::weak_ptr<connection_state>> waiters;
    // Packets ever queued, and ever finished (sent, failed or discarded); both count in queue order.
    std::uint64_t queued{}, finished{};
    bool writing{};

    // Completed writes own no references into these buffers. Bound storage independently of the path MTU.
    static constexpr std::size_t cached_capacity = 2048;
    std::array<buffer, 64> sent_buffers{};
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
        if (cached < sent_buffers.size() && data.capacity() && data.capacity() <= cached_capacity)
        {
            sent_buffers[cached++] = std::move(data);
        }
    }

    send_slice acquire_slice(std::size_t size);

    // Finish the same-key prefix before exposing any packet bytes to a UDP writer.
    void protect_front();
    std::size_t complete_application_prefix(std::size_t count);
    void available();
};

struct engine : std::enable_shared_from_this<engine>
{
    io_context& io;
    std::shared_ptr<configuration> config;
    policy_factory policies;
    socket_binding port;
    std::optional<socket_binding> alternate, draining_socket, preferred_port;
    wire::preferred_address advertised;
    std::map<std::uint32_t, socket_binding> path_sockets;
    pace::detail::reactor_signal events;
    // Notified as the socket writers finish packets.
    pace::detail::reactor_signal sent;
    std::map<buffer, std::weak_ptr<connection_state>, cid_less> routes;
    std::map<buffer, std::shared_ptr<terminal_route>, cid_less> terminal;
    std::map<buffer, std::weak_ptr<connection_state>> reset_routes;
    // A server runs every handshake inside the engine (`handshakes`, in arrival order) and queues a connection for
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
    std::array<std::byte, 32> reset_key{};
    std::size_t cid_length{};
    bool open = true, accepting{}, started{};
    engine(io_context&, udp::endpoint, std::shared_ptr<configuration>, policy_factory);
    ~engine();
    void close();
    void check() const;
    void start();
    void listen_on(const socket_binding&);
    void inject(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);

    bool holds(const socket_binding& s) const
    {
        return port.state == s.state || (preferred_port && preferred_port->state == s.state)
               || (draining_socket && draining_socket->state == s.state) || (alternate && alternate->state == s.state)
               || std::ranges::any_of(path_sockets, [&](const auto& entry) { return entry.second.state == s.state; });
    }

    bool send(
        udp::endpoint,
        buffer,
        const socket_binding* via = nullptr,
        bool candidate_path = false,
        bool ect0 = false,
        std::weak_ptr<connection_state> connection = {},
        std::uint32_t path_id = 0,
        const udp::packet_info* source = nullptr,
        bool path_mtu_limited = false,
        const std::optional<queued_packet>& quic = {},
        bool* filtered = nullptr,
        send_slice slice = {}
    );
    template <bool tracing>
    void receive(
        const socket_binding&,
        const udp::endpoint&,
        bytes,
        unsigned,
        const udp::packet_info* arrival = nullptr
    );
    template <bool tracing>
    void dispatch(const socket_binding&, const udp::endpoint&, bytes, unsigned, const udp::packet_info* arrival);
    void stateless_reset(
        bytes id,
        std::size_t packet_size,
        const udp::endpoint&,
        const socket_binding& via,
        const udp::packet_info* arrival
    );
    void socket_failed(const socket_binding&, const std::error_code&);
    /// Closes the engine; its open connections report `reason`.
    void fail(const std::error_code& reason);
    enum class admission
    {
        start,
        retry,
        refuse
    };
    admission admit(const std::string& source, bool validated);
    void refuse(const wire::header&, const udp::endpoint&, const udp::packet_info*);
    void handshake_complete(const std::shared_ptr<connection_state>&);
    buffer cid();
    buffer new_token(const udp::endpoint&, std::uint32_t version);
    void retain_terminal(const connection_state&, buffer);
    void forget_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>&);
    void expire_terminal(const std::vector<buffer>& ids, const std::shared_ptr<terminal_route>&);
    bool handle_reset(bytes token, const udp::endpoint&);
    buffer register_reset(bytes token, const std::shared_ptr<connection_state>&);
    buffer reset_token(bytes id) const;
};

// NOLINTNEXTLINE(misc-multiple-inheritance): path zero's recovery state is the connection's own
struct connection_state
    : std::enable_shared_from_this<connection_state>
    , path_recovery
{
    std::shared_ptr<engine> owner;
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

    void provision_paths();
    void issue_path_id(std::uint32_t id);
    void multipath_control(const wire::frame&);
    void observe_extra(path_view, std::size_t);
    void extra_challenge(path_view, const wire::frame&);
    void abandon_extra(std::uint32_t);
    void advertise_backup(std::uint32_t, bool);
    void release_extra_sockets();
    void extra_event(std::uint32_t, std::string_view);

    bool using_preferred_port{};

    const socket_binding& primary_port() const
    {
        return using_preferred_port && owner->preferred_port ? *owner->preferred_port : owner->port;
    }

    const udp::packet_info* primary_source(const socket_binding& socket) const
    {
        return !local_source.local_address.empty() && socket.state == owner->port.state ? &local_source : nullptr;
    }

    bool active(path_view r) const
    {
        return !r.path_id && r.socket.state == primary_port().state && same_endpoint(peer, r.peer);
    }

    bool allow(path_view, kind) const;
    bool observe(path_view, std::size_t, const wire::plaintext&);
    void path_frame(path_view, const wire::frame&);
    void finish_observation(path_view, std::uint64_t, bool);
    bool probe_path(path_validation&, std::uint32_t id = 0, bytes response = {});
    void abandon_path();
    void activate_path();
    void clear_output_waiter(std::uint32_t id = 0);
    std::size_t send_probe(path_view, bytes, bool response = false);
    void path_event(const path_validation&, std::string_view) const;
    void restart_recovery();

    bool responding_to_migration() const
    {
        // RFC 9000 section 9.6.2 keeps non-probing traffic on the original
        // server address until the preferred path has passed validation.
        return candidate && !candidate->initiated && candidate->migrating
               && (!owner->preferred_port || using_preferred_port
                   || candidate->socket.state != owner->preferred_port->state || candidate->validated);
    }

    std::uint64_t output_route_id() const
    {
        return responding_to_migration() ? candidate->id : active_route_id;
    }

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
    pace::detail::reactor_signal events;
    pace::detail::reactor_signal incoming_stream;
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
    bool mark_ecn(std::uint32_t id, const socket_binding&);
    void sent_marked(std::uint32_t id = 0);
    void validate_ecn(std::uint32_t id, packet_space&, const wire::frame&, stamp);
    void start_mtu(std::uint32_t id = 0, bool same_path = false, bool base_validated = false);
    template <bool tracing>
    void probe_mtu(std::uint32_t id, stamp now);
    void ack_mtu(std::uint32_t id, const wire::frame&, stamp);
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

    std::size_t pending_packet_size(kind, const item&) const;
    std::size_t initial_payload_limit() const;
    void fit_initial_frame(packet_space&, const item&);
    void select_pto(kind, std::uint32_t id, bool ping_only);
    template <bool tracing>
    void send_pending_pto(std::uint32_t id);

    bool fit_application_frame(packet_space&, const item&, std::size_t mtu);
    std::pair<item, std::size_t> bundle(const packet_space&, std::size_t room) const;
    void settle(const item&);
    void abandon_output(const stream_buffer&);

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
    std::shared_ptr<socket_output> close_output;
    std::uint64_t close_sequence{};
    bool version_locked{}, peer_validated{};
    std::optional<wire::protection> original_rx;
    std::map<std::uint64_t, std::shared_ptr<stream_buffer>> streams;
    // Out-of-order STREAM fragments held across all streams. 8192 fragments cost under 1 MB of overhead per
    // connection. With adjacent data coalesced a fragment marks a gap, and only a peer sending tiny frames at
    // scattered offsets, or a loss pattern no real path shows, leaves thousands of gaps open in one window.
    std::shared_ptr<std::size_t> stream_fragments = std::make_shared<std::size_t>();
    static constexpr std::size_t max_stream_fragments = 8192;
    std::deque<std::shared_ptr<stream_buffer>> incoming;
    std::array<std::uint64_t, 2> opened{};
    // Highest stream count used by the peer and closed slots awaiting a MAX_STREAMS update, by direction.
    std::array<std::uint64_t, 2> peer_opened{}, released_slots{};
    void advertise_stream_credit(bool uni, bool blocked = false);
    std::array<std::map<std::uint64_t, std::uint64_t>, 4> closed_streams;
    std::uint64_t buffered_send{};
    static constexpr std::size_t datagram_queue_limit = 128;
    std::deque<std::vector<std::byte>> datagrams;
    std::size_t queued_datagrams{};
    bool reading_datagram{};
    std::optional<std::uint64_t> blocked_at;
    std::array<std::optional<std::uint64_t>, 2> streams_blocked_at;
    std::vector<std::vector<std::byte>> early_requests;
    std::size_t early_stream_count{};
    bool finish_early_requests{};
    unsigned early_initial_retries{};
    std::uint64_t total_sent{};
    std::uint64_t total_received{};
    receive_window window{connection_window, connection_window};
    stamp idle_since = clock::now(), expiry = never, armed_expiry = never;
    // Retry invalidates writes but only version negotiation restarts packet numbering.
    std::uint64_t send_generation{}, send_space_generation{};
    stamp send_retry_at = never;
    unsigned initial_size_rejections{};
    // A path that refuses datagrams of at most 1200 bytes as too large for this many retry rounds (about 1.3 s)
    // cannot carry QUIC: it is retired when another path is usable, and otherwise the connection closes with
    // NO_VIABLE_PATH.
    static constexpr unsigned max_size_rejections = 16;
    void output_submitted(const queued_packet&, std::uint32_t id);
    void output_deferred(const queued_packet&, std::uint32_t id);
    void output_finished(const queued_packet&, std::uint32_t id, output_result);
    std::uint64_t received_bytes{}, sent_bytes{};
    bool open = true, queued{}, address_valid{}, connected{}, confirmed{}, early_sent{}, parameters_set{},
         authenticated_packet{};
    bool connecting{}, opening{}, accepting{}, idle_restart{}, sent_phase{}, received_phase{}, phase_acked{}, closing{};
    std::uint64_t tx_generation_count{};
    std::array<std::uint8_t, 8> fixed_bit_random{};
    unsigned fixed_bit_remaining{};
    crypto::secret_buffer tx_secret, rx_secret, next_secret;
    std::optional<wire::protection> previous_rx, next_rx;
    stamp previous_expiry = never, early_expiry = never;
    std::uint64_t authentication_failures{};
    stamp idle_deadline() const;
    stamp validation_deadline() const;
    // A server bounds each handshake from its first Initial (transport_options::handshake_timeout).
    stamp handshake_deadline = never;
    // The address group a server admits this client's handshake under (see engine::admit).
    std::string handshake_source;
    io_context::timer_handle timer;
    std::exception_ptr failure;
    // The error code of the CONNECTION_CLOSE the peer sent, by frame type (0x1c or 0x1d).
    std::optional<std::uint64_t> peer_transport_error, peer_application_error;
    explicit connection_state(std::shared_ptr<engine>);
    ~connection_state();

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
    void close(std::uint64_t code, bool application);
    void fail(const std::exception_ptr&);
    void schedule();
    void flush_scheduled();
    template <bool tracing>
    void flush();
    stamp batch_deadline(const packet_space& packets) const;
    void refresh();
    template <bool tracing>
    void timeout();
    void start(std::string name);
    void initial_keys(bytes dcid);
    void install(kind level, crypto::direction dir);
    void receive_crypto(kind level, const wire::frame&);
    void sync();
    void apply_parameters(bytes encoded);
    void submit(const tls::handshake_message&);
    template <bool tracing>
    void receive(const wire::header&, bytes, path_view);
    template <bool tracing>
    void frames(kind, wire::plaintext, std::size_t packet_size, path_view);
    template <bool tracing>
    void handle(kind, const wire::frame&, buffer* single_frame = nullptr);
    template <bool tracing>
    bool send_packet(
        kind,
        bytes,
        item = {},
        const path_view* probe = nullptr,
        bytes probe_cid = {},
        packet_probe purpose = packet_probe::none,
        stamp pacing_time = never,
        std::optional<std::uint32_t> ack_path = {}
    );
    item enqueue(
        kind,
        buffer,
        std::weak_ptr<stream_buffer> stream = {},
        std::size_t count = 0,
        bool fin = false,
        std::uint64_t offset = 0
    );
    template <bool tracing>
    void ack(kind, const wire::frame&, bool on_active_path, std::uint32_t id = 0);
    template <bool tracing>
    void detect_loss(packet_space&, stamp, std::uint32_t id = 0);
    void resolve(const sent_packet&, loss_history::outcome, stamp, std::uint32_t id = 0);
    void discard(kind);
    micros pto(bool app, std::uint32_t id = 0) const;
    void change_keys(bool peer_update = false);
    void issue_id();
    void issue_spare_ids();
    void rotate();
    std::shared_ptr<stream_buffer> stream_for(std::uint64_t, bool sending = false);
    std::shared_ptr<stream_buffer> new_stream(stream_type);
    void stream_frame(const wire::frame&, bool early, buffer* single_frame = nullptr);
    void consumed(stream_buffer&, std::uint64_t);
    void release(stream_buffer&);
    bool stream_closed(std::uint64_t id) const;
    void send_stream(stream_buffer&, bytes, bool fin, kind level = kind::application, bytes tail = {});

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
};

micros probe_interval(const connection_state&);
udp::endpoint canonical(const udp::endpoint&);
buffer control(std::initializer_list<std::uint64_t> fields);
bool same(bytes a, bytes b);
} // namespace pace::quic::detail
