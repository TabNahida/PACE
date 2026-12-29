#pragma once

#include <pace/net/stream_io.hpp>
#include <pace/net/tcp.hpp>
#include <pace/tls/session.hpp>

#ifdef PACE_HAS_TLS

#include <array>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pace
{
struct relay_access;
} // namespace pace

namespace pace::tls
{
class stream;
} // namespace pace::tls

namespace pace::tls::detail
{
class driver;

// Type erasure behind the generic tls::stream constructor.
class transport
{
public:
    virtual ~transport() = default;
    virtual io_context& context() const noexcept = 0;
    virtual bool is_open() const noexcept = 0;
    virtual bool supports_concurrent_io() const noexcept = 0;
    virtual task<std::size_t> read_some(std::span<std::byte>, bool* waiting_for_input) = 0;
    virtual task<void> write_all(std::span<const std::byte>) = 0;
    virtual task<void> shutdown_write() = 0;
    virtual task<void> shutdown(std::chrono::milliseconds) = 0;
    virtual void close() noexcept = 0;
};

// Adapts a byte_stream to detail::transport.
template <byte_stream Transport>
class transport_model final : public transport
{
public:
    explicit transport_model(Transport transport)
        : transport_(std::move(transport))
    {
    }

    transport_model(const transport_model&) = delete;
    transport_model& operator=(const transport_model&) = delete;

    ~transport_model() override
    {
        close();
    }

    [[nodiscard]] io_context& context() const noexcept override
    {
        return transport_.context();
    }

    [[nodiscard]] bool is_open() const noexcept override
    {
        if constexpr (requires {
                          { transport_.is_open() } noexcept -> std::same_as<bool>;
                      })
        {
            return open_ && transport_.is_open();
        }
        return open_;
    }

    [[nodiscard]] bool supports_concurrent_io() const noexcept override
    {
        if constexpr (requires {
                          { transport_.supports_concurrent_io() } noexcept -> std::same_as<bool>;
                      })
        {
            return transport_.supports_concurrent_io();
        }
        else
        {
            return true;
        }
    }

    task<std::size_t> read_some(std::span<std::byte> buffer, bool* waiting_for_input) override
    {
        if constexpr (requires {
                          { transport_.read_interruptible(buffer) } -> std::same_as<task<std::size_t>>;
                      })
        {
            // A wrapper (any_stream) reports whether the stream it holds really has such reads.
            bool interruptible = true;
            if constexpr (requires {
                              { transport_.interruptible_reads() } noexcept -> std::same_as<bool>;
                          })
            {
                interruptible = transport_.interruptible_reads();
            }
            if (waiting_for_input && interruptible)
            {
                *waiting_for_input = true;
                return transport_.read_interruptible(buffer);
            }
        }
        return transport_.read_some(buffer);
    }

    task<void> write_all(std::span<const std::byte> bytes) override
    {
        return transport_.write_all(bytes);
    }

    task<void> shutdown_write() override
    {
        return transport_.shutdown_write();
    }

    task<void> shutdown(std::chrono::milliseconds timeout) override
    {
        if constexpr (requires {
                          { transport_.close_gracefully(timeout) } -> std::same_as<task<void>>;
                      })
        {
            co_await transport_.close_gracefully(timeout);
            close();
        }
        else if constexpr (requires { transport_.finish_write(); })
        {
            // QUIC: send FIN and drain; dropping the stream before the peer's FIN cancels its send side.
            co_await transport_.shutdown_write();
            std::array<std::byte, 4096> discard{};
            while (co_await transport_.read_some(discard))
            {
                co_await context().yield();
            }
            open_ = false;
        }
        else
        {
            close();
        }
        co_return;
    }

    void close() noexcept override
    {
        if (!std::exchange(open_, false))
        {
            return;
        }
        transport_.close();
    }

    Transport release()
    {
        Transport result(std::move(transport_));
        open_ = false;
        return result;
    }

private:
    Transport transport_;
    bool open_ = true;
};

} // namespace pace::tls::detail

