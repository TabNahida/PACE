#pragma once

#ifdef PACE_HAS_WEBTRANSPORT
#include <pace/http/router.hpp>
#include <pace/http3/protocol.hpp>
#include <pace/quic/connection.hpp>
#include <pace/runtime/task.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pace::webtransport
{
/// How a session ended: the code and message of the WT_CLOSE_SESSION capsule that closed it, or code 0 and an empty
/// message for a CONNECT stream that ended without one. `clean` is false when the CONNECT stream or the connection
/// was reset or failed instead.
struct close_info
{
    /// The application's 32-bit error code.
    std::uint32_t code = 0;
    /// UTF-8, at most 1024 bytes.
    std::string message{};
    /// Whether the session was closed in order, by either side.
    bool clean = true;
};

/// One WebTransport stream of a session: bidirectional, or the one direction of a unidirectional stream that this
/// side may use. A QUIC stream underneath, without HTTP framing. At most one read and one write may be outstanding at
/// a time; all calls run on the session's context. Move-only; a moved-from stream may only be destroyed, assigned to,
/// or asked id() (0) or close(). Destroying an unfinished stream resets it with application error code 0, as close()
/// does. When its session ends, every stream of it is reset with WT_SESSION_GONE.
class stream
{
public:
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    ~stream();
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;

    /// The QUIC stream ID; 0 for a moved-from stream.
    [[nodiscard]] std::uint64_t id() const noexcept;
    /// True for a unidirectional stream.
    [[nodiscard]] bool is_unidirectional() const noexcept;
    /// True if this side opened the stream.
    [[nodiscard]] bool is_local() const noexcept;
    /// The context of the session's connection.
    [[nodiscard]] io_context& context() const noexcept;

    /// Reads at least one byte into `buffer`; returns 0 at the end of the peer's data (or for an empty buffer).
    /// Throws std::logic_error on the sending side of a unidirectional stream, std::system_error when the peer reset
    /// the stream (see peer_reset()), the session ended or the connection failed.
    task<std::size_t> read_some(std::span<std::byte> buffer);
    /// Completes when QUIC has accepted every byte. Throws std::logic_error after finish_write() or on a receive-only
    /// stream, std::system_error when the peer sent STOP_SENDING (see peer_stop()), the session ended or the
    /// connection failed.
    task<void> write_all(std::span<const std::byte> bytes);
    /// finish_write() as a byte_stream operation.
    task<void> shutdown_write();
    /// Ends the sending direction in order (QUIC FIN); the receiving direction stays usable.
    void finish_write();
    /// Abandons the stream with application error code `code`: RESET_STREAM_AT for the sending direction, which still
    /// delivers the stream header so that the peer knows the session, and STOP_SENDING for the receiving one, each with
    /// the code mapped into HTTP/3's WT_APPLICATION_ERROR range. Data after the header that the peer has not
    /// acknowledged is discarded. Does nothing on a moved-from or already reset stream.
    void reset(std::uint32_t code = 0) noexcept;
    /// Asks the peer to stop sending (STOP_SENDING with `code`); later reads fail.
    void stop_sending(std::uint32_t code = 0);
    /// reset(0) as a byte_stream operation.
    void close() noexcept;
    /// The application code of the peer's RESET_STREAM, or empty when it did not reset the stream or used a code
    /// outside the WebTransport range (WT_SESSION_GONE when its session ended, for example).
    [[nodiscard]] std::optional<std::uint32_t> peer_reset() const noexcept;
    /// The application code of the peer's STOP_SENDING, like peer_reset().
    [[nodiscard]] std::optional<std::uint32_t> peer_stop() const noexcept;

private:
    friend struct stream_access;
    struct state;
    explicit stream(std::shared_ptr<state> value) noexcept;
    std::shared_ptr<state> state_;
};

/// One WebTransport session (draft-ietf-webtrans-http3-17) over HTTP/3: streams the two sides open, and unreliable
/// datagrams. Created by connect() or, on a server, handed to the session_handler of accept_handler(). Without
/// WebTransport flow control each HTTP/3 connection carries one session. All calls run on the connection's context.
/// One accept_stream(), one receive_datagram() and one closed() may be pending at a time. Move-only; a moved-from
/// session may only be destroyed or assigned to. Destroying a client session that is still open resets its CONNECT
/// stream and closes its connection.
class session
{
public:
    session(session&&) noexcept;
    session& operator=(session&&) noexcept;
    ~session();
    session(const session&) = delete;
    session& operator=(const session&) = delete;

    /// The next stream the peer opened, bidirectional or unidirectional, in arrival order. Throws
    /// std::system_error(connection_aborted) once the session has ended. Up to 64 opened streams wait for this call;
    /// later ones are reset with WT_BUFFERED_STREAM_REJECTED.
    task<stream> accept_stream();
    /// Opens a stream for this session, waiting while the peer's QUIC stream limit is reached. Throws
    /// std::system_error(connection_aborted) once the session has ended.
    task<stream> open_stream(quic::stream_type type = quic::stream_type::bidirectional);

    /// Sends one datagram (HTTP Datagram in a QUIC DATAGRAM frame). Returns false when it was dropped locally because
    /// the send queue was full; true does not mean that the peer received it. Throws std::system_error with
    /// message_size above max_datagram_size(), and with connection_aborted once the session has ended.
    task<bool> send_datagram(std::span<const std::byte> bytes);
    /// The next datagram, or empty once the session has ended. Up to 16 received datagrams wait; later ones are
    /// dropped and counted by dropped_datagrams().
    task<std::optional<std::vector<std::byte>>> receive_datagram();
    /// The largest payload send_datagram() accepts now; 0 once the session has ended.
    [[nodiscard]] std::size_t max_datagram_size() const;
    /// Received datagrams dropped because 16 were already waiting.
    [[nodiscard]] std::uint64_t dropped_datagrams() const noexcept;

    /// Closes the session in order: sends WT_CLOSE_SESSION with `code` and `message` (cut to 1024 bytes at a UTF-8
    /// character boundary), ends the CONNECT stream and resets the session's streams. Does nothing once the session
    /// has ended. The peer then ends its side; closed() reports when it has.
    task<void> close(std::uint32_t code = 0, std::string_view message = {});
    /// Asks the peer to wind the session down (WT_DRAIN_SESSION). The session stays usable.
    task<void> drain();
    /// Whether the peer asked to wind down: it sent WT_DRAIN_SESSION, or its HTTP/3 connection is going away (GOAWAY).
    [[nodiscard]] bool draining() const noexcept;
    /// Waits until the session has ended and returns how; on a client, also until its connection has closed. Throws
    /// std::system_error(operation_canceled) when the call is cancelled first.
    task<close_info> closed();
    /// False once the session has ended (closed by either side, or its stream or connection failed).
    [[nodiscard]] bool is_open() const noexcept;

    /// The application protocol the server selected from the client's list (WT-Protocol), or empty.
    [[nodiscard]] const std::string& protocol() const noexcept;
    /// The extended CONNECT request that opened the session: as received on a server (with its connection
    /// information), as sent on a client.
    [[nodiscard]] const http::request& request() const noexcept;
    /// The QUIC stream ID of the CONNECT stream, which is also the session ID.
    [[nodiscard]] std::uint64_t id() const noexcept;
    /// The context of the session's connection.
    [[nodiscard]] io_context& context() const noexcept;

private:
    friend struct session_access;
    struct state;
    explicit session(std::shared_ptr<state> value) noexcept;
    std::shared_ptr<state> state_;
};

/// Runs one accepted session. The session is valid until the returned task completes; when it completes without
/// closing the session, the server closes it with code 0.
using session_handler = std::function<task<void>(session&)>;

/// What accept_handler() accepts. Invalid values throw std::invalid_argument from accept_handler().
struct server_options
{
    /// Application protocols this server speaks, in preference order. When the client offers a list
    /// (WT-Available-Protocols), the first protocol here that the client offers is selected and sent back
    /// (WT-Protocol); with no match, no protocol is selected. Each must be a nonempty printable ASCII string.
    std::vector<std::string> protocols{};
    /// Decides each request after the Origin check; may read its headers (for example Authorization) and
    /// connection information. False answers 403. Empty: allow.
    std::function<bool(const http::request&)> authorize{};
    /// Decides an Origin header value. Empty: the origin must be https:// with the request's own authority (the
    /// same-origin rule; draft 17 section 3.2). Requests without Origin (non-browser clients) pass this check.
    std::function<bool(std::string_view origin, const http::request&)> check_origin{};
    /// Concurrent sessions shared by every copy of the handler, at least 1. Beyond it requests get 429.
    std::size_t max_sessions = 256;
    /// After the session_handler returns, how long the server waits for the client to end its side of the
    /// CONNECT stream before it resets the stream. Must be positive.
    std::chrono::milliseconds close_timeout{1000};
};

/// An http::handler for a WebTransport route: serve it as route("CONNECT", path, ...) on an HTTP/3 server with
/// http3::server_options::webtransport set. It checks the request (extended CONNECT with :protocol
/// "webtransport-h3", or "webtransport" from older clients) and the client's HTTP Datagram support (400 otherwise),
/// Origin, `authorize` (403) and the session limit (429), selects an application protocol, answers 200 and runs
/// `handle`. Requests over HTTP/1.1 or HTTP/2 get 501: WebTransport over HTTP/2 is not implemented. Throws
/// std::invalid_argument for an empty handler or invalid options.
[[nodiscard]] http::handler accept_handler(session_handler handle, server_options options = {});

/// How connect() opens a session. Invalid values throw std::invalid_argument from connect().
struct client_options
{
    /// TLS configuration (trust, client identity); ALPN is set to {"h3"}. Borrowed: it must outlive the call.
    /// Null uses verified system trust.
    const tls::config* tls = nullptr;
    /// QUIC settings; DATAGRAM frames must stay enabled (max_datagram_frame_size above 0). Borrowed: it must outlive
    /// the call. Null uses quic::transport_options{}.
    const quic::transport_options* transport = nullptr;
    /// Bounds of the HTTP/3 connection.
    http3::limits bounds{};
    /// Application protocols to offer (WT-Available-Protocols), in preference order. When the server selects one,
    /// it must be one of these; otherwise connect() fails with WT_ALPN_ERROR.
    std::vector<std::string> protocols{};
    /// Extra request header fields, such as Origin or Authorization.
    http::header_map headers{};
};

/// Opens a session at an https:// `url` over a new QUIC connection (ALPN "h3"). With DNS enabled, hostname URLs
/// race QUIC handshakes across resolved addresses. The session owns the connection and closes it when it ends.
/// Throws std::invalid_argument for another scheme, http::protocol_error when the server does not offer WebTransport
/// and HTTP Datagrams,
/// std::system_error(permission_denied) when it answers the CONNECT with a status other than 2xx. `io` must outlive
/// the session.
task<session> connect(io_context& io, std::string url, client_options options = {});
/// connect() on the current context.
task<session> connect(std::string url, client_options options = {});
/// Opens a session over an established QUIC connection that negotiated ALPN "h3" and DATAGRAM frames, sending the
/// CONNECT for `target` (path and query) to `authority`. `options.tls` and `options.transport` are not used.
task<session> connect(
    http3::transport_connection transport,
    std::string authority,
    std::string target,
    client_options options = {}
);
} // namespace pace::webtransport
#endif
