#pragma once

#include <pace/net/relay.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/cancellation.hpp>
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

namespace pace
{
class any_stream;
} // namespace pace

namespace pace::tls::detail
{
template <byte_stream Transport>
class transport_model;
} // namespace pace::tls::detail

namespace pace::detail
{
// Reaches the private read_interruptible(span) of PACE's own streams (tcp::stream, proxy::stream): a read whose
// cancellation leaves the stream usable, which tls::stream uses to park on transport input.
struct interruptible_access
{
    template <class Stream>
    static constexpr bool available = requires(Stream& stream, std::span<std::byte> buffer) {
        { stream.read_interruptible(buffer) } -> std::same_as<task<std::size_t>>;
    };

    template <class Stream>
    static task<std::size_t> read(Stream& stream, std::span<std::byte> buffer)
    {
        return stream.read_interruptible(buffer);
    }

    // Whether read() really leaves `stream` usable when cancelled: a wrapper (any_stream) answers for what it holds.
    template <class Stream>
    static bool reads_interruptibly(const Stream& stream) noexcept
    {
        if constexpr (requires {
                          { stream.interruptible_reads() } noexcept -> std::same_as<bool>;
                      })
        {
            return stream.interruptible_reads();
        }
        else
        {
            return available<Stream>;
        }
    }
};

// The optional members any_stream forwards. A member with one of these names but another signature is a mistake
// that would otherwise be ignored silently (a supports_concurrent_io() without noexcept would read as concurrent),
// so the model rejects it at compile time.
template <class Stream>
concept stream_is_open = requires(const Stream& stream) {
    { stream.is_open() } noexcept -> std::same_as<bool>;
};
template <class Stream>
concept declares_is_open = requires { &Stream::is_open; } || requires(Stream& stream) { stream.is_open(); };

template <class Stream>
concept stream_concurrency = requires(const Stream& stream) {
    { stream.supports_concurrent_io() } noexcept -> std::same_as<bool>;
};
template <class Stream>
concept declares_concurrency =
    requires { &Stream::supports_concurrent_io; } || requires(Stream& stream) { stream.supports_concurrent_io(); };

template <class Stream>
concept stream_protocol = requires(const Stream& stream) {
    { stream.selected_protocol() } -> std::convertible_to<std::string>;
};
template <class Stream>
concept declares_protocol =
    requires { &Stream::selected_protocol; } || requires(Stream& stream) { stream.selected_protocol(); };

template <class Stream>
concept stream_graceful_close = requires(Stream& stream, std::chrono::milliseconds linger) {
    { stream.close_gracefully(linger) } -> std::same_as<task<void>>;
};
template <class Stream>
concept declares_graceful_close = requires {
    &Stream::close_gracefully;
} || requires(Stream& stream, std::chrono::milliseconds linger) { stream.close_gracefully(linger); };

template <class Stream>
concept valid_optional_members = (stream_is_open<Stream> || !declares_is_open<Stream>)
                                 && (stream_concurrency<Stream> || !declares_concurrency<Stream>)
                                 && (stream_protocol<Stream> || !declares_protocol<Stream>)
                                 && (stream_graceful_close<Stream> || !declares_graceful_close<Stream>);

// The interface behind any_stream; one model per wrapped type.
class any_stream_base
{
public:
    any_stream_base() = default;
    any_stream_base(const any_stream_base&) = delete;
    any_stream_base& operator=(const any_stream_base&) = delete;
    virtual ~any_stream_base() = default;

    virtual task<std::size_t> read_some(std::span<std::byte> buffer) = 0;
    virtual task<std::size_t> read_interruptible(std::span<std::byte> buffer) = 0;
    virtual task<void> write_all(std::span<const std::byte> bytes) = 0;
    virtual task<void> shutdown_write() = 0;
    virtual task<void> close_gracefully(std::chrono::milliseconds linger) = 0;
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
    [[nodiscard]] virtual bool supports_concurrent_io() const noexcept = 0;
    [[nodiscard]] virtual bool interruptible_reads() const noexcept = 0;
    [[nodiscard]] virtual std::string selected_protocol() const = 0;
    virtual tcp::stream* relay_socket(bool reading) noexcept = 0;
};

template <byte_stream Stream>
class any_stream_model final : public any_stream_base
{
    // A QUIC or WebTransport stream: close() resets it and would discard the FIN it queued and unacknowledged data,
    // while its destructor still delivers them.
    static constexpr bool queues_fin = requires(Stream& stream) { stream.finish_write(); };

public:
    explicit any_stream_model(Stream&& stream)
        : wrapped(std::move(stream))
    {
    }

