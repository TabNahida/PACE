#pragma once
#include <pace/quic/connection.hpp>

namespace pace::quic
{
// Internal: lets a multiplexed protocol (HTTP/3) wake a connection's driver task.
struct quic_driver
{
    template <class Handle>
    static task<void> wait_events(Handle& handle)
    {
        return handle.wait_events();
    }

    template <class Stream>
    static auto pending_write_bytes(const Stream& s)
    {
        return s.pending_write_bytes();
    }

    template <class Stream>
    static bool is_reset(const Stream& s) noexcept
    {
        return s.is_reset();
    }

    template <class Stream>
    static auto try_read(Stream& s, std::span<std::byte> bytes, bool defer_credit = false)
    {
        return s.try_read(bytes, defer_credit);
    }

    template <class Stream>
    static void credit(Stream& s, std::size_t bytes)
    {
        s.credit(bytes);
    }

    template <class Stream>
    static auto try_write(Stream& s, std::span<const std::byte> bytes)
    {
        return s.try_write(bytes);
    }

    template <class Connection>
    static auto server_name(const Connection& c)
    {
        return c.server_name();
    }

#ifdef PACE_HAS_NATIVE_TLS
    static std::string_view server_name(const tls::handshake13& handshake)
    {
        return handshake.received_server_name();
    }
#endif

    template <class Connection>
    static auto try_open_stream(Connection& c, stream_type type = stream_type::bidirectional)
    {
        return c.try_open_stream(type);
    }

    template <class Connection>
    static auto try_accept_stream(Connection& c)
    {
        return c.try_accept_stream();
    }

#ifdef PACE_QUIC_NATIVE
    static auto accept(native::listener& l)
    {
        return l.accept_connection(std::chrono::seconds(10));
    }

    static void wake(native::connection&);
#else
    static auto accept(listener& l)
    {
        return l.accept();
    }

    static void wake(connection&);
#endif
};
} // namespace pace::quic
