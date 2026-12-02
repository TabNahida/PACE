#pragma once

#include <pace/net/tcp.hpp>
#include <pace/tls/client_hello.hpp>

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

namespace pace::tls
{
class tls_driver;

/// Type erasure behind the generic tls::stream constructor; not part of the public API.
class tls_transport
{
public:
    virtual ~tls_transport() = default;
    virtual io_context& context() const noexcept = 0;
    virtual bool is_open() const noexcept = 0;
    virtual tls::stream* nested_stream() noexcept = 0;
    virtual bool supports_concurrent_io() const noexcept = 0;
    virtual task<std::size_t> read_some(std::span<std::byte>) = 0;
    virtual task<void> write_all(std::span<const std::byte>) = 0;
    virtual task<void> shutdown(std::chrono::milliseconds) = 0;
    virtual void close() noexcept = 0;
};

/// Adapts a byte_stream to tls_transport; not part of the public API.
template <byte_stream Transport>
class tls_transport_model final : public tls_transport
{
public:
    explicit tls_transport_model(Transport transport)
        : transport_(std::move(transport))
    {
    }

    tls_transport_model(const tls_transport_model&) = delete;
    tls_transport_model& operator=(const tls_transport_model&) = delete;

    ~tls_transport_model() override
    {
        close();
    }

    io_context& context() const noexcept override
    {
        return transport_.context();
    }

    bool is_open() const noexcept override
    {
        if constexpr (requires {
                          { transport_.is_open() } noexcept -> std::same_as<bool>;
                      })
        {
            return open_ && transport_.is_open();
        }
        return open_;
    }

    tls::stream* nested_stream() noexcept override
    {
        if constexpr (std::same_as<Transport, tls::stream>)
        {
            return &transport_;
        }
        else
        {
            return nullptr;
        }
    }

    bool supports_concurrent_io() const noexcept override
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

    task<std::size_t> read_some(std::span<std::byte> buffer) override
    {
        return transport_.read_some(buffer);
    }

    task<void> write_all(std::span<const std::byte> bytes) override
    {
        return transport_.write_all(bytes);
    }

