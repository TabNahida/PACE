#pragma once

#include <pace/http/types.hpp>
#include <pace/net/relay.hpp>
#include <pace/net/stream_io.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace pace
{
struct relay_access;

namespace tcp
{
class stream;
} // namespace tcp
} // namespace pace

namespace pace::http
{
class body_reader;
class body_writer;
class datagram_tunnel;

namespace detail
{
struct datagram_inbox;
/// Builds the body endpoints of a streaming handler for servers and the buffered adapter. Not part of the API.
struct body_access;
/// A streaming callable as servers store it. Not part of the API.
using streaming_function = std::function<task<void>(request, body_reader&, body_writer&)>;
} // namespace detail

/// The request body of a streaming handler (or the response body of a request_stream), read in owned, nonempty
/// chunks. Valid until the handler returns. One read at a time.
class body_reader
{
public:
    body_reader(const body_reader&) = delete;
    body_reader& operator=(const body_reader&) = delete;
    ~body_reader() = default;

    /// The next nonempty chunk, or an empty string at the end of the body. A peer failure or a body over a limit
    /// throws http::protocol_error; transport failures throw std::system_error.
    task<std::string> read()
    {
        return read_();
    }

    /// Trailer fields; complete once read() has returned the end of the body.
    [[nodiscard]] const header_map& trailers() const noexcept
    {
        return *trailers_;
    }

    /// After joining a cancelled read, let the server finish the response and discard the unread request body.
    void abandon()
    {
        if (abandon_)
        {
            abandon_();
        }
    }

    /// The server's limit for a handler that buffers the whole body; empty when none applies.
    [[nodiscard]] std::optional<std::size_t> buffered_limit() const noexcept
    {
        return limit_;
    }

private:
    friend struct detail::body_access;
    friend struct stream_exchange;

    body_reader(
        std::function<task<std::string>()> read,
        const header_map& trailers,
        std::function<void()> abandon = {},
        std::optional<std::size_t> limit = {}
    )
        : read_(std::move(read))
        , trailers_(&trailers)
        , abandon_(std::move(abandon))
        , limit_(limit)
    {
    }

    std::function<task<std::string>()> read_;
    const header_map* trailers_;
    std::function<void()> abandon_;
    std::optional<std::size_t> limit_;
};

/// Receives a final upstream response head and streams its body.
using streamed_response_handler = std::function<task<void>(const response&, body_reader&)>;

/// A request whose body is uploaded and whose response is read in pieces, on an HTTP/1, HTTP/2 or HTTP/3 connection.
/// The callbacks run on the connection's context; upload and receive can run concurrently.
struct request_stream
{
    /// Returns the next chunk of the request body; an empty chunk ends it.
    std::function<task<std::string>()> upload{};
    /// Receives the final response head and reads its body.
    streamed_response_handler receive{};
    /// Declared length of the upload, sent as Content-Length; an unknown length uses chunked framing for an HTTP/1.1
    /// upload.
    std::optional<std::size_t> content_length{};
    /// Called once after the upload ends to obtain request trailers.
    std::function<header_map()> trailers{};
    /// Receives informational heads in wire order, before receive.
    response_head_handler informational{};
};

/// A full-duplex byte stream: an accepted or opened CONNECT, an HTTP/1 Upgrade or a taken-over connection. One read
/// and one write may be pending at once. A tunnel from accept_tunnel, takeover or open_tunnel owns or shares what it
/// needs; one from borrow() only refers to its stream, which must outlive it. close() is abortive and idempotent;
/// shutdown_write() ends the sending direction. Move only while idle; a moved-from tunnel is closed.
class tunnel
{
public:
    tunnel(tunnel&& other) noexcept
        : owner_(std::move(other.owner_))
        , io_(other.io_)
        , read_(std::move(other.read_))
        , write_(std::move(other.write_))
        , end_(std::move(other.end_))
        , close_(std::move(other.close_))
        , open_(std::exchange(other.open_, false))
        , relay_transport_(std::exchange(other.relay_transport_, nullptr))
        , relay_handle_(std::exchange(other.relay_handle_, nullptr))
    {
    }

