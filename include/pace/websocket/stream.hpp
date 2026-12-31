#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/proxy/chain.hpp>
#endif

#include <pace/net/buffer.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/result.hpp>
#include <pace/runtime/this_context.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <variant>
#include <vector>

namespace pace::websocket
{
/// Which side of the HTTP/1.1 Upgrade handshake a stream performs.
enum class role
{
    client,
    server
};
/// Data frame opcode of a whole message. Text must be valid UTF-8.
enum class message_type
{
    text,
    binary
};

/// One complete application message, reassembled from its fragments: text (valid UTF-8) or binary bytes.
struct message
{
    /// The payload: a std::string for a text message, bytes for a binary one.
    std::variant<std::string, std::vector<std::byte>> payload{};

    /// Text or binary, from the payload.
    [[nodiscard]] message_type type() const noexcept
    {
        return payload.index() == 0 ? message_type::text : message_type::binary;
    }
};

/// Per-stream bounds, checked by the constructor: max_header_bytes must be 64 bytes to 1 MiB, the others nonzero,
/// and max_frame_bytes at most max_message_bytes; otherwise it throws std::invalid_argument.
struct limits
{
    /// HTTP Upgrade request or response head.
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    /// Payload of one data frame, sent or received.
    std::size_t max_frame_bytes = std::size_t{64} * 1024;
    /// Payload of one reassembled message.
    std::size_t max_message_bytes = std::size_t{1024} * 1024;
    /// Data frames in one message.
    std::size_t max_fragments = 1024;
    /// Ping, pong and close frames handled by one receive() call; bounds control-frame floods.
    std::size_t max_control_frames = 1024;
};

/// What a client asked for in its Upgrade request, as seen by a server's accept().
struct upgrade_request
{
    /// Request target: origin-form path and query.
    std::string target{};
    /// Host field.
    std::string host{};
    /// Origin field, or empty.
    std::string origin{};
    /// Offered subprotocols, in the client's order.
    std::vector<std::string> protocols{};
};

/// A WebSocket protocol violation, by the peer or in the upgrade exchange. After the upgrade the stream sends the
/// matching close frame (best effort); in every case it closes its transport. Its code compares equal to
/// std::errc::message_size for close code 1009 (a message or frame over the limits) and to std::errc::protocol_error
/// otherwise.
class protocol_error : public std::system_error
{
public:
    /// Creates an error carrying close status `code`.
    protocol_error(std::uint16_t code, const std::string& message)
        : std::system_error(
              std::make_error_code(code == 1009 ? std::errc::message_size : std::errc::protocol_error),
              message
          )
        , code_(code)
    {
    }

    /// The RFC 6455 close status: 1002 protocol, 1007 invalid UTF-8, 1008 policy (control flood or a rejected
    /// upgrade), 1009 too big.
    [[nodiscard]] std::uint16_t close_code() const noexcept
    {
        return code_;
    }

private:
    std::uint16_t code_;
};

template <class Transport>
class message_stream;

class tunnel_transport;

namespace detail
{
struct buffer_access;

// The transports of basic_stream's explicit instantiations.
template <class Transport>
inline constexpr bool stream_transport =
    std::is_same_v<Transport, tcp::stream> || std::is_same_v<Transport, tunnel_transport>
#ifdef PACE_HAS_TLS
    || std::is_same_v<Transport, tls::stream>
#endif
#ifdef PACE_HAS_PROXY
    || std::is_same_v<Transport, proxy::stream>
#endif
    ;
} // namespace detail

/// An RFC 6455 WebSocket over an owned, connected `tcp::stream`, handshaken `tls::stream` or proxy stream, or over an
/// HTTP/2 or HTTP/3 extended CONNECT stream or an HTTP/1.1 connection an HTTP server upgraded (`tunneled_stream`,
/// which relies on the HTTP layer for the opening handshake). One receive and one send may overlap on a duplex
/// transport. The opening handshake and close_gracefully() require an idle stream. A conflicting operation throws
/// std::logic_error and leaves the active one running. Use the transport's io_context and move only while idle.
/// A moved-from stream may be destroyed, assigned to, or asked is_open() and close().
template <class Transport>
class basic_stream
{
    static_assert(
        detail::stream_transport<Transport>,
        "websocket::basic_stream: the transport must be tcp::stream, tls::stream, proxy::stream or the tunnel of "
        "tunneled_stream (the instantiations PACE builds); it is not a customization point"
    );

public:
    /// Takes ownership of `transport` before any HTTP bytes have been read from it.
    /// Throws std::invalid_argument for an invalid role or limits.
    explicit basic_stream(Transport transport, role mode, limits bounds = {});
    /// Closes the transport without a closing handshake.
    ~basic_stream();
    basic_stream(basic_stream&&) noexcept;
    basic_stream& operator=(basic_stream&&) noexcept;
    basic_stream(const basic_stream&) = delete;
    basic_stream& operator=(const basic_stream&) = delete;

