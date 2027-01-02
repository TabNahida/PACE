#include "quic/core/state.hpp"
#include "runtime/idle_cache.hpp"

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

void stream_buffer::push_ready(bytes part)
{
    store_ready(part, nullptr);
}

void stream_buffer::push_ready(buffer part)
{
    store_ready(part, &part);
}

void stream_buffer::store_ready(bytes part, buffer* owner)
{
    // In-order input borrows the packet only until this call returns.
    // Copy directly into a mergeable tail, or adopt a reassembled chunk.
    const auto take = [&] { return owner ? std::move(*owner) : buffer(part.begin(), part.end()); };
    if (ready.empty())
    {
        ready = take();
        return;
    }
    // Keep the first fragment allocation, then pack adjacent unread bytes into bounded chunks.
    // When two chunks cannot be merged, their combined length exceeds the chunk size.
    constexpr std::size_t chunk_size = 4096;
    auto* queued = std::get_if<chunks>(&extra);
    auto& tail = queued && !queued->empty() ? queued->back() : ready;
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
    if (!queued)
    {
        queued = &extra.emplace<chunks>();
    }
    else if (!owner && !queued->empty() && part.size() <= chunk_size / 2)
    {
        // Two unread chunks show sustained input. Size the next one for
        // the previous fill, without reserving a page for a tiny fragment.
        buffer next;
        next.reserve(std::min({chunk_size, tail.size(), 4 * part.size()}));
        next.insert(next.end(), part.begin(), part.end());
        queued->push_back(std::move(next));
        return;
    }
    queued->push_back(take());
}

void stream_buffer::pop_ready()
{
    if (auto* queued = std::get_if<chunks>(&extra); queued && !queued->empty())
    {
        ready = std::move(queued->front());
        queued->pop_front();
    }
    else if (std::holds_alternative<small_input>(extra))
    {
        extra.emplace<std::monostate>();
    }
    else
    {
        ready = buffer{};
    }
}

void stream_buffer::clear_receive()
{
    ready = buffer{};
    extra.emplace<std::monostate>();
    position = 0;
    gaps.reset();
}

namespace
{
bool credit_due(const receive_window& window, std::uint64_t amount = 0) noexcept
{
    return window.limit - (window.consumed + amount) <= window.size / 2;
}
} // namespace

bool receive_window::advance(std::uint64_t amount, micros rtt, std::uint64_t cap, stamp now)
{
    consumed += amount;
    if (!credit_due(*this))
    {
        return false;
    }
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

bool connection_state::yield_stream_credit()
{
    const auto previous_limit = std::exchange(credit_turn_limit, 0);
    const auto& app = space(kind::application);
    if (peer_opened[0] >= previous_limit || incoming.empty() || app.pending.size() != 1 || !confirmed || closing
        || candidate || !paths.empty() || pending_pto || output_blocked || send_retry_at != never
        || app.ack_at == never)
    {
        return false;
    }
    const auto& frame = *app.pending.front();
    if (frame.done || frame.transmitted() || frame.shared_payload || frame.data.empty()
        || frame.data.front() != std::byte{wire::max_streams_frame::first})
    {
        return false;
    }
    const auto time = now();
    if (app.ack_at <= time || expiry <= time || pmtu.due <= time)
    {
        return false;
    }
    // The IO host drains posts before the stream continuations they woke.
    // Let one batch of those continuations run before sending this grant.
    // Repost even if the application never accepts or answers the stream.
    schedule();
    return queued;
}

void connection_state::advertise_stream_credit(bool uni, bool blocked)
{
    auto& limit = uni ? local.max_uni : local.max_bidi;
    auto& released = released_slots[uni];
    const auto initial = uni ? owner->config->initial_uni_streams : owner->config->initial_bidi_streams;
    // With a full stream window of data outstanding, batch larger grants
    // but keep at least one bidirectional slot in reserve. A blocked peer
    // always gets every available slot. Control streams remain independent.
    const bool backlogged = !uni && initial >= 4 && buffered_send >= owner->config->stream_window;
    const auto reserve = initial / (backlogged ? 4 : 2);
    if (released && (blocked || limit - peer_opened[uni] <= reserve))
    {
        const auto next = limit + released;
        // Several streams may retire in a single pass. Only replace an unsent
        // MAX_STREAMS at the tail, never a frame already tied to a packet.
        const auto type = static_cast<std::byte>(uni ? wire::max_streams_frame::last : wire::max_streams_frame::first);
        const auto& pending = space(kind::application).pending;
        const bool replace = !pending.empty() && pending.back().use_count() == 1 && !pending.back()->transmitted()
                             && !pending.back()->done && !pending.back()->shared_payload
                             && !pending.back()->data.empty() && pending.back()->data.front() == type;
        buffer fresh;
        auto& data = replace ? pending.back()->data : fresh;
        data.reserve(1 + wire::varint_width(next));
        data.clear();
        wire::max_streams_frame{next, uni}.write(data);
        if (!replace)
        {
            // Only a fresh grant with unused bidirectional slots may yield.
            // Never hold a blocked peer or delay an existing flight.
            const bool offer = !uni && !blocked && limit > peer_opened[0] && pending.empty() && !queued;
            enqueue(kind::application, std::move(fresh));
            credit_turn_limit = offer && queued ? limit : 0;
        }
        limit = next;
        released = 0;
    }
}

std::shared_ptr<stream_buffer> connection_state::stream_for(std::uint64_t id, bool defer_announcement)
{
    const bool uni = (id & 2) != 0;
    const bool ours = (id & 1) == server();
    const auto ordinal = id / 4;
    if (ours || ordinal < peer_opened[uni])
    {
        if (const auto* stream = streams.find(id))
        {
            return *stream;
        }
    }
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
    stream->send_limit = uni ? remote.uni : ours ? remote.bidi_remote : remote.bidi_local;
    const auto receive_window = owner->config->stream_window;
    // All peer opens in a packet share its receive instant. Local opens
    // have no such packet and start their window at the current time.
    const auto opened_at = !ours && last_received != stamp{} ? last_received : now();
    stream->window = {receive_window, receive_window, 0, opened_at};
    streams.insert(stream);
    if (!ours && !defer_announcement)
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
            enqueue(kind::application, wire::encode(wire::streams_blocked_frame{limit, uni}));
            streams_blocked_at[uni] = limit;
            if (!uni)
            {
                awaiting_bidi_credit = true;
            }
        }
        return {};
    }
    const auto id = 4 * opened[uni]++ + (uni ? 2 : 0) + static_cast<unsigned>(server());
    return stream_for(id, true);
}