    task<std::size_t> read_some(std::span<std::byte> buffer) override
    {
        // Forward the wrapped stream's task itself: no coroutine frame of our own per operation.
        return wrapped.read_some(buffer);
    }

    task<std::size_t> read_interruptible(std::span<std::byte> buffer) override
    {
        if constexpr (interruptible_access::available<Stream>)
        {
            return interruptible_access::read(wrapped, buffer);
        }
        else
        {
            return wrapped.read_some(buffer);
        }
    }

    task<void> write_all(std::span<const std::byte> bytes) override
    {
        return wrapped.write_all(bytes);
    }

    task<void> shutdown_write() override
    {
        write_shut_ = true;
        return wrapped.shutdown_write();
    }

    task<void> close_gracefully(std::chrono::milliseconds linger) override
    {
        if (linger.count() < 0)
        {
            throw std::invalid_argument("any_stream close_gracefully linger must be nonnegative");
        }
        if (!open_)
        {
            co_return;
        }
        if constexpr (stream_graceful_close<Stream>)
        {
            try
            {
                co_await wrapped.close_gracefully(linger);
            }
            catch (...)
            {
                close();
                throw;
            }
            close();
        }
        else
        {
            co_await drain_and_close(linger);
        }
    }

    void close() noexcept override
    {
        if (std::exchange(open_, false))
        {
            wrapped.close();
        }
    }

    [[nodiscard]] bool is_open() const noexcept override
    {
        if constexpr (stream_is_open<Stream>)
        {
            return open_ && wrapped.is_open();
        }
        else
        {
            return open_;
        }
    }

    [[nodiscard]] bool supports_concurrent_io() const noexcept override
    {
        if constexpr (stream_concurrency<Stream>)
        {
            return wrapped.supports_concurrent_io();
        }
        else
        {
            return true;
        }
    }

    [[nodiscard]] bool interruptible_reads() const noexcept override
    {
        return interruptible_access::available<Stream>;
    }

    [[nodiscard]] std::string selected_protocol() const override
    {
        if constexpr (stream_protocol<Stream>)
        {
            return wrapped.selected_protocol();
        }
        else
        {
            return {};
        }
    }

    tcp::stream* relay_socket(bool reading) noexcept override
    {
        return open_ ? relay_access::forwarded_socket(wrapped, reading) : nullptr;
    }

    Stream wrapped;

private:
    // Half-closes (unless the caller already did), discards peer input until end of stream, `linger` or 64 KiB, and
    // closes; as tcp::stream::close_gracefully, for a type without one. A stream that queues its FIN is never closed
    // after the shutdown: it is left to its destructor, and its drain is ended through task cancellation.
    task<void> drain_and_close(std::chrono::milliseconds linger)
    {
        auto& io = wrapped.context();
        const auto caller = co_await this_task::cancellation();
        cancellation_source drain;
        bool expired = false;
        io_context::timer_handle timer;
        io_context::cancellation_handle cancelled;
        try
        {
            if (linger.count() > 0)
            {
                timer = io.call_after(
                    linger,
                    [this, &expired, &drain]
                    {
                        expired = true;
                        drain.request_cancellation();
                        if constexpr (queues_fin)
                        {
                            (void)this; // ended through `drain` only
                        }
                        else
                        {
                            close();
                        }
                    }
                );
            }
            if constexpr (!queues_fin)
            {
                // Streams need not observe task tokens: the caller's cancellation closes this one.
                cancelled = io.on_cancel(caller, [this](std::error_code) { close(); });
            }
            if (!std::exchange(write_shut_, true))
            {
                co_await wrapped.shutdown_write();
            }
            if (linger.count() > 0)
            {
                co_await with_cancellation(drain.token(), discard_input());
            }
        }
        catch (const std::system_error&)
        {
            if (!expired)
            {
                release();
                // A stream closed by the caller's cancellation reports operation_canceled; report the caller's reason.
                if (const auto reason = caller.error())
                {
                    throw std::system_error(reason);
                }
                throw;
            }
        }
        catch (...)
        {
            release();
            throw;
        }
        release();
    }