    /// Client: sends the Upgrade request with Host `host` and origin-form `target`, offering `protocols`, and
    /// validates the server's answer. Throws std::invalid_argument for an invalid host, target or protocol list,
    /// websocket::protocol_error for a rejected or invalid answer.
    task<void> handshake(std::string host, std::string target = "/", std::vector<std::string> protocols = {})
    requires(!std::is_same_v<Transport, tunnel_transport>);
    /// Server: reads the Upgrade request, selects the first of `supported_protocols` the client offered, asks
    /// `authorize` (if set; it runs synchronously and must not block) and answers 101, or 400, 403 or 426 and
    /// throws websocket::protocol_error. Returns the request's target, Host, Origin and offered protocols.
    task<upgrade_request> accept(
        std::vector<std::string> supported_protocols = {},
        std::function<bool(const upgrade_request&)> authorize = {}
    )
    requires(!std::is_same_v<Transport, tunnel_transport>);

    /// Returns the next complete message. Reassembles fragments, answers ping, consumes pong, and returns nullopt
    /// after a peer close (having sent the close reply and closed the transport). EOF without a close frame and any
    /// protocol violation throw websocket::protocol_error.
    task<std::optional<message>> receive();
    /// Waits for one message as receive() does, then takes only complete, unfragmented data frames already
    /// buffered. Stops before the next control frame. Returns the number of filled slots, or zero on peer close.
    /// Only the returned prefix is replaced on success. Keep the nonempty destination alive and exclusively
    /// available until completion. On failure discard its contents. An empty destination throws std::invalid_argument.
    task<std::size_t> receive_batch(std::span<message> destination);
    /// Same batch and ownership rules. Returns zero only for a clean peer close.
    /// Transport and protocol failures return their error code, as with pace::as_result.
    task<result<std::size_t>> receive_batch(as_result_t, std::span<message> destination);
    /// Sends `value` in frames of `fragment_bytes` (0, or a value above max_frame_bytes, means max_frame_bytes).
    /// The data is owned across suspension. Throws std::invalid_argument for invalid UTF-8 text or a message over
    /// the limits, std::logic_error after close.
    task<void> send(message value, std::size_t fragment_bytes = 0);
    /// Sends every message in order, keeping its frame boundaries. Adjacent small messages may share a write.
    /// The limits and fragmentation rules of send() apply to each message. Keep the messages alive and unchanged
    /// until completion. Validates the entire batch before writing. A transport failure can leave a prefix sent.
    task<void> send_batch(std::span<const message> messages, std::size_t fragment_bytes = 0);

    /// Sends a text message; see send().
    task<void> send_text(std::string text, std::size_t fragment_bytes = 0)
    {
        return send({std::move(text)}, fragment_bytes);
    }

    /// Sends a binary message, copying `bytes` before returning; see send().
    task<void> send_binary(std::span<const std::byte> bytes, std::size_t fragment_bytes = 0)
    {
        return send({std::vector<std::byte>(bytes.begin(), bytes.end())}, fragment_bytes);
    }

    /// Sends a ping with `payload` (copied before returning), at most 125 bytes; throws std::invalid_argument
    /// otherwise.
    task<void> ping(std::span<const std::byte> payload = {})
    {
        return send_control(9, std::string(as_string_view(payload)));
    }

    /// Sends an unsolicited pong with `payload` (copied before returning), at most 125 bytes; throws
    /// std::invalid_argument otherwise.
    task<void> pong(std::span<const std::byte> payload = {})
    {
        return send_control(10, std::string(as_string_view(payload)));
    }