bool connection_state::receive_stream(
    std::uint64_t id,
    std::uint64_t offset,
    bytes data,
    bool fin,
    std::optional<std::uint64_t> reset,
    bool early,
    buffer* single_frame,
    std::optional<std::uint64_t> reliable
)
{
    const bool ours = (id & 1) == server();
    if ((id & 2) && ours)
    {
        throw wire::error(5, "peer wrote to a send-only QUIC stream");
    }
    // The index keeps the stream alive through this receive. Transfer the
    // extra owner directly to the accept queue on the first incoming frame.
    auto current = stream_for(id, true);
    auto* s = current.get();
    if (!ours && !s->announced)
    {
        incoming.push_back(std::move(current));
        s->announced = true;
    }
    const auto end = offset + data.size();
    const bool final = fin || reset;
    if ((s->final_size && (end > *s->final_size || (final && end != *s->final_size))) || (final && end < s->highest))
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
    if (final)
    {
        s->final_size = end;
    }
    if (reset)
    {
        // Once a RESET_STREAM_AT is involved, a later reset of the same stream may lower its Reliable Size but not
        // change its error code (draft-ietf-quic-reliable-stream-reset-11, Section 5.2). RFC 9000 alone does not
        // forbid two RESET_STREAM frames with different codes: the first one counts.
        s->reset_at_received |= reliable.has_value();
        if (s->reset_at_received
            && ((s->peer_reset && *s->peer_reset != *reset) || (s->reset_at && s->reset_at->code != *reset)))
        {
            throw wire::error(5, "QUIC stream reset with another error code");
        }
        const auto delivered = reliable.value_or(0);
        const auto keep = s->reset_at ? std::min(delivered, s->reset_at->size) : delivered;
        if (!s->receive_reset && keep > s->delivered && !s->reset && !s->read_stopped && !s->released)
        {
            // The application reads the first `keep` bytes before it hears of the reset.
            s->reset_at = stream_buffer::deferred_reset{keep, *reset};
        }
        else if (!s->receive_reset)
        {
            // Reads fail from now on and the credit returns to the connection below, so the
            // unread payload must not stay resident until the application drops its handle.
            s->receive_reset = true;
            note_end_signal(*s);
            s->peer_reset = reset;
            s->reset_at.reset();
            s->clear_receive();
        }
    }
    if (s->reset || s->receive_reset || s->read_stopped || s->released)
    {
        consumed(*s, s->highest - s->window.consumed);
        return false;
    }
    // Only the last stream under this limit needs help. Let earlier
    // replies aggregate their ACKs with the rest of a busy receive batch.
    const bool complete = fin && awaiting_bidi_credit && ours && id / 4 + 1 == remote.max_bidi && s->finish
                          && !s->send_reset && !s->reset_at;
    if (data.empty() || end <= s->received_prefix)
    {
        return complete && s->received_prefix == end;
    }
    auto& gaps = s->gaps;
    if (offset <= s->received_prefix && (!gaps || gaps->parts.empty() || end <= gaps->parts.begin()->first))
    {
        // A new prefix would occupy one interval before the first gap.
        // Keep that admission check even when delivering it directly.
        if (*stream_fragments >= max_stream_fragments)
        {
            throw wire::error(1, "too many noncontiguous QUIC fragments");
        }
        data = data.subspan(static_cast<std::size_t>(s->received_prefix - offset));
        // A complete short stream needs no second receive chunk. For a larger final
        // frame, keep the packet allocation when it adds little header overhead.
        constexpr std::size_t max_overhead = 64;
        if (fin && !s->received_prefix && data.size() <= sizeof(stream_buffer::small_input::data))
        {
            auto& input = s->extra.emplace<stream_buffer::small_input>();
            std::ranges::copy(data, input.data.begin());
            input.size = static_cast<std::uint8_t>(data.size());
        }
        else if (
            single_frame && s->ready.empty() && data.size() >= max_overhead
            && single_frame->capacity() - data.size() <= max_overhead
        )
        {
            s->position = single_frame->size() - data.size();
            s->ready = std::move(*single_frame);
        }
        else
        {
            s->push_ready(data);
        }
        s->received_prefix = end;
        if (!gaps)
        {
            return complete;
        }
        gaps->next = end;
    }
    else
    {
        if (!gaps)
        {
            gaps = std::make_unique<assembler>();
            gaps->next = s->received_prefix;
            gaps->limit = max_stream_fragments;
            gaps->shared = stream_fragments;
        }
        gaps->insert(offset, data);
    }
    for (auto part = gaps->pop(); !part.empty(); part = gaps->pop())
    {
        s->push_ready(std::move(part));
    }
    s->received_prefix = gaps->next;
    if (gaps->parts.empty())
    {
        gaps.reset();
    }
    return complete && s->received_prefix == end;
}

