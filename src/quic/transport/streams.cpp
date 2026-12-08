#include "quic/driver.hpp"
#include "quic/transport/state.hpp"

#include <cstring>
#include <iterator>
#include <limits>
#include <ranges>

namespace pace::quic::detail
{
void assembler::insert(std::uint64_t offset, bytes data)
{
    const auto end = offset + data.size();
    if (end <= next || data.empty())
    {
        return;
    }
    // Insert only uncovered intervals. Duplicate fragments never inflate the receive buffer.
    auto pos = std::max(next, offset);
    auto it = parts.lower_bound(pos);
    if (it != parts.begin())
    {
        auto prev = std::prev(it);
        pos = std::max(pos, prev->first + prev->second.size());
    }
    while (pos < end)
    {
        const auto stop = it == parts.end() ? end : std::min(end, it->first);
        if (pos < stop)
        {
            auto gap = data.subspan(static_cast<std::size_t>(pos - offset), static_cast<std::size_t>(stop - pos));
            if (auto prev = it == parts.begin() ? parts.end() : std::prev(it);
                prev != parts.end() && prev->first + prev->second.size() == pos)
            {
                wire::append(prev->second, gap);
            }
            else
            {
                if ((shared ? *shared : parts.size()) >= limit)
                {
                    throw wire::error(error, "too many noncontiguous QUIC fragments");
                }
                parts.emplace_hint(it, pos, buffer(gap.begin(), gap.end()));
                if (shared)
                {
                    ++*shared;
                }
            }
            pos = stop;
        }
        if (pos < end)
        {
            pos = std::max(pos, it->first + it->second.size());
            ++it;
        }
    }
}

buffer assembler::pop()
{
    auto it = parts.begin();
    if (it == parts.end() || it->first != next)
    {
        return {};
    }
    auto data = std::move(it->second);
    parts.erase(it);
    if (shared)
    {
        --*shared;
    }
    next += data.size();
    return data;
}

void assembler::clear()
{
    if (shared)
    {
        *shared -= parts.size();
    }
    parts.clear();
}

void stream_buffer::push_ready(buffer part)
{
    if (ready.empty())
    {
        ready = std::move(part);
        return;
    }
    // Keep the first fragment allocation, then pack adjacent unread bytes into bounded chunks.
    // When two chunks cannot be merged, their combined length exceeds the chunk size.
    constexpr std::size_t chunk_size = 4096;
    auto& tail = later && !later->empty() ? later->back() : ready;
    if (tail.size() <= chunk_size && part.size() <= chunk_size - tail.size())
    {
        const auto size = tail.size() + part.size();
        if (size > tail.capacity())
        {
            tail.reserve(std::min(chunk_size, std::max(size, 2 * tail.capacity())));
        }
        tail.insert(tail.end(), part.begin(), part.end());
        return;
    }
    if (!later)
    {
        later.emplace();
    }
    later->push_back(std::move(part));
}

void stream_buffer::pop_ready()
{
    if (later && !later->empty())
    {
        ready = std::move(later->front());
        later->pop_front();
    }
    else
    {
        ready = buffer{};
    }
}

void stream_buffer::clear_receive()
{
    ready = buffer{};
    later.reset();
    position = 0;
    fragments.clear();
}

bool receive_window::advance(std::uint64_t amount, micros rtt, std::uint64_t cap)
{
    consumed += amount;
    if (limit - consumed > size / 2)
    {
        return false;
    }
    const auto now = clock::now();
    if (now - updated < 2 * rtt)
    {
        size = std::min(cap, size * 2);
    }
    updated = now;
    limit = std::min(wire::maximum, consumed + size);
    return true;
}

bool receive_window::release_credit(std::uint64_t blocked_limit)
{
    // A blocked sender can use credit we would normally batch until half the
    // receive window has been consumed. Preserve the configured buffer bound.
    const auto available = std::min(wire::maximum, consumed + size);
    if (blocked_limit != limit || available <= limit)
    {
        return false;
    }
    limit = available;
    return true;
}

buffer control(std::initializer_list<std::uint64_t> fields)
{
    buffer result;
    for (auto value : fields)
    {
        wire::varint(result, value);
    }
    return result;
}

void connection_state::advertise_stream_credit(bool uni, bool blocked)
{
    auto& limit = uni ? local.max_uni : local.max_bidi;
    auto& released = released_slots[uni];
    const auto initial = uni ? owner->config->initial_uni_streams : owner->config->initial_bidi_streams;
    if (released && (blocked || limit - peer_opened[uni] <= initial / 2))
    {
        const auto next = limit + released;
        enqueue(kind::application, control({uni ? 0x13U : 0x12U, next}));
        limit = next;
        released = 0;
    }
}

std::shared_ptr<stream_buffer> connection_state::stream_for(std::uint64_t id, bool sending)
{
    if (auto it = streams.find(id); it != streams.end())
    {
        return it->second;
    }
    const bool uni = (id & 2) != 0;
    const bool ours = (id & 1) == server();
    const auto ordinal = id / 4;
    if (ours && ordinal >= opened[uni])
    {
        throw wire::error(5, "unopened local QUIC stream");
    }
    if (!ours && ordinal >= (uni ? local.max_uni : local.max_bidi))
    {
        throw wire::error(4, "QUIC stream limit exceeded");
    }
    if (!ours && ordinal + 1 > peer_opened[uni])
    {
        // Opening a higher numbered stream also opens the intervening streams of the same type.
        peer_opened[uni] = ordinal + 1;
        advertise_stream_credit(uni);
    }
    auto stream = std::allocate_shared<stream_buffer>(send_allocator<stream_buffer>{});
    stream->id = id;
    stream->fragments.shared = stream_fragments;
    stream->fragments.limit = max_stream_fragments;
    stream->send_limit = uni ? remote.uni : ours ? remote.bidi_remote : remote.bidi_local;
    streams.emplace(id, stream);
    if (!ours && !sending)
    {
        incoming.push_back(stream);
        stream->announced = true;
    }
    return stream;
}

std::shared_ptr<stream_buffer> connection_state::new_stream(stream_type type)
{
    if (type != stream_type::unidirectional && type != stream_type::bidirectional)
    {
        throw std::invalid_argument("invalid QUIC stream type");
    }
    const bool uni = type == stream_type::unidirectional;
    const auto limit = uni ? remote.max_uni : remote.max_bidi;
    if (opened[uni] >= limit)
    {
        if (streams_blocked_at[uni] != limit)
        {
            enqueue(kind::application, control({uni ? 0x17U : 0x16U, limit}));
            streams_blocked_at[uni] = limit;
        }
        return {};
    }
    const auto id = 4 * opened[uni]++ + (uni ? 2 : 0) + static_cast<unsigned>(server());
    return stream_for(id, true);
}

void connection_state::stream_frame(const wire::frame& f, bool early, buffer* single_frame)
{
    const bool ours = (f.id & 1) == server();
    if ((f.id & 2) && ours)
    {
        throw wire::error(5, "peer wrote to a send-only QUIC stream");
    }
    auto s = stream_for(f.id);
    if (!ours && !s->announced)
    {
        incoming.push_back(s);
        s->announced = true;
    }
    const auto end = f.offset + f.data.size();
    if ((s->final_size && (end > *s->final_size || ((f.fin || f.type == 4) && end != *s->final_size)))
        || ((f.fin || f.type == 4) && end < s->highest))
    {
        throw wire::error(6, "inconsistent QUIC final size");
    }
    const auto delta = end - std::min(end, s->highest);
    if (end > s->window.limit || delta > window.limit - total_received)
    {
        throw wire::error(3, "QUIC receive credit exceeded");
    }
    // QUIC tickets advertise an unlimited max_early_data_size: 0-RTT is bounded only by the
    // remembered flow-control limits checked above (RFC 9001, Section 4.6.1).
    if (early)
    {
        s->early = true;
    }
    s->highest = std::max(s->highest, end);
    total_received += delta;
    if (f.fin || f.type == 4)
    {
        s->final_size = end;
    }
    if (f.type == 4)
    {
        // Reads fail from now on and the credit returns to the connection below, so the
        // unread payload must not stay resident until the application drops its handle.
        s->receive_reset = true;
        if (!s->peer_reset)
        {
            s->peer_reset = f.value;
        }
        s->clear_receive();
    }
    if (s->reset || s->receive_reset || s->read_stopped || s->released)
    {
        consumed(*s, s->highest - s->window.consumed);
        return;
    }
    auto& fragments = s->fragments;
    if (f.offset == fragments.next && fragments.parts.empty() && !f.data.empty()
        && (fragments.shared ? *fragments.shared : 0) < fragments.limit)
    {
        // The fragment can be delivered immediately, without allocating an interval in the reassembly map.
        // A final STREAM frame owns the packet's last bytes. Retain its allocation when header overhead
        // is small and there is no older unread chunk. Only the stream bytes count as delivered.
        constexpr std::size_t max_overhead = 64;
        if (single_frame && s->ready.empty() && f.data.size() >= max_overhead
            && single_frame->capacity() - f.data.size() <= max_overhead)
        {
            s->position = single_frame->size() - f.data.size();
            s->ready = std::move(*single_frame);
        }
        else
        {
            s->push_ready(buffer(f.data.begin(), f.data.end()));
        }
        fragments.next = end;
        return;
    }
    fragments.insert(f.offset, f.data);
    for (auto part = s->fragments.pop(); !part.empty(); part = s->fragments.pop())
    {
        s->push_ready(std::move(part));
    }
}

void connection_state::consumed(stream_buffer& s, std::uint64_t n)
{
    if (s.window.advance(n, srtt, 4 * stream_window) && !s.final_size)
    {
        enqueue(kind::application, control({0x11, s.id, s.window.limit}));
    }
    if (window.advance(n, srtt, 4 * connection_window))
    {
        enqueue(kind::application, control({0x10, window.limit}));
    }
    const bool uni = (s.id & 2) != 0;
    const bool ours = (s.id & 1) == server();
    const bool receive_complete = (uni && ours) || s.final_size.has_value();
    const bool send_complete = (uni && !ours) || s.send_reset || (s.fin_acked && s.acknowledged == s.total);
    if (!s.released || !receive_complete || !send_complete || !streams.contains(s.id))
    {
        return;
    }
    if (!ours)
    {
        const auto limit = uni ? local.max_uni : local.max_bidi;
        if (limit + released_slots[uni] < (std::uint64_t{1} << 60))
        {
            ++released_slots[uni];
            advertise_stream_credit(uni);
        }
    }
    // Coalesce closed IDs by initiator and direction, so late retransmissions cannot reopen streams.
    insert_number(closed_streams[s.id % 4], s.id / 4);
    streams.erase(s.id);
}

bool connection_state::stream_closed(std::uint64_t id) const
{
    const auto& ranges = closed_streams[id % 4];
    auto it = ranges.upper_bound(id / 4);
    return it != ranges.begin() && std::prev(it)->second >= id / 4;
}

void connection_state::release(stream_buffer& s)
{
    s.released = true;
    const bool uni = (s.id & 2) != 0;
    const bool ours = (s.id & 1) == server();
    if (!s.finish && !s.send_reset && (!uni || ours))
    {
        s.send_reset = true;
        // RFC 9000, Section 3.3: no STREAM frame follows RESET_STREAM, not even a retransmission.
        abandon_output(s);
        enqueue(kind::application, control({4, s.id, 0, s.total}));
    }
    if (!s.final_size && !s.reset && !s.read_stopped && (!uni || !ours))
    {
        enqueue(kind::application, control({5, s.id, 0}));
    }
    s.clear_receive();
    consumed(s, s.highest - s.window.consumed);
}

void stream_buffer::acknowledge(std::uint64_t offset, std::size_t length)
{
    if (!length)
    {
        return;
    }
    // A transmission is reported once, even if its packet was retransmitted. Merge adjacent
    // acknowledged byte ranges before advancing the contiguous frontier exposed to HTTP/3.
    auto end = offset + length;
    auto next = acknowledged_ranges.lower_bound(offset);
    if (next != acknowledged_ranges.end() && next->first == end)
    {
        end = next->second;
        next = acknowledged_ranges.erase(next);
    }
    if (offset == acknowledged)
    {
        acknowledged = end;
        return;
    }
    if (next != acknowledged_ranges.begin())
    {
        auto previous = std::prev(next);
        if (previous->second == offset)
        {
            previous->second = end;
            return;
        }
    }
    acknowledged_ranges.emplace_hint(next, offset, end);
}

namespace
{
struct stream_buffers
{
    static constexpr std::size_t largest = 2048;
    std::array<buffer, 128> unused{};
    std::size_t count{};
};

stream_buffers& frame_buffers()
{
    static thread_local stream_buffers buffers;
    return buffers;
}

buffer stream_payload(std::uint64_t id, std::uint64_t offset, bytes data, bool fin, bytes tail = {})
{
    buffer payload;
    const auto capacity = stream_frame_budget + data.size() + tail.size();
    auto& buffers = frame_buffers();
    if (capacity <= stream_buffers::largest && buffers.count)
    {
        payload = std::move(buffers.unused[--buffers.count]);
    }
    payload.reserve(capacity);
    wire::varint(payload, fin ? 15U : 14U);
    wire::varint(payload, id);
    wire::varint(payload, offset);
    wire::varint(payload, data.size() + tail.size());
    wire::append(payload, data);
    if (!tail.empty())
    {
        wire::append(payload, tail);
    }
    return payload;
}
} // namespace

void connection_state::settle(const item& content)
{
    if (!content || std::exchange(content->done, true))
    {
        return;
    }
    for (const auto& part : content->parts)
    {
        settle(part);
    }
    buffered_send -= content->bytes;
    if (auto stream = content->stream.lock())
    {
        stream->acknowledge(content->offset, content->bytes);
        stream->fin_acked |= content->fin;
        if (stream->released)
        {
            consumed(*stream, 0);
        }
    }
    if (content->bytes && content.use_count() == 1 && content->data.capacity() <= stream_buffers::largest)
    {
        auto& buffers = frame_buffers();
        if (buffers.count < buffers.unused.size())
        {
            // The last retained transmission is settled. Scrub plaintext before reuse on another connection.
            crypto::erase(content->data);
            content->data.clear();
            buffers.unused[buffers.count++] = std::move(content->data);
        }
    }
}

void connection_state::send_stream(stream_buffer& s, bytes data, bool fin, kind level, bytes tail)
{
    auto& pending = space(level).pending;
    const auto size = data.size() + tail.size();
    if (fin && !size && !pending.empty())
    {
        // Only a never-sent frame can gain FIN. An ACK for an earlier copy
        // must never acknowledge a FIN the peer has not received.
        auto& last = *pending.back();
        if (!last.latest_packet && !last.done && last.bytes && last.stream.lock().get() == &s
            && last.offset + last.bytes == s.total)
        {
            last.data.front() |= std::byte{1};
            last.fin = s.finish = true;
            return;
        }
    }
    enqueue(level, stream_payload(s.id, s.total, data, fin, tail), streams.at(s.id), size, fin, s.total);
    s.total += size;
    total_sent += size;
    buffered_send += size;
    s.finish |= fin;
}

// A queued transmission may outlive its path or be retried after an MTU reduction.
// Replace the old STREAM frame once, even when copies of it are still in flight.
bool connection_state::fit_application_frame(packet_space& s, const item& original, std::size_t mtu)
{
    const auto room = mtu - short_header_budget;
    if (original->data.size() <= room)
    {
        return true;
    }
    if (original->unreliable)
    {
        --queued_datagrams;
        s.pending.pop_front();
        return false;
    }
    wire::reader reader{original->data};
    const auto frame = wire::read_frame(reader, kind::application);
    if (frame.type < 8 || frame.type > 15)
    {
        throw std::logic_error("oversized QUIC control frame");
    }
    original->done = true;
    s.pending.pop_front();
    // Traverse in reverse so the lowest offset is sent first.
    auto end = frame.data.size();
    while (end)
    {
        const auto length = std::min(end, room - stream_frame_budget); // type, stream ID, offset, and length varints
        const auto begin = end - length;
        const auto offset = frame.offset + begin;
        const bool fin = frame.fin && end == frame.data.size();
        auto payload = stream_payload(frame.id, offset, frame.data.subspan(begin, length), fin);
        s.pending.push_front(
            std::make_shared<transmission>(transmission{std::move(payload), original->stream, length, offset, fin})
        );
        end = begin;
    }
    return false;
}

stream_state::~stream_state()
{
    if (owner->open && owner->owner->open && !owner->owner->io.stopped())
    {
        try
        {
            owner->release(*data);
        }
        catch (...)
        {
            owner->fail(std::current_exception());
        }
    }
}

void stream_state::check() const
{
    owner->check();
    if (data->reset)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
}

namespace
{
std::optional<std::size_t> read(
    stream_state& state,
    std::span<std::byte> out,
    bool defer_credit = false,
    driver::stream_input* chunk = nullptr
)
{
    state.check();
    auto& s = *state.data;
    if ((s.id & 2) && (s.id & 1) == state.owner->server())
    {
        throw std::logic_error("cannot read send-only QUIC stream");
    }
    if (s.receive_reset || s.read_stopped)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (out.empty())
    {
        return chunk ? std::nullopt : std::optional<std::size_t>(0);
    }
    if (s.ready.empty())
    {
        const bool fin = s.final_size && s.delivered == *s.final_size;
        if (chunk)
        {
            chunk->bytes = {};
            chunk->fin = fin;
        }
        return fin ? std::optional<std::size_t>(0) : std::nullopt;
    }
    const auto remaining = s.ready.size() - s.position;
    const auto n = std::min(out.size(), remaining);
    if (chunk && n == remaining)
    {
        chunk->storage = std::move(s.ready);
        chunk->bytes = bytes(chunk->storage).subspan(s.position, n);
    }
    else
    {
        std::memcpy(out.data(), s.ready.data() + s.position, n);
        if (chunk)
        {
            chunk->bytes = out.first(n);
        }
    }
    s.position += n;
    if (n == remaining)
    {
        s.position = 0;
        s.pop_ready();
    }
    s.delivered += n;
    if (chunk)
    {
        chunk->fin = s.final_size && s.delivered == *s.final_size;
    }
    if (!defer_credit)
    {
        state.owner->consumed(s, n);
    }
    return n;
}

std::size_t write(stream_state& state, bytes first, bytes second = {}, bool fin = false)
{
    state.check();
    auto& c = *state.owner;
    auto& s = *state.data;
    if (s.send_reset)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (s.finish || ((s.id & 2) && (s.id & 1) != c.server()))
    {
        throw std::logic_error("invalid QUIC stream write");
    }
    const auto room = std::min<std::uint64_t>(
        {s.send_limit - s.total,
         c.remote.max_data - c.total_sent,
         connection_window - c.buffered_send,
         stream_window - (s.total - s.acknowledged)}
    );
    const auto head = first.first(std::min<std::size_t>(first.size(), room));
    const auto tail = second.first(std::min<std::size_t>(second.size(), room - head.size()));
    const bool finished = fin && head.size() == first.size() && tail.size() == second.size();
    if (!head.empty() || !tail.empty() || finished)
    {
        const auto packet = c.largest_send_mtu() - short_header_budget;
        auto available = packet;
        const auto& pending = c.space(kind::application).pending;
        // Fit the start of a large write alongside the trailing reliable frames already in the queue.
        if (head.size() + tail.size() > packet)
        {
            for (const auto& item : std::views::reverse(pending))
            {
                const auto& frame = *item;
                if (frame.done || frame.unreliable || frame.data.empty() || frame.data.size() > available)
                {
                    break;
                }
                available -= frame.data.size();
                if (available <= stream_frame_budget)
                {
                    available = packet;
                    break;
                }
            }
        }
        auto rest_head = head;
        auto rest_tail = tail;
        do
        {
            // Reserve the encoded STREAM fields. Full frames then have equal wire lengths across offset widths.
            const auto header =
                1 + wire::varint_width(s.id) + wire::varint_width(s.total) + wire::varint_width(available);
            const auto budget = available - header;
            const auto part_head = rest_head.first(std::min(rest_head.size(), budget));
            const auto part_tail = rest_tail.first(std::min(rest_tail.size(), budget - part_head.size()));
            rest_head = rest_head.subspan(part_head.size());
            rest_tail = rest_tail.subspan(part_tail.size());
            c.send_stream(
                s,
                part_head,
                finished && rest_head.empty() && rest_tail.empty(),
                kind::application,
                part_tail
            );
            available = packet;
        } while (!rest_head.empty() || !rest_tail.empty());
    }
    else if (!first.empty() || !second.empty())
    {
        if (s.total == s.send_limit && s.blocked_at != s.send_limit)
        {
            c.enqueue(kind::application, control({0x15, s.id, s.send_limit}));
            s.blocked_at = s.send_limit;
        }
        if (c.total_sent == c.remote.max_data && c.blocked_at != c.remote.max_data)
        {
            c.enqueue(kind::application, control({0x14, c.remote.max_data}));
            c.blocked_at = c.remote.max_data;
        }
    }
    return head.size() + tail.size();
}
} // namespace

driver::input_status driver::inspect_input(const stream& handle)
{
    const auto& state = *handle.state_;
    const auto& s = *state.data;
    // A protocol driver still visits every stream for resets and flow/QPACK progress. It can
    // skip a read probe when the stream has no buffered input, final offset or error to deliver.
    return {
        s.peer_reset,
        s.peer_stop,
        !s.ready.empty() || s.final_size.has_value() || s.reset || s.read_stopped || s.receive_reset
            || !state.owner->open || !state.owner->owner->open || state.owner->owner->io.stopped()
    };
}

bool driver::try_read_chunk(stream& s, std::span<std::byte> scratch, stream_input& chunk)
{
    guard operation(s.state_->reading);
    return read(*s.state_, scratch, true, &chunk).has_value();
}

std::size_t driver::try_write(stream& s, bytes first, bytes second, bool fin)
{
    guard operation(s.state_->writing);
    return write(*s.state_, first, second, fin);
}
} // namespace pace::quic::detail

