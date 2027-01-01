#include "quic/driver.hpp"
#include "quic/transport/engine.hpp"

namespace pace::quic::detail
{

namespace
{
// Keep scans of completed inputs on the stream's end flags. The receive buffer
// and connection may be cold while the response is still being acknowledged.
driver::input_status end_signals(const stream_buffer& s) noexcept
{
    const bool reset = s.peer_reset.has_value();
    const bool stop = s.peer_stop.has_value();
    return {reset || stop, false, s.fin_acked};
}
} // namespace

std::uint64_t driver::signal_limit(const connection_base& handle) noexcept
{
    return handle.state_->signalled_end;
}

driver::signal_watch driver::watch_signals(const stream& handle) noexcept
{
    return {handle.state_->data.get()};
}

driver::input_status driver::inspect_signals(const stream& handle) noexcept
{
    return end_signals(*handle.state_->data);
}

driver::input_status driver::inspect_input(const stream& handle)
{
    const auto& state = *handle.state_;
    const auto& s = *state.data;
    auto status = inspect_signals(handle);
    status.readable = s.final_size.has_value() || !s.ready.empty() || s.reset || s.read_stopped || s.receive_reset
                      || !state.owner->open || !state.owner->owner->live();
    return status;
}

bool driver::try_read_chunk(stream& s, std::span<std::byte> scratch, stream_input& chunk)
{
    guard operation(s.state_->reading);
    return read_stream(*s.state_, scratch, true, &chunk).has_value();
}

bool driver::fits_stream_pair(const stream& handle, std::size_t payload) noexcept
{
    const auto& c = *handle.state_->owner;
    // Reserve space for the packet header and two maximum-width STREAM headers.
    return c.paths.empty() && payload <= (c.pmtu.current - short_header_budget) / 2 - stream_frame_budget;
}

bool driver::defer_bulk_write(const stream& handle)
{
    const auto& state = *handle.state_;
    const auto& s = *state.data;
    // Always leave a ready prefix for the packet writer. Large frames can
    // reach the byte threshold while half the slots are still free.
    if (s.ready_frames < stream_buffer::ready_limit / 2 || s.finish || s.send_reset)
    {
        return false;
    }
    state.check();
    const auto& c = *state.owner;
    // Small packets still need a second batch. On paths that can cover the
    // window in one batch, count bytes queued or in flight for this stream.
    const auto window = c.owner->config->stream_window;
    const bool large_batch = c.pmtu.current * stream_buffer::ready_limit >= window && s.unsettled >= window / 2;
    if (!large_batch && (!s.backlog || s.backlog->size() < stream_buffer::ready_limit))
    {
        return false;
    }
    // Count only local pressure. If credit is exhausted, report the real
    // flow-control stall so that the driver keeps its peer timeout.
    const auto flight = c.in_flight();
    return c.paths.empty() && c.buffered_send > flight && c.buffered_send - flight >= window
           && state.write_capacity() != 0;
}

driver::write_budget driver::bulk_write_capacity(const stream& handle) noexcept
{
    const auto& state = *handle.state_;
    const auto& c = *state.owner;
    // The stream can grow a backlog during the write. Stay below the
    // connection-wide deferral threshold even if the first slice is ready.
    const auto window = c.owner->config->stream_window;
    const auto queued = c.buffered_send - std::min(c.buffered_send, c.in_flight());
    if (queued >= window)
    {
        return {0, false};
    }
    const auto credit = state.write_capacity();
    return {std::min(window - queued, credit), credit <= window - queued};
}

driver::write_retry driver::retry_status(const stream& handle)
{
    const auto& state = *handle.state_;
    state.check();
    const auto& s = *state.data;
    const auto& c = *state.owner;
    const bool stream_full = s.total == s.send_limit;
    const bool connection_full = c.total_sent == c.remote.max_data;
    // Keep error handling and the first BLOCKED frame at each new limit in
    // write_stream. A local send-buffer limit alone is not a peer stall.
    if (s.send_reset || s.finish || state.write_capacity() || (stream_full && s.blocked_at != s.send_limit)
        || (connection_full && c.blocked_at != c.remote.max_data))
    {
        return write_retry::ready;
    }
    if (!stream_full && !connection_full)
    {
        return write_retry::queue_limited;
    }
    if (stream_full && !connection_full && c.buffered_send < c.owner->config->connection_window)
    {
        return write_retry::stream_limited;
    }
    return write_retry::blocked;
}

std::size_t driver::try_write(
    stream& s,
    bytes first,
    bytes second,
    bool fin,
    const std::shared_ptr<const std::string>* backing
)
{
    guard operation(s.state_->writing);
    return write_stream(*s.state_, first, second, fin, backing);
}
} // namespace pace::quic::detail