void connection_state::consumed(stream_buffer& s, std::uint64_t n)
{
    // Only an actual window update needs the host clock. Count small
    // reads immediately so blocked peers and release see the full credit.
    if (n && (credit_due(s.window, n) || credit_due(window, n)))
    {
        const auto time = now();
        if (s.window.advance(n, srtt, owner->config->max_stream_window, time) && !s.final_size)
        {
            enqueue(kind::application, wire::encode(wire::max_stream_data_frame{s.id, s.window.limit}));
        }
        if (window.advance(n, srtt, owner->config->max_connection_window, time))
        {
            enqueue(kind::application, wire::encode(wire::max_data_frame{window.limit}));
        }
    }
    else if (n)
    {
        s.window.consumed += n;
        window.consumed += n;
    }
    if (!s.released)
    {
        return;
    }
    const bool uni = (s.id & 2) != 0;
    const bool ours = (s.id & 1) == server();
    const bool receive_complete = (uni && ours) || s.final_size.has_value();
    // After a RESET_STREAM_AT, once the bytes it still delivers are acknowledged.
    const bool send_complete = (uni && !ours) || (s.send_reset && s.acknowledged >= s.reliable_size)
                               || (s.fin_acked && s.acknowledged == s.total);
    if (!receive_complete || !send_complete)
    {
        return;
    }
    const auto* retiring = streams.find(s.id);
    if (!retiring || retiring->get() != &s)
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
    streams.erase(s.id, reuse_stream_windows);
}

void connection_state::reset_received(stream_buffer& s, std::uint64_t code)
{
    s.receive_reset = true;
    note_end_signal(s);
    s.peer_reset = code;
    s.reset_at.reset();
    s.clear_receive();
    consumed(s, s.highest - s.window.consumed);
}

void connection_state::reset_sending(stream_buffer& s, std::uint64_t code, std::uint64_t reliable)
{
    if (s.send_reset)
    {
        // Only a lower Reliable Size, with the same code (draft-ietf-quic-reliable-stream-reset-11, Section 5.2).
        if (reliable >= s.reliable_size)
        {
            return;
        }
        // The previous Reliable Size was nonzero, so its code is known.
        code = s.reset_code;
    }
    s.send_reset = true;
    note_end_signal(s);
    s.reset_code = code;
    if (reliable)
    {
        abandon_beyond(s, reliable);
        s.reliable_size = reliable;
        enqueue(kind::application, wire::encode(wire::reset_stream_at_frame{s.id, code, s.total, reliable}));
        return;
    }
    if (s.reliable_size)
    {
        abandon_beyond(s, 0);
        s.reliable_size = 0;
    }
    else
    {
        abandon_output(s);
    }
    enqueue(kind::application, wire::encode(wire::reset_stream_frame{s.id, code, s.total}));
}

void connection_state::abandon_beyond(stream_buffer& s, std::uint64_t reliable)
{
    const auto drop = [&](const auto& self, const item& content) -> void
    {
        if (!content || content->done)
        {
            return;
        }
        if ((content->bytes || content->fin) && content->offset >= reliable && content->stream.get() == &s)
        {
            content->done = true;
            buffered_send -= content->bytes;
            s.unsettled -= content->bytes;
        }
        for (const auto& part : content->parts)
        {
            self(self, part);
        }
    };
    const auto from = [&](const packet_space& packets)
    {
        for (const auto& content : packets.pending)
        {
            drop(drop, content);
        }
        for (const auto& [number, packet] : packets.sent)
        {
            drop(drop, packet.content);
        }
    };
    if (s.backlog)
    {
        auto& queue = *s.backlog;
        while (!queue.empty())
        {
            auto& [frame, count] = queue.runs.back();
            // Drop whole never-sent frames, keeping the frame that contains
            // the last byte below Reliable Size, exactly as for single slots.
            if (frame->offset < reliable)
            {
                if (count > 1)
                {
                    const auto keep = 1 + (reliable - frame->offset - 1) / frame->bytes;
                    if (keep < count)
                    {
                        const auto removed = count - static_cast<std::size_t>(keep);
                        buffered_send -= removed * frame->bytes;
                        s.unsettled -= removed * frame->bytes;
                        queue.frames -= removed;
                        count -= removed;
                        frame->fin = false;
                    }
                }
                break;
            }
            const auto removed = frame->bytes * count;
            buffered_send -= removed;
            s.unsettled -= removed;
            queue.frames -= count;
            queue.runs.pop_back();
        }
        if (queue.empty())
        {
            s.backlog.reset();
        }
    }
    from(spaces[2]);
    for (const auto& [id, path] : paths)
    {
        from(path.packets);
    }
}

bool connection_state::stream_closed(std::uint64_t id) const
{
    const auto& ranges = closed_streams[id % 4];
    if (ranges.size() == 1)
    {
        const auto& [first, last] = *ranges.begin();
        return id / 4 >= first && id / 4 <= last;
    }
    auto it = ranges.upper_bound(id / 4);
    return it != ranges.begin() && std::prev(it)->second >= id / 4;
}

void connection_state::release(stream_buffer& s)
{
    s.released = true;
    const bool uni = (s.id & 2) != 0;
    const bool ours = (s.id & 1) == server();
    if (!s.finish && !s.send_reset && !s.parked && (!uni || ours))
    {
        // RFC 9000, Section 3.3: no STREAM frame follows RESET_STREAM, not even a retransmission.
        reset_sending(s, 0, 0);
    }
    if (!s.final_size && !s.reset && !s.read_stopped && !s.parked && (!uni || !ours))
    {
        enqueue(kind::application, wire::encode(wire::stop_sending_frame{s.id, 0}));
    }
    // A fully read stream has neither a gap nor a ready buffer. An
    // exhausted chunk queue can still own storage until this release.
    if (s.delivered != s.highest || !std::holds_alternative<std::monostate>(s.extra))
    {
        s.clear_receive();
    }
    consumed(s, s.highest - s.window.consumed);
}