    task<void> discard_input()
    {
        std::array<std::byte, 4096> discard{};
        std::size_t discarded = 0;
        while (discarded < std::size_t{64} * 1024)
        {
            const auto count = co_await wrapped.read_some(discard);
            if (!count)
            {
                co_return;
            }
            discarded += count;
        }
    }

    // Ends this model's use of the stream: a stream that queues its FIN is left to its destructor, others close.
    void release() noexcept
    {
        if constexpr (queues_fin)
        {
            open_ = false;
        }
        else
        {
            close();
        }
    }

    bool open_ = true;
    bool write_shut_ = false;
};

// The cheap exclusions come first: a conjunction is checked left to right and stops at the first false operand, so
// any_stream's own move constructor never asks whether any_stream is move constructible through its converting
// constructor, which Clang 16 to 20 reject as a constraint that depends on itself.
template <class Stream>
concept erasable_stream = !std::same_as<std::remove_cvref_t<Stream>, any_stream> && !std::is_reference_v<Stream>
                          && !std::is_const_v<Stream> && byte_stream<Stream> && std::move_constructible<Stream>;
} // namespace pace::detail

namespace pace
{
/// An owning, move-only byte stream that holds any pace::byte_stream: a TCP, TLS, QUIC or proxy stream, an
/// http::tunnel, or an application type. It satisfies byte_stream itself and forwards each operation to the wrapped
/// stream with one virtual call and no allocation of its own, so it keeps that stream's contract: one read and one
/// write may be outstanding at once when the wrapped type allows it (supports_concurrent_io()), suspended operations
/// end with std::errc::operation_canceled on close(), and every operation runs on context(). The wrapped stream lives
/// on the heap and does not move when the any_stream does. Move only while idle; a moved-from any_stream keeps its
/// context and is closed: its read, write and shutdown calls throw std::logic_error.
class any_stream
{
public:
    /// Takes ownership of `stream`, an rvalue (move a named stream in; a copyable stream is never copied), which must
    /// be connected (a TLS stream after its handshake). Allocates once.
    template <class Stream>
    requires detail::erasable_stream<Stream>
    any_stream(Stream&& stream) // NOLINT(google-explicit-constructor,bugprone-forwarding-reference-overload)
        : io_(&stream.context())
    {
        // One message per mistaken optional member, and no model built from it.
        static_assert(
            detail::stream_is_open<Stream> || !detail::declares_is_open<Stream>,
            "pace::any_stream: an optional is_open() must be `bool is_open() const noexcept`"
        );
        static_assert(
            detail::stream_concurrency<Stream> || !detail::declares_concurrency<Stream>,
            "pace::any_stream: an optional supports_concurrent_io() must be "
            "`bool supports_concurrent_io() const noexcept`"
        );
        static_assert(
            detail::stream_protocol<Stream> || !detail::declares_protocol<Stream>,
            "pace::any_stream: an optional selected_protocol() must be const and return the ALPN protocol ID as a "
            "std::string"
        );
        static_assert(
            detail::stream_graceful_close<Stream> || !detail::declares_graceful_close<Stream>,
            "pace::any_stream: an optional close_gracefully must be "
            "`task<void> close_gracefully(std::chrono::milliseconds)`"
        );
        if constexpr (detail::valid_optional_members<Stream>)
        {
            stream_ = std::make_unique<detail::any_stream_model<Stream>>(std::forward<Stream>(stream));
        }
    }

    any_stream(any_stream&& other) noexcept
        : io_(other.io_)
        , stream_(std::move(other.stream_))
    {
    }

    any_stream& operator=(any_stream&& other) noexcept
    {
        io_ = other.io_;
        stream_ = std::move(other.stream_);
        return *this;
    }

    any_stream(const any_stream&) = delete;
    any_stream& operator=(const any_stream&) = delete;
    /// Destroys the wrapped stream, which closes it as that type's destructor does.
    ~any_stream() = default;