namespace pace::tls
{
/// Whether a context configures clients or servers.
enum class role
{
    client,
    server
};

/// The result of a ClientHello handoff.
template <class Transport>
struct client_hello_handoff
{
    /// The original, still-open transport.
    Transport transport;
    /// Every byte already read in wire order, including the constructor prefix
    /// and any bytes read ahead after the ClientHello.
    std::vector<std::byte> pre_read{};
};

/// The result of stream::detach().
template <class Transport>
struct detached_transport
{
    /// The original, still-open transport.
    Transport transport;
    /// Every byte read from the transport that TLS has not processed, in wire order.
    std::vector<std::byte> unread{};
};

/// Alert failures during the handshake or while processing later records throw alert_error. Bare transport EOF
/// without close_notify throws std::system_error with protocol_error and carries no alert.
/// Move-only TLS over an owned byte stream. After the handshake, a full-duplex transport supports
/// one active read and one active write. Move only while idle and keep the borrowed buffers alive during I/O.
/// Every constructor takes its configuration by value: pass an rvalue to move it in.
class stream
{
public:
    /// TLS over a new, unconnected TCP socket on `io`; call connect().
    stream(io_context& io, config configuration);
    /// TLS over an accepted or connected TCP stream; call handshake().
    stream(tcp::stream transport, config configuration, role mode = role::server);
    /// Copies TLS bytes already consumed from this TCP stream and replays them
    /// before reading from the socket. The prefix may end anywhere in a record.
    stream(tcp::stream transport, config configuration, std::span<const std::byte> pre_read, role mode = role::server);

    /// The transport must already be connected and ready for bidirectional I/O.
    /// Its close/reset must cancel pending operations on its owning reactor.
    /// Shutdown may overlap a transport read and write. Adapters with serialized
    /// I/O can declare supports_concurrent_io() const noexcept returning false.
    template <byte_stream Transport>
    requires(!std::same_as<Transport, tcp::stream>)
    stream(
        Transport transport,
        config configuration,
        std::span<const std::byte> pre_read = {},
        role mode = role::server
    )
        : stream(
              std::make_unique<detail::transport_model<Transport>>(std::move(transport)),
              std::move(configuration),
              pre_read,
              mode
          )
    {
    }

    template <byte_stream Transport>
    requires(!std::same_as<Transport, tcp::stream>)
    stream(Transport transport, config configuration, role mode)
        : stream(std::move(transport), std::move(configuration), {}, mode)
    {
    }

    /// Closes the transport immediately, without close_notify.
    ~stream();
    /// Only while idle. The source then supports only destruction, assignment, close() and is_open().
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;

    /// connect is available on TCP-backed client streams. CA verification requires a DNS
    /// name or IP address. The default SNI is derived from a DNS peer name; config::server_name overrides it,
    /// and an empty config::server_name suppresses it.
    /// Failure or cancellation closes the transport; TLS errors throw std::system_error(protocol_error).
    task<void> connect(tcp::endpoint endpoint, std::string peer_name);
    /// Handshake on a connected transport: clients pass the expected peer name, servers pass nothing.
    task<void> handshake(std::string peer_name = {});

    /// Client handshake offering the complete buffer as 0-RTT if a ticket permits it; reports whether the peer
    /// accepted it. On false the caller can send the buffer after the handshake. The buffer is borrowed until the
    /// task completes.
    task<bool> handshake_with_early_data(std::string peer_name, std::span<const std::byte> early_data);
    /// Accepted server-side 0-RTT bytes, removed from the stream.
    [[nodiscard]] std::vector<std::byte> take_early_data();

    /// Server only. Empty on a completed TLS handshake. On handoff this stream
    /// becomes moved-from and the caller owns the original, still-open transport
    /// and its pre-read bytes. Transport must match the type passed at construction.
    template <byte_stream Transport = tcp::stream>
    task<std::optional<client_hello_handoff<Transport>>> handshake_with_handoff()
    {
        using model_type = detail::transport_model<Transport>;
        if constexpr (std::same_as<Transport, tcp::stream>)
        {
            require_tcp_handoff();
        }
        else if (!dynamic_cast<model_type*>(generic_transport()))
        {
            throw std::logic_error("TLS handoff requires the original transport type");
        }
        co_await handshake_impl({}, std::nullopt, true);
        if (!handoff_requested())
        {
            co_return std::nullopt;
        }
        if constexpr (std::same_as<Transport, tcp::stream>)
        {
            co_return release_tcp();
        }
        else
        {
            auto [transport, prefix] = release_generic();
            auto& model = static_cast<model_type&>(*transport);
            co_return client_hello_handoff<Transport>{model.release(), std::move(prefix)};
        }
    }