void stream_buffer::ack_ranges::merge(std::uint64_t offset, std::uint64_t end, std::uint64_t& prefix)
{
    // Each transmission is reported once. Coalesce adjacent ranges before
    // exposing any additional contiguous bytes to flow control and HTTP/3.
    if (!multiple)
    {
        if (offset == prefix)
        {
            if (end == first)
            {
                prefix = last;
                first = last = 0;
            }
            else
            {
                prefix = end;
            }
            return;
        }
        if (first == last)
        {
            first = offset;
            last = end;
            return;
        }
        if (last == offset)
        {
            last = end;
            return;
        }
        if (first == end)
        {
            first = offset;
            return;
        }
        auto ranges = std::make_unique<tree>();
        ranges->emplace(first, last);
        multiple = std::move(ranges);
        first = last = 0;
    }
    auto& ranges = *multiple;
    auto next = ranges.lower_bound(offset);
    if (next != ranges.end() && next->first == end)
    {
        end = next->second;
        next = ranges.erase(next);
    }
    if (offset == prefix)
    {
        prefix = end;
        if (ranges.empty())
        {
            multiple.reset();
        }
        return;
    }
    if (next != ranges.begin())
    {
        const auto previous = std::prev(next);
        if (previous->second == offset)
        {
            previous->second = end;
            return;
        }
    }
    ranges.emplace_hint(next, offset, end);
}

namespace
{
struct stream_buffers final : pace::detail::idle_cache
{
    static constexpr std::size_t largest = 2048;
    std::array<buffer, 128> unused{};
    std::size_t count{}, cold{};
    using idle_cache::watch;

    stream_buffers() noexcept
        : idle_cache(trim)
    {
    }

    static bool trim(idle_cache& entry) noexcept
    {
        auto& pool = static_cast<stream_buffers&>(entry);
        // The bottom slots have gone a full interval without a hit.
        // Keep the working set in LIFO order, including its capacities.
        if (pool.cold)
        {
            const auto keep = pool.count - pool.cold;
            for (std::size_t i = 0; i < keep; ++i)
            {
                pool.unused[i].swap(pool.unused[i + pool.cold]);
            }
            while (pool.count > keep)
            {
                buffer{}.swap(pool.unused[--pool.count]);
            }
        }
        pool.cold = pool.count;
        return pool.count != 0;
    }
};

stream_buffers& frame_buffers()
{
    static thread_local stream_buffers buffers;
    return buffers;
}

constexpr std::size_t direct_stream_limit = 128;
static_assert(direct_stream_limit + short_header_budget + stream_frame_budget <= base_mtu);

buffer take_stream_buffer(std::size_t capacity, std::size_t initial = 0)
{
    buffer payload;
    auto& buffers = frame_buffers();
    if (capacity <= stream_buffers::largest && buffers.count)
    {
        payload = std::move(buffers.unused[--buffers.count]);
        buffers.cold = std::min(buffers.cold, buffers.count);
    }
    if (payload.capacity() < capacity)
    {
        payload.clear();
        payload.reserve(capacity);
    }
    payload.resize(initial);
    return payload;
}

buffer stream_payload(
    std::uint64_t id,
    std::uint64_t offset,
    bytes data,
    bool fin,
    bytes tail = {},
    const transmission* previous = nullptr
)
{
    const auto size = (previous ? previous->bytes : 0) + data.size() + tail.size();
    const auto header = wire::stream_frame::header_size(id, offset, size);
    // Reserve the complete output for short writes. Larger bodies and
    // ranges rebuilt after a split only initialize the header before append.
    const bool direct = !previous && size <= direct_stream_limit;
    auto payload = take_stream_buffer(stream_frame_budget + size, direct ? header + size : header);
    wire::stream_frame::write_header(std::span(payload).first(header), id, offset, size, fin);
    if (direct)
    {
        auto body = std::span(payload).subspan(header);
        std::ranges::copy(data, body.begin());
        std::ranges::copy(tail, body.subspan(data.size()).begin());
        return payload;
    }
    if (previous)
    {
        previous->append_stream_data(payload);
    }
    wire::append(payload, data);
    if (!tail.empty())
    {
        wire::append(payload, tail);
    }
    return payload;
}

void charge_stream(connection_state& connection, stream_buffer& stream, std::size_t size)
{
    stream.total += size;
    stream.unsettled += size;
    connection.total_sent += size;
    connection.buffered_send += size;
}

bool contiguous_tail(const transmission& last, std::size_t length, const body_slice& owner, bytes next)
{
    return owner && last.shared_payload && last.shared_payload.get() + length == next.data()
           && owner.shares(last.shared_payload);
}

// A final write can be the short remainder of an earlier, credit-limited
// write. Extend only a private, never-sent frame in the same immutable
// extent. Its FIN then has exactly the same recovery history as its data.
bool finish_stream_tail(
    connection_state& connection,
    stream_buffer& stream,
    std::size_t room,
    bytes tail,
    const std::shared_ptr<const std::string>& backing
)
{
    auto& pending = connection.space(kind::application).pending;
    const auto* run = stream.backlog ? &stream.backlog->runs.back() : nullptr;
    if (run ? run->count != 1 : pending.empty())
    {
        return false;
    }
    const auto& slot = run ? run->first : pending.back();
    auto& last = *slot;
    if (!last.shared_payload || !last.scheduled || last.done || last.transmitted() || last.fin
        || last.order + 1 != connection.frames_queued || last.offset + last.bytes != stream.total
        || slot.use_count() != 1 || last.stream.get() != &stream)
    {
        return false;
    }
    const auto length = last.bytes + tail.size();
    const auto header = wire::stream_frame::header_size(stream.id, last.offset, length);
    if (length + header > room
        || !contiguous_tail(last, last.payload_tail().size(), connection.pin_body(backing), tail))
    {
        return false;
    }
    last.bytes = length;
    last.shared_header_size = header;
    last.fin = stream.finish = true;
    charge_stream(connection, stream, tail.size());
    return true;
}

// Two consecutive frames in the private backlog can be separated by another stream
// when their ready slots rotate. Finish the last unsent packet before adding more.
// The caller has already checked flow control and has more than one packet to send.
bool complete_stream_packet(
    connection_state& connection,
    stream_buffer& stream,
    std::size_t packet,
    bytes& head,
    bytes& tail,
    const body_slice& pinned
)
{
    const auto* run = stream.backlog ? &stream.backlog->runs.back() : nullptr;
    auto& pending = connection.space(kind::application).pending;
    // The final private frame may just have rotated into the last ready slot.
    // A new frame would wait in a fresh backlog, not necessarily next to it.
    // Only extend the queue's own tail, never across a different writer.
    if (run ? run->count != 1
            : stream.ready_frames != stream_buffer::ready_limit || !pinned || !head.empty() || pending.empty()
                  || pending.back().use_count() != 1 || pending.back()->stream.get() != &stream)
    {
        return false;
    }
    auto& last = *(run ? run->first : pending.back());
    if (!last.scheduled || last.done || last.transmitted() || last.fin || !last.bytes
        || last.offset + last.bytes != stream.total || last.encoded_size() >= packet)
    {
        return false;
    }
    // Recompute the length width: the old tail might have fit in a single-byte varint.
    const auto header = wire::stream_frame::header_size(stream.id, last.offset, packet);
    if (last.bytes + header >= packet)
    {
        return false;
    }
    const auto extra = packet - header - last.bytes;
    const auto first = head.first(std::min(extra, head.size()));
    const auto second = tail.first(extra - first.size());
    // When the scheduler resumes partway through the same immutable
    // extent, the old lease already owns the rest of this packet.
    if (first.empty() && contiguous_tail(last, last.payload_tail().size(), pinned, second))
    {
        last.shared_header_size = wire::stream_frame::header_size(stream.id, last.offset, last.bytes + extra);
    }
    else if (!run)
    {
        return false; // A ready frame can only grow in its original immutable extent.
    }
    else
    {
        last.data = stream_payload(stream.id, last.offset, first, false, second, &last);
        last.shared_payload.reset();
    }
    last.bytes += extra;
    head = head.subspan(first.size());
    tail = tail.subspan(second.size());
    charge_stream(connection, stream, extra);
    return true;
}
} // namespace

