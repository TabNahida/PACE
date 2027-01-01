#pragma once
#include <pace/quic/connection.hpp>
#include "quic/core/stream_chunk.hpp"
#include "quic/core/stream_signals.hpp"

namespace pace::quic::detail
{
// Internal transport operations for multiplexed application protocols.
struct driver
{
    // The largest TLS handshake message, header included, to buffer from the peer when it starts with `type`.
    static std::size_t peer_message_limit(const tls::handshake13& engine, unsigned type) noexcept
    {
        return engine.peer_message_limit(type);
    }

    static task<connection> dial(
        io_context& io,
        const tls::config& settings,
        const udp::endpoint& peer,
        const std::string& name,
        const transport_options& options = {}
    )
    {
        return quic::connect(io, settings, peer, name, options);
    }

    static task<void> wait_events(connection_base& handle)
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

    static std::uint64_t peer_bidi_limit(const connection_base& c)
    {
        return c.peer_bidi_limit();
    }

    static std::uint64_t outgoing_bidi_credit(const connection_base& c)
    {
        return c.outgoing_bidi_credit();
    }

    static auto try_read(stream& s, std::span<std::byte> bytes, bool defer_credit = false)
    {
        return s.try_read(bytes, defer_credit);
    }

    // Drivers may receive a whole owned chunk or a view into scratch for a partial read or a short
    // final chunk. Return credit separately after consuming the bytes.
    using stream_input = stream_chunk;

    struct input_status
    {
        // Only fetch the error codes on the uncommon peer_reset / peer_stop path.
        bool reset_or_stop{};
        bool readable{};
        // Acknowledgement of our FIN can precede that of earlier STREAM bytes.
        bool write_fin_acked{};
    };

    // Drivers that have finished reading still need peer signals and send acknowledgements.
    // inspect_signals leaves readable false even when data is buffered.
    static input_status inspect_signals(const stream&) noexcept;
    static input_status inspect_input(const stream&);

    // A non-owning view of the end signals, valid only while the stream stays
    // attached. A missing view must always fall back to inspecting the stream.
    struct signal_watch
    {
        const stream_end_flags* data = nullptr;

        bool quiet() const noexcept
        {
            return data && !data->fin_acked && !data->send_reset && !data->receive_reset;
        }
    };

    // End flags cannot be set on stream IDs at or above this limit.
    // Query on the owning reactor immediately before examining a run.
    static std::uint64_t signal_limit(const connection_base&) noexcept;
    static signal_watch watch_signals(const stream&) noexcept;

    static bool try_read_chunk(stream&, std::span<std::byte> scratch, stream_input&);

    static void credit(stream& s, std::size_t bytes)
    {
        s.credit(bytes);
    }

    static auto try_write(stream& s, std::span<const std::byte> bytes)
    {
        return s.try_write(bytes);
    }

    // A sizing hint for buffered replies. Packet construction still honours the current path on every send.
    static bool fits_stream_pair(const stream&, std::size_t payload) noexcept;

    // True only when another bulk write has credit but can stay in the
    // application until the queued STREAM frames make progress.
    static bool defer_bulk_write(const stream&);

    // Bytes that can be offered together without crossing either a credit
    // boundary or the point where a bulk producer must recheck the queue.
    struct write_budget
    {
        std::uint64_t bytes;
        // The next slice would stop partway even without local queue pressure.
        bool credit_limited;
    };

    static write_budget bulk_write_capacity(const stream&) noexcept;

    // Recheck a nonempty write that was refused, without rescheduling it in
    // the HTTP/3 priority queue until QUIC can make progress.
    enum class write_retry
    {
        ready,
        blocked,
        stream_limited,
        queue_limited
    };
    static write_retry retry_status(const stream&);

    // Queue consecutive slices of one stream. Only the second slice can
    // have immutable backing, which must own its full extent. Attach FIN
    // only after a complete write.
    static std::size_t try_write(
        stream&,
        std::span<const std::byte> first,
        std::span<const std::byte> second,
        bool fin,
        const std::shared_ptr<const std::string>* backing = nullptr
    );

    static auto server_name(const connection_base& c)
    {
        return c.server_name();
    }

    static std::string_view server_name(const tls::handshake13& handshake)
    {
        return handshake.server_name();
    }

    static auto try_open_stream(connection_base& c, stream_type type = stream_type::bidirectional)
    {
        return c.try_open_stream(type);
    }

    static auto try_accept_stream(connection_base& c)
    {
        return c.try_accept_stream();
    }

    static bool datagrams_negotiated(const connection_base& c) noexcept
    {
        return c.datagrams_negotiated();
    }

    static std::size_t max_receive_datagram_size(const connection_base& c) noexcept
    {
        return c.max_receive_datagram_size();
    }

    static std::size_t max_send_datagram_size(const connection_base& c) noexcept
    {
        return c.max_send_datagram_size();
    }

    static auto try_receive_datagram(connection_base& c)
    {
        return c.try_receive_datagram();
    }

    static void wake(connection_base&);

    // Releases the handle without ending the stream: no RESET_STREAM or STOP_SENDING, and what arrives on it later is
    // discarded. For streams that must stay open as long as the connection, as HTTP/3's critical streams after a
    // handoff do, whoever holds the connection.
    static void park(stream&) noexcept;

    // close() only queues the CONNECTION_CLOSE. If the context stops before its socket writer runs, it never leaves
    // and the peer waits for its idle timeout. A one-shot call that owns its connection, and so may be the last work
    // on its context, therefore awaits one of these before it completes.
    //
    // Waits until a CONNECTION_CLOSE this connection queued, if any, has been handed to the socket: at most a short
    // protocol linger, regardless of the caller's cancellation. io_context::stop() still ends the wait, by throwing.
    static task<void> flush_close(connection_base&);

    // close(application_error), then flush_close().
    static task<void> close_flushed(connection_base& c, std::uint64_t application_error)
    {
        c.close(application_error);
        co_await flush_close(c);
    }

    static auto accept(listener_base& listener)
    {
        return listener.accept_connection();
    }

    static void limit_initial_streams(listener_base&, std::uint64_t bidi, std::uint64_t uni);
};
} // namespace pace::quic::detail