namespace pace::quic
{
using namespace detail;

stream::stream(std::shared_ptr<stream_state> state)
    : state_(std::move(state))
    , context_(&engine_of(*state_->owner).io)
{
}

void detail::driver::park(stream& s) noexcept
{
    if (s.state_)
    {
        s.state_->data->parked = true;
        s.state_.reset();
    }
}

stream::stream(stream&&) noexcept = default;
stream& stream::operator=(stream&&) noexcept = default;
stream::~stream() = default;

std::uint64_t stream::id() const noexcept
{
    return state_ ? state_->data->id : 0;
}

bool stream::is_unidirectional() const noexcept
{
    return (id() & 2) != 0;
}

bool stream::is_local() const noexcept
{
    return state_ && (id() & 1) == state_->owner->server();
}

io_context& stream::context() const noexcept
{
    return *context_;
}

bool stream::received_early_data() const noexcept
{
    return state_ && state_->data->early;
}

std::optional<std::uint64_t> stream::peer_reset() const noexcept
{
    return state_ ? state_->data->peer_reset : std::nullopt;
}

std::optional<std::uint64_t> stream::peer_stop() const noexcept
{
    return state_ ? state_->data->peer_stop : std::nullopt;
}

bool stream::send_complete() const noexcept
{
    return state_ && state_->data->fin_acked;
}

void stream::stop_sending(std::uint64_t application_error)
{
    if (!state_)
    {
        throw std::logic_error("QUIC stream stop_sending on a moved-from stream");
    }
    if (is_unidirectional() && is_local())
    {
        throw std::logic_error("cannot stop receiving on a send-only QUIC stream");
    }
    const auto& s = *state_->data;
    // The public operation preserves buffered data after FIN and any reliable prefix of RESET_STREAM_AT.
    // HTTP/3 can still discard that data explicitly through the internal stop_read().
    if (!s.final_size && !s.read_stopped && !s.reset)
    {
        (void)stop_read(application_error);
    }
}

bool stream::stop_read(std::uint64_t application_error)
{
    state_->check();
    auto& s = *state_->data;
    auto& c = *state_->owner;
    if (!s.final_size)
    {
        c.enqueue(kind::application, wire::encode(wire::stop_sending_frame{s.id, application_error}));
    }
    s.read_stopped = true;
    s.clear_receive();
    c.consumed(s, s.highest - s.window.consumed);
    c.notify();
    return true;
}

std::optional<std::size_t> stream::try_read(std::span<std::byte> buffer, bool defer_credit)
{
    guard operation(state_->reading);
    return read_stream(*state_, buffer, defer_credit);
}

void stream::credit(std::size_t bytes)
{
    auto& s = *state_->data;
    if (!s.reset && !s.receive_reset && !s.read_stopped)
    {
        state_->owner->consumed(s, bytes);
    }
}

std::size_t stream::try_write(std::span<const std::byte> bytes)
{
    guard operation(state_->writing);
    return write_stream(*state_, bytes);
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    auto state = state_;
    guard operation(state->reading);
    for (;;)
    {
        if (auto n = read_stream(*state, buffer))
        {
            co_return *n;
        }
        co_await io_of(*state->owner).events.wait();
    }
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    auto state = state_;
    guard operation(state->writing);
    while (!bytes.empty())
    {
        auto n = write_stream(*state, bytes);
        bytes = bytes.subspan(n);
        if (!n)
        {
            co_await io_of(*state->owner).events.wait();
        }
    }
}

task<void> stream::wait_events()
{
    auto state = state_;
    state->check();
    co_await io_of(*state->owner).events.wait();
    state->check();
}

// Out of line: GCC 16 cannot read inline coroutine bodies back from the pace.quic module.
task<void> stream::drain()
{
    return drain_to(0);
}

task<void> stream::drain_to(std::uint64_t max_pending)
{
    auto state = state_;
    state->check();
    auto& c = *state->owner;
#if defined(__linux__)
    // Draining an isolated write provides a natural end to its batch. Submit it before sleeping
    // for the peer's ACK. Larger queues and shared listener sockets can still combine writers.
    auto& owner = engine_of(c);
    if (c.queued && !state->data->send_reset && !c.log && owner.connection_count == 1
        && engine::binding(*c.primary_port()).native_udp && !c.primary_port()->writing
        && c.space(kind::application).pending.size() == 1
        && state->data->total - state->data->acknowledged > max_pending && owner.on_host())
    {
        c.queued = false;
        try
        {
            owner.flush(c);
            c.notify();
        }
        catch (...)
        {
            c.fail(std::current_exception());
        }
    }
#endif
    for (;;)
    {
        state->check();
        if (state->data->send_reset)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (state->data->total - state->data->acknowledged <= max_pending)
        {
            co_return;
        }
        co_await io_of(c).events.wait();
    }
}

std::uint64_t stream::pending_write_bytes() const
{
    state_->check();
    if (state_->data->send_reset)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    return state_->data->total - state_->data->acknowledged;
}

void stream::finish_write()
{
    guard operation(state_->writing);
    state_->check();
    if (is_unidirectional() && !is_local())
    {
        throw std::logic_error("cannot finish receive-only QUIC stream");
    }
    if (state_->data->send_reset)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (!state_->data->finish)
    {
        state_->owner->send_stream(state_->data, {}, true);
    }
}

task<void> stream::shutdown_write()
{
    finish_write();
    co_return;
}

void stream::close() noexcept
{
    reset();
}

void stream::reset(std::uint64_t application_error) noexcept
{
    if (!state_ || state_->data->reset)
    {
        return;
    }
    auto& c = *state_->owner;
    auto& s = *state_->data;
    s.reset = true;
    // A RESET_STREAM_AT still delivering data is lowered to nothing.
    const bool announced = s.send_reset && !s.reliable_size;
    s.clear_receive();
    try
    {
        if (c.open)
        {
            // A stream whose data and FIN were all acknowledged has nothing left to reset (RFC 9000, Section 3.1),
            // and one already reset, in answer to STOP_SENDING, has said so.
            const bool delivered = s.fin_acked && s.acknowledged == s.total;
            if ((!is_unidirectional() || is_local()) && !delivered && !announced)
            {
                // No STREAM frame follows RESET_STREAM, not even a retransmission (RFC 9000, Section 3.3). This
                // also returns the stream's share of the connection's send buffer.
                c.reset_sending(s, application_error, 0);
            }
            s.send_reset = true;
            c.note_end_signal(s);
            if (!s.read_stopped && (!is_unidirectional() || !is_local()))
            {
                c.enqueue(kind::application, wire::encode(wire::stop_sending_frame{id(), application_error}));
            }
            c.consumed(s, s.highest - s.window.consumed);
        }
    }
    catch (...)
    {
        c.fail(std::current_exception());
    }
    c.notify();
}

void stream::reset_at(std::uint64_t application_error, std::uint64_t reliable_size)
{
    if (!state_)
    {
        throw std::logic_error("QUIC stream reset_at on a moved-from stream");
    }
    auto& c = *state_->owner;
    auto& s = *state_->data;
    if (is_unidirectional() && !is_local())
    {
        throw std::logic_error("cannot reset the receive-only side of a QUIC stream");
    }
    if (reliable_size > s.total)
    {
        throw std::invalid_argument("QUIC reliable size beyond the bytes written");
    }
    if (reliable_size && !c.remote.reset_stream_at)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    // Nothing is left to reset once data and FIN were all acknowledged (RFC 9000, Section 3.1).
    if (s.reset || !c.open || (s.fin_acked && s.acknowledged == s.total))
    {
        return;
    }
    try
    {
        c.reset_sending(s, application_error, reliable_size);
    }
    catch (...)
    {
        c.fail(std::current_exception());
    }
    c.notify();
}
} // namespace pace::quic
