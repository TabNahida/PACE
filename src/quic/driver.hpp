#pragma once
#include <pace/quic/connection.hpp>

namespace pace::quic
{
// Internal transport operations for multiplexed application protocols.
struct quic_driver
{
    static task<connection> dial(
        io_context& io,
        const tls::config& settings,
        const udp::endpoint& peer,
        const std::string& name,
        const transport_options& options = {}
    )
    {
        return quic::connect(io, settings, peer, name, std::chrono::seconds(10), options);
    }

    static task<void> wait_events(native::connection& handle)
    {
        return handle.wait_events();
    }

    static task<void> wait_events(stream& handle)
    {
        return handle.wait_events();
    }

    static auto pending_write_bytes(const stream& s)
    {
        return s.pending_write_bytes();
    }

    static auto peer_reset(const stream& s) noexcept
    {
        return s.peer_reset();
    }

    static auto peer_stop(const stream& s) noexcept
    {
        return s.peer_stop();
    }

    static bool send_complete(const stream& s) noexcept
    {
        return s.send_complete();
    }

    static bool stop_read(stream& s, std::uint64_t code)
    {
        return s.stop_read(code);
    }

    static std::uint64_t peer_bidi_limit(const native::connection& c)
    {
        return c.peer_bidi_limit();
    }

    static std::uint64_t outgoing_bidi_credit(const native::connection& c)
    {
        return c.outgoing_bidi_credit();
    }

    static auto try_read(stream& s, std::span<std::byte> bytes, bool defer_credit = false)
    {
        return s.try_read(bytes, defer_credit);
    }

    static void credit(stream& s, std::size_t bytes)
    {
        s.credit(bytes);
    }

    static auto try_write(stream& s, std::span<const std::byte> bytes)
    {
        return s.try_write(bytes);
    }

    static auto server_name(const native::connection& c)
    {
        return c.server_name();
    }

    static std::string_view server_name(const tls::handshake13& handshake)
    {
        return handshake.received_server_name();
    }

    static auto try_open_stream(native::connection& c, stream_type type = stream_type::bidirectional)
    {
        return c.try_open_stream(type);
    }

    static auto try_accept_stream(native::connection& c)
    {
        return c.try_accept_stream();
    }

    static bool datagrams_negotiated(const native::connection& c) noexcept
    {
        return c.datagrams_negotiated();
    }

    static std::size_t max_receive_datagram_size(const native::connection& c) noexcept
    {
        return c.max_receive_datagram_size();
    }

    static std::size_t max_send_datagram_size(const native::connection& c) noexcept
    {
        return c.max_send_datagram_size();
    }

    static auto try_receive_datagram(native::connection& c)
    {
        return c.try_receive_datagram();
    }

    static void wake(native::connection&);

    static auto accept(native::listener& listener)
    {
        return listener.accept_connection(std::chrono::seconds(10));
    }

    static void limit_initial_streams(native::listener&, std::uint64_t bidi, std::uint64_t uni);
};
} // namespace pace::quic
