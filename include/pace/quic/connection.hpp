#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/net/buffer.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/net/udp.hpp>
#include <pace/quic/policies.hpp>
#include <pace/tls/handshake.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pace::quic
{
namespace detail
{
struct driver;
struct configuration;
struct token_store;
struct engine;
struct connection_state;
struct stream_state;
struct worker_group;
struct listener_group_access;

// How the socket of one worker of a listener group is opened.
enum class group_socket : unsigned char
{
    // An ordinary bind: a listener of its own, or the one socket of a single-socket group.
    none,
    // Bound with SO_REUSEPORT, sharing the port with the other workers.
    reuse_port,
    // Not bound: the worker sends and receives through the first worker's socket.
    unbound
};

// A listener's place in a listener group.
struct group_member
{
    std::shared_ptr<worker_group> group;
    std::size_t index{};
};
} // namespace detail

/// Direction of a stream opened with `connection::open_stream()`.
enum class stream_type
{
    bidirectional,
    unidirectional
};

/// QUIC versions PACE implements. Other values travel only in version negotiation.
enum class version : std::uint32_t
{
    /// RFC 9000.
    v1 = 0x00000001,
    /// RFC 9369.
    v2 = 0x6b3343cf
};

/// ECN validation state of a path (RFC 9000 section 13.4.2).
enum class ecn_state
{
    /// Not started: no ECN-marked packet sent yet.
    idle,
    /// Sending ECT(0)-marked packets and waiting for the peer's counts.
    testing,
    /// Marked packets were sent but the peer's acknowledgments do not yet show whether marks arrive.
    unknown,
    /// Validated: the path carries ECN marks.
    capable,
    /// Validation failed; packets are sent without ECN marks.
    failed
};

/// Snapshot of a single validated sending path.
struct path_statistics
{
    std::uint32_t path_id{};
    std::chrono::microseconds smoothed_rtt{}, min_rtt{}, latest_rtt{};
    /// Window and flight size in bytes, pacing rate in bytes per second.
    std::uint64_t congestion_window{}, bytes_in_flight{}, pacing_rate{};
    /// Maximum UDP payload size in bytes.
    std::size_t path_mtu{};
    ecn_state ecn{};
    /// Cumulative protected QUIC traffic on this path ID, including probes and retransmissions.
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    /// Standby status advertised by this endpoint and by its peer, respectively.
    bool local_backup{}, peer_backup{};
};

/// Snapshot of a connection: RTT, congestion and MTU of the active path, traffic summed over all paths.
struct transport_statistics
{
    std::chrono::microseconds smoothed_rtt{}, min_rtt{}, latest_rtt{};
    /// Window and flight size in bytes, pacing rate in bytes per second.
    std::uint64_t congestion_window{}, bytes_in_flight{}, pacing_rate{};
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    /// Current maximum UDP payload in bytes on the active path.
    std::size_t path_mtu{};
};

/// Which message to discard when another DATAGRAM would overflow the receive queue.
enum class datagram_overflow
{
    drop_newest,
    drop_oldest,
};

/// Bytes copied to the caller and whether the rest of this message was discarded.
struct datagram_receipt
{
    std::size_t size{};
    bool truncated{};
};

/// Application DATAGRAM frames across all paths of this connection, excluding packet-level control frames.
struct datagram_statistics
{
    /// Frames sent and valid frames received before applying the receive queue policy.
    std::uint64_t sent{}, received{};
    /// Local receive drops and sends rejected by queue limits, a reduced MTU or a failed write.
    std::uint64_t dropped_incoming{}, rejected_outgoing{};
    /// Sent frames whose packet was declared lost. A later ACK does not reduce this estimate.
    std::uint64_t lost{};
};

/// Address-validation tokens a client received (NEW_TOKEN frames), kept per server for later connections so that
/// they can skip a Retry round trip. Safe to share between connections and threads; holds at most 64 tokens.
class token_cache
{
public:
    token_cache();
    ~token_cache();
    token_cache(const token_cache&) = delete;
    token_cache& operator=(const token_cache&) = delete;

private:
    friend struct detail::configuration;
    std::shared_ptr<detail::token_store> store_;
};

/// QUIC transport settings. TLS identity, trust and ALPN belong to tls::config. Set the fields with designated
/// initializers; they are grouped by purpose and keep their order. Invalid values throw std::invalid_argument when a
/// connection or listener is created.
struct transport_options
{
    // Versions.
    /// Versions offered (client) or accepted (server), in preference order: one, or two different ones.
    std::vector<version> versions{version::v1, version::v2};
    /// The version of a client's first Initial packet; must be in `versions`. Empty selects versions.front().
    std::optional<version> initial_version{};

    // Handshake and address validation.
    /// Bounds a client handshake (connect, connect_early, connect_early_batch), where expiry throws
    /// std::system_error(timed_out), and, on a server, each incoming handshake from the client's first Initial packet,
    /// where expiry silently abandons the connection before accept() sees it. A transport policy, like the idle
    /// timeout, so it has a finite default. Empty: only the idle timeout and the enclosing boundary bound the
    /// handshake. Must be positive.
    std::optional<std::chrono::milliseconds> handshake_timeout = std::chrono::seconds(10);
    /// Server: answer each new client with a Retry to validate its address first, at the cost of a round trip.
    bool require_retry = false;
    /// Client: where address-validation tokens are kept for later connections to the same server. Copies of these
    /// options share the cache, which is what lets later connections use the tokens. Null keeps no tokens.
    std::shared_ptr<token_cache> tokens = std::make_shared<token_cache>();

    // Connection lifetime.
    /// Close a connection after this long without activity (max_idle_timeout); the peer's shorter value wins.
    /// Empty: no idle timeout from this endpoint. Must be positive and at most a year.
    std::optional<std::chrono::milliseconds> idle_timeout = std::chrono::seconds(30);

    // Paths.
    /// Whether the peer may move this connection to a new address. False sends disable_active_migration.
    bool active_migration = true;
    /// Offer multipath QUIC (RFC 10069) with this initial path ID limit; 0 negotiates path 0 only. Empty: no multipath.
    /// At most 8.
    std::optional<std::uint32_t> initial_max_path_id{};

    // Datagrams.
    /// Largest incoming DATAGRAM frame in bytes, including framing; 0 does not offer DATAGRAM. At most 65527.
    std::size_t max_datagram_frame_size = 65527;

    // Diagnostics.
    /// Write a qlog trace for every connection through this destination, whatever the policies. Empty: no qlog.
    std::optional<trace::qlog> qlog{};

    // Flow control (added in 1.1).
    /// Bytes of stream data the peer may send on the whole connection before this endpoint grants more
    /// (initial_max_data). The same amount bounds what this endpoint buffers for sending, unacknowledged data
    /// included, across all its streams. At least 1200 and at most max_data_window.
    std::uint64_t initial_max_data = std::uint64_t{4} * 1024 * 1024;
    /// Bytes the peer may send on each stream before this endpoint grants more (initial_max_stream_data_bidi_local,
    /// _bidi_remote and _uni). The same amount bounds what one stream buffers for sending. At least 1200 and at most
    /// max_stream_data_window.
    std::uint64_t initial_max_stream_data = std::uint64_t{256} * 1024;
    /// How far the connection receive window may grow while the application reads as fast as data arrives (window
    /// auto-tuning). At most 2^62 - 1.
    std::uint64_t max_data_window = std::uint64_t{16} * 1024 * 1024;
    /// How far each stream's receive window may grow, as max_data_window. At most 2^62 - 1.
    std::uint64_t max_stream_data_window = std::uint64_t{1024} * 1024;
    /// Bidirectional streams the peer may open at first (initial_max_streams_bidi); each stream that closes lets it
    /// open another. At most 2^60.
    std::uint64_t initial_max_streams_bidi = 64;
    /// Unidirectional streams the peer may open at first (initial_max_streams_uni), as initial_max_streams_bidi.
    std::uint64_t initial_max_streams_uni = 64;

    // Acknowledgement frequency (draft-ietf-quic-ack-frequency; added in 1.1).
    /// The shortest ACK delay this endpoint honours, advertised as min_ack_delay: a peer may then ask it, with
    /// ACK_FREQUENCY and IMMEDIATE_ACK frames, to acknowledge more or less often. Empty: not advertised, and a peer
    /// that sends those frames violates the protocol. Positive and at most 25 ms, this endpoint's max_ack_delay.
    std::optional<std::chrono::microseconds> min_ack_delay = std::chrono::milliseconds(1);
    /// Ask a peer that advertised min_ack_delay to acknowledge less often while this endpoint's congestion window
    /// holds many packets: at most every tenth ack-eliciting packet, and at least four times per round trip but
    /// never later than the peer's own max_ack_delay. Probe timeouts then ask for an immediate acknowledgement. Fewer
    /// ACKs cost the peer and the path less but give the sender coarser feedback. Off by default.
    bool request_ack_frequency = false;

    // Keep-alive (added in 1.1).
    /// Once the handshake completes, send a PING whenever nothing has arrived from the peer for this long, so that an
    /// idle connection stays open and the NAT binding of its active path stays fresh. A PING that goes unanswered is
    /// followed by no other until a packet arrives; probe timeouts retransmit it, and the idle timeout still closes a
    /// connection whose peer has gone. With an idle timeout (the shorter of both ends'), PINGs are sent at least every
    /// half of it. Empty: no keep-alive. Must be positive and at most a year.
    std::optional<std::chrono::milliseconds> keep_alive{};

    /// Compatibility with peers known to accept QUIC DATAGRAMs without advertising max_datagram_frame_size.
    /// Only when the peer omits the parameter, assume this outgoing frame limit (including framing) after
    /// receiving its transport parameters. An explicit peer value, even zero, always wins. At most 65527.
    /// Zero disables the assumption (default). Does not enable HTTP Datagrams or change the receive limit.
    std::size_t assume_peer_max_datagram_frame_size = 0;

    /// Limit per direction, from 1 to 65535. A full send queue always reports no_buffer_space.
    std::size_t max_queued_datagrams = 128;
    /// Drop new arrivals by default. Choose drop_oldest for freshness-sensitive consumers.
    datagram_overflow receive_overflow = datagram_overflow::drop_newest;
    /// Payload bytes per direction. Must be positive. An oversized arrival cannot evict other messages.
    std::size_t max_queued_datagram_bytes = std::size_t{8} * 1024 * 1024;
};

/// One QUIC stream of a connection. Move-only; the handle keeps its connection's state alive.
/// At most one read and one write may be outstanding at a time; all calls run on the connection's context.
/// A moved-from stream may only be destroyed, assigned to, or asked context() or close(); its id() is 0.
class stream
{
public:
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    /// Releases the handle without waiting. After finish_write(), queued data is still delivered while the connection
    /// stays open; without finish_write(), the stream is reset with code 0 in both directions.
    ~stream();
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;
    /// The QUIC stream ID; 0 for a moved-from stream.
    [[nodiscard]] std::uint64_t id() const noexcept;
    /// True if the peer delivered bytes on this stream in 0-RTT packets.
    [[nodiscard]] bool received_early_data() const noexcept;
    /// True for a unidirectional stream.
    [[nodiscard]] bool is_unidirectional() const noexcept;
    /// True if this endpoint opened the stream.
    [[nodiscard]] bool is_local() const noexcept;
    /// The io_context that owns the connection; a moved-from stream still reports it.
    [[nodiscard]] io_context& context() const noexcept;
    /// Reads at least one byte into `buffer`; returns 0 at the peer's FIN (or for an empty buffer).
    /// Throws std::logic_error on an overlapping read or on the sending-only side of a unidirectional stream,
    /// std::system_error on cancellation, reset or connection failure.
    task<std::size_t> read_some(std::span<std::byte> buffer);
    /// Completes when the transport has accepted every byte of `bytes`; does not wait for acknowledgement.
    /// Throws std::logic_error on an overlapping write, after finish_write() or on a receive-only stream.
    task<void> write_all(std::span<const std::byte> bytes);
    /// finish_write() as a byte_stream operation: queues FIN and completes at once.
    task<void> shutdown_write();
    /// Abortive: reset() with code 0 as a byte_stream operation. It abandons both directions at once and discards
    /// written data the peer has not acknowledged; it is not a graceful end. To deliver everything, call
    /// finish_write() (or shutdown_write()) and await drain() first. Does nothing on a moved-from stream.
    void close() noexcept;

    /// Wait until all queued payload bytes are acknowledged. FIN is tracked separately.
    task<void> drain();
    /// Wait until at most max_pending bytes remain beyond the contiguous ACK frontier.
    /// Includes unsent data, excludes FIN. Zero is equivalent to drain().
    task<void> drain_to(std::uint64_t max_pending);
    /// Queues FIN on the sending direction; the receive direction stays usable.
    /// Throws std::logic_error on the receive-only side of a unidirectional stream.
    void finish_write();
    /// Asks the peer to stop sending and discards unread data. The sending direction stays usable.
    /// Pending and later reads fail with std::system_error(operation_canceled). Repeated calls and calls after
    /// a peer FIN or reset do nothing. Throws std::logic_error on the send-only side of a unidirectional stream.
    void stop_sending(std::uint64_t application_error = 0);
    /// Abandons the stream with `application_error` and wakes its pending operations. Data that was written but
    /// not yet acknowledged is discarded, not delivered; the peer is not told again once it has acknowledged all
    /// data and the FIN.
    void reset(std::uint64_t application_error = 0) noexcept;
    /// Abandons the sending direction with `application_error` but still delivers its first `reliable_size` bytes
    /// (RESET_STREAM_AT, draft-ietf-quic-reliable-stream-reset-11): they are retransmitted until acknowledged, and
    /// the peer reads them before it sees the reset. Data beyond them is discarded. The receiving direction stays
    /// usable. Calling it again may only lower `reliable_size`; reset() lowers it to 0. A `reliable_size` of 0 sends
    /// RESET_STREAM. Throws std::invalid_argument if `reliable_size` exceeds the bytes written, std::logic_error on
    /// the receive-only side of a unidirectional stream, and std::system_error(operation_not_supported) for a nonzero
    /// `reliable_size` when the peer did not advertise reset_stream_at (connection_base::reset_stream_at_supported()).
    void reset_at(std::uint64_t application_error, std::uint64_t reliable_size);
    /// The application error code of the RESET_STREAM with which the peer abandoned its sending direction, or empty.
    /// Reads fail with std::system_error(operation_canceled) from then on.
    [[nodiscard]] std::optional<std::uint64_t> peer_reset() const noexcept;
    /// The application error code of the STOP_SENDING with which the peer refused further data, or empty. Writes
    /// fail with std::system_error(operation_canceled) from then on.
    [[nodiscard]] std::optional<std::uint64_t> peer_stop() const noexcept;

private:
    friend struct detail::driver;
    friend class connection_base;
    /// Waits for transport progress on the connection; spurious wakeups are permitted. Recheck state after it.
    task<void> wait_events();
    /// Reads without suspending, for multiplexed protocol drivers: nullopt means no data yet, 0 means FIN,
    /// otherwise the number of bytes copied.
    std::optional<std::size_t> try_read(std::span<std::byte> buffer, bool defer_credit = false);
    void credit(std::size_t bytes);
    /// Queues as many bytes as the flow-control windows allow without suspending; 0 means would-block.
    std::size_t try_write(std::span<const std::byte> bytes);
    /// Bytes written but not yet acknowledged by the peer. Does not cover the FIN itself.
    [[nodiscard]] std::uint64_t pending_write_bytes() const;
    [[nodiscard]] bool send_complete() const noexcept;
    bool stop_read(std::uint64_t application_error);
    explicit stream(std::shared_ptr<detail::stream_state> state);
    std::shared_ptr<detail::stream_state> state_;
    // Kept outside state_ so that a moved-from stream still answers context().
    io_context* context_ = nullptr;
};

/// What `connect_early_batch` does with the end of each early request.
enum class early_fin
{
    /// Leave the stream open for writing after the request.
    keep_open,
    /// Send FIN with the last bytes of each request.
    finish
};

/// The policy-independent part of a client or accepted QUIC connection: every basic_connection<Policies> derives from
/// it, so code that does not depend on the policies can take a `connection_base&`. Move-only. All members run on the
/// owning io_context. One connect(), one open and one accept may be outstanding at a time; an overlap throws
/// std::logic_error. A moved-from connection may only be destroyed, assigned to, or asked context(), is_open(),
/// negotiated(), server_name() or close().
class connection_base
{
public:
    /// The negotiated QUIC version, or empty before the handshake.
    [[nodiscard]] std::optional<version> negotiated_version() const noexcept;
    /// The TLS 1.3 parameters, or empty before handshake completion and on a moved-from connection.
    [[nodiscard]] std::optional<tls::negotiated_parameters> negotiated() const noexcept;
    [[nodiscard]] transport_statistics statistics() const;
    /// Query an established connection by path ID. Returns nullopt for unknown, validating or abandoned paths.
    [[nodiscard]] std::optional<path_statistics> statistics(std::uint32_t path_id) const;
    /// Whether update_keys() may start a key update now: the handshake is confirmed and the last update acknowledged.
    [[nodiscard]] bool can_update_keys() const noexcept;
    /// Whether the peer advertised reset_stream_at, so that stream::reset_at() may keep a nonzero reliable size;
    /// false before the handshake has delivered its transport parameters.
    [[nodiscard]] bool reset_stream_at_supported() const noexcept;
    /// Starts a key update (RFC 9001 section 6). Throws std::logic_error unless can_update_keys().
    void update_keys();
    /// Switches to a fresh connection ID the peer issued, retiring the current one.
    void rotate_connection_id();
    [[nodiscard]] udp::endpoint local_endpoint() const;
    /// The peer's address on the active path.
    [[nodiscard]] udp::endpoint remote_endpoint() const;
    /// Authenticated preferred addresses, in local-family preference order.
    [[nodiscard]] std::vector<udp::endpoint> preferred_addresses() const;
    [[nodiscard]] bool multipath_negotiated() const noexcept;
    /// Raise the negotiated local path ID limit with MAX_PATH_ID.
    void increase_max_path_id(std::uint32_t limit);
    /// IDs of the validated paths, active and standby.
    [[nodiscard]] std::vector<std::uint32_t> validated_paths() const;
    /// Ask the peer to treat a validated path as backup or available.
    void set_path_backup(std::uint32_t path_id, bool backup = true);
    /// Establish and validate an additional multipath path. Validation gives up after three probe timeouts
    /// (std::system_error(timed_out)); waits for path IDs or connection IDs are bounded by the enclosing boundary.
    /// Throws std::system_error: operation_not_supported without negotiated multipath or on an injected port,
    /// permission_denied when the path policy refuses it, no_space_on_device when no path ID is left.
    task<std::uint32_t> add_path(udp::endpoint local, udp::endpoint remote);
    /// As above, binding the new path's UDP socket to OS interface `interface_index` as well as its local address.
    task<std::uint32_t> add_path(udp::endpoint local, udp::endpoint remote, unsigned interface_index);
    /// Validate a new local socket before moving the connection. Port zero selects an ephemeral port.
    task<void> rebind(udp::endpoint local);
    /// Visit each remote port in order, waiting `interval` before each validated migration.
    /// A failed probe reports its error and leaves the previous route usable. Throws std::invalid_argument for an
    /// empty list, port 0 or a non-positive interval, and std::system_error(operation_not_supported) when active
    /// migration is disabled by the server.
    task<void> hop_ports(std::vector<std::uint16_t> ports, std::chrono::milliseconds interval);
    /// Probe an alternative route to the same server and move to it. Client only, after handshake confirmation.
    /// Validation gives up after three probe timeouts (std::system_error(timed_out)).
    task<void> migrate(udp::endpoint local, udp::endpoint remote);
    /// Move to another route at once, without path validation (added in 1.1). Client only; waits for handshake
    /// confirmation. Packets leave from `local` (port 0: a new socket on an ephemeral port) to `remote` from then on,
    /// with a fresh connection ID when the server has issued a spare one. `local` may be any address; `remote` must
    /// be the current server address (family and scope included) with any port. The route left behind, its socket
    /// and server port, keeps receiving for `linger` and then closes; its connection ID retires with it. RTT and
    /// congestion state are kept unless the local address changes. The server must accept the new route: a server
    /// port change is outside RFC 9000 and needs one that follows a client's address change (a port range DNAT'ed to
    /// one socket, for example). Throws std::invalid_argument for port 0, mixed families, another server address
    /// (an IPv4-mapped IPv6 form of an IPv4 one included) or a negative `linger`, std::logic_error on a server,
    /// before connect() or while a migrate() or switch_route() is in progress, std::system_error:
    /// operation_not_supported on an injected port or when the server disabled active migration, permission_denied
    /// when the path policy refuses.
    task<void> switch_route(udp::endpoint local, udp::endpoint remote, std::chrono::milliseconds linger);
    /// Port hopping without path validation (added in 1.1): after each `interval`, a switch_route() from a new socket
    /// on the current local address to the next of `ports` on the current server address, the route left behind
    /// lingering for `linger`. Throws as hop_ports(), also std::invalid_argument for a negative `linger` and
    /// std::system_error(operation_not_supported) on an injected port, and std::logic_error while a hop_ports() or
    /// switch_ports() runs.
    task<void> switch_ports(
        std::vector<std::uint16_t> ports,
        std::chrono::milliseconds interval,
        std::chrono::milliseconds linger
    );
    connection_base(connection_base&&) noexcept;
    connection_base& operator=(connection_base&&) noexcept;
    /// Releases the handle. Streams keep the connection's state alive until they are released too.
    ~connection_base();
    connection_base(const connection_base&) = delete;
    connection_base& operator=(const connection_base&) = delete;
    /// Performs the QUIC/TLS 1.3 handshake with `peer` (a numeric address) and verifies that the certificate
    /// matches `expected_name` (a DNS name, sent as SNI, or an IP address). transport_options::handshake_timeout and
    /// the enclosing boundary bound it. An empty name is accepted only where tls::config allows it: under
    /// insecure_skip_verify, or with allow_empty_peer_name and a pin or verify_peer. Throws std::invalid_argument for
    /// another empty name or port 0,
    /// std::system_error(timed_out) at the handshake timeout, std::system_error(protocol_error) on a TLS/QUIC
    /// failure. A failed connect closes the connection.
    task<void> connect(udp::endpoint peer, std::string expected_name);
    /// Send a replay-safe first request on a bidirectional stream. Returns after authentication.
    /// If early data is unavailable or rejected, send the request once with 1-RTT keys. Copies `request` before
    /// returning.
    task<stream> connect_early(udp::endpoint peer, std::string expected_name, std::span<const std::byte> request);
    /// Offer one replay-safe request per bidirectional stream. Returns the accepted prefix, in order.
    /// After authentication the caller can send the remaining requests on ordinary streams.
    task<std::vector<stream>> connect_early_batch(
        udp::endpoint peer,
        std::string expected_name,
        std::vector<std::vector<std::byte>> requests,
        early_fin end = early_fin::keep_open
    );
    [[nodiscard]] bool resumed() const noexcept;
    [[nodiscard]] bool ech_accepted() const noexcept;
    [[nodiscard]] bool early_data_accepted() const noexcept;
    /// Largest DATAGRAM payload allowed by the current path MTU and the advertised or assumed peer limit.
    /// Zero if sending is disabled or only an empty payload fits.
    [[nodiscard]] std::size_t max_datagram_size() const;
    /// Queue one unreliable application message. Throws std::system_error: operation_not_supported without a
    /// positive advertised or assumed limit, message_size above max_datagram_size(), no_buffer_space at a queue limit.
    void send_datagram(std::span<const std::byte> data);
    /// Waits for the next DATAGRAM payload. Throws std::system_error(operation_not_supported) when
    /// transport_options::max_datagram_frame_size is 0.
    task<std::vector<std::byte>> receive_datagram();
    /// Consume one message, copying at most output.size() bytes. Keep the buffer alive until completion.
    /// Only one receive of either form may be outstanding. A short buffer discards the suffix.
    task<datagram_receipt> receive_datagram(std::span<std::byte> output);
    /// Snapshot of DATAGRAM counters on the owning io_context.
    [[nodiscard]] datagram_statistics datagrams() const;
    /// Opens a stream, waiting while the peer's stream limit is reached.
    task<stream> open_stream(stream_type type = stream_type::bidirectional);
    /// Waits for the next stream the peer opened. A stream becomes visible when its first data or FIN arrives.
    task<stream> accept_stream();
    /// The io_context that owns the connection; a moved-from connection still reports it.
    [[nodiscard]] io_context& context() const noexcept;
    /// The ALPN protocol negotiated by the handshake, or an empty string before it.
    [[nodiscard]] std::string selected_protocol() const;
    /// SNI received by the server or offered by the client. Accepted ECH uses the inner name.
    /// Empty before handshake completion, on a moved-from connection or when no SNI was sent.
    [[nodiscard]] std::string server_name() const;
    /// The peer's DER certificate chain, leaf first, after authentication.
    [[nodiscard]] const crypto::certificate_chain& peer_certificates() const noexcept;
    /// False after close, a connection failure, when the owning context has stopped, or when moved-from.
    [[nodiscard]] bool is_open() const noexcept;
    /// Queues CONNECTION_CLOSE, best effort, discards unacknowledged output and invalidates every stream of this
    /// connection. Pending operations fail. Other connections on the same listener are not affected. The packet is
    /// written when the owning context next runs, so a context stopped right after close() may never send it.
    void close(std::uint64_t application_error = 0) noexcept;
    /// The error code of the CONNECTION_CLOSE with which the peer's QUIC stack closed this connection: a transport
    /// error code (RFC 9000 section 20.1; 0x100 to 0x1ff carry a TLS alert). Empty if the peer sent none.
    [[nodiscard]] std::optional<std::uint64_t> peer_transport_error() const noexcept;
    /// The error code of the CONNECTION_CLOSE with which the peer's application closed this connection, the value its
    /// close(application_error) passed. Empty if the peer sent none.
    [[nodiscard]] std::optional<std::uint64_t> peer_application_error() const noexcept;

private:
    template <class>
    friend class basic_connection;
    friend class listener_base;
    friend struct detail::driver;
    connection_base(io_context&, const tls::config&, const transport_options&, detail::policy_factory);
    explicit connection_base(std::shared_ptr<detail::connection_state> state);
    void receive_external(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    [[nodiscard]] void* congestion_state(std::uint32_t path_id) const;
    [[nodiscard]] bool datagrams_negotiated() const noexcept;
    [[nodiscard]] std::size_t max_send_datagram_size() const noexcept;
    [[nodiscard]] std::size_t max_receive_datagram_size() const noexcept;
    std::optional<std::vector<std::byte>> try_receive_datagram();
    [[nodiscard]] std::uint64_t peer_bidi_limit() const;
    [[nodiscard]] std::uint64_t outgoing_bidi_credit() const;
    /// Opens a stream without suspending; nullopt while the peer's stream limit is reached.
    std::optional<stream> try_open_stream(stream_type type = stream_type::bidirectional);
    /// Takes the next peer-opened stream without suspending; nullopt if none is waiting.
    std::optional<stream> try_accept_stream();
    /// Waits for transport progress on this connection; spurious wakeups are permitted.
    task<void> wait_events();
    std::shared_ptr<detail::connection_state> state_;
    // Kept outside state_ so that a moved-from connection still answers context().
    io_context* context_ = nullptr;
};

/// The policy-independent part of a QUIC listener: a bound UDP socket that accepts QUIC connections. Not copyable or
/// movable; it must outlive its accepted connections. Only one accept() may be outstanding at a time.
class listener_base
{
public:
    /// Closes the listener; see close().
    ~listener_base();
    listener_base(const listener_base&) = delete;
    listener_base& operator=(const listener_base&) = delete;
    /// Bind a second, explicitly addressed UDP port and advertise it as the preferred address (RFC 9000
    /// section 9.6) on future handshakes. Returns the bound address. Throws std::invalid_argument for a wildcard or
    /// scoped address, and std::logic_error on a second call or a listener with an injected port.
    udp::endpoint set_preferred_address(udp::endpoint local);
    /// Bind another UDP socket that feeds this listener like its first one: new clients may start their handshake
    /// on it, and a connection answers from the socket its client's packets arrive on, including after the client
    /// moves to another of the listener's ports (connection_base::hop_ports). Returns the bound address, with the
    /// port the system chose for port 0. May be called any number of times; the sockets close with the listener.
    /// Each port costs a descriptor and a receive loop with its buffers (64 KiB; about 576 KiB with Linux batched
    /// receives): forward a large port range to one port with the firewall instead.
    /// Throws std::logic_error on a listener with an injected port or one of a listener group, and std::system_error
    /// when the bind fails.
    udp::endpoint add_port(udp::endpoint local);
    /// The bound address, with the port the system chose for port 0.
    [[nodiscard]] udp::endpoint local_endpoint() const;
    /// The io_context that owns the listener.
    [[nodiscard]] io_context& context() const noexcept;
    /// False after close(), an engine failure, or when the owning context has stopped.
    [[nodiscard]] bool is_open() const noexcept;
    /// Cancels a pending accept() and invalidates every connection accepted on this listener.
    void close() noexcept;

private:
    template <class>
    friend class basic_listener;
    friend struct detail::driver;
    listener_base(io_context&, udp::endpoint, const tls::config&, const transport_options&, detail::policy_factory);
    listener_base(
        io_context&,
        udp::endpoint,
        const tls::config&,
        const transport_options&,
        detail::policy_factory,
        detail::group_member
    );
    void receive_external(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    task<connection_base> accept_connection();
    std::shared_ptr<detail::engine> state_;
};

/// A QUIC connection whose transport behaviour is chosen by `Policies`, a quic::policy_set checked when the class is
/// instantiated. It adds constructors, inject() and congestion() to connection_base. Custom policy sets need
/// <pace/quic/custom_policies.hpp>.
template <class Policies = default_policies>
class basic_connection : public connection_base
{
    static_assert(detail::check_policies<Policies>());
    friend struct detail::engine_access;
    explicit basic_connection(connection_base connection);

public:
    /// Creates an unconnected client on `io`, with ALPN {"pace-quic"} if no ALPN is set. Copies both configurations.
    basic_connection(io_context&, const tls::config&, const transport_options& = {});
    basic_connection(
        io_context&,
        const tls::config&,
        detail::transform_of<Policies>::type,
        const transport_options& = {}
    );
    basic_connection(io_context&, const tls::config&, io::injected, const transport_options& = {})
    requires injected_io<Policies>;
    basic_connection(
        io_context&,
        const tls::config&,
        io::injected,
        detail::transform_of<Policies>::type,
        const transport_options& = {}
    )
    requires injected_io<Policies>;

    /// Feeds one received datagram from the application-owned port.
    void inject(std::span<const std::byte> payload, udp::endpoint peer, const udp::packet_info& info = {})
    requires injected_io<Policies>
    {
        receive_external(payload, std::move(peer), info);
    }

    /// The congestion controller of path `path_id` (0, the first path, by default), for example to select an
    /// algorithm with cc::select::use<>. Paths added later start from a default-constructed controller, so choose the
    /// algorithm in the policy to apply it to every path. Throws std::invalid_argument unless the path is validated:
    /// for an unknown or abandoned path, and for one still validating. The reference is invalidated when the path
    /// is abandoned, when path 0 moves to a new peer address with a controller that has no reset_path(), which
    /// replaces it, and when the connection's last handle is released; fetch it again after any of these.
    [[nodiscard]] detail::controller_of<Policies>::type& congestion(std::uint32_t path_id = 0);
};

/// A QUIC listener whose accepted connections use `Policies`. It adds constructors, inject() and accept() to
/// listener_base. Custom policy sets need <pace/quic/custom_policies.hpp>.
template <class Policies = default_policies>
class basic_listener : public listener_base
{
    static_assert(detail::check_policies<Policies>());

public:
    /// Binds a UDP address and starts receiving. The TLS config supplies the server identity. Copies both
    /// configurations.
    basic_listener(io_context&, udp::endpoint, const tls::config&, const transport_options& = {});
    basic_listener(io_context&, const tls::config&, io::injected, const transport_options& = {})
    requires injected_io<Policies>;
    basic_listener(
        io_context&,
        const tls::config&,
        io::injected,
        detail::transform_of<Policies>::type,
        const transport_options& = {}
    )
    requires injected_io<Policies>;

    /// Feeds one received datagram from the application-owned port.
    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
    requires injected_io<Policies>
    {
        receive_external(payload, std::move(peer), info);
    }

    basic_listener(
        io_context&,
        udp::endpoint,
        const tls::config&,
        detail::connection_id_of<Policies>::type issuer,
        const transport_options& = {}
    );
    basic_listener(
        io_context&,
        udp::endpoint,
        const tls::config&,
        detail::connection_id_of<Policies>::type issuer,
        detail::transform_of<Policies>::type,
        const transport_options& = {}
    );

    /// Waits for the next connection whose handshake has completed. The listener runs handshakes concurrently, each
    /// bounded by transport_options::handshake_timeout from its first packet; one that fails or expires never reaches
    /// accept().
    task<basic_connection<Policies>> accept();

private:
    template <class>
    friend class basic_listener_group;
    basic_listener(
        io_context&,
        udp::endpoint,
        const tls::config&,
        const transport_options&,
        detail::policy_factory,
        detail::group_member
    );
};
extern template class basic_connection<default_policies>;
extern template class basic_listener<default_policies>;
using connection = basic_connection<>;
using listener = basic_listener<>;

/// Binds a listener on `io`; same as the listener constructor.
[[nodiscard]] inline listener listen(
    io_context& io,
    udp::endpoint local,
    const tls::config& settings,
    const transport_options& options = {}
)
{
    return {io, std::move(local), settings, options};
}

/// Binds a listener on the current context. Must be called inside a running io_context.
[[nodiscard]] inline listener listen(
    udp::endpoint local,
    const tls::config& settings,
    const transport_options& options = {}
)
{
    return listen(this_context(), std::move(local), settings, options);
}

/// Creates a client connection on `io` and completes its handshake. The task owns its configurations.
inline task<connection> connect(
    io_context& io,
    tls::config settings,
    udp::endpoint peer,
    std::string expected_name,
    transport_options options = {}
)
{
    connection result(io, settings, options);
    co_await result.connect(std::move(peer), std::move(expected_name));
    co_return result;
}

/// Same as connect(io_context&, ...) on the current context.
inline task<connection> connect(
    tls::config settings,
    udp::endpoint peer,
    std::string expected_name,
    transport_options options = {}
)
{
    connection result(this_context(), settings, options);
    co_await result.connect(std::move(peer), std::move(expected_name));
    co_return result;
}
} // namespace pace::quic
#endif
