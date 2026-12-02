#pragma once

#ifdef PACE_HAS_NATIVE_TLS
#include <pace/net/stream_io.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/tls/client_hello.hpp>
#include <pace/tls/session.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

namespace pace::tls
{
// Experimental TLS over an already connected byte stream. One read and one write may overlap
// after the handshake on a full-duplex transport. Keep the stream alive and unmoved during I/O.
template <byte_stream Transport>
class native_stream
{
public:
    static native_stream client(
        Transport transport,
        config configuration,
        std::string name,
        crypto::buffer pre_read = {}
    )
    {
        return native_stream(
            std::move(transport),
            session::client(std::move(configuration), std::move(name)),
            true,
            std::move(pre_read)
        );
    }

    static native_stream server(Transport transport, config configuration, crypto::buffer pre_read = {})
    {
        return native_stream(
            std::move(transport),
            session::server(std::move(configuration)),
            false,
            std::move(pre_read)
        );
    }

    native_stream(native_stream&& other) noexcept(std::is_nothrow_move_constructible_v<Transport>)
        : transport_(std::move(other.transport_))
        , session_(std::move(other.session_))
        , client_(other.client_)
        , open_(std::exchange(other.open_, false))
        , prefix_(std::move(other.prefix_))
        , pending_(std::move(other.pending_))
        , early_(std::move(other.early_))
        , offset_(other.offset_)
    {
    }

    ~native_stream()
    {
        close();
    }

    io_context& context() const noexcept
    {
        return transport_.context();
    }

    bool is_open() const noexcept
    {
        return open_;
    }

    bool supports_concurrent_io() const noexcept
    {
        if constexpr (requires { transport_.supports_concurrent_io(); })
        {
            return transport_.supports_concurrent_io();
        }
        return true;
    }

    std::string_view negotiated_alpn() const noexcept
    {
        return session_.alpn();
    }

    const crypto::certificate_chain& peer_certificates() const noexcept
    {
        return session_.peer_certificates();
    }

    bool ech_accepted() const noexcept
    {
        return session_.ech_accepted();
    }

    bool resumed() const noexcept
    {
        return session_.resumed();
    }

    bool early_data_accepted() const noexcept
    {
        return session_.early_data_accepted();
    }

    crypto::buffer take_early_data()
    {
        require_connected();
        return std::exchange(early_, {});
    }

    task<void> handshake(crypto::bytes early_data = {})
    {
        (void)co_await perform_handshake(early_data, false);
    }

    // Returns true only if all supplied bytes were sent and accepted as 0-RTT.
    // Otherwise the caller can send them once after this handshake.
    task<bool> try_early_handshake(crypto::bytes early_data)
    {
        co_return co_await perform_handshake(early_data, true);
    }

private:
    task<bool> perform_handshake(crypto::bytes early_data, bool optional)
    {
        operation guard(*this, busy_);
        if (session_.connected())
        {
            throw std::logic_error("TLS handshake already completed");
        }
        try
        {
            bool sent = false;
            if (client_)
            {
                co_await send(session_.start());
                if (!early_data.empty() && (!optional || early_data.size() <= session_.early_write_capacity()))
                {
                    co_await send(session_.write_early(early_data));
                    sent = true;
                }
            }
            else if (!early_data.empty())
            {
                throw std::invalid_argument("only TLS clients send early data");
            }
            while (!session_.connected())
            {
                co_await receive();
            }
            co_return sent&& session_.early_data_accepted();
        }
        catch (...)
        {
            close();
            throw;
        }
    }

public:
    task<std::size_t> read_some(std::span<std::byte> output)
    {
        operation guard(*this, reading_);
        require_connected();
        if (output.empty())
        {
            co_return 0;
        }
        bool waiting_for_input = false;
        try
        {
            while (pending_.empty() && !session_.peer_closed())
            {
                co_await receive(&waiting_for_input);
            }
            auto count = std::min(output.size(), pending_.size() - offset_);
            if (count)
            {
                std::memcpy(output.data(), pending_.data() + offset_, count);
                offset_ += count;
                if (offset_ == pending_.size())
                {
                    pending_.clear();
                    offset_ = 0;
                }
            }
            co_return count;
        }
        catch (const std::system_error& error)
        {
            if (!waiting_for_input || context().stopped() || error.code() != std::errc::operation_canceled)
            {
                close();
            }
            throw;
        }
        catch (...)
        {
            close();
            throw;
        }
    }