    /// One read and one write can overlap after the handshake on a full-duplex transport.
    /// Returns decrypted bytes after the handshake; 0 with a nonempty buffer means a verified close_notify.
    /// Transport EOF without close_notify throws std::system_error(protocol_error).
    /// May decrypt every record already read from the transport; use read_record() before detach().
    task<std::size_t> read_some(std::span<std::byte> buffer);
    /// The plaintext of the next application-data record, possibly empty, or std::nullopt after a verified
    /// close_notify. Handshake records before it are processed; ciphertext after it stays unprocessed for detach().
    /// Throws std::logic_error while plaintext already decrypted for read_some is unread.
    task<std::optional<std::vector<std::byte>>> read_record();
    /// Encrypts and sends every byte. Completes once all ciphertext for this call was handed to the transport;
    /// the stream buffers no outbound records.
    task<void> write_all(std::span<const std::byte> data);
    /// Sends close_notify and leaves the connection open for reading: the peer reads end of stream, and read_some
    /// keeps returning its data until its own close_notify. Writing afterwards fails. Requires a completed
    /// handshake and an idle write direction; throws std::system_error(protocol_error) on a TLS failure. After
    /// leave_write() it half-closes the transport instead (TCP FIN), and write_raw() then throws
    /// std::system_error(broken_pipe).
    task<void> shutdown_write();

    /// Exchange close_notify cooperatively, waiting at most `linger` for the peer's, then close; closes on
    /// cancellation and errors too. Reaching the linger closes normally, without promising peer receipt; a zero
    /// linger sends close_notify without waiting, and a negative one throws std::invalid_argument before anything is
    /// sent. Requires a completed handshake and no other active operation. A generic transport with
    /// close_gracefully(std::chrono::milliseconds) is closed that way with the linger left. After leave_read() or
    /// leave_write(), it sends close_notify only while the write direction still encrypts, waits for none, and closes
    /// the transport gracefully within the linger: a TCP transport as tcp::stream::close_gracefully does, a custom one
    /// through its close_gracefully; after shutdown_write() sent the FIN, both discard input until EOF.
    task<void> close_gracefully(std::chrono::milliseconds linger = std::chrono::milliseconds(100));

    /// Leaves TLS at a record boundary without close_notify. Requires a completed handshake, no other operation and
    /// no unread decrypted plaintext. Writes nothing (a KeyUpdate response the peer requested is not sent: no
    /// application record follows), then returns the transport and the bytes read from it that TLS has not
    /// processed. The stream becomes moved-from. After leave_read() or leave_write() it also works; after leave_read()
    /// `unread` is empty, since leave_read() returned those bytes.
    /// Transport must match the type passed at construction.
    template <byte_stream Transport = tcp::stream>
    task<detached_transport<Transport>> detach()
    {
        using model_type = detail::transport_model<Transport>;
        require_transport(std::same_as<Transport, tcp::stream>);
        if constexpr (!std::same_as<Transport, tcp::stream>)
        {
            if (!dynamic_cast<model_type*>(generic_transport()))
            {
                throw std::logic_error("TLS detach requires the original transport type");
            }
        }
        auto unread = co_await detach_records();
        if constexpr (std::same_as<Transport, tcp::stream>)
        {
            co_return detached_transport<tcp::stream>{release_detached_tcp(), std::move(unread)};
        }
        else
        {
            auto released = release_generic();
            auto& model = static_cast<model_type&>(*released.transport);
            co_return detached_transport<Transport>{model.release(), std::move(unread)};
        }
    }

