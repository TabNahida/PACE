#pragma once

#include <pace/http/types.hpp>
#include <pace/net/stream_io.hpp>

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
/// A request body delivered as owned, nonempty chunks. An empty chunk marks EOF.
struct body_reader
{
    std::function<task<std::string>()> read;
    /// Populated when read() reaches EOF.
    const header_map& trailers;
    /// After joining a cancelled read, let the server finish the response and discard unread request bytes.
    std::function<void()> abandon{};
    /// Server limit to apply if a handler needs to buffer the whole request.
    std::optional<std::size_t> buffered_limit{};
};

/// Receives a final upstream response head and streams its body.
using streamed_response_handler = std::function<task<void>(const response&, body_reader&)>;

/// A request whose body is uploaded and whose response is read in pieces, on an HTTP/2 or HTTP/3 connection. The
/// callbacks run on the connection's context; upload and receive can run concurrently.
struct request_stream
{
    /// Returns the next chunk of the request body; an empty chunk ends it.
    std::function<task<std::string>()> upload;
    /// Receives the final response head and reads its body.
    streamed_response_handler receive;
    /// Declared length of the upload, sent as Content-Length; empty sends none.
    std::optional<std::size_t> content_length;
    /// Called once after the upload ends to obtain request trailers.
    std::function<header_map()> trailers{};
    /// Receives informational heads in wire order, before receive.
    response_head_handler informational{};
};

/// A byte stream available for the lifetime of the streaming handler that claimed it.
/// One read and one write may be pending concurrently.
class tunnel
{
    std::shared_ptr<void> owner_;
    io_context* io_;
    std::function<task<std::size_t>(std::span<std::byte>)> read_;
    std::function<task<void>(std::span<const std::byte>)> write_;
    std::function<task<void>()> end_;
    std::function<void()> close_;
    bool open_ = true;
    friend struct pace::relay_access;
    void* relay_transport_ = nullptr;
    tcp::stream* (*relay_handle_)(void*, bool) = nullptr;

    tcp::stream* relay_socket(bool reading) noexcept
    {
        return is_open() && relay_handle_ ? relay_handle_(relay_transport_, reading) : nullptr;
    }

public:
    template <byte_stream Stream>
    explicit tunnel(Stream& stream)
        : io_(&stream.context())
        , read_([&stream](std::span<std::byte> bytes) { return stream.read_some(bytes); })
        , write_([&stream](std::span<const std::byte> bytes) { return stream.write_all(bytes); })
        , end_([&stream] { return stream.shutdown_write(); })
        , close_([&stream] { stream.close(); })
    {
        if constexpr (requires { stream.relay_socket(true); })
        {
            relay_transport_ = &stream;
            relay_handle_ = [](void* transport, bool reading)
            { return static_cast<Stream*>(transport)->relay_socket(reading); };
        }
        else if constexpr (std::same_as<Stream, tcp::stream>)
        {
            relay_transport_ = &stream;
            relay_handle_ = [](void* transport, bool) { return static_cast<tcp::stream*>(transport); };
        }
    }

    tunnel(tunnel&&) noexcept = default;
    tunnel& operator=(tunnel&&) noexcept = default;
    ~tunnel() = default;

    /// Own an idle byte stream. The owned stream must support concurrent I/O.
    template <byte_stream Stream>
    static tunnel own(Stream stream)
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
};

class datagram_tunnel;
struct datagram_inbox;

/// Send the response head and optional length, then await each write before reusing its bytes.
/// The server completes the message when the handler returns.
class body_writer
{
    using start_function = std::function<task<void>(response, std::optional<std::size_t>)>;
    using write_function = std::function<task<void>(std::string_view)>;
    using takeover_function = std::function<task<tunnel>(std::optional<response>)>;
    using finish_function = std::function<task<void>(header_map)>;
    start_function start_;
    write_function write_;
    takeover_function takeover_;
    finish_function finish_;
    response_head_handler inform_;
    friend struct stream_exchange;
    std::shared_ptr<datagram_inbox> datagrams_;
    bool* datagram_protocol_ = nullptr;

public:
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

    /// Send a bodyless 1xx head before starting the final response. Use accept_tunnel for 101.
    task<void> inform(const response& head) const
    {
        if (!inform_)
        {
            throw std::logic_error("this HTTP handler cannot send informational responses");
        }
        return inform_(head);
    }

    task<void> start(response head, std::optional<std::size_t> length = {}) const
    {
        return start_(std::move(head), length);
    }

    task<void> write(std::string_view bytes) const
    {
        return write_(bytes);
    }

    /// Accept a CONNECT with a 2xx response or an HTTP/1 Upgrade with a 101 response.
    /// Call before starting a response. For HTTP/1, finish reading any framed request body first.
    task<tunnel> accept_tunnel(response head = {}) const
    {
        if (!takeover_)
        {
            throw std::logic_error("this HTTP handler cannot accept a tunnel");
        }
        return takeover_(std::move(head));
    }

    /// Accept extended CONNECT or Upgrade and advertise the Capsule Protocol.
    task<datagram_tunnel> accept_datagrams(response head = {}) const;

    /// Claim an HTTP/1 connection after its request head. Buffered bytes become raw input.
    task<tunnel> takeover() const
    {
        if (!takeover_)
        {
            throw std::logic_error("this HTTP handler cannot take over a connection");
        }
        return takeover_(std::nullopt);
    }

    /// Finish a streamed response with trailers after writing its last data.
    /// HTTP/1 sends trailers on chunked, body-bearing responses.
    task<void> finish(header_map trailers = {}) const
    {
        if (!finish_)
        {
            throw std::logic_error("this HTTP handler cannot finish a response explicitly");
        }
        return finish_(std::move(trailers));
    }
};

/// The request holds the head. The body endpoints are valid until this invocation returns.
using streaming_handler = std::function<task<void>(request, body_reader&, body_writer&)>;
} // namespace pace::http