std::size_t stream_buffer::retained_send_buffers() noexcept
{
    return frame_buffers().count;
}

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
    auto* stream = content->stream.get();
    // A reset stream gave its share of the send buffer back when it was reset (abandon_output, abandon_beyond).
    if (stream && (!stream->send_reset || content->offset < stream->reliable_size))
    {
        buffered_send -= content->bytes;
        stream->unsettled -= content->bytes;
    }
    if (stream)
    {
        stream->acknowledge(content->offset, content->bytes);
        if (content->fin)
        {
            stream->fin_acked = true;
            note_end_signal(*stream);
        }
        if (stream->released)
        {
            // This can retire the last owner. Do not use the borrowed pointer below.
            consumed(*stream, 0);
        }
    }
    // An ACK for any copy retires this range. Other packets (including PTO
    // probes) can still hold the transmission, but no longer need its file.
    // Other ranges own separate slices. A unique frame dies with its packet.
    if (content.use_count() != 1)
    {
        content->shared_payload.reset();
        return;
    }
    if (!content->data.empty() && content->bytes && content->data.capacity() <= stream_buffers::largest)
    {
        auto& buffers = frame_buffers();
        if (buffers.count < buffers.unused.size())
        {
            // Erase plaintext but keep the scrubbed extent. The next short
            // write can overwrite those bytes without zeroing them again.
            crypto::erase(content->data);
            content->shared_payload.reset();
            buffers.unused[buffers.count++] = std::move(content->data);
            buffers.watch();
        }
    }
}

body_slice body_slice::pins::acquire(const std::shared_ptr<const std::string>& body, std::size_t budget)
{
    lease** vacant = nullptr;
    for (auto& entry : entries_)
    {
        if (entry)
        {
            if (entry->body.get() == body.get())
            {
                return body_slice(entry);
            }
            budget -= std::min(budget, entry->body->capacity());
        }
        else if (!vacant)
        {
            vacant = &entry;
        }
    }
    if (!vacant || body->capacity() > budget)
    {
        return {};
    }
    auto* storage = send_allocator<lease>{}.allocate(1);
    *vacant = std::construct_at(storage, lease{body, vacant, 0});
    return body_slice(*vacant);
}

body_slice connection_state::pin_body(const std::shared_ptr<const std::string>& body)
{
    constexpr auto maximum = std::size_t{1} << 20;
    if (!body || !body.use_count() || body->capacity() > maximum)
    {
        return {};
    }
    if (!pinned_bodies)
    {
        pinned_bodies = std::make_unique<body_slice::pins>();
    }
    const auto budget = std::min<std::uint64_t>(owner->config->connection_window, 4 * maximum);
    return pinned_bodies->acquire(body, static_cast<std::size_t>(budget));
}

void stream_backlog::run_queue::push_back(run entry)
{
    if (!overflow && count < local.size())
    {
        local[(head + count) % local.size()] = std::move(entry);
        ++count;
        return;
    }
    if (!overflow)
    {
        overflow = std::make_unique<std::deque<run>>();
    }
    overflow->push_back(std::move(entry));
}

item stream_backlog::run_queue::take_front()
{
    if (count)
    {
        auto frame = std::move(local[head].first);
        head = (head + 1) % local.size();
        --count;
        return frame;
    }
    auto frame = std::move(overflow->front().first);
    overflow->pop_front();
    return frame;
}

void stream_backlog::run_queue::pop_back()
{
    if (overflow)
    {
        overflow->pop_back();
        if (overflow->empty())
        {
            overflow.reset();
        }
        return;
    }
    back().first.reset();
    --count;
}

