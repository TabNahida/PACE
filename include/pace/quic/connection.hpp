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
#include <string>
#include <utility>
#include <vector>

namespace pace::quic
{
struct quic_driver;

/// Direction of a stream opened with `connection::open_stream()`.
enum class stream_type
{
    bidirectional,
    unidirectional
};

enum class ecn_state
{
    idle,
    testing,
    unknown,
    capable,
    failed
};

/// Snapshot of a single validated sending path.
struct path_statistics
{
    std::uint32_t path_id;
    std::chrono::microseconds smoothed_rtt, min_rtt, latest_rtt;
    /// Window and flight size in bytes, pacing rate in bytes per second.
    std::uint64_t congestion_window, bytes_in_flight, pacing_rate;
    /// Maximum UDP payload size in bytes.
    std::size_t path_mtu;
    ecn_state ecn;
    /// Cumulative protected QUIC traffic on this path ID, including probes and retransmissions.
    std::uint64_t packets_sent{}, packets_received{}, packets_lost{}, bytes_sent{}, bytes_received{};
    /// Standby status advertised by this endpoint and by its peer, respectively.
    bool local_backup{}, peer_backup{};
};

struct transport_statistics
{
    std::chrono::microseconds smoothed_rtt, min_rtt, latest_rtt;
    std::uint64_t congestion_window, bytes_in_flight, pacing_rate;
    std::uint64_t packets_sent, packets_received, packets_lost, bytes_sent, bytes_received;
    /// Current maximum UDP payload in bytes on the active path.
    std::size_t path_mtu;
};

namespace native
{
struct configuration;
struct token_cache;
struct engine;
struct connection_state;
struct stream_state;
} // namespace native

/// QUIC transport settings. TLS identity, trust, and ALPN belong to tls::config.
/// Copies share the client address-validation token cache.
class transport_options
{
public:
    transport_options();
    /// Largest incoming DATAGRAM frame in bytes, including framing. Zero disables reception.
    void set_max_datagram_frame_size(std::size_t bytes);
    void set_version(std::uint32_t version);
    void set_idle_timeout(std::chrono::milliseconds timeout);
    void set_versions(std::vector<std::uint32_t> versions);
    /// Advertise versions in preference order and send the first client Initial using `initial`.
    void set_versions(std::vector<std::uint32_t> versions, std::uint32_t initial);
    void require_retry(bool enable);
    void disable_active_migration(bool disable = true);
    /// Offer RFC 10069. Zero negotiates path 0 only, nullopt disables the extension.
    void set_initial_max_path_id(std::optional<std::uint32_t> limit);
    void set_qlog(trace::qlog destination);

private:
    friend struct native::configuration;

    std::vector<std::uint32_t> versions_{1, 0x6b3343cf};
    std::uint32_t initial_version_ = 1;
    std::size_t datagram_limit_ = 65527;
    std::optional<std::uint32_t> initial_max_path_id_;
    bool retry_ = false, disable_migration_ = false;
    trace::qlog log_destination_;
    std::chrono::milliseconds idle_timeout_{30000};
    std::shared_ptr<native::token_cache> tokens_;
};

namespace native
{
/// One QUIC stream of a connection. Move-only; the handle keeps its connection's state alive.
/// At most one read and one write may be outstanding at a time; all calls run on the connection's context.
class stream
{
public:
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    /// Releases the handle. Queued output is not waited for; keep a handle until it is acknowledged.
    ~stream();
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;
    /// The QUIC stream ID.
    std::uint64_t id() const noexcept;
    /// True if the peer delivered bytes on this stream in 0-RTT packets.
    bool received_early_data() const noexcept;
    /// True for a unidirectional stream.
    bool is_unidirectional() const noexcept;
    /// True if this endpoint opened the stream.
    bool is_local() const noexcept;
    /// The io_context that owns the connection.
    io_context& context() const noexcept;
    /// Reads at least one byte into `buffer`; returns 0 at the peer's FIN (or for an empty buffer).
    /// Throws std::logic_error on an overlapping read or on the sending-only side of a unidirectional stream,
    /// std::system_error on cancellation, reset or connection failure.
    task<std::size_t> read_some(std::span<std::byte> buffer);
    /// Completes when the transport has accepted every byte of `bytes`; does not wait for acknowledgement.
    /// Throws std::logic_error on an overlapping write, after finish_write() or on a receive-only stream.
    task<void> write_all(std::span<const std::byte> bytes);
    /// finish_write() as a byte_stream operation: queues FIN and completes at once.
    task<void> shutdown_write();
    /// reset() as a byte_stream operation: abandons both directions at once.
    void close() noexcept;