    /// Completes with 1..buffer.size() bytes, or 0 at end of stream. The buffer is borrowed until completion.
    task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        require_stream();
        return stream_->read_some(buffer);
    }

    /// Completes once the wrapped stream accepted every byte. The bytes are borrowed until completion.
    task<void> write_all(std::span<const std::byte> bytes)
    {
        require_stream();
        return stream_->write_all(bytes);
    }

    /// Ends the sending direction as the wrapped stream does (FIN, close_notify); reading stays possible.
    task<void> shutdown_write()
    {
        require_stream();
        return stream_->shutdown_write();
    }

    /// The wrapped stream's close_gracefully(linger) when it has one; otherwise shutdown_write() (unless it was already
    /// called), then discard input until end of stream, `linger` or 64 KiB, then close(). A zero linger closes right
    /// after the shutdown; a negative one throws std::invalid_argument before anything is sent. Errors and
    /// cancellation close the stream and propagate. A stream with finish_write() (QUIC, WebTransport) is never closed
    /// after its shutdown, since close() resets it: it is left to its destructor, which delivers what it queued.
    /// Requires no other outstanding operation. Does nothing on a closed stream.
    task<void> close_gracefully(std::chrono::milliseconds linger = std::chrono::milliseconds(100))
    {
        require_stream();
        return stream_->close_gracefully(linger);
    }

    /// Closes the wrapped stream at once; suspended operations end with operation_canceled. Idempotent.
    void close() noexcept
    {
        if (stream_)
        {
            stream_->close();
        }
    }

    /// False after close() or a move, or when the wrapped stream has is_open() and reports false.
    [[nodiscard]] bool is_open() const noexcept
    {
        return stream_ && stream_->is_open();
    }

    /// The wrapped stream's supports_concurrent_io() when it has one, else true: byte_stream allows one read and one
    /// write at a time. False means operations must not overlap.
    [[nodiscard]] bool supports_concurrent_io() const noexcept
    {
        return stream_ && stream_->supports_concurrent_io();
    }

    /// The ALPN protocol ID the wrapped stream negotiated, from its selected_protocol() (a tls::stream or
    /// proxy::stream has one), else empty.
    [[nodiscard]] std::string selected_protocol() const
    {
        return stream_ ? stream_->selected_protocol() : std::string{};
    }

    /// The context of the wrapped stream; a moved-from any_stream still reports it.
    [[nodiscard]] io_context& context() const noexcept
    {
        return *io_;
    }

    /// The wrapped stream when it is a `Stream`, else null. For configuration and inspection while no operation
    /// runs; reading or writing it directly bypasses nothing, but must respect the outstanding-operation limits.
    template <class Stream>
    [[nodiscard]] Stream* target() noexcept
    {
        return const_cast<Stream*>(std::as_const(*this).template target<Stream>());
    }

    template <class Stream>
    [[nodiscard]] const Stream* target() const noexcept
    {
        if constexpr (detail::erasable_stream<Stream>)
        {
            const auto* model = dynamic_cast<const detail::any_stream_model<Stream>*>(stream_.get());
            return model ? &model->wrapped : nullptr;
        }
        else
        {
            return nullptr;
        }
    }

private:
    friend struct pace::relay_access;
    using relay_socket_opt_in = relay_access::socket_opt_in;
    template <byte_stream Transport>
    friend class pace::tls::detail::transport_model;
    friend struct pace::detail::interruptible_access;

    // For tls::stream over an any_stream: a read whose cancellation leaves the wrapped stream usable, when the
    // wrapped stream has one (interruptible_reads()).
    task<std::size_t> read_interruptible(std::span<std::byte> buffer)
    {
        require_stream();
        return stream_->read_interruptible(buffer);
    }

    [[nodiscard]] bool interruptible_reads() const noexcept
    {
        return stream_ && stream_->interruptible_reads();
    }

    void require_stream() const
    {
        if (!stream_)
        {
            throw std::logic_error("any_stream was moved from");
        }
    }

    tcp::stream* relay_socket(bool reading) noexcept
    {
        return stream_ ? stream_->relay_socket(reading) : nullptr;
    }

    io_context* io_;
    std::unique_ptr<detail::any_stream_base> stream_;
};

} // namespace pace