item stream_backlog::take()
{
    auto& [next, count] = runs[0];
    if (count == 1)
    {
        --frames;
        return runs.take_front();
    }

    // Materialize one independent recovery record per ready slot. The run
    // never aliases a transmitted record, even across loss and PTO.
    auto frame = item::make();
    frame->stream = next->stream;
    frame->bytes = next->bytes;
    frame->offset = next->offset;
    frame->order = next->order;
    frame->scheduled = true;
    frame->shared_header_size = next->shared_header_size;
    frame->shared_payload = next->shared_payload;
    next->shared_payload.advance(next->bytes);
    next->offset += next->bytes;
    ++next->order;
    --count;
    --frames;
    return frame;
}

// The head can be consumed in part when a different stream precedes
// this rotation. Shift its full strides together, leaving FIN on the
// short last slice. No ready slots or flow-control credit are added.
void stream_backlog::consume_prefix(std::size_t length)
{
    auto& [next, count] = runs[0];
    const auto stride = next->bytes;
    const auto full = count - 1;
    const auto id = next->stream.id();
    if (full)
    {
        // Every shifted start lies between two original starts with the
        // same varint width. Only the last slice can cross a boundary.
        auto body = item::make();
        body->stream = next->stream;
        body->bytes = stride;
        body->offset = next->offset + length;
        body->order = next->order;
        body->scheduled = true;
        body->shared_header_size = next->shared_header_size;
        body->shared_payload = next->shared_payload.at(next->shared_payload.get() + length);
        runs.head = (runs.head + runs.local.size() - 1) % runs.local.size();
        runs.local[runs.head] = {std::move(body), full};
        ++runs.count;
    }
    const auto skip = full * stride + length;
    next->shared_payload.advance(skip);
    next->offset += skip;
    next->order += full;
    next->bytes -= length;
    next->shared_header_size = wire::stream_frame::header_size(id, next->offset, next->bytes);
    count = 1;
}

item stream_backlog::take_aligned(std::size_t room)
{
    const auto& first = *front();
    if (room <= stream_frame_budget || !first.shared_payload || !first.data.empty() || first.encoded_size() == room)
    {
        return take();
    }
    const auto id = first.stream.id();
    const auto capacity = room - wire::stream_frame::header_size(id, first.offset, room);
    if (first.bytes > capacity)
    {
        if (runs[0].count > 1 && runs.count == runs.local.size())
        {
            return take();
        }
        auto prefix = item::make();
        prefix->stream = first.stream;
        prefix->bytes = capacity;
        prefix->offset = first.offset;
        prefix->order = first.order;
        prefix->scheduled = true;
        prefix->shared_header_size = wire::stream_frame::header_size(id, first.offset, capacity);
        prefix->shared_payload = first.shared_payload;
        consume_prefix(capacity);
        return prefix;
    }
    if (first.bytes == capacity || first.fin || runs.size() < 2 || runs[0].count != 1)
    {
        return take();
    }
    // Reunite a short remainder with its contiguous successor. Never join
    // different owners, a temporary application prefix or a reset stream.
    const auto& next = *runs[1].first;
    if (!next.shared_payload || !next.data.empty() || first.order + 1 != next.order
        || first.offset + first.bytes != next.offset
        || first.shared_payload.get() + first.bytes != next.shared_payload.get()
        || !first.shared_payload.shares(next.shared_payload))
    {
        return take();
    }
    auto part = take();
    const auto more = std::min(capacity - part->bytes, next.bytes);
    if (more == next.bytes)
    {
        part->fin = take()->fin;
    }
    else
    {
        consume_prefix(more);
    }
    part->bytes += more;
    part->shared_header_size = wire::stream_frame::header_size(id, part->offset, part->bytes);
    return part;
}