namespace pace::quic
{
using namespace detail;

stream::stream(std::shared_ptr<stream_state> state)
    : state_(std::move(state))
    , context_(&state_->owner->owner->io)
{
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

bool stream::stop_read(std::uint64_t application_error)
{
    state_->check();
    auto& s = *state_->data;
    auto& c = *state_->owner;
    if (!s.final_size)
    {
        c.enqueue(kind::application, control({5, s.id, application_error}));
    }
    s.read_stopped = true;
    s.clear_receive();
    c.consumed(s, s.highest - s.window.consumed);
    c.events.notify();
    return true;
}

std::optional<std::size_t> stream::try_read(std::span<std::byte> buffer, bool defer_credit)
{
    guard operation(state_->reading);
    return read(*state_, buffer, defer_credit);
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
    return write(*state_, bytes);
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    auto state = state_;
    guard operation(state->reading);
    for (;;)
    {
        if (auto n = read(*state, buffer))
        {
            co_return *n;
        }
        co_await state->owner->events.wait();
    }
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    auto state = state_;
    guard operation(state->writing);
    while (!bytes.empty())
    {
        auto n = write(*state, bytes);
        bytes = bytes.subspan(n);
        if (!n)
        {
            co_await state->owner->events.wait();
        }
    }
}

task<void> stream::wait_events()
{
    auto state = state_;
    state->check();
    co_await state->owner->events.wait();
    state->check();
}

// Out of line: GCC 16 cannot read inline coroutine bodies back from the pace.quic module.
task<void> stream::drain()
{
    auto state = state_;
    state->check();
    auto& c = *state->owner;
#if defined(__linux__)
    // Draining an isolated write provides a natural end to its batch. Submit it before sleeping
    // for the peer's ACK. Larger queues and shared listener sockets can still combine writers.
    if (c.queued && !state->data->send_reset && !c.log && c.owner->connection_count == 1 && c.primary_port().native_udp
        && !c.primary_port().output->writing && c.space(kind::application).pending.size() == 1
        && state->data->total != state->data->acknowledged && io_context::current() == &c.owner->io)
    {
        c.queued = false;
        try
        {
            c.flush_scheduled();
            c.events.notify();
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
        if (state->data->total == state->data->acknowledged)
        {
            co_return;
        }
        co_await c.events.wait();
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
        state_->owner->send_stream(*state_->data, {}, true);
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
    const bool announced = std::exchange(s.send_reset, true);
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
                c.abandon_output(s);
                c.enqueue(kind::application, control({4, id(), application_error, s.total}));
            }
            if (!is_unidirectional() || !is_local())
            {
                c.enqueue(kind::application, control({5, id(), application_error}));
            }
            c.consumed(s, s.highest - s.window.consumed);
        }
    }
    catch (...)
    {
        c.fail(std::current_exception());
    }
    c.events.notify();
}
} // namespace pace::quic
