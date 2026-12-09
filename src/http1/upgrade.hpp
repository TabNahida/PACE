#pragma once
#include <pace/http1/protocol.hpp>
#include <pace/net/relay.hpp>

namespace pace::http1
{
task<http::response> request_upgrade(
    tcp::stream& stream,
    const http::request& outgoing,
    std::string& pending,
    limits bounds,
    const http::response_head_handler& informational
);
#ifdef PACE_HAS_TLS
task<http::response> request_upgrade(
    tls::stream& stream,
    const http::request& outgoing,
    std::string& pending,
    limits bounds,
    const http::response_head_handler& informational
);
#endif

template <class Transport>
class raw_connection
{
    decltype(relay_access::endpoint(std::declval<Transport&>())) stream_;
    std::string& pending_;
    std::size_t offset_ = 0;
    friend struct pace::relay_access;
    friend class http::tunnel;
    template <class>
    friend class owned_connection;
    using relay_socket_opt_in = relay_access::socket_opt_in;

    tcp::stream* relay_socket(bool reading) noexcept
    {
        if constexpr (std::same_as<Transport, tcp::stream>)
        {
            if (!reading || offset_ == pending_.size())
            {
                return &stream_;
            }
        }
        return nullptr;
    }

public:
    raw_connection(Transport& stream, std::string& pending)
        : stream_(relay_access::endpoint(stream))
        , pending_(pending)
    {
    }

    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        if (offset_ == pending_.size() || bytes.empty())
        {
            co_return co_await stream_.read_some(bytes);
        }
        const auto count = std::min(bytes.size(), pending_.size() - offset_);
        std::copy_n(as_bytes(pending_).data() + offset_, count, bytes.data());
        offset_ += count;
        co_return count;
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return stream_.write_all(bytes);
    }

    task<void> shutdown_write()
    {
        return stream_.shutdown_write();
    }

    void close() noexcept
    {
        stream_.close();
    }

    io_context& context() const noexcept
    {
        return stream_.context();
    }
};

// A connection a server handler took over with tunnel_ownership::owned: the transport, moved out of the server, and
// the bytes the server had read past the request head, replayed first.
template <class Transport>
class owned_connection
{
    struct state
    {
        state(Transport&& transport, std::string&& buffered)
            : stream(std::move(transport))
            , pending(std::move(buffered))
            , raw(stream, pending)
        {
        }

        state(const state&) = delete;
        state& operator=(const state&) = delete;
        ~state() = default;

        Transport stream;
        std::string pending;
        raw_connection<Transport> raw;
    };

    std::unique_ptr<state> state_;
    friend struct pace::relay_access;
    friend class http::tunnel;
    using relay_socket_opt_in = relay_access::socket_opt_in;

    tcp::stream* relay_socket(bool reading) noexcept
    {
        return state_->raw.relay_socket(reading);
    }

public:
    owned_connection(Transport&& stream, std::string&& pending)
        : state_(std::make_unique<state>(std::move(stream), std::move(pending)))
    {
    }

    task<std::size_t> read_some(std::span<std::byte> bytes)
    {
        return state_->raw.read_some(bytes);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return state_->raw.write_all(bytes);
    }

    task<void> shutdown_write()
    {
        return state_->raw.shutdown_write();
    }

    void close() noexcept
    {
        state_->raw.close();
    }

    io_context& context() const noexcept
    {
        return state_->raw.context();
    }
};

} // namespace pace::http1