    /// Leaves TLS for reading at a record boundary, while the write direction keeps encrypting: for protocols such as
    /// XTLS Vision that switch one direction at a time. Requires a completed TLS 1.3 handshake, no other read and no
    /// unread decrypted plaintext (use read_record() from where the peer may switch). Writes nothing and returns every
    /// byte read from the transport that TLS has not processed, in wire order; later reads use read_raw(), and TLS
    /// reads throw std::logic_error. TLS 1.2 throws std::system_error(operation_not_supported).
    task<std::vector<std::byte>> leave_read();
    /// After leave_read(): reads transport bytes, as the transport's read_some does; 0 means end of stream. As for TLS
    /// reads, a read cancelled while it waits for input on TCP (or a transport with interruptible reads) leaves the
    /// stream usable; any other failure closes it.
    task<std::size_t> read_raw(std::span<std::byte> buffer);
    /// Stops encrypting at a record boundary, while the read direction keeps decrypting. Requires a completed TLS 1.3
    /// handshake, no other write and no close_notify sent. Writes nothing (not even a KeyUpdate response the peer
    /// requested); later writes use write_raw() and TLS writes throw std::logic_error. Afterwards the stream never
    /// sends a TLS record: shutdown_write() half-closes the transport, close_gracefully() sends no close_notify, and
    /// a post-handshake CertificateRequest fails the read. TLS 1.2 throws std::system_error(operation_not_supported).
    task<void> leave_write();
    /// After leave_write(): writes every byte straight to the transport, in order after any record already queued.
    /// Failure closes the stream.
    task<void> write_raw(std::span<const std::byte> data);

    /// Closes or resets the transport immediately, cancelling waits, without close_notify. Keep the object alive
    /// until suspended operations finish.
    void close() noexcept;
    /// Sets TCP_NODELAY; throws std::logic_error unless the transport is a tcp::stream.
    void set_no_delay(bool enabled = true);
    /// Whether the transport is open (not whether the handshake succeeded); false when moved-from.
    [[nodiscard]] bool is_open() const noexcept;
    /// Whether the underlying transport supports one read and one write at the same time.
    [[nodiscard]] bool supports_concurrent_io() const noexcept;
    /// The transport's reactor; a moved-from stream still reports the reactor it belonged to.
    [[nodiscard]] io_context& context() const noexcept;
    /// The authenticated certificate chain in DER, leaf first, after a successful handshake.
    [[nodiscard]] const crypto::certificate_chain& peer_certificates() const noexcept;
    /// Whether the completed handshake authenticated a peer certificate under the configured policy.
    [[nodiscard]] bool peer_verified() const noexcept;
    [[nodiscard]] bool resumed() const noexcept;
    /// Empty until the handshake completes and on a moved-from stream.
    [[nodiscard]] std::optional<negotiated_parameters> negotiated() const noexcept;
    [[nodiscard]] bool ech_accepted() const noexcept;
    [[nodiscard]] bool early_data_accepted() const noexcept;

    /// Server only: whether request_client_certificate() can be called now. Requires a completed TLS 1.3 handshake
    /// with config::post_handshake_auth, a client that offered post-handshake authentication, a protocol other than
    /// h2 (RFC 8740), no pending request and no close_notify in either direction.
    [[nodiscard]] bool post_handshake_auth_available() const noexcept;
    /// Server only: asks the client for a certificate after the handshake (RFC 8446 section 4.6.2), for example
    /// after reading a request that needs one, and waits for the answer. Returns true when the client sent a
    /// certificate that the configured verification policy accepted (under insecure_skip_verify any certificate,
    /// while peer_verified() stays false), false when it declined; peer_certificates() and peer_verified() then
    /// describe that answer. Application records that arrive before the answer, up to 1 MiB, stay readable
    /// afterwards, record by record for read_record(); detach() refuses until they are read, as it does any
    /// decrypted plaintext. Requires no other read; a write may overlap. A certificate
    /// that fails verification, or no certificate under client_authentication::require, sends an alert and throws
    /// std::system_error(protocol_error), as does more application data before the answer. Failure and
    /// cancellation close the stream.
    /// Throws std::invalid_argument for client_authentication::none and std::logic_error unless
    /// post_handshake_auth_available().
    task<bool> request_client_certificate(client_authentication policy = client_authentication::request);

