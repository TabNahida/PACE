#pragma once
#include <pace/quic/connection.hpp>

namespace pace::quic
{
// Internal transport operations for multiplexed application protocols.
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
    static auto peer_reset(const Stream& s) noexcept
    {
        return s.peer_reset();
    }

    template <class Stream>
    static auto peer_stop(const Stream& s) noexcept
    {
        return s.peer_stop();
    }

    template <class Stream>
    static bool send_complete(const Stream& s) noexcept
    {
        return s.send_complete();
    }

    template <class Stream>
    static bool stop_read(Stream& s, std::uint64_t code)
    {
        return s.stop_read(code);
    }

    template <class Connection>
    static std::uint64_t peer_bidi_limit(const Connection& c)
    {
        return c.peer_bidi_limit();
    }

    template <class Connection>
    static bool close_gracefully(Connection& c, std::uint64_t code)
    {
        return c.close_gracefully(code);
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

    template <class Connection>
    static bool datagrams_negotiated(const Connection& c) noexcept
    {
        return c.datagrams_negotiated();
    }

    template <class Connection>
    static std::size_t max_receive_datagram_size(const Connection& c) noexcept
    {
        return c.max_receive_datagram_size();
    }

    template <class Connection>
    static auto try_receive_datagram(Connection& c)
    {
        return c.try_receive_datagram();
    }

#ifndef PACE_QUIC_NATIVE
    template <class Connection>
    static auto observed_peer(const Connection& c)
    {
        return c.observed_peer();
    }

    template <class Connection>
    static auto bound_endpoint(const Connection& c)
    {
        return c.bound_endpoint();
    }

    template <class Connection>
    static void limit_udp_payload(Connection& c, std::size_t size)
    {
        c.limit_udp_payload(size);
    }
#endif

#ifdef PACE_QUIC_NATIVE
    static auto accept(native::listener& l)
    {
        return l.accept_connection(std::chrono::seconds(10));
    }

    static void wake(native::connection&);
    static void limit_initial_streams(native::context&, std::uint64_t bidi, std::uint64_t uni);
#else
    static auto accept(listener& l)
    {
        return l.accept();
    }

    static void wake(connection&);
#endif
};
} // namespace pace::quic