    task<void> write_all(std::span<const std::byte> input)
    {
        operation guard(*this, writing_);
        require_connected();
        try
        {
            while (!input.empty())
            {
                auto part = input.first(std::min<std::size_t>(input.size(), 16384));
                co_await send(session_.write({reinterpret_cast<const std::uint8_t*>(part.data()), part.size()}));
                input = input.subspan(part.size());
            }
        }
        catch (...)
        {
            close();
            throw;
        }
    }

    task<void> shutdown_write()
    {
        operation guard(*this, writing_);
        require_connected();
        try
        {
            co_await send(session_.close_notify());
        }
        catch (...)
        {
            close();
            throw;
        }
    }

    void close() noexcept
    {
        if (std::exchange(open_, false))
        {
            transport_.close();
            if (output_ready_)
            {
                output_ready_->close();
            }
        }
    }

    /// The peer and listener endpoints and trusted PROXY metadata, when the transport has them.
    [[nodiscard]] auto remote_endpoint() const
    requires requires(const Transport& stream) { stream.remote_endpoint(); }
    {
        return transport_.remote_endpoint();
    }

    [[nodiscard]] auto local_endpoint() const
    requires requires(const Transport& stream) { stream.local_endpoint(); }
    {
        return transport_.local_endpoint();
    }

    [[nodiscard]] auto proxy_header() const noexcept
    requires requires(const Transport& stream) { stream.proxy_header(); }
    {
        return transport_.proxy_header();
    }

private:
    Transport transport_;
    session session_;
    bool client_, open_ = true, busy_ = false, reading_ = false, writing_ = false;
    std::unique_ptr<channel<bool>> output_ready_;
    crypto::buffer prefix_, pending_, early_;
    std::size_t offset_ = 0;

    native_stream(Transport t, session s, bool client, crypto::buffer prefix)
        : transport_(std::move(t))
        , session_(std::move(s))
        , client_(client)
        , prefix_(std::move(prefix))
    {
    }

    struct operation
    {
        bool& active;

        operation(native_stream& s, bool& direction)
            : active(direction)
        {
            if (!s.open_ || active || s.busy_
                || ((&direction == &s.busy_ || !s.supports_concurrent_io()) && (s.reading_ || s.writing_)))
            {
                throw std::logic_error("TLS transport closed or busy");
            }
            active = true;
        }

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;

        ~operation()
        {
            active = false;
        }
    };

    void require_connected() const
    {
        if (!session_.connected())
        {
            throw std::logic_error("TLS handshake incomplete");
        }
    }

    task<void> send(crypto::buffer&& bytes)
    {
        if (bytes.empty())
        {
            co_return;
        }
        if (!output_ready_)
        {
            output_ready_ = std::make_unique<channel<bool>>(context(), 1);
            output_ready_->try_send(true);
        }
        if (!(co_await output_ready_->receive()))
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        // The record is already sealed. Serialize writes in record-layer order, including
        // alerts and KeyUpdate responses generated by the read direction.
        co_await transport_.write_all(std::as_bytes(std::span(bytes)));
        output_ready_->try_send(true);
    }