    /// Wait until all queued payload bytes are acknowledged. FIN is tracked separately.
    task<void> drain();
    /// Queues FIN on the sending direction; the receive direction stays usable.
    /// Throws std::logic_error on the receive-only side of a unidirectional stream.
    void finish_write();
    /// Abandons the stream with `application_error` and wakes its pending operations.
    void reset(std::uint64_t application_error = 0) noexcept;

private:
    friend struct ::pace::quic::quic_driver;
    /// Waits for transport progress on the connection; spurious wakeups are permitted. Recheck state after it.
    task<void> wait_events();
    /// Reads without suspending, for multiplexed protocol drivers: nullopt means no data yet, 0 means FIN,
    /// otherwise the number of bytes copied.
    std::optional<std::size_t> try_read(std::span<std::byte> buffer, bool defer_credit = false);
    void credit(std::size_t bytes);
    /// Queues as many bytes as the flow-control windows allow without suspending; 0 means would-block.
    std::size_t try_write(std::span<const std::byte> bytes);
    /// Bytes written but not yet acknowledged by the peer. Does not cover the FIN itself.
    std::uint64_t pending_write_bytes() const;
    std::optional<std::uint64_t> peer_reset() const noexcept;
    std::optional<std::uint64_t> peer_stop() const noexcept;
    bool send_complete() const noexcept;
    bool stop_read(std::uint64_t application_error);
    explicit stream(std::shared_ptr<stream_state> state);
    std::shared_ptr<stream_state> state_;
    friend class connection;
};

/// A client or accepted QUIC connection. Move-only. All members run on the owning io_context.
/// One connect(), one open and one accept may be outstanding at a time; an overlap throws std::logic_error.
class connection
{
protected:
    void receive_external(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    connection(io_context&, const tls::config&, const transport_options&, policy_factory);
    void* congestion_state() const;

public:
    std::uint32_t negotiated_version() const noexcept;
    transport_statistics statistics() const;
    /// Query an established connection by path ID. Returns nullopt for unknown, validating or abandoned paths.
    std::optional<path_statistics> statistics(std::uint32_t path_id) const;
    bool can_update_keys() const noexcept;
    void update_keys();
    void rotate_connection_id();
    udp::endpoint local_endpoint() const;
    udp::endpoint peer_endpoint() const;
    /// Authenticated preferred addresses, in local-family preference order.
    std::vector<udp::endpoint> preferred_addresses() const;
    bool multipath_negotiated() const noexcept;
    /// Raise the negotiated local path ID limit with MAX_PATH_ID.
    void increase_max_path_id(std::uint32_t limit);
    std::vector<std::uint32_t> validated_paths() const;
    /// Ask the peer to treat a validated path as backup or available.
    void set_path_backup(std::uint32_t path_id, bool backup = true);
    /// Establish and validate an additional path.
    task<std::uint32_t> add_path(
        udp::endpoint local,
        udp::endpoint remote,
        std::chrono::milliseconds timeout = std::chrono::seconds(5)
    );
    /// Bind the new path's UDP socket to a specific OS interface in addition to its local address.
    task<std::uint32_t> add_path(
        udp::endpoint local,
        udp::endpoint remote,
        unsigned interface_index,
        std::chrono::milliseconds timeout = std::chrono::seconds(5)
    );
    /// Validate a new local socket before moving the connection. Port zero selects an ephemeral port.
    task<void> rebind(udp::endpoint local, std::chrono::milliseconds timeout = std::chrono::seconds(5));
    /// Visit each remote port in order, waiting interval before each validated migration.
    /// A failed probe reports its error and leaves the previous route usable.
    task<void> hop_ports(
        std::vector<std::uint16_t> ports,
        std::chrono::milliseconds interval,
        std::chrono::milliseconds validation_timeout = std::chrono::seconds(5)
    );
    /// Probe an alternative route to the same server. Client only, after handshake confirmation.
    task<void> migrate(
        udp::endpoint local,
        udp::endpoint remote,
        std::chrono::milliseconds timeout = std::chrono::seconds(5)
    );
    connection(connection&&) noexcept;
    connection& operator=(connection&&) noexcept;
    /// Releases the handle. Streams keep the connection's state alive until they are released too.
    ~connection();
    connection(const connection&) = delete;
    connection& operator=(const connection&) = delete;
    /// Performs the QUIC/TLS 1.3 handshake with `peer` (a numeric address) and verifies that the certificate
    /// matches `expected_name` (a DNS name, sent as SNI, or an IP address). A nonpositive `timeout` allows one
    /// immediate attempt. Throws std::invalid_argument for an empty name or port 0,
    /// std::system_error(timed_out) at the deadline, std::system_error(protocol_error) on a TLS/QUIC failure.
    /// A failed connect closes the connection.
    task<void> connect(
        udp::endpoint peer,
        std::string expected_name,
        std::chrono::milliseconds timeout = std::chrono::seconds(10)
    );
    /// Send a replay-safe first request on a bidirectional stream. Returns after authentication.
    /// If early data is unavailable or rejected, send the request once with 1-RTT keys. Copies `request` before
    /// returning.
    task<stream> connect_early(
        udp::endpoint peer,
        std::string expected_name,
        std::span<const std::byte> request,
        std::chrono::milliseconds timeout = std::chrono::seconds(10)
    );
    /// Offer one replay-safe request per bidirectional stream. Returns the accepted prefix, in order.
    /// After authentication the caller can send the remaining requests on ordinary streams.
    task<std::vector<stream>> connect_early_batch(
        udp::endpoint peer,
        std::string expected_name,
        std::vector<std::vector<std::byte>> requests,
        std::chrono::milliseconds timeout = std::chrono::seconds(10)
    );
    /// With finish_requests, send FIN with the last bytes of each early request.
    task<std::vector<stream>> connect_early_batch(
        udp::endpoint peer,
        std::string expected_name,
        std::vector<std::vector<std::byte>> requests,
        std::chrono::milliseconds timeout,
        bool finish_requests
    );
    bool resumed() const noexcept;
    bool ech_accepted() const noexcept;
    bool early_data_accepted() const noexcept;
    /// Largest sendable DATAGRAM payload, or zero when the peer did not offer DATAGRAM.
    std::size_t max_datagram_size() const;
    /// Queue one unreliable application message. A full send queue reports no_buffer_space.
    void send_datagram(std::span<const std::byte> data);
    task<std::vector<std::byte>> receive_datagram();
    /// Opens a stream, waiting while the peer's stream limit is reached.
    task<stream> open_stream(stream_type type = stream_type::bidirectional);
    /// Waits for the next stream the peer opened. A stream becomes visible when its first data or FIN arrives.
    task<stream> accept_stream();
    /// The io_context that owns the connection.
    io_context& context() const noexcept;
    /// The ALPN protocol negotiated by the handshake, or an empty string before it.
    std::string selected_protocol() const;
    /// The peer's DER certificate chain, leaf first, after authentication.
    const crypto::certificate_chain& peer_certificates() const noexcept;
    /// False after close, a connection failure, or when the owning context has stopped.
    bool is_open() const noexcept;
    /// Sends CONNECTION_CLOSE best-effort, discards unacknowledged output and invalidates every stream of this
    /// connection. Pending operations fail. Other connections on the same listener are not affected.
    void close(std::uint64_t application_error = 0) noexcept;

private:
    friend struct ::pace::quic::quic_driver;
    std::string server_name() const;
    bool datagrams_negotiated() const noexcept;
    std::size_t max_send_datagram_size() const noexcept;
    std::size_t max_receive_datagram_size() const noexcept;
    std::optional<std::vector<std::byte>> try_receive_datagram();
    std::uint64_t peer_bidi_limit() const;
    std::uint64_t outgoing_bidi_credit() const;
    /// Opens a stream without suspending; nullopt while the peer's stream limit is reached.
    std::optional<stream> try_open_stream(stream_type type = stream_type::bidirectional);
    /// Takes the next peer-opened stream without suspending; nullopt if none is waiting.
    std::optional<stream> try_accept_stream();
    /// Waits for transport progress on this connection; spurious wakeups are permitted.
    task<void> wait_events();
    explicit connection(std::shared_ptr<connection_state> state);
    std::shared_ptr<connection_state> state_;
    friend class listener;
};

/// A bound UDP socket that accepts QUIC connections. Not copyable or movable; it must outlive its accepted
/// connections. Only one accept() may be outstanding at a time.
class listener
{
protected:
    void receive_external(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    listener(io_context&, udp::endpoint, const tls::config&, const transport_options&, policy_factory);

public:
    /// Closes the listener; see close().
    ~listener();
    listener(const listener&) = delete;
    listener& operator=(const listener&) = delete;
    /// Waits for a new connection and completes its handshake. `handshake_timeout` starts when the connection
    /// is taken from the accept queue, not while waiting for a peer. A handshake failure throws, but the listener
    /// stays usable while is_open() is true.
protected:
    task<connection> accept_connection(std::chrono::milliseconds handshake_timeout);

public:
    /// Bind a second, explicitly addressed UDP port to advertise on future handshakes.
    udp::endpoint set_preferred_address(udp::endpoint local);
    /// The bound address, with the port the system chose for port 0.
    udp::endpoint local_endpoint() const;
    /// The io_context that owns the listener.
    io_context& context() const noexcept;
    /// False after close(), an engine failure, or when the owning context has stopped.
    bool is_open() const noexcept;
    /// Cancels a pending accept() and invalidates every connection accepted on this listener.
    void close() noexcept;

private:
    friend struct ::pace::quic::quic_driver;
    std::shared_ptr<engine> state_;
};
} // namespace native

using native::stream;

template <class Policies = default_policies>
class basic_connection : public native::connection
{
    friend struct engine_access;
    explicit basic_connection(native::connection connection);

public:
    /// Creates an unconnected client on `io`, with ALPN {"pace-quic"} if no ALPN is set.
    basic_connection(io_context&, const tls::config&, const transport_options& = {});
    basic_connection(io_context&, const tls::config&, Policies::packet_transform, const transport_options& = {});
    basic_connection(io_context&, const tls::config&, io::injected, const transport_options& = {})
    requires injected_io<Policies>;
    basic_connection(
        io_context&,
        const tls::config&,
        io::injected,
        Policies::packet_transform,
        const transport_options& = {}
    )
    requires injected_io<Policies>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
    requires injected_io<Policies>
    {
        receive_external(payload, std::move(peer), info);
    }