void connection_state::send_stream(
    const std::shared_ptr<stream_buffer>& stream,
    bytes data,
    bool fin,
    kind level,
    bytes tail,
    const body_slice& backing,
    std::size_t stride
)
{
    auto& s = *stream;
    auto& pending = space(level).pending;
    const auto size = data.size() + tail.size();
    std::size_t count = 1;
    if (stride)
    {
        // The caller supplies the entire pinned range, not a pointer to
        // the first packet and an unchecked number of subsequent bytes.
        if (level != kind::application || s.ready_frames != stream_buffer::ready_limit || !backing || !data.empty()
            || stride < 1024 || size < stride || size % stride)
        {
            throw std::logic_error("invalid deferred STREAM range");
        }
        count = size / stride;
        if (s.backlog)
        {
            // A scheduling boundary may interrupt one immutable extent.
            // Join only consecutive full slots with identical header widths.
            auto& run = s.backlog->runs.back();
            auto& last = *run.first;
            const auto extent = run.count * last.bytes;
            if (last.bytes == stride && last.data.empty() && !last.fin && last.order + run.count == frames_queued
                && last.offset + extent == s.total
                && last.shared_header_size == wire::stream_frame::header_size(s.id, s.total, stride)
                && contiguous_tail(last, extent, backing, tail))
            {
                run.count += count;
                last.fin = fin;
                s.backlog->frames += count;
                frames_queued += count;
                charge_stream(*this, s, size);
                s.finish |= fin;
                return;
            }
        }
    }
    if (fin && !size && (s.backlog || !pending.empty()))
    {
        // Only a never-sent frame can gain FIN. An ACK for an earlier copy
        // must never acknowledge a FIN the peer has not received.
        auto& last = *(s.backlog ? s.backlog->runs.back().first : pending.back());
        const auto copies = s.backlog ? s.backlog->runs.back().count : 1;
        if (!last.transmitted() && !last.done && last.bytes && last.stream.get() == &s
            && last.offset + last.bytes * copies == s.total)
        {
            if (!last.shared_payload)
            {
                last.data.front() |= std::byte{1};
            }
            last.fin = s.finish = true;
            return;
        }
    }
    // STREAM frames need no owner outside the queue. Publish the complete
    // frame, including its backing, before a deferred flush can see it.
    auto frame = item::make();
    frame->stream = stream->observe();
    frame->bytes = stride ? stride : size;
    frame->offset = s.total;
    frame->fin = fin;
    // A preceding frame can leave little space for the first slice. Use the
    // existing pin even for short ready slices and retain only their framing.
    // Keep the backlog rules unchanged: take_aligned may join private slices.
    if (backing && !tail.empty()
        && (tail.size() >= 1024 || (s.backlog && data.empty()) || s.ready_frames < stream_buffer::ready_limit))
    {
        // Framing may be temporary even when the following bytes are pinned.
        if (!data.empty())
        {
            // A short slice used to leave a packet-sized spare behind.
            // Keep the same reserve without copying the file into it.
            const auto capacity = tail.size() < 1024 ? stream_frame_budget + size : data.size();
            frame->data = take_stream_buffer(capacity);
            wire::append(frame->data, data);
        }
        frame->shared_header_size = wire::stream_frame::header_size(s.id, s.total, frame->bytes);
        frame->shared_payload = backing.at(tail.data());
    }
    else
    {
        frame->data = stream_payload(s.id, s.total, data, fin, tail);
    }
    frame->order = frames_queued;
    frames_queued += count;
    frame->scheduled = level == kind::application;
    if (frame->scheduled && s.ready_frames == stream_buffer::ready_limit)
    {
        if (!s.backlog)
        {
            s.backlog = std::make_unique<stream_backlog>();
        }
        s.backlog->runs.push_back({std::move(frame), count});
        s.backlog->frames += count;
    }
    else
    {
        pending.push_back(std::move(frame));
        if (level == kind::application)
        {
            ++s.ready_frames;
        }
        schedule();
    }
    charge_stream(*this, s, size);
    s.finish |= fin;
}

// A queued transmission may outlive its path or be retried after an MTU reduction.
// Replace the old STREAM frame once, even when copies of it are still in flight.
bool connection_state::fit_application_frame(packet_space& s, const item& original, std::size_t mtu)
{
    const auto room = mtu - short_header_budget;
    if (original->encoded_size() <= room)
    {
        return true;
    }
    if (original->datagram)
    {
        release_datagram(*original);
        ++datagram_counts.rejected_outgoing;
        s.pending.pop_front();
        return false;
    }
    // Path MTU changes are rare. Split a contiguous frame, as on the
    // copying path, and release the old backing before retransmission.
    if (original->shared_payload)
    {
        buffer materialized;
        materialized.reserve(original->encoded_size());
        original->append_to(materialized);
        original->data = std::move(materialized);
        original->shared_payload.reset();
    }
    wire::reader reader{original->data};
    const auto parsed = wire::read_frame(reader, kind::application);
    const auto* stream = std::get_if<wire::stream_frame>(&parsed);
    if (!stream)
    {
        throw std::logic_error("oversized QUIC control frame");
    }
    const auto& frame = *stream;
    original->done = true;
    s.pending.pop_front();
    auto end = frame.data.size();
    // A reliable reset retains a whole frame that spans the boundary.
    // Once split, a suffix starting at or beyond Reliable Size would never
    // settle. Retire that charge with the original and requeue only the
    // retained prefix. The final stream size still belongs to RESET_STREAM_AT.
    if (auto* sender = original->stream.get(); sender && sender->send_reset && frame.offset < sender->reliable_size
                                               && sender->reliable_size - frame.offset < end)
    {
        const auto keep = static_cast<std::size_t>(sender->reliable_size - frame.offset);
        buffered_send -= end - keep;
        sender->unsettled -= end - keep;
        end = keep;
    }
    // Traverse in reverse so the lowest offset is sent first.
    while (end)
    {
        const auto length = std::min(end, room - stream_frame_budget); // type, stream ID, offset, and length varints
        const auto begin = end - length;
        const auto offset = frame.offset + begin;
        const bool fin = frame.fin && end == frame.data.size();
        auto payload = stream_payload(frame.stream_id, offset, frame.data.subspan(begin, length), fin);
        auto part = item::make(transmission{std::move(payload), original->stream, length, offset, fin});
        // The last fragment releases the original ready slot.
        part->scheduled = std::exchange(original->scheduled, false);
        part->order = original->order;
        part->losses = original->losses;
        part->first_loss = original->first_loss;
        s.pending.push_front(std::move(part));
        end = begin;
    }
    return false;
}