    task<void> receive(bool* waiting_for_input = nullptr)
    {
        std::array<std::byte, 16384> data; // NOLINT(cppcoreguidelines-pro-type-member-init): read_some fills it
        crypto::bytes input = prefix_;
        if (input.empty())
        {
            if (waiting_for_input)
            {
                *waiting_for_input = true;
            }
            auto n = co_await transport_.read_some(data);
            if (waiting_for_input)
            {
                *waiting_for_input = false;
            }
            if (n == 0 || n > data.size())
            {
                throw std::system_error(std::make_error_code(std::errc::protocol_error), "TLS EOF before close_notify");
            }
            input = {reinterpret_cast<const std::uint8_t*>(data.data()), n};
        }
        session_output result;
        std::exception_ptr error;
        try
        {
            result = session_.receive(input);
        }
        catch (...)
        {
            error = std::current_exception();
        }
        prefix_.clear();
        if (error)
        {
            try
            {
                co_await send(session_.take_pending_alert());
            }
            catch (...) // NOLINT(bugprone-empty-catch): the alert is best effort; the original error follows.
            {
            }
            std::rethrow_exception(error);
        }
        co_await send(std::move(result.outbound));
        early_.insert(early_.end(), result.early_data.begin(), result.early_data.end());
        pending_ = std::move(result.application);
    }
};

// Owns the original record prefix for replay and the reassembled frame for routing.
// Keep this object alive and unmoved while using the views returned by hello().
struct inspected_hello
{
    crypto::buffer records;
    std::string message;

    client_hello hello() const
    {
        return parse_client_hello(message);
    }
};

// Borrow the transport and stop before writing any TLS bytes. Hand off the transport and records
// to the selected backend, or replay records through native_stream::server on this endpoint.
template <byte_stream Transport>
task<inspected_hello> inspect_client_hello(Transport& transport, crypto::buffer pre_read = {})
{
    inspected_hello result{std::move(pre_read), {}};
    std::size_t pos = 0;
    auto fill = [&](std::size_t end) -> task<void>
    {
        if (result.records.size() < end)
        {
            auto offset = result.records.size();
            result.records.resize(end);
            co_await pace::read_exact(transport, std::as_writable_bytes(std::span(result.records).subspan(offset)));
        }
    };
    for (;;)
    {
        co_await fill(pos + 5);
        auto& raw = result.records;
        auto n = (std::size_t{raw[pos + 3]} << 8) | raw[pos + 4];
        if (raw[pos] != 22 || raw[pos + 1] != 3 || raw[pos + 2] > 3 || !n || n > 16384)
        {
            throw std::invalid_argument("invalid ClientHello record");
        }
        pos += 5;
        co_await fill(pos + n);
        result.message.append(reinterpret_cast<const char*>(raw.data() + pos), n);
        pos += n;
        if (result.message.size() < 4)
        {
            continue;
        }
        const auto* h = reinterpret_cast<const unsigned char*>(result.message.data());
        const auto length = 4 + (std::size_t{h[1]} << 16) + (std::size_t{h[2]} << 8) + h[3];
        if (h[0] != 1 || length > 131072 || result.message.size() > length)
        {
            throw std::invalid_argument("invalid ClientHello frame");
        }
        if (result.message.size() == length)
        {
            (void)result.hello();
            co_return result;
        }
    }
}

// A connected socket is owned by each attempt. An authenticated ECH reconfiguration may be
// retried once on a new socket. The retry never sends early data or disables ECH.
inline task<native_stream<tcp::stream>> connect(
    io_context& io,
    config configuration,
    tcp::endpoint endpoint,
    std::string peer_name
)
{
    for (unsigned attempt = 0;; ++attempt)
    {
        tcp::stream socket(io);
        co_await socket.connect(endpoint);
        auto stream = native_stream<tcp::stream>::client(std::move(socket), configuration, peer_name);
        try
        {
            co_await stream.handshake();
            co_return std::move(stream);
        }
        catch (const ech_retry& retry)
        {
            if (attempt || retry.configs().empty())
            {
                throw;
            }
            configuration.ech_configs = retry.configs();
            configuration.resume.reset();
            configuration.max_early_data = 0;
        }
    }
}

} // namespace pace::tls
#endif