    tunnel& operator=(tunnel&& other) noexcept
    {
        tunnel moved(std::move(other));
        swap(moved);
        return *this;
    }

    tunnel(const tunnel&) = delete;
    tunnel& operator=(const tunnel&) = delete;
    ~tunnel() = default;

    /// A tunnel over a byte stream it does not own; `stream` must outlive the tunnel.
    template <byte_stream Stream>
    [[nodiscard]] static tunnel borrow(Stream& stream)
    {
        return tunnel(stream);
    }

    /// A tunnel owning an idle byte stream. The owned stream must support concurrent I/O.
    template <byte_stream Stream>
    [[nodiscard]] static tunnel own(Stream stream)
    {
        auto owner = std::make_shared<Stream>(std::move(stream));
        tunnel result(*owner);
        result.owner_ = std::move(owner);
        return result;
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return *io_;
    }

    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        return read_(bytes);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return write_(bytes);
    }

    task<void> shutdown_write()
    {
        return end_();
    }

    [[nodiscard]] bool is_open() const noexcept
    {
        return open_ && static_cast<bool>(close_);
    }

    void close() noexcept
    {
        if (std::exchange(open_, false) && close_)
        {
            close_();
        }
    }

private:
    friend struct pace::relay_access;
    using relay_socket_opt_in = relay_access::socket_opt_in;

    template <byte_stream Stream>
    explicit tunnel(Stream& stream)
        : io_(&stream.context())
        , read_([&stream](std::span<std::byte> bytes) { return stream.read_some(bytes); })
        , write_([&stream](std::span<const std::byte> bytes) { return stream.write_all(bytes); })
        , end_([&stream] { return stream.shutdown_write(); })
        , close_([&stream] { stream.close(); })
    {
        // Through relay_access, which reaches the private socket hook of a proxy::stream or any_stream.
        if constexpr (std::same_as<Stream, tcp::stream> || relay_access::forwards_socket<Stream>)
        {
            relay_transport_ = &stream;
            relay_handle_ = [](void* transport, bool reading)
            { return relay_access::forwarded_socket(*static_cast<Stream*>(transport), reading); };
        }
    }

    void swap(tunnel& other) noexcept
    {
        std::swap(owner_, other.owner_);
        std::swap(io_, other.io_);
        read_.swap(other.read_);
        write_.swap(other.write_);
        end_.swap(other.end_);
        close_.swap(other.close_);
        std::swap(open_, other.open_);
        std::swap(relay_transport_, other.relay_transport_);
        std::swap(relay_handle_, other.relay_handle_);
    }

    tcp::stream* relay_socket(bool reading) noexcept
    {
        return is_open() && relay_handle_ ? relay_handle_(relay_transport_, reading) : nullptr;
    }

    std::shared_ptr<void> owner_;
    io_context* io_ = nullptr;
    std::function<task<std::size_t>(std::span<std::byte>)> read_;
    std::function<task<void>(std::span<const std::byte>)> write_;
    std::function<task<void>()> end_;
    std::function<void()> close_;
    bool open_ = true;
    void* relay_transport_ = nullptr;
    tcp::stream* (*relay_handle_)(void*, bool) = nullptr;
};

/// Whether a tunnel from body_writer::accept_tunnel or takeover borrows the server's connection or takes it over.
enum class tunnel_ownership
{
    /// The tunnel refers to the connection the server keeps, and is valid until the handler returns.
    borrowed,
    /// The tunnel owns the connection's transport and the bytes the server had buffered, and outlives the handler.
    /// The server lets go of the connection: it neither closes nor counts nor drains it. HTTP/1 only.
    owned
};

/// The response of a streaming handler: send the head with an optional length, then the body, awaiting each write
/// before reusing its bytes. The server completes the message when the handler returns. Valid until the handler
/// returns. A call the server cannot honour throws std::logic_error from the returned task.
class body_writer
{
public:
    body_writer(const body_writer&) = delete;
    body_writer& operator=(const body_writer&) = delete;
    ~body_writer() = default;

    /// Send a bodyless 1xx head before starting the final response. Use accept_tunnel for 101.
    task<void> inform(response head) const;