    typename Policies::congestion_control& congestion();
};

template <class Policies = default_policies>
class basic_endpoint : public native::listener
{
public:
    /// Binds a UDP address and starts receiving. The TLS config supplies the server identity.
    basic_endpoint(io_context&, udp::endpoint, const tls::config&, const transport_options& = {});
    basic_endpoint(io_context&, const tls::config&, io::injected, const transport_options& = {})
    requires injected_io<Policies>;
    basic_endpoint(
        io_context&,
        const tls::config&,
        io::injected,
        Policies::packet_transform,
        const transport_options& = {}
    )
    requires injected_io<Policies>;

    void inject(std::span<const std::byte> payload, udp::endpoint peer, udp::packet_info info = {})
    requires injected_io<Policies>
    {
        receive_external(payload, std::move(peer), info);
    }

    basic_endpoint(
        io_context&,
        udp::endpoint,
        const tls::config&,
        Policies::connection_id issuer,
        const transport_options& = {}
    );
    basic_endpoint(
        io_context&,
        udp::endpoint,
        const tls::config&,
        Policies::connection_id issuer,
        Policies::packet_transform,
        const transport_options& = {}
    );

    task<basic_connection<Policies>> accept(std::chrono::milliseconds timeout = std::chrono::seconds(10));
};
extern template class basic_connection<default_policies>;
extern template class basic_endpoint<default_policies>;
using connection = basic_connection<>;
using listener = basic_endpoint<>;

/// Binds a listener on `io`; same as the listener constructor.
inline listener listen(
    io_context& io,
    udp::endpoint local,
    const tls::config& settings,
    const transport_options& options = {}
)
{
    return {io, std::move(local), settings, options};
}

/// Binds a listener on the current context. Must be called inside a running io_context.
inline listener listen(udp::endpoint local, const tls::config& settings, const transport_options& options = {})
{
    return listen(this_context(), std::move(local), settings, options);
}

/// Creates a client connection on `io` and completes its handshake. The task owns its configuration.
inline task<connection> connect(
    io_context& io,
    tls::config settings,
    udp::endpoint peer,
    std::string expected_name,
    std::chrono::milliseconds timeout = std::chrono::seconds(10),
    transport_options options = {}
)
{
    connection result(io, settings, options);
    co_await result.connect(std::move(peer), std::move(expected_name), timeout);
    co_return result;
}

/// Same as connect(io_context&, ...) on the current context.
inline task<connection> connect(
    tls::config settings,
    udp::endpoint peer,
    std::string expected_name,
    std::chrono::milliseconds timeout = std::chrono::seconds(10),
    transport_options options = {}
)
{
    connection result(this_context(), settings, options);
    co_await result.connect(std::move(peer), std::move(expected_name), timeout);
    co_return result;
}
} // namespace pace::quic
#endif
