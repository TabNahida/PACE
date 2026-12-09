#pragma once

#include <pace/net/relay.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/io_context.hpp>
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

namespace detail
{
// The interface behind any_stream; one model per wrapped type.
class any_stream_base
{
public:
    any_stream_base() = default;
    any_stream_base(const any_stream_base&) = delete;
    any_stream_base& operator=(const any_stream_base&) = delete;
    virtual ~any_stream_base() = default;

    virtual task<std::size_t> read_some(std::span<std::byte> buffer) = 0;
    virtual task<void> write_all(std::span<const std::byte> bytes) = 0;
    virtual task<void> shutdown_write() = 0;
    virtual task<void> close_gracefully(std::chrono::milliseconds linger) = 0;
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
    [[nodiscard]] virtual bool supports_concurrent_io() const noexcept = 0;
    [[nodiscard]] virtual std::string selected_protocol() const = 0;
    virtual tcp::stream* relay_socket(bool reading) noexcept = 0;
};

template <byte_stream Stream>
class any_stream_model final : public any_stream_base
{
public:
    explicit any_stream_model(Stream stream)
        : wrapped(std::move(stream))
    {
    }

    task<std::size_t> read_some(std::span<std::byte> buffer) override
    {
        // Forward the wrapped stream's task itself: no coroutine frame of our own per operation.
        return wrapped.read_some(buffer);
    }

    task<void> write_all(std::span<const std::byte> bytes) override
    {
        return wrapped.write_all(bytes);
    }

    task<void> shutdown_write() override
    {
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
        if constexpr (requires {
                          { wrapped.close_gracefully(linger) } -> std::same_as<task<void>>;
                      })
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
        if constexpr (requires {
                          { wrapped.is_open() } noexcept -> std::same_as<bool>;
                      })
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
        if constexpr (requires {
                          { wrapped.supports_concurrent_io() } noexcept -> std::same_as<bool>;
                      })
        {
            return wrapped.supports_concurrent_io();
        }
        else
        {
            return true;
        }
    }

    [[nodiscard]] std::string selected_protocol() const override
    {
        if constexpr (requires {
                          { wrapped.selected_protocol() } -> std::convertible_to<std::string>;
                      })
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
    // Half-closes, discards peer input until EOF, `linger` or 64 KiB, and closes; as tcp::stream::close_gracefully
    // for a type without one. A stream that queues its FIN (QUIC) is left to its destructor after a clean EOF, since
    // close() would reset what it still has to deliver.
    task<void> drain_and_close(std::chrono::milliseconds linger)
    {
        auto& io = wrapped.context();
        bool expired = false;
        try
        {
            co_await wrapped.shutdown_write();
            if (linger.count() == 0)
            {
                close();
                co_return;
            }
            // Custom streams need not observe task tokens; the timer and the caller's cancellation close them.
            const auto timer = io.call_after(
                linger,
                [this, &expired]
                {
                    expired = true;
                    wrapped.close();
                }
            );
            const auto token = co_await this_task::cancellation();
            const auto cancelled = io.on_cancel(token, [this](std::error_code) { wrapped.close(); });
            std::array<std::byte, 4096> discard{};
            std::size_t discarded = 0;
            while (discarded < std::size_t{64} * 1024)
            {
                const auto count = co_await wrapped.read_some(discard);
                if (!count)
                {
                    if constexpr (requires { wrapped.finish_write(); })
                    {
                        open_ = false;
                        co_return;
                    }
                    break;
                }
                discarded += count;
            }
        }
        catch (const std::system_error&)
        {
            if (!expired)
            {
                close();
                throw;
            }
        }
        catch (...)
        {
            close();
            throw;
        }
        close();
    }

    bool open_ = true;
};

template <class Stream>
inline constexpr bool erasable_stream =
    byte_stream<Stream> && std::move_constructible<Stream> && !std::same_as<Stream, any_stream>;
} // namespace detail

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
    /// Takes ownership of `stream`, which must be connected (a TLS stream after its handshake). Allocates once.
    template <class Stream>
    requires detail::erasable_stream<Stream>
    any_stream(Stream stream) // NOLINT(google-explicit-constructor): converts like std::function
        : io_(&stream.context())
        , stream_(std::make_unique<detail::any_stream_model<Stream>>(std::move(stream)))
    {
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

    /// The wrapped stream's close_gracefully(linger) when it has one; otherwise shutdown_write(), then discard input
    /// until end of stream, `linger` or 64 KiB, then close(). A zero linger closes right after the shutdown; a
    /// negative one throws std::invalid_argument before anything is sent. Errors and cancellation close the stream
    /// and propagate. Requires no other outstanding operation. Does nothing on a closed stream.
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

    /// The wrapped stream's selected_protocol() (ALPN of a tls::stream or proxy::stream), else empty.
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