    /// The negotiated ALPN protocol, or an empty string.
    [[nodiscard]] std::string selected_protocol() const;

    /// The TLS Server Name Indication, or an empty string when the client sent none.
    [[nodiscard]] std::string server_name() const;

    /// Endpoints and trusted PROXY metadata of the TCP transport. remote_endpoint() throws std::logic_error while
    /// the transport's PROXY header is pending, as tcp::stream::remote_endpoint() does.
    [[nodiscard]] tcp::endpoint remote_endpoint() const;
    [[nodiscard]] tcp::endpoint local_endpoint() const;
    [[nodiscard]] std::shared_ptr<const proxy_protocol::header> proxy_header() const noexcept;

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
    // Kept outside impl_ so that a moved-from stream still answers context() (noexcept, as byte streams require).
    io_context* context_;
    stream(
        std::unique_ptr<detail::transport> transport,
        config configuration,
        std::span<const std::byte> pre_read,
        role mode
    );
    friend struct pace::relay_access;

    class relay_view
    {
    public:
        explicit relay_view(stream& owner);
        ~relay_view();
        relay_view(const relay_view&) = delete;
        relay_view& operator=(const relay_view&) = delete;
        task<std::size_t> read_some(std::span<std::byte> bytes);
        task<std::span<const std::byte>> read_view(std::size_t limit);
        task<void> write_all(std::span<const std::byte> bytes);
        // write_parts seals up to this many bytes before its first suspension.
        [[nodiscard]] std::size_t inline_write_limit() const;
        task<void> write_parts(std::span<const std::string_view> parts);
        task<void> shutdown_write();
        void close() noexcept;
        [[nodiscard]] io_context& context() const noexcept;

    private:
        stream& owner_;
    };

    friend task<stream> connect(tcp::endpoint, std::string, client_options);
    friend class detail::driver;
    task<void> connect_impl(
        tcp::endpoint endpoint,
        std::string peer_name,
        std::optional<std::string> server_name,
        tcp::connect_options transport = {}
    );
    task<void> handshake_impl(std::string peer_name, std::optional<std::string> server_name, bool allow_handoff);
    task<bool> perform_handshake(
        std::string peer_name,
        std::optional<std::string> sni,
        bool allow_handoff,
        std::span<const std::byte> early_data
    );
    task<std::size_t> read_impl(std::span<std::byte> buffer, bool relayed);
    task<std::span<const std::byte>> read_view(std::size_t limit, bool relayed);
    task<void> write_impl(std::span<const std::byte> data, bool relayed, std::span<const std::string_view> parts = {});
    task<void> shutdown_write_impl(bool relayed);
    [[nodiscard]] implementation& state() const;
    [[nodiscard]] bool handoff_requested() const noexcept;
    void require_tcp_handoff() const;
    [[nodiscard]] detail::transport* generic_transport() const noexcept;
    client_hello_handoff<std::unique_ptr<detail::transport>> release_generic();
    // Release the original TCP socket and prefix before a handshake or after a ClientHello handoff.
    client_hello_handoff<tcp::stream> release_tcp();
    void require_transport(bool tcp) const;
    task<std::vector<std::byte>> detach_records();
    tcp::stream release_detached_tcp();
};

/// The first ClientHello read from a transport. Owns the original record prefix for replay and the reassembled
/// handshake message for routing. Keep this object alive and unmoved while using the views returned by hello().
struct inspected_hello
{
    /// Every byte read from the transport, in wire order: the ClientHello records and anything after them.
    std::vector<std::byte> records{};
    /// The ClientHello handshake message with its four-byte header.
    std::vector<std::byte> message{};