stream_state::~stream_state()
{
    if (owner->open && owner->owner->live())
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

std::optional<std::size_t> read_stream(
    stream_state& state,
    std::span<std::byte> out,
    bool defer_credit,
    stream_chunk* chunk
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
    if (const auto* small = std::get_if<stream_buffer::small_input>(&s.extra))
    {
        // Inline input is a single complete STREAM at offset zero. Neither
        // a chunk cursor nor a second read is needed when it fits.
        const auto size = small->size;
        if (out.size() >= size && !s.reset_at)
        {
            std::memcpy(out.data(), small->data.data(), size);
            s.extra.emplace<std::monostate>();
            s.delivered = size;
            if (!defer_credit)
            {
                state.owner->consumed(s, size);
            }
            if (chunk)
            {
                chunk->bytes = out.first(size);
                chunk->fin = true;
            }
            return size;
        }
        // Preserve the normal ownership of an unread tail across calls.
        s.ready.assign(small->data.begin(), small->data.begin() + small->size);
        s.extra.emplace<std::monostate>();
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
    const auto input = bytes(s.ready);
    const auto remaining = input.size() - s.position;
    auto n = std::min(out.size(), remaining);
    if (s.reset_at)
    {
        // A RESET_STREAM_AT reaches the application after its Reliable Size.
        n = static_cast<std::size_t>(std::min<std::uint64_t>(n, s.reset_at->size - s.delivered));
    }
    if (chunk && n == remaining)
    {
        chunk->storage = std::move(s.ready);
        chunk->bytes = bytes(chunk->storage).subspan(s.position, n);
    }
    else
    {
        std::memcpy(out.data(), input.data() + s.position, n);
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
    if (!defer_credit)
    {
        state.owner->consumed(s, n);
    }
    if (s.reset_at && s.delivered >= s.reset_at->size)
    {
        state.owner->reset_received(s, s.reset_at->code);
    }
    if (chunk)
    {
        // A RESET_STREAM_AT whose Reliable Size is the final size still ends the stream with a reset, not FIN.
        chunk->fin = !s.receive_reset && s.final_size && s.delivered == *s.final_size;
    }
    return n;
}

std::uint64_t stream_state::write_capacity() const
{
    const auto& c = *owner;
    const auto& s = *data;
    return std::min<std::uint64_t>(
        {s.send_limit - s.total,
         c.remote.max_data - c.total_sent,
         c.owner->config->connection_window - c.buffered_send,
         c.owner->config->stream_window - (s.total - s.acknowledged)}
    );
}

std::size_t write_stream(
    stream_state& state,
    bytes first,
    bytes second,
    bool fin,
    const std::shared_ptr<const std::string>* backing
)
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
    const auto room = state.write_capacity();
    // A complete short stream fits even the minimum path MTU. Its only
    // frame still goes through normal scheduling, accounting and recovery.
    if (fin && !s.total && first.size() <= direct_stream_limit && second.size() <= direct_stream_limit - first.size()
        && first.size() + second.size() <= room)
    {
        c.send_stream(state.data, first, true, kind::application, second);
        return first.size() + second.size();
    }
    const auto head = first.first(std::min<std::size_t>(first.size(), room));
    const auto tail = second.first(std::min<std::size_t>(second.size(), room - head.size()));
    const bool finished = fin && head.size() == first.size() && tail.size() == second.size();
    if (!head.empty() || !tail.empty() || finished)
    {
        const auto packet = c.largest_send_mtu() - short_header_budget;
        if (finished && backing && s.total && head.empty() && !tail.empty() && tail.size() < packet
            && finish_stream_tail(c, s, packet, tail, *backing))
        {
            return tail.size();
        }
        auto available = packet;
        auto rest_head = head;
        auto rest_tail = tail;
        body_slice pinned;
        if (backing && tail.size() >= 1024 && (head.empty() || head.size() + tail.size() > packet))
        {
            pinned = c.pin_body(*backing);
        }
        // Fit the start of a large write alongside the trailing reliable frames already in the queue.
        if (head.size() + tail.size() > packet && !complete_stream_packet(c, s, packet, rest_head, rest_tail, pinned))
        {
            const auto fit = [&](const transmission& frame)
            {
                if (frame.done || frame.unreliable || !frame.encoded_size() || frame.encoded_size() > available)
                {
                    return false;
                }
                available -= frame.encoded_size();
                if (available <= stream_frame_budget)
                {
                    available = packet;
                    return false;
                }
                return true;
            };
            if (s.backlog)
            {
                auto& runs = s.backlog->runs;
                for (auto i = runs.size(); i; --i)
                {
                    const auto& run = runs[i - 1];
                    if (run.count != 1 || !fit(*run.first))
                    {
                        break;
                    }
                }
            }
            else
            {
                for (const auto& frame : std::views::reverse(c.space(kind::application).pending))
                {
                    if (!fit(*frame))
                    {
                        break;
                    }
                }
            }
        }
        do
        {
            // Reserve the encoded STREAM fields. Full frames then have equal wire lengths across offset widths.
            const auto header = wire::stream_frame::header_size(s.id, s.total, available);
            const auto budget = available - header;
            const auto part_head = rest_head.first(std::min(rest_head.size(), budget));
            rest_head = rest_head.subspan(part_head.size());
            // Only the private backlog can contain a run. Never cross a
            // change in the encoded offset width or retain a caller's prefix.
            auto take = std::min(rest_tail.size(), budget - part_head.size());
            if (pinned && s.ready_frames == stream_buffer::ready_limit && available == packet && part_head.empty()
                && rest_tail.size() >= 2 * budget && budget >= 1024)
            {
                auto count = rest_tail.size() / budget;
                const auto width = wire::varint_width(s.total);
                if (width < 8)
                {
                    const auto until = (std::uint64_t{1} << (width * 8 - 2)) - s.total;
                    count = static_cast<std::size_t>(std::min<std::uint64_t>(count, (until + budget - 1) / budget));
                }
                take = budget * count;
            }
            const auto part_tail = rest_tail.first(take);
            rest_tail = rest_tail.subspan(take);
            c.send_stream(
                state.data,
                part_head,
                finished && rest_head.empty() && rest_tail.empty(),
                kind::application,
                part_tail,
                pinned,
                take > budget ? budget : 0
            );
            available = packet;
        } while (!rest_head.empty() || !rest_tail.empty());
    }
    else if (!first.empty() || !second.empty())
    {
        if (s.total == s.send_limit && s.blocked_at != s.send_limit)
        {
            c.enqueue(kind::application, wire::encode(wire::stream_data_blocked_frame{s.id, s.send_limit}));
            s.blocked_at = s.send_limit;
        }
        if (c.total_sent == c.remote.max_data && c.blocked_at != c.remote.max_data)
        {
            c.enqueue(kind::application, wire::encode(wire::data_blocked_frame{c.remote.max_data}));
            c.blocked_at = c.remote.max_data;
        }
    }
    return head.size() + tail.size();
}
} // namespace pace::quic::detail