    /// Starts the closing handshake. A pending or subsequent receive processes the reply. Use valid UTF-8 of
    /// at most 123 bytes. No data may be sent afterwards.
    task<void> send_close(std::uint16_t code = 1000, std::string reason = {});
    /// Sends close (unless already sent), discards incoming messages until the peer's close frame, then closes the
    /// transport in every case. Returns true if the peer's close frame arrived, false if `linger` expired first (a
    /// zero linger does not wait); other errors propagate. A negative linger throws std::invalid_argument before
    /// anything is sent.
    task<bool> close_gracefully(
        std::uint16_t code = 1000,
        std::string reason = {},
        std::chrono::milliseconds linger = std::chrono::milliseconds(100)
    );
    /// Closes the transport immediately, without a closing handshake. Pending operations fail.
    void close() noexcept;
    /// True until the transport is closed.
    [[nodiscard]] bool is_open() const noexcept;
    /// The io_context that owns the transport.
    [[nodiscard]] io_context& context() const noexcept;
    /// The negotiated subprotocol, or an empty string.
    [[nodiscard]] std::string selected_protocol() const;
    /// The status code of the peer's close frame; empty if none arrived or it carried no status.
    [[nodiscard]] std::optional<std::uint16_t> peer_close_code() const;
    /// The reason text of the peer's close frame, or an empty string.
    [[nodiscard]] std::string peer_close_reason() const;

private:
    friend class message_stream<Transport>;
    friend struct detail::buffer_access;
    task<void> send_control(unsigned opcode, std::string payload);
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

/// Adapts an idle, upgraded WebSocket on its owning context. Both peers must agree that an empty
/// text message marks directional EOF. All other message payloads are concatenated; writes use binary
/// messages. One read and one write may overlap. Move or destroy only after pending operations finish.
template <class Transport>
class message_stream
{
public:
    explicit message_stream(basic_stream<Transport>&& socket);
    ~message_stream();
    message_stream(const message_stream&) = delete;
    message_stream& operator=(const message_stream&) = delete;
    message_stream(message_stream&&) noexcept;
    message_stream& operator=(message_stream&&) noexcept;

    /// Reads into a nonempty buffer, returning zero at peer EOF.
    task<std::size_t> read_some(std::span<std::byte> bytes);
    /// Writes all bytes in bounded binary messages. Empty writes send nothing.
    task<void> write_all(std::span<const std::byte> bytes);
    /// Signals EOF to the peer while leaving the reverse direction readable.
    task<void> shutdown_write();
    /// Aborts the transport and wakes pending operations.
    void close() noexcept;
    [[nodiscard]] io_context& context() const noexcept;

private:
    struct state;
    std::unique_ptr<state> state_;
    io_context* context_;
    state& checked_state() const;
};

/// WebSocket over plain TCP (`ws`).
using stream = basic_stream<tcp::stream>;
extern template class basic_stream<tcp::stream>;
#ifdef PACE_HAS_TLS
/// WebSocket over TLS (`wss`); the TLS handshake must be complete, with ALPN empty or "http/1.1".
using secure_stream = basic_stream<tls::stream>;
extern template class basic_stream<tls::stream>;
#endif
/// Client: wraps a connected TCP or handshaken TLS `transport` and performs handshake(). `authority` is the Host
/// value (with the port when needed), not a URL. The task owns all arguments.
template <class Transport>
task<basic_stream<Transport>> upgrade(
    Transport transport,
    std::string authority,
    std::string target = "/",
    std::vector<std::string> protocols = {},
    limits bounds = {}
)
{
    basic_stream<Transport> result(std::move(transport), role::client, bounds);
    co_await result.handshake(std::move(authority), std::move(target), std::move(protocols));
    co_return result;
}

/// Server: wraps an accepted TCP or handshaken TLS `transport` and performs basic_stream::accept(). Returns only
/// the stream; call the member accept() to also get the upgrade_request. An empty `authorize` accepts every request.
template <class Transport>
task<basic_stream<Transport>> accept(
    Transport transport,
    std::vector<std::string> protocols = {},
    std::function<bool(const upgrade_request&)> authorize = {},
    limits bounds = {}
)
{
    basic_stream<Transport> result(std::move(transport), role::server, bounds);
    co_await result.accept(std::move(protocols), std::move(authorize));
    co_return result;
}

/// Client: connects TCP to `peer` (a numeric address) on `io`, then performs upgrade().
inline task<stream> connect(
    io_context& io,
    tcp::endpoint peer,
    std::string authority,
    std::string target = "/",
    std::vector<std::string> protocols = {},
    limits bounds = {}
)
{
    auto transport = co_await tcp::connect(std::move(peer), {.context = &io});
    co_return co_await upgrade(
        std::move(transport),
        std::move(authority),
        std::move(target),
        std::move(protocols),
        bounds
    );
}

#ifdef PACE_HAS_PROXY
task<basic_stream<proxy::stream>> connect(
    tcp::endpoint peer,
    std::string authority,
    proxy::connect_options options,
    std::string target = "/",
    std::vector<std::string> protocols = {},
    limits bounds = {}
);
#endif

/// connect() on the current context.
inline task<stream> connect(
    tcp::endpoint peer,
    std::string authority,
    std::string target = "/",
    std::vector<std::string> protocols = {},
    limits bounds = {}
)
{
    co_return co_await connect(
        this_context(),
        std::move(peer),
        std::move(authority),
        std::move(target),
        std::move(protocols),
        bounds
    );
}
} // namespace pace::websocket