    /// Parses `message`; throws std::system_error(protocol_error) if it is not a valid ClientHello.
    [[nodiscard]] client_hello hello() const
    {
        return parse_client_hello(message);
    }
};

namespace detail
{
template <class Transport>
task<void> inspect_client_hello(Transport& transport, inspected_hello& result)
{
    auto invalid = [](const char* reason)
    { throw std::system_error(std::make_error_code(std::errc::protocol_error), reason); };
    std::size_t pos = 0;
    auto fill = [&](std::size_t end) -> task<void>
    {
        if (result.records.size() < end)
        {
            auto offset = result.records.size();
            result.records.resize(end);
            auto remaining = std::as_writable_bytes(std::span(result.records).subspan(offset));
            while (!remaining.empty())
            {
                const auto count = co_await transport.read_some(remaining);
                if (!count || count > remaining.size())
                {
                    invalid("TLS EOF before ClientHello completed");
                }
                remaining = remaining.subspan(count);
            }
        }
    };
    for (;;)
    {
        co_await fill(pos + 5);
        auto& raw = result.records;
        auto n = (std::to_integer<std::size_t>(raw[pos + 3]) << 8) | std::to_integer<std::size_t>(raw[pos + 4]);
        if (raw[pos] != std::byte{22} || raw[pos + 1] != std::byte{3} || raw[pos + 2] > std::byte{3} || !n || n > 16384)
        {
            invalid("invalid ClientHello record");
        }
        pos += 5;
        co_await fill(pos + n);
        result.message.insert(
            result.message.end(),
            raw.begin() + static_cast<std::ptrdiff_t>(pos),
            raw.begin() + static_cast<std::ptrdiff_t>(pos + n)
        );
        pos += n;
        if (result.message.size() < 4)
        {
            continue;
        }
        const auto& h = result.message;
        const auto length = 4 + (std::to_integer<std::size_t>(h[1]) << 16) + (std::to_integer<std::size_t>(h[2]) << 8)
                            + std::to_integer<std::size_t>(h[3]);
        if (h[0] != std::byte{1} || length > 131072 || result.message.size() > length)
        {
            invalid("invalid ClientHello frame");
        }
        if (result.message.size() == length)
        {
            (void)result.hello();
            co_return;
        }
    }
}

template <class Transport>
task<inspected_hello> inspect_client_hello_owned(Transport& transport, std::vector<std::byte> pre_read)
{
    inspected_hello result{std::move(pre_read), {}};
    co_await inspect_client_hello(transport, result);
    co_return result;
}
} // namespace detail

/// Reads the first ClientHello from a borrowed transport and stops before writing any TLS bytes. Hand off the
/// transport and `records` to the selected backend, or replay `records` through a TLS stream on this endpoint.
/// `pre_read` holds bytes already read from the transport; it is copied before the task is returned. A malformed
/// record or ClientHello, or end of stream before it completes, throws std::system_error(protocol_error).
template <class Transport>
requires requires(Transport& stream, std::span<std::byte> bytes) {
    { stream.read_some(bytes) } -> std::same_as<task<std::size_t>>;
}
task<inspected_hello> inspect_client_hello(Transport& transport, std::span<const std::byte> pre_read = {})
{
    return detail::inspect_client_hello_owned(transport, std::vector<std::byte>(pre_read.begin(), pre_read.end()));
}

/// Connects with an owned configuration. When the server rejects ECH and authenticates retry configurations
/// (ech_retry_error), retries once with them, without resumption or early data.
task<stream> connect(io_context& io, config configuration, tcp::endpoint endpoint, std::string peer_name);

/// Opens a verified TLS connection on the current context. options.tls selects a borrowed configuration, which must
/// outlive the task; null uses system trust. Retries ECH once, as the overload above does.
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
/// One request and an exactly framed reply over TLS, including the handshake and shutdown. Copies `request` before
/// returning, so the task does not borrow it.
task<std::vector<std::byte>> async_exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::span<const std::byte> request,
    std::size_t reply_size,
    client_options options = {}
);
/// The blocking form, on a fresh context within the `wait` budget (30 seconds by default).
[[nodiscard]] std::vector<std::byte> exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::span<const std::byte> request,
    std::size_t reply_size,
    blocking_options wait = {},
    client_options options = {}
);

/// Server handshake over an accepted TCP stream. The task owns its configuration.
inline task<stream> accept(tcp::stream transport, config configuration)
{
    stream result(std::move(transport), std::move(configuration));
    co_await result.handshake();
    co_return result;
}
} // namespace pace::tls
#endif // PACE_HAS_TLS