    task<void> shutdown(std::chrono::milliseconds timeout) override
    {
        if constexpr (requires {
                          { transport_.shutdown(timeout) } -> std::same_as<task<void>>;
                      })
        {
            co_await transport_.shutdown(timeout);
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
} // namespace pace::tls

namespace pace::tls
{
/// Whether a context configures clients or servers.
enum class role
{
    client,
    server
};
/// Where a client context's initial trust roots come from.
enum class trust_source
{
    system,     ///< OpenSSL's default trust paths, loaded by the constructor.
    application ///< No roots and no default-path loading; add roots with load_verify_*.
};
/// What a server with SNI routing does for a missing or unrecognized name.
enum class sni_policy
{
    use_default, ///< Serve the default certificate.
    reject       ///< Fail the handshake.
};
/// What a verification pin hashes.
enum class pin_type
{
    leaf_certificate,       ///< DER encoding of the leaf certificate.
    subject_public_key_info ///< DER SubjectPublicKeyInfo of the leaf certificate.
};
/// 32 raw SHA-256 bytes.
using sha256_digest = std::array<std::byte, 32>;
/// Peer-supplied DER certificates in wire order, leaf first. The view and its
/// contents are borrowed for the call. Return true to accept the chain.
using verification_callback = std::function<bool(std::span<const std::string>)>;

class client_hello_action;
/// Server-side ClientHello inspection; the result decides how the handshake continues.
using client_hello_callback = std::function<client_hello_action(const client_hello&)>;

/// Configuration freezes on first stream construction, registration as an SNI
/// target or selection by a ClientHello callback. Subsequent setters throw
/// logic_error. Streams retain shared ownership of their configuration and
/// routing targets. Clients default to CA and name verification.
class context
{
public:
    /// application starts with no trusted roots and never loads default paths. A system client loads OpenSSL's
    /// default trust paths and throws std::system_error if that fails.
    explicit context(role mode = role::client, trust_source trust = trust_source::system);
    ~context();
    /// A moved-from context throws std::logic_error from its setters and cannot create streams.
    context(context&&) noexcept;
    context& operator=(context&&) noexcept;
    context(const context&) = delete;
    context& operator=(const context&) = delete;

    /// Adds the trust roots of a PEM file. Throws std::system_error(protocol_error) if OpenSSL cannot load it.
    void load_verify_file(const std::string& pem_file);
    /// Copies one or more PEM CERTIFICATE blocks into the owned trust store.
    /// No filesystem access; the input may be released immediately after return.
    /// Empty or mixed-content input throws std::invalid_argument; nothing is added on failure.
    void load_verify_pem(std::string_view certificates);
    /// Client-only alternatives to CA verification. The pin hashes the DER
    /// encoding of the selected leaf object. Both modes check any supplied peer name.
    void set_verify_pin(pin_type type, sha256_digest digest);
    /// Runs synchronously on the owning reactor. May run concurrently across
    /// reactors sharing this context. Returning false or throwing rejects the peer.
    void set_verify_callback(verification_callback verifier);
    /// Disables certificate and name verification for testing and interoperability.
    void insecure_skip_verify();
    /// Whether the TLS configuration checks the peer identity.
    bool verifies_peer() const noexcept;
    /// Loads a PEM chain (leaf first) and its unencrypted PEM key, checking that they match before installing
    /// them. Throws std::system_error(protocol_error) on failure, keeping any earlier pair.
    void use_certificate_chain(const std::string& certificate_chain_file, const std::string& private_key_file);
    /// Server preference order; an offered list without overlap fails negotiation.
    /// An empty list disables ALPN. Clients must check the negotiated protocol.
    /// Each identifier is 1..255 bytes and the list at most 65535 encoded bytes (std::invalid_argument).
    void set_alpn_protocols(const std::vector<std::string>& protocols);
    /// Offer X25519MLKEM768 and X25519 initially. Disable to send only a classical key share.
    void set_hybrid_key_exchange(bool enabled);
    /// Receives NSS key log lines without a newline. Invocations may be concurrent.
    /// An empty callback disables logging. Exceptions from the diagnostic sink are ignored.
    void set_key_log_callback(std::function<void(std::string_view)> callback);
    /// Exact ASCII DNS names and wildcard suffixes such as "*.example.com".
    /// Exact names win, then the longest suffix. Wildcards require at least one more label.
    /// Registration freezes and retains the server target. Targets cannot contain
    /// their own SNI mappings. A selected target's failure never uses the default.
    void add_server_name(std::string name, const context& configuration);
    /// Missing and unrecognized SNI independently use the default certificate or
    /// fail this handshake. Both default to use_default. Server contexts only.
    void set_server_name_policy(sni_policy missing, sni_policy unrecognized);
    /// Server only. Invoked once for the first ClientHello, before certificate
    /// selection. The callback runs on the reactor and may run concurrently
    /// across reactors sharing the context. Throwing aborts the handshake.
    void set_client_hello_callback(client_hello_callback callback);

private:
    struct implementation;
    std::shared_ptr<implementation> impl_;
    friend class stream;
    friend class client_hello_action;
    friend class tls_driver;
};

/// The decision returned by a client_hello_callback.
class client_hello_action
{
public:
    /// Continue with this context's ordinary SNI and certificate selection.
    static client_hello_action proceed() noexcept
    {
        return {};
    }

    /// Select and retain a server context immediately. Its configuration freezes.
    /// Throws std::invalid_argument for a client context.
    static client_hello_action select(const context& configuration);

    /// Send a fatal handshake alert.
    static client_hello_action reject() noexcept
    {
        return client_hello_action(kind::reject);
    }

    /// Pause before writing anything, for handshake_with_handoff().
    static client_hello_action handoff() noexcept
    {
        return client_hello_action(kind::handoff);
    }

private:
    enum class kind
    {
        proceed,
        select,
        reject,
        handoff
    };

    explicit client_hello_action(kind value) noexcept
        : kind_(value)
    {
    }

    client_hello_action() = default;
    kind kind_ = kind::proceed;
    std::shared_ptr<context::implementation> configuration_;
    friend class stream;
};

/// The result of a ClientHello handoff.
template <class Transport>
struct client_hello_handoff
{
    /// The original, still-open transport.
    Transport transport;
    /// Every byte already read in wire order, including the constructor prefix
    /// and any bytes read ahead after the ClientHello.
    std::string pre_read;
};

/// Move-only TLS over an owned byte stream. After the handshake, a full-duplex transport supports
/// one active read and one active write. Move only while idle and keep the borrowed buffers alive during I/O.
class stream
{
public:
    /// TLS over a new, unconnected TCP socket on `io`; call connect(). Freezes `configuration`.
    stream(io_context& io, const tls::context& configuration);
    /// TLS over an accepted or connected TCP stream; call handshake(). Freezes `configuration`.
    stream(tcp::stream transport, const tls::context& configuration);
    /// Copies TLS bytes already consumed from this TCP stream and replays them
    /// before reading from the socket. The prefix may end anywhere in a record.
    stream(tcp::stream transport, const tls::context& configuration, std::string_view pre_read);

    /// The transport must already be connected and ready for bidirectional I/O.
    /// Its close/reset must cancel pending operations on its owning reactor.
    /// Shutdown may overlap a transport read and write. Adapters with serialized
    /// I/O can declare supports_concurrent_io() const noexcept returning false.
    template <byte_stream Transport>
    requires(!std::same_as<Transport, tcp::stream>)
    stream(Transport transport, const tls::context& configuration, std::string_view pre_read = {})
        : stream(std::make_unique<tls_transport_model<Transport>>(std::move(transport)), configuration, pre_read)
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
    /// name or IP address. The default SNI is
    /// derived from a DNS peer name. An explicit empty server_name suppresses SNI.
    /// Failure or cancellation closes the transport; TLS errors throw std::system_error(protocol_error).
    task<void> connect(tcp::endpoint endpoint, std::string peer_name);
    /// As above, sending `server_name` as SNI (none when empty).
    task<void> connect(tcp::endpoint endpoint, std::string peer_name, std::string server_name);
    /// Handshake on a connected transport: clients pass the expected peer name, servers pass nothing.
    task<void> handshake(std::string peer_name = {});
    /// Client handshake sending `server_name` as SNI (none when empty).
    task<void> handshake(std::string peer_name, std::string server_name);

    /// Server only. Empty on a completed TLS handshake. On handoff this stream
    /// becomes moved-from and the caller owns the original, still-open transport
    /// and its pre-read bytes. Transport must match the type passed at construction.
    template <byte_stream Transport = tcp::stream>
    task<std::optional<client_hello_handoff<Transport>>> handshake_with_handoff()
    {
        using model_type = tls_transport_model<Transport>;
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
    task<std::size_t> read_some(std::span<std::byte> buffer);
    /// Encrypts and sends every byte; completes once the ciphertext was handed to the transport.
    task<void> write_all(std::span<const std::byte> bytes);
    /// Sends close_notify and leaves the connection open for reading: the peer reads end of stream, and read_some
    /// keeps returning its data until its own close_notify. Writing afterwards fails. Requires a completed
    /// handshake and an idle write direction; throws std::system_error(protocol_error) on a TLS failure.
    task<void> shutdown_write();

    /// Exchange close_notify cooperatively, closing even on cancellation/error or
    /// timeout. Expiring this bound closes normally, without promising peer receipt.
    /// Requires a completed handshake and no other active operation.
    task<void> shutdown(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));

    /// The same as shutdown(), under the tcp::stream name.
    task<void> close_gracefully(std::chrono::milliseconds timeout = std::chrono::milliseconds(100))
    {
        return shutdown(timeout);
    }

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
    /// The negotiated ALPN protocol, or an empty string.
    [[nodiscard]] std::string selected_protocol() const;

    /// The TLS Server Name Indication, or an empty string when the client sent none.
    [[nodiscard]] std::string server_name() const;
    /// Endpoints and trusted PROXY metadata of the TCP transport.
    [[nodiscard]] tcp::endpoint remote_endpoint() const;
    [[nodiscard]] tcp::endpoint local_endpoint() const;
    [[nodiscard]] std::shared_ptr<const proxy_protocol::header> proxy_header() const noexcept;

private:
    struct implementation;
    struct record_io;
    std::unique_ptr<implementation> impl_;
    // Kept outside impl_ so that a moved-from stream still answers context() (noexcept, as byte streams require).
    io_context* context_;
    stream(std::unique_ptr<tls_transport> transport, const tls::context& configuration, std::string_view pre_read);
    friend struct pace::relay_access;

    class relay_view
    {
    public:
        explicit relay_view(stream& owner);
        ~relay_view();
        relay_view(const relay_view&) = delete;
        relay_view& operator=(const relay_view&) = delete;
        task<std::size_t> read_some(std::span<std::byte> bytes);
        task<void> write_all(std::span<const std::byte> bytes);
        task<void> shutdown_write();
        void close() noexcept;
        io_context& context() const noexcept;

    private:
        std::unique_ptr<record_io> state_;
    };

    friend task<stream> connect(tcp::endpoint, std::string, client_options);
    friend class tls_driver;
    friend struct tls::context::implementation;
    task<void> connect_impl(
        tcp::endpoint endpoint,
        std::string peer_name,
        std::optional<std::string> server_name,
        tcp::connect_options transport = {}
    );
    task<void> handshake_impl(std::string peer_name, std::optional<std::string> server_name, bool allow_handoff);
    task<bool> perform_handshake();
    bool handoff_requested() const noexcept;
    void require_tcp_handoff() const;
    tls_transport* generic_transport() const noexcept;
    client_hello_handoff<tcp::stream> release_tcp();
    client_hello_handoff<std::unique_ptr<tls_transport>> release_generic();
};

/// Opens a verified TLS connection. options.tls selects a borrowed configuration; null uses system trust.
task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options = {});
/// One request and an exactly framed reply over TLS. The budget includes handshake and shutdown.
task<std::string> async_exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::string request,
    std::size_t reply_size,
    client_options options = {}
);
std::string exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::string request,
    std::size_t reply_size,
    client_options options = {}
);

/// Server handshake over an accepted TCP stream; `configuration` is borrowed through task completion.
inline task<stream> accept(tcp::stream transport, const context& configuration)
{
    stream result(std::move(transport), configuration);
    co_await result.handshake();
    co_return result;
}
} // namespace pace::tls
#endif // PACE_HAS_TLS
