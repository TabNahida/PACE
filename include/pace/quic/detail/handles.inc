// Shared handle declarations for public and backend namespaces.
/// Opaque implementation state, defined in the library sources.
struct configuration;
/// Opaque implementation state, defined in the library sources.
struct engine;
/// Opaque implementation state, defined in the library sources.
struct connection_state;
/// Opaque implementation state, defined in the library sources.
struct stream_state;

/// Shared QUIC/TLS 1.3 role, trust, certificate and ALPN configuration for the selected backend.
/// Copies share one state. Configure it fully before the first connection or listener uses it, and do not
/// change it while any of them is alive. The role-only configuration always verifies peers.
class context
{
public:
    /// Creates a configuration for `mode` with the system trust store and ALPN `{"pace-quic"}`.
    /// Throws std::invalid_argument for an invalid role, std::system_error(protocol_error) if TLS initialization fails.
    explicit context(role mode = role::client);
    /// Largest incoming DATAGRAM frame in bytes, including framing. Zero disables reception.
    /// A backend without DATAGRAM support rejects a nonzero limit.
    void set_max_datagram_frame_size(std::size_t bytes);
#ifdef PACE_QUIC_NATIVE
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
#endif
#ifdef PACE_HAS_NATIVE_TLS
    context(role mode, const tls::config& settings);
#endif
    /// Whether the TLS configuration checks the peer identity.
    bool verifies_peer() const noexcept
    {
        return verifies_peer_;
    }

    /// Adds the PEM certificates in `path` to the trusted roots. Throws std::system_error(protocol_error).
    void load_verify_file(const std::string& path);
    /// Loads a PEM certificate chain and its unencrypted PEM private key (server side).
    /// Throws std::system_error(protocol_error) if a file cannot be loaded or the key does not match.
    void use_certificate_chain(const std::string& chain, const std::string& key);
    /// Replaces the ALPN list. Each identifier is 1-255 bytes and the encoded list at most 65535 bytes;
    /// throws std::invalid_argument otherwise, including for an empty list. Servers pick by their own order.
    void set_alpn_protocols(const std::vector<std::string>& protocols);

private:
    std::shared_ptr<configuration> state_;
    bool verifies_peer_ = true;
    friend class connection;
    friend class listener;
    friend struct ::pace::quic::quic_driver;
};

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
#ifdef PACE_HAS_NATIVE_TLS
    /// True if the peer delivered bytes on this stream in 0-RTT packets.
    bool received_early_data() const noexcept;
#endif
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
    // OpenSSL defers the FIN check to close_gracefully's stream flush.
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
    using context_type = class context;

public:
    /// Creates an unconnected client bound to an ephemeral UDP port on `io`.
    /// Throws std::invalid_argument if `config` is not a client configuration.
#ifdef PACE_QUIC_NATIVE
protected:
    void receive_external(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    connection(io_context&, const context_type&, policy_factory);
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
#else
    connection(io_context& io, const context_type& config);
#ifdef PACE_HAS_NATIVE_TLS
    connection(io_context& io, const tls::config& config)
        : connection(io, context_type(role::client, config))
    {
    }
#endif
#endif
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
#ifdef PACE_HAS_NATIVE_TLS
    /// Send a replay-safe first request on a bidirectional stream. Returns after authentication.
    /// If early data is unavailable or rejected, send the request once with 1-RTT keys.
    task<stream> connect_early(
        udp::endpoint peer,
        std::string expected_name,
        std::string request,
        std::chrono::milliseconds timeout = std::chrono::seconds(10)
    );
#ifdef PACE_QUIC_NATIVE
    /// Offer one replay-safe request per bidirectional stream. Returns the accepted prefix, in order.
    /// After authentication the caller can send the remaining requests on ordinary streams.
    task<std::vector<stream>> connect_early_batch(
        udp::endpoint peer,
        std::string expected_name,
        std::vector<std::string> requests,
        std::chrono::milliseconds timeout = std::chrono::seconds(10)
    );
    /// With finish_requests, send FIN with the last bytes of each early request.
    task<std::vector<stream>> connect_early_batch(
        udp::endpoint peer,
        std::string expected_name,
        std::vector<std::string> requests,
        std::chrono::milliseconds timeout,
        bool finish_requests
    );
#endif
    bool resumed() const noexcept;
    bool ech_accepted() const noexcept;
    bool early_data_accepted() const noexcept;
#endif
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
    /// False after close, a connection failure, or when the owning context has stopped.
    bool is_open() const noexcept;
    /// Sends CONNECTION_CLOSE best-effort, discards unacknowledged output and invalidates every stream of this
    /// connection. Pending operations fail. Other connections on the same listener are not affected.
    void close(std::uint64_t application_error = 0) noexcept;

private:
    friend struct ::pace::quic::quic_driver;
    std::string server_name() const;
    bool datagrams_negotiated() const noexcept;
    std::size_t max_receive_datagram_size() const noexcept;
    std::optional<std::vector<std::byte>> try_receive_datagram();
#ifndef PACE_QUIC_NATIVE
    std::optional<udp::endpoint> observed_peer() const;
    udp::endpoint bound_endpoint() const;
    void limit_udp_payload(std::size_t size);
#endif
    std::uint64_t peer_bidi_limit() const;
    bool close_gracefully(std::uint64_t application_error);
    /// Opens a stream without suspending; nullopt while the peer's stream limit is reached.
    std::optional<stream> try_open_stream(stream_type type = stream_type::bidirectional);
    /// Takes the next peer-opened stream without suspending; nullopt if none is waiting.
    std::optional<stream> try_accept_stream();
    /// Waits for transport progress on this connection; spurious wakeups are permitted.
    task<void> wait_events();
    explicit connection(std::shared_ptr<connection_state> state);
    std::shared_ptr<connection_state> state_;
    friend class listener;
    friend struct quic_driver;
};

/// A bound UDP socket that accepts QUIC connections. Not copyable or movable; it must outlive its accepted
/// connections. Only one accept() may be outstanding at a time.
class listener
{
    using context_type = class context;

public:
    /// Binds `local` (a numeric address; IPv6 endpoints are IPv6-only) and starts receiving.
    /// Throws std::invalid_argument if `config` is not a server configuration, std::system_error if binding fails.
#ifdef PACE_QUIC_NATIVE
protected:
    void receive_external(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    listener(io_context&, udp::endpoint, const context_type&, policy_factory);

public:
#else
    listener(io_context& io, udp::endpoint local, const context_type& config);
#ifdef PACE_HAS_NATIVE_TLS
    listener(io_context& io, udp::endpoint local, const tls::config& config)
        : listener(io, std::move(local), context_type(role::server, config))
    {
    }
#endif
#endif
    /// Closes the listener; see close().
    ~listener();
    listener(const listener&) = delete;
    listener& operator=(const listener&) = delete;
    /// Waits for a new connection and completes its handshake. `handshake_timeout` starts when the connection
    /// is taken from the accept queue, not while waiting for a peer. A handshake failure throws, but the listener
    /// stays usable while is_open() is true.
#ifdef PACE_QUIC_NATIVE
protected:
    task<connection> accept_connection(std::chrono::milliseconds handshake_timeout);

public:
    /// Bind a second, explicitly addressed UDP port to advertise on future handshakes.
    udp::endpoint set_preferred_address(udp::endpoint local);

public:
#else
    task<connection> accept(std::chrono::milliseconds handshake_timeout = std::chrono::seconds(10));
#endif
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