    /// Send the final response head; `length` declares the body size, empty streams it (chunked on HTTP/1.1).
    task<void> start(response head, std::optional<std::size_t> length = {}) const
    {
        return start_(std::move(head), length);
    }

    /// Send the next piece of the body; `bytes` must stay valid until the task completes.
    task<void> write(std::string_view bytes) const
    {
        return write_(bytes);
    }

    /// Accept a CONNECT with a 2xx response or an HTTP/1 Upgrade with a 101 response.
    /// Call before starting a response. For HTTP/1, finish reading any framed request body first.
    task<tunnel> accept_tunnel(response head = {}) const;

    /// Accept extended CONNECT or Upgrade and advertise the Capsule Protocol.
    task<datagram_tunnel> accept_datagrams(response head = {}) const;

    /// Claim an HTTP/1 connection after its request head. Buffered bytes become raw input.
    task<tunnel> takeover() const;

    /// accept_tunnel with a chosen ownership. An owned tunnel needs an HTTP/1 connection (std::logic_error
    /// otherwise); once the handler returns, the server's connection task ends without closing it.
    task<tunnel> accept_tunnel(response head, tunnel_ownership ownership) const;

    /// takeover with a chosen ownership. An owned tunnel outlives the handler, as with accept_tunnel.
    task<tunnel> takeover(tunnel_ownership ownership) const;

    /// Finish a streamed response with trailers after writing its last data.
    /// HTTP/1 sends trailers on chunked, body-bearing responses.
    task<void> finish(header_map trailers = {}) const;

private:
    using start_function = std::function<task<void>(response, std::optional<std::size_t>)>;
    using write_function = std::function<task<void>(std::string_view)>;
    using takeover_function = std::function<task<tunnel>(std::optional<response>, tunnel_ownership)>;
    using finish_function = std::function<task<void>(header_map)>;
    friend struct detail::body_access;
    friend struct stream_exchange;

    body_writer(
        start_function begin,
        write_function send,
        takeover_function claim = {},
        finish_function end = {},
        response_head_handler inform = {}
    )
        : start_(std::move(begin))
        , write_(std::move(send))
        , takeover_(std::move(claim))
        , finish_(std::move(end))
        , inform_(std::move(inform))
    {
    }

    // `inner`'s operations with another start function.
    body_writer(const body_writer& inner, start_function begin)
        : start_(std::move(begin))
        , write_(inner.write_)
        , takeover_(inner.takeover_)
        , finish_(inner.finish_)
        , inform_(inner.inform_)
        , datagrams_(inner.datagrams_)
        , datagram_protocol_(inner.datagram_protocol_)
    {
    }

    start_function start_;
    write_function write_;
    takeover_function takeover_;
    finish_function finish_;
    response_head_handler inform_;
    std::shared_ptr<detail::datagram_inbox> datagrams_;
    bool* datagram_protocol_ = nullptr;
};

namespace detail
{
struct body_access
{
    template <class... Arguments>
    [[nodiscard]] static body_reader reader(Arguments&&... arguments)
    {
        return body_reader(std::forward<Arguments>(arguments)...);
    }

    template <class... Arguments>
    [[nodiscard]] static body_writer writer(Arguments&&... arguments)
    {
        return body_writer(std::forward<Arguments>(arguments)...);
    }

    /// A writer with `inner`'s operations whose final response head goes through `start` (http::app adds fields).
    [[nodiscard]] static body_writer with_start(
        const body_writer& inner,
        std::function<task<void>(response, std::optional<std::size_t>)> start
    )
    {
        return {inner, std::move(start)};
    }

    // Upgrades bypass start(). Keep the original takeover operation and its ownership policy.
    template <class Edit>
    static void edit_tunnel(body_writer& writer, Edit edit)
    {
        if (writer.takeover_)
        {
            writer.takeover_ =
                [claim = std::move(writer.takeover_), edit](std::optional<response> head, tunnel_ownership ownership)
            {
                if (head)
                {
                    edit(*head);
                }
                return claim(std::move(head), ownership);
            };
        }
    }

    template <class Observe>
    static void observe_tunnel(body_writer& writer, Observe observe)
    {
        edit_tunnel(writer, [observe](const response& head) { observe(head.status); });
    }
};
} // namespace detail
} // namespace pace::http
