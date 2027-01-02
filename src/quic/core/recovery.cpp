#include "quic/core/state.hpp"

#include <cmath>
#include <iterator>
#include <ranges>

namespace pace::quic::detail
{
loss_history::entry& loss_history::defer(std::uint64_t order)
{
    if (!deferred)
    {
        deferred = std::make_unique<std::deque<entry>>();
    }
    // A wider gap or a revised timestamp needs individual slots. The
    // stored prefix cannot exceed the flight [base, next).
    const auto count = std::max({order + 1, end_ack, base + 1 + std::bit_width(ack_mask)}) - base;
    if (count > deferred->max_size())
    {
        throw std::length_error("QUIC loss history exceeds addressable size");
    }
    if (count > deferred->size())
    {
        deferred->resize(static_cast<std::size_t>(count));
    }
    while (ack_mask)
    {
        const auto index = static_cast<std::size_t>(std::countr_zero(ack_mask)) + 1;
        (*deferred)[index].result = outcome::acknowledged;
        ack_mask &= ack_mask - 1;
    }
    if (first_ack)
    {
        for (auto i = first_ack; i < end_ack; ++i)
        {
            (*deferred)[static_cast<std::size_t>(i - base)].result = outcome::acknowledged;
        }
        first_ack = end_ack = 0;
    }
    return (*deferred)[static_cast<std::size_t>(order - base)];
}

void loss_history::retime(const sent_packet& packet)
{
    // A blocked socket can revise the same timestamp more than once.
    // Preserve the original order and interval for persistent congestion.
    if (packet.send_order >= base && packet.send_order < next)
    {
        auto& slot = defer(packet.send_order);
        if (slot.result == outcome::pending)
        {
            slot = {packet.time, outcome::retimed};
        }
    }
}

bool loss_history::resolve(std::uint64_t order, stamp sent_at, outcome result, micros duration)
{
    if (order < base || order >= next)
    {
        return false;
    }
    if (order > base)
    {
        // Settle later, in send order, after the gap closes.
        auto& slot = defer(order);
        if (slot.result != outcome::retimed)
        {
            slot.sent = sent_at;
        }
        slot.result = result;
        return false;
    }
    if (deferred && !deferred->empty() && deferred->front().result == outcome::retimed)
    {
        sent_at = deferred->front().sent;
    }
    bool persistent = false;
    while (result != outcome::pending && result != outcome::retimed)
    {
        if (result == outcome::acknowledged)
        {
            start.reset();
        }
        else if (result == outcome::lost)
        {
            if (!start)
            {
                start = sent_at;
            }
            else if (sent_at - *start > duration)
            {
                persistent = true;
                start.reset();
            }
        }
        advance();
        if (!deferred || deferred->empty())
        {
            break;
        }
        deferred->pop_front();
        if (deferred->empty())
        {
            break;
        }
        result = deferred->front().result;
        sent_at = deferred->front().sent;
    }
    return persistent;
}

bool insert_number(std::map<std::uint64_t, std::uint64_t>& ranges, std::uint64_t n)
{
    // Most numbers extend or follow the newest range: update it in place.
    if (!ranges.empty())
    {
        const auto last = std::prev(ranges.end());
        if (n > last->second)
        {
            if (last->second + 1 == n)
            {
                last->second = n;
            }
            else
            {
                ranges.emplace_hint(ranges.end(), n, n);
            }
            return true;
        }
    }
    auto after = ranges.upper_bound(n);
    auto before = ranges.end();
    if (after != ranges.begin())
    {
        before = std::prev(after);
        if (before->second >= n)
        {
            return false;
        }
        if (before->second + 1 != n)
        {
            before = ranges.end();
        }
    }
    auto end = n;
    if (after != ranges.end() && after->first == n + 1)
    {
        end = after->second;
        after = ranges.erase(after);
    }
    if (before != ranges.end())
    {
        before->second = end;
    }
    else
    {
        ranges.emplace_hint(after, n, end);
    }
    return true;
}

void packet_space::skip(std::uint64_t number)
{
    if (number < skipped_floor)
    {
        return;
    }
    insert_number(skipped, number);
    if (skipped.size() > max_skipped_ranges)
    {
        skipped_floor = skipped.begin()->second + 1;
        skipped.erase(skipped.begin());
    }
}

bool packet_space::take_awaiting(std::uint64_t number)
{
    if (!awaiting_send.empty() && awaiting_send.front() == number)
    {
        awaiting_send.erase(awaiting_send.begin());
        return true;
    }
    // A second binding can hand off a later packet on path zero first.
    auto it = std::ranges::lower_bound(awaiting_send, number);
    if (it == awaiting_send.end() || *it != number)
    {
        return false;
    }
    awaiting_send.erase(it);
    return true;
}

bool packet_space::remember(std::uint64_t n, stamp now, unsigned ecn)
{
    const bool newest = received.empty() || n > received.rbegin()->second;
    if (n < floor || !insert_number(received, n))
    {
        return false;
    }
    if (received.size() > 64)
    {
        floor = received.begin()->second + 1;
        received.erase(received.begin());
    }
    if (ecn >= 1 && ecn <= 3)
    {
        ++received_ecn[ecn == 2 ? 0 : ecn == 1 ? 1 : 2];
    }
    if (newest)
    {
        largest_time = now;
    }
    else
    {
        reordered_through = expected();
    }
    return true;
}

void packet_space::sent_ack(stamp now)
{
    ack_sent = now;
    ack_at = never;
    eliciting = 0;
    if (!received.empty())
    {
        largest_reported = received.rbegin()->second;
        reported = true;
    }
}

bool packet_space::reordered(std::uint64_t number, std::uint64_t threshold) const
{
    // Largest Acked - Reordering Threshold: the peer may already have declared this packet lost.
    if (reported && largest_reported >= threshold && number <= largest_reported - threshold)
    {
        return true;
    }
    // The smallest Unreported Missing packet: the first gap above Largest Reported Missing, or above everything this
    // space still remembers.
    const auto largest = received.rbegin()->second;
    auto missing = std::max(floor, reported && largest_reported >= threshold ? largest_reported - threshold + 1 : 0);
    if (auto after = received.upper_bound(missing); after != received.begin() && std::prev(after)->second >= missing)
    {
        missing = std::prev(after)->second + 1;
    }
    return missing < largest && largest - missing >= threshold;
}

bool packet_space::complete_submission(std::uint64_t number)
{
    const auto submitted = std::ranges::find(submitting, number);
    if (submitted == submitting.end())
    {
        return false;
    }
    submitting.erase(submitted);
    const auto acked = std::ranges::find(acked_submitting, number);
    if (acked == acked_submitting.end())
    {
        return false;
    }
    acked_submitting.erase(acked);
    return true;
}

buffer packet_space::piggyback_ack(stamp now, bool multipath, std::size_t room) const
{
    if (received.empty())
    {
        return {};
    }
    const auto path_id = multipath ? std::optional<std::uint32_t>(0) : std::nullopt;
    // Type, optional path zero and range count take one byte each. The
    // largest number, delay, first range and three ECN counters take up to
    // eight each, as do the two fields of every additional range.
    const bool latest = latest_ack_only(multipath);
    const auto encode = [&]
    { return ack_frame(now, path_id, std::numeric_limits<std::size_t>::max(), nullptr, latest); };
    const auto extra = latest ? 0 : received.size() - 1;
    if (room >= 3 + 8 * (6 + 2 * extra))
    {
        return encode();
    }
    const auto delay = static_cast<std::uint64_t>(std::chrono::duration_cast<micros>(now - largest_time).count()) / 8;
    if (minimum_ack_size(delay, multipath) + multipath > room)
    {
        return {};
    }
    auto ack = encode();
    if (ack.size() > room)
    {
        return {};
    }
    return ack;
}

buffer packet_space::ack_frame(
    stamp now,
    std::optional<std::uint32_t> path_id,
    std::size_t limit,
    std::size_t* delay_field,
    bool latest_only
) const
{
    auto it = received.rbegin();
    if (it == received.rend())
    {
        throw std::logic_error("QUIC ACK without received packets");
    }
    const auto delay = std::chrono::duration_cast<micros>(now - largest_time).count();
    const bool report = received_ecn != ecn_counts{};
    buffer result;
    // Most ACKs cover one contiguous range. Leave room for the counters without growing on each field.
    result.reserve(32 + 2 * (latest_only ? 1 : received.size()));
    wire::varint(
        result,
        path_id ? (report ? wire::path_ack_frame::last : wire::path_ack_frame::first)
                : (report ? wire::ack_frame::last : wire::ack_frame::first)
    );
    if (path_id)
    {
        wire::varint(result, *path_id);
    }
    wire::varint(result, it->second);
    if (delay_field)
    {
        // A two-byte varint holds up to 16383 units, about 131 ms: past any max_ack_delay a peer counts (RFC 9002,
        // Section 5.3). endpoint::live() builds a longer-waiting ACK anew rather than cap it.
        *delay_field = result.size();
        wire::integer(result, 2, 0x4000 | std::min<std::uint64_t>(static_cast<std::uint64_t>(delay) / 8, 0x3fff));
    }
    else
    {
        wire::varint(result, static_cast<std::uint64_t>(delay) / 8);
    }
    // At most 64 ranges are retained, so the additional range count takes one byte.
    const auto range_count = result.size();
    result.push_back(std::byte{0});
    wire::varint(result, it->second - it->first);
    const bool limited = limit != std::numeric_limits<std::size_t>::max();
    std::size_t ecn_size = 0;
    if (limited && report)
    {
        for (auto count : received_ecn)
        {
            ecn_size += wire::varint_width(count);
        }
    }
    auto previous = it->first;
    while (!latest_only && ++it != received.rend())
    {
        const auto gap = previous - it->second - 2;
        const auto length = it->second - it->first;
        if (limited && result.size() + wire::varint_width(gap) + wire::varint_width(length) + ecn_size > limit)
        {
            break;
        }
        wire::varint(result, gap);
        wire::varint(result, length);
        result[range_count] = static_cast<std::byte>(as_uint(result[range_count]) + 1);
        previous = it->first;
    }
    if (report)
    {
        for (auto count : received_ecn)
        {
            wire::varint(result, count);
        }
    }
    return result;
}

item connection_state::enqueue(kind level, buffer data)
{
    // Control frames such as NEW_CONNECTION_ID can have an external owner.
    auto content = item::make();
    content->data = std::move(data);
    content->order = frames_queued++;
    space(level).pending.push_back(content);
    schedule();
    return content;
}

void connection_state::enqueue_datagram(item frame)
{
    // DATAGRAM is encoded with a one-byte type and no Length. Other
    // unreliable transmissions (e.g. PATH_RESPONSE) are not DATAGRAMs.
    frame->unreliable = true;
    frame->datagram = true;
    const auto payload = frame->data.size() - 1;
    auto& pending = space(kind::application).pending;
    // Allow a pair of datagrams (e.g. two fragments of one message) a
    // turn after one stream quantum. Keep FIFO order between datagrams.
    // A sustained burst joins the tail, without scanning the whole queue.
    const auto prefix = stream_buffer::ready_limit + queued_datagrams;
    if (queued_datagrams < 2 && pending.size() > prefix && pending[prefix]->scheduled
        && (!queued_datagrams
            || std::ranges::any_of(
                std::views::take(pending, static_cast<std::ptrdiff_t>(prefix)),
                &transmission::unreliable
            )))
    {
        pending.insert(pending.begin() + static_cast<std::ptrdiff_t>(prefix), std::move(frame));
    }
    else
    {
        pending.push_back(std::move(frame));
    }
    ++queued_datagrams;
    queued_datagram_bytes += payload;
    schedule();
}

void connection_state::release_datagram(const transmission& frame)
{
    --queued_datagrams;
    queued_datagram_bytes -= frame.data.size() - 1;
}

namespace
{
constexpr std::size_t minimum_gap = 128;

// A rotation can follow several short frames in the same packet. Two
// consecutive frames that cannot share a packet mark a boundary. Replay
// packing from that boundary in wire order, leaving longer chains to bundle().
std::size_t rotation_room(const std::deque<item>& pending, std::size_t room, std::size_t tail)
{
    constexpr std::size_t lookback = 3;
    static_assert(lookback <= stream_buffer::ready_limit);
    auto start = pending.size() - 1;
    auto size = tail;
    for (;;)
    {
        const auto& previous = *pending[start - 1];
        const auto length = previous.encoded_size();
        if (length > room - size)
        {
            break;
        }
        if (pending.size() - start == lookback || !previous.scheduled || previous.done || previous.transmitted())
        {
            return room;
        }
        --start;
        size = length;
    }
    for (++start; start < pending.size(); ++start)
    {
        const auto length = pending[start]->encoded_size();
        size = length > room - size ? length : size + length;
    }
    return size + minimum_gap <= room ? room - size : room;
}
} // namespace

// Rotate a fresh STREAM frame to the tail only when one of this stream's
// slots leaves the ready queue. Retransmissions and control keep their priority.
item packet_space::pop_pending(std::size_t frame_budget)
{
    auto& frame = *pending.front();
    frame.queued = false;
    if (std::exchange(frame.scheduled, false))
    {
        if (auto* stream = frame.stream.get())
        {
            if (stream->backlog)
            {
                auto& backlog = *stream->backlog;
                // A lone stream and the interior of a long write already
                // produce full packets. Only look for gaps when rotating
                // across streams near the last batch of a write.
                if (frame_budget && backlog.size() <= pacing_batch_packets
                    && pending.size() > stream_buffer::ready_limit && !stream->send_reset
                    && backlog.front()->encoded_size() <= frame_budget)
                {
                    auto room = frame_budget;
                    const auto& last = *pending.back();
                    const auto tail = last.encoded_size();
                    // An unsent MAX_STREAMS can share the next rotated slice, too.
                    // Only borrow from a run with a successor so the old tail
                    // can rejoin that write through take_aligned().
                    const bool credit =
                        !last.scheduled && !last.unreliable && !last.shared_payload && !last.data.empty()
                        && backlog.runs.size() > 1
                        && (last.data.front() == static_cast<std::byte>(wire::max_streams_frame::first)
                            || last.data.front() == static_cast<std::byte>(wire::max_streams_frame::last));
                    if (tail + minimum_gap <= room && (last.scheduled || credit) && !last.done && !last.transmitted())
                    {
                        room = rotation_room(pending, room, tail);
                    }
                    pending.push_back(backlog.take_aligned(room));
                }
                else
                {
                    pending.push_back(backlog.take());
                }
                if (backlog.empty())
                {
                    stream->backlog.reset();
                }
            }
            else
            {
                --stream->ready_frames;
            }
        }
    }
    auto owner = std::move(pending.front());
    pending.pop_front();
    return owner;
}

void connection_state::discard(kind level)
{
    auto& s = space(level);
    // The packets leave bytes in flight, neither acknowledged nor lost (RFC 9002, Section 6.4): they neither start nor
    // break a run of losses that establishes persistent congestion (Section 7.6.2).
    for (const auto& [n, p] : s.sent)
    {
        flight -= p.size;
        resolve(p, loss_history::outcome::rejected, now());
    }
    if (log && !s.sent.empty())
    {
        log->metrics(*this, 0);
    }
    // 0-RTT and 1-RTT share their packet number space, including across early rejection.
    packet_space reset;
    reset.next = s.next;
    if (level == kind::early)
    {
        reset.awaiting_send = std::move(s.awaiting_send);
        reset.submitting = std::move(s.submitting);
        reset.skipped = std::move(s.skipped);
        reset.skipped_floor = s.skipped_floor;
    }
    s = std::move(reset);
    auto& epoch = key(level);
    epoch.rx.reset();
    epoch.tx.reset();
    if (level == kind::initial || level == kind::handshake)
    {
        // The next encryption level starts a fresh PTO timer (RFC 9002, Appendix A.11).
        backoff = unanswered_probes = 0;
        if (pending_pto && pending_pto->level == level)
        {
            pending_pto.reset();
        }
    }
}

micros connection_state::pto(bool app, std::uint32_t id) const
{
    const auto& r = recovery_for(id);
    return r.srtt + std::max(micros(1000), 4 * r.variance)
           + (app && confirmed ? micros(remote.ack_delay * 1000) : micros::zero());
}

micros connection_state::retransmission_period() const
{
    // As long as the idle timeout would wait for a silent peer (whose value can exceed a year), and at least the 30 s
    // default of the idle timeout.
    constexpr std::uint64_t year = std::uint64_t{366} * 24 * 3600 * 1000;
    auto idle = local.idle ? local.idle : remote.idle;
    if (remote.idle)
    {
        idle = std::min(idle, remote.idle);
    }
    return std::max(
        {micros(std::chrono::seconds(30)), micros(std::chrono::milliseconds(std::min(idle, year))), 3 * pto(true)}
    );
}

bool connection_state::retransmitted(transmission& frame, stamp now) const
{
    if (!frame.losses)
    {
        frame.first_loss = now;
    }
    if (frame.losses < std::numeric_limits<std::uint8_t>::max())
    {
        ++frame.losses;
    }
    return frame.losses >= retransmission_limit && now - frame.first_loss >= retransmission_period();
}

namespace
{
bool can_retransmit(const item& content)
{
    if (!content || content->unreliable || content->done || content->queued)
    {
        return false;
    }
    // Retransmission is the loss and probe path: check every STREAM frame for a reset of its stream.
    if (content->abandoned())
    {
        content->done = true;
        return false;
    }
    return true;
}

// Loss detection walks packets in send order. Pushing each one to the
// front independently would put the last gap ahead of the first one.
struct retransmission_batch
{
    packet_space& space;
    std::size_t added{};

    template <class Count>
    void prepend(const item& content, const Count& count)
    {
        if (content && !content->parts.empty())
        {
            for (const auto& part : content->parts)
            {
                prepend(part, count);
            }
        }
        else if (can_retransmit(content))
        {
            count(content);
            content->queued = true;
            space.pending.push_front(content);
            ++added;
        }
    }

    void finish() const
    {
        if (added > 1)
        {
            // Only touch this batch. Fresh frames keep their ready slots.
            const auto first = space.pending.begin();
            std::reverse(first, first + static_cast<std::ptrdiff_t>(added));
        }
    }
};

void retransmit(packet_space& s, const item& content)
{
    retransmission_batch batch{s};
    batch.prepend(content, [](const item&) {});
    batch.finish();
}

item probe_payload(const item& content)
{
    if (!can_retransmit(content) || content->parts.empty())
    {
        return can_retransmit(content) ? content : item{};
    }
    item probe;
    for (const auto& part : content->parts)
    {
        if (auto frame = probe_payload(part))
        {
            if (!probe)
            {
                probe = item::make();
                probe->queued = false;
            }
            frame->append_to(probe->data);
            probe->parts.push_back(std::move(frame));
        }
    }
    return probe;
}

item pto_ping()
{
    return item::make(transmission{.data = wire::encode(wire::ping_frame{}), .queued = false});
}
} // namespace

item packet_space::outstanding_payload(kind level) const
{
    for (const auto& [pn, packet] : sent)
    {
        const auto& data = packet.content;
        if (data && data->latest_packet == pn)
        {
            if (const auto probe = probe_payload(data);
                probe
                && (level == kind::application
                        ? probe->carries_stream_data()
                        : !probe->data.empty() && probe->data.front() == std::byte{wire::crypto_frame::first}))
            {
                return data;
            }
        }
    }
    return {};
}

void connection_state::select_pto(kind level, std::uint32_t id, bool ping_only)
{
    auto& pending = recovery_for(id).pending_pto;
    pending = std::make_unique<pto_round>();
    auto& round = *pending;
    round.level = level;
    round.generation = send_generation;
    const auto add = [&](kind space, const item& data) { round.probes[round.count++] = {space, data}; };
    if (ping_only)
    {
        add(level, pto_ping());
        return;
    }
    auto& s = space(level);
    const auto other = level == kind::initial ? kind::handshake : kind::initial;
    if (level != kind::application && key(other).tx)
    {
        // The peer might still be at the other encryption level.
        if (auto crypto = space(other).outstanding_payload(other))
        {
            add(other, crypto);
        }
    }
    const auto stream = level == kind::application ? s.outstanding_payload(level) : item{};
    if (stream)
    {
        add(level, stream);
    }
    for (const auto& [pn, packet] : s.sent)
    {
        const auto& content = packet.content;
        if (round.count == round.probes.size())
        {
            break;
        }
        if (content && content->latest_packet == pn && content != stream && probe_payload(content))
        {
            add(level, content);
        }
    }
    if (round.count == 2 && round.probes[0].first == kind::handshake && round.probes[1].first == kind::initial)
    {
        // The client discards Initial keys as soon as a Handshake packet is sent.
        std::swap(round.probes[0], round.probes[1]);
    }
    if (!round.count)
    {
        add(level, pto_ping());
    }
    else if (level != kind::application && round.count == 1 && round.probes[0].first == level && s.pending.empty())
    {
        // Either ACK completes the same CRYPTO range.
        add(level, round.probes[0].second);
    }
}

template <bool tracing>
void connection_state::send_pending_pto(std::uint32_t id)
{
    auto& r = recovery_for(id);
    if (!r.pending_pto || r.output_blocked || !usable(id))
    {
        return;
    }
    auto& round = *r.pending_pto;
    if (round.generation != send_generation)
    {
        r.pending_pto.reset();
        return;
    }
    while (round.next < round.count)
    {
        const auto& [level, content] = round.probes[round.next];
        if (key(level).tx)
        {
            auto probe = probe_payload(content);
            if (probe && level == kind::application && probe->encoded_size() + short_header_budget > send_mtu(id))
            {
                retransmit(spaces[2], probe);
                probe.reset();
            }
            if (!probe)
            {
                probe = pto_ping();
            }
            // A peer asked to acknowledge less often is asked to acknowledge the probe at once.
            if (level == kind::application && !id && ack_rate.reduced()
                && probe->encoded_size() + 1 + short_header_budget <= send_mtu(id))
            {
                probe = immediate_probe(probe);
            }
            const bool admitted = id ? send_on<tracing>(id, probe->data, probe, packet_probe::pto)
                                     : send_packet<tracing>(level, probe->data, probe, nullptr, {}, packet_probe::pto);
            if (!admitted)
            {
                return;
            }
            if (!std::exchange(round.admitted, true))
            {
                if (level == kind::application)
                {
                    const auto& s = application_space(id);
                    if (r.ecn == ecn_state::capable && r.backoff >= 2
                        && std::ranges::any_of(
                            s.sent,
                            [&](const auto& e) { return e.second.ect0 && (id || e.second.route_id == active_route_id); }
                        ))
                    {
                        set_ecn(id, ecn_state::failed, "marked_packets_unacknowledged");
                    }
                    if (std::ranges::any_of(
                            s.sent,
                            [&](const auto& e)
                            { return e.second.size > base_mtu && (id || e.second.route_id == active_route_id); }
                        ))
                    {
                        lost_large_packet(id, r.pmtu.current);
                    }
                }
                // The previous round counts as unanswered if the peer sent packets after it, yet acknowledged nothing:
                // a peer that sends ACK frames with what it sends anyway (packet_space::repeat_ack) would have
                // acknowledged that probe had it arrived.
                if (r.backoff && last_received > r.last_probe_round)
                {
                    ++r.unanswered_probes;
                }
                r.last_probe_round = now();
                ++r.backoff;
            }
        }
        ++round.next;
    }
    r.pending_pto.reset();
}

void connection_state::evacuate(std::uint32_t id)
{
    auto& s = application_space(id);
    auto& r = recovery_for(id);
    const auto& cc = controller_for(id);
    for (const auto& [number, packet] : std::views::reverse(s.sent))
    {
        r.flight -= packet.size;
        retransmit(spaces[2], packet.content);
        if (std::ranges::binary_search(s.awaiting_send, number))
        {
            continue;
        }
        cc.loss(cc.controller, cc::sample{now(), packet.time, packet.size, r.flight});
        ++r.traffic.packets_lost;
        if (packet.content && packet.content->datagram)
        {
            ++datagram_counts.lost;
        }
        if (log)
        {
            log->packet("packet_lost", kind::application, number, 0, {}, {}, r.qlog_tuple, false, id);
            log->metrics(*this, id, packet.time);
        }
    }
    s.sent.clear();
    s.ack_at = s.loss_at = never;
    r.history = {};
    r.backoff = r.unanswered_probes = 0;
    r.pmtu.packet_number.reset();
    if (log)
    {
        log->metrics(*this, id);
    }
}

void connection_state::restart_recovery()
{
    for (auto& s : spaces)
    {
        for (auto it = s.sent.rbegin(); it != s.sent.rend(); ++it)
        {
            retransmit(s, it->second.content);
        }
        s.sent.clear();
        s.loss_at = never;
    }
    flight = delivered = backoff = unanswered_probes = 0;
    last_delivery = last_delivery_sent = now();
    next_send = {};
    history = {};
    srtt = latest = micros(333000);
    variance = srtt / 2;
    minimum = micros::max();
    if (!path.reset_congestion(path.controller))
    {
        path = owner->make_path();
    }
}

void connection_state::resolve(const sent_packet& p, loss_history::outcome result, stamp now, std::uint32_t id)
{
    if (!p.send_order)
    {
        return; // Sent before the first RTT sample or on a candidate route.
    }
    auto& transport = recovery_for(id);
    const auto duration = 3 * (pto(false, id) + micros(remote.ack_delay * 1000));
    if (transport.history.resolve(p.send_order, p.time, result, duration))
    {
        const auto& binding = controller_for(id);
        binding.persistent(binding.controller, cc::sample{now, p.time, 0, transport.flight});
    }
}

void connection_state::output_submitted(const queued_packet& packet, std::uint32_t id)
{
    if (packet.generation == send_generation)
    {
        auto& s = id ? application_space(id) : space(packet.level);
        if (!s.take_awaiting(packet.number))
        {
            return;
        }
        s.submitting.push_back(packet.number);
        if (recovery_for(id).stalled_since != never)
        {
            resume_output(s, id, now());
        }
        if (!s.sent.empty() && s.largest_ack && packet.number <= *s.largest_ack)
        {
            // A later packet can be acknowledged while this binding is still waiting.
            s.loss_at = std::min(s.loss_at, now());
            schedule();
        }
        if (packet.purpose == packet_probe::mtu)
        {
            auto& mtu = recovery_for(id).pmtu;
            ++mtu.attempts;
            mtu.due = now() + std::max(micros(std::chrono::seconds(1)), 3 * pto(true, id));
            schedule();
        }
    }
}

void connection_state::resume_output(packet_space& s, std::uint32_t id, stamp now)
{
    auto& r = recovery_for(id);
    const auto since = std::exchange(r.stalled_since, never);
    if (now - since < micros(1000))
    {
        return; // Within the timer granularity: nothing to correct.
    }
    // The datagrams that waited leave now, as one burst at most: pace from here, not from when they were built, so
    // that the credit of the stall is not spent again on the next flight (RFC 9002, Section 7.7).
    const auto& binding = controller_for(id);
    const auto rate = std::max<std::uint64_t>(1, binding.rate(binding.controller));
    r.next_send =
        std::max(r.next_send, now + pacing_interval(r.queued_bytes, rate) - pacing_interval(pacing_burst, rate));
    // They are sent now for the probe timer, RTT samples and time-threshold loss detection too.
    bool moved = false;
    const auto restart = [&](std::uint64_t number)
    {
        if (s.sent.contains(number))
        {
            auto& packet = s.sent.at(number);
            r.history.retime(packet);
            packet.time = now;
            moved = true;
        }
    };
    for (const auto number : s.awaiting_send)
    {
        restart(number);
    }
    for (const auto number : s.submitting)
    {
        restart(number);
    }
    if (moved)
    {
        s.last_sent = std::max(s.last_sent, now);
    }
    schedule();
}

stamp connection_state::stall_limit(std::uint32_t id) const
{
    const auto since = recovery_for(id).stalled_since;
    return since == never ? never : since + 3 * pto(true, id);
}

void connection_state::output_deferred(const queued_packet& packet, std::uint32_t id)
{
    if (packet.generation < send_space_generation)
    {
        return;
    }
    auto& s = id ? application_space(id) : space(packet.level);
    if (packet.generation != send_generation)
    {
        s.skip(packet.number); // Retry keeps the packet number but invalidates the write.
        return;
    }
    if (const auto acked = std::ranges::find(s.acked_submitting, packet.number); acked != s.acked_submitting.end())
    {
        // The socket did not take the datagram an ACK named: the peer acknowledged a packet that never left.
        s.acked_submitting.erase(acked);
        std::erase(s.submitting, packet.number);
        fail(std::make_exception_ptr(wire::error(10, "QUIC ACK for an unsent packet")));
        return;
    }
    auto& awaiting = s.awaiting_send;
    awaiting.insert(std::ranges::lower_bound(awaiting, packet.number), packet.number);
    std::erase(s.submitting, packet.number);
    // The writer waits for the socket: hold the probe timer until it writes again. The ACKs sealed into this packet
    // and those queued behind it report delays that end now: they are sent anew when the writer resumes.
    auto& r = recovery_for(id);
    if (r.stalled_since == never)
    {
        r.stalled_since = now();
        ++r.stalls;
    }
    if (packet.purpose == packet_probe::mtu)
    {
        auto& mtu = recovery_for(id).pmtu;
        if (mtu.packet_number == packet.number)
        {
            --mtu.attempts;
            mtu.due = never;
        }
    }
}

void connection_state::output_finished(const queued_packet& packet, std::uint32_t id, output_result result)
{
    // A retired port is released once its writer has finished what it queued.
    if (!owner->retiring.empty())
    {
        owner->release_retired();
    }
    auto& r = recovery_for(id);
    if (packet.paced)
    {
        r.queued_bytes -= packet.size;
        if (std::exchange(r.batch_blocked, false))
        {
            schedule();
        }
    }
    if (r.stalled_since != never && open && packet.generation == send_generation)
    {
        // The writer gave the packet up rather than submit it, a stale ACK for example: it no longer waits, and
        // what waited behind it leaves now.
        resume_output(id ? application_space(id) : space(packet.level), id, now());
    }
    else if (r.stalled_since != never)
    {
        r.stalled_since = never;
    }
    if (!open || packet.generation < send_space_generation)
    {
        return;
    }
    if (packet.generation != send_generation)
    {
        if (result == output_result::failed || result == output_result::too_large)
        {
            space(packet.level).skip(packet.number);
        }
        return;
    }
    auto& space_of = id ? application_space(id) : space(packet.level);
    if (space_of.complete_submission(packet.number))
    {
        // An ACK named this packet while its write was in progress. A cancelled write may still have left; any other
        // failure means the peer acknowledged a packet that never left (RFC 9000, Section 13.1).
        if (result != output_result::sent && result != output_result::interrupted)
        {
            fail(std::make_exception_ptr(wire::error(10, "QUIC ACK for an unsent packet")));
            return;
        }
        if (const auto it = space_of.sent.find(packet.number); it != space_of.sent.end())
        {
            acknowledge_sent(packet.level, space_of, it, id, true, now(), false);
            schedule();
        }
        result = output_result::sent;
    }
    // Publish a final outcome once. In particular, successful submission to
    // a deferred writer does not mean the socket has accepted this message.
    if (packet.datagram)
    {
        if (result == output_result::sent)
        {
            ++datagram_counts.sent;
        }
        else
        {
            ++datagram_counts.rejected_outgoing;
        }
    }
    if (result == output_result::sent)
    {
        if (packet.level == kind::initial)
        {
            initial_size_rejections = 0;
        }
        if (packet.purpose == packet_probe::mtu && idle_restart)
        {
            idle_since = now();
            idle_restart = false;
            schedule();
        }
        if (packet.level == kind::handshake && !server() && key(kind::initial).tx)
        {
            discard(kind::initial);
            schedule();
        }
        return;
    }
    const auto now = this->now();
    auto& s = id ? application_space(id) : space(packet.level);
    const bool was_queued = s.take_awaiting(packet.number);
    // Cancelling a submitted UDP operation can race with a successful native send.
    if (was_queued || result != output_result::interrupted)
    {
        s.skip(packet.number);
    }
    const bool too_large = result == output_result::too_large;
    if (auto it = s.sent.find(packet.number); it != s.sent.end())
    {
        const auto& p = it->second;
        r.flight -= p.size;
        if (p.ect0 && (id || p.route_id == active_route_id))
        {
            --r.sent_ect0;
        }
        resolve(p, loss_history::outcome::rejected, now, id);
        r.next_send = std::max(now, r.next_send - p.pacing_charge);
        if (too_large && packet.level == kind::application && p.size > base_mtu && p.size <= r.pmtu.current
            && (id || p.route_id == active_route_id))
        {
            start_mtu(id, true, true);
        }
        retransmit(id ? spaces[2] : s, p.content);
        const bool last = s.last_sent == p.time;
        s.sent.erase(it);
        if (last)
        {
            s.last_sent = s.sent.empty() ? stamp{} : s.sent.rbegin()->second.time;
        }
        if (s.sent.empty())
        {
            s.loss_at = never;
        }
    }
    if (packet.ack_path)
    {
        auto& ack = *packet.ack_path ? application_space(*packet.ack_path) : space(packet.level);
        if (!ack.received.empty())
        {
            ack.ack_at = std::min(ack.ack_at, now);
        }
    }
    if (packet.candidate && candidate && candidate->id == packet.route_id)
    {
        candidate->sent -= packet.size;
    }
    --r.traffic.packets_sent;
    r.traffic.bytes_sent -= packet.size;
    sent_bytes -= packet.size;
    constexpr unsigned max_initial_size_rejections = 3;
    if (too_large && packet.level == kind::initial && ++initial_size_rejections >= max_initial_size_rejections)
    {
        fail(std::make_exception_ptr(wire::error(0x10, "QUIC path cannot send an Initial datagram")));
        return;
    }
    if (packet.purpose == packet_probe::mtu && r.pmtu.packet_number == packet.number)
    {
        reject_mtu(id, now, too_large);
    }
    if (result != output_result::invalidated
        && (!too_large || packet.size <= base_mtu || packet.level == kind::initial))
    {
        const bool undersized = too_large && packet.level != kind::initial;
        // The only usable path holds back all output while it backs off. Beside another usable path the backoff
        // is this path's own: the scheduler passes it over, and the connection keeps its 1 ms retry.
        const bool sole = !has_alternative(id);
        // Packets of one flush fail together: they share a round and its retry time.
        const bool pending = sole ? send_retry_at != never && send_retry_at > now : r.rejection_retry > now;
        if (!pending)
        {
            r.rejection_retry = now + r.rejection_backoff(now, undersized);
        }
        if (sole)
        {
            if (!pending)
            {
                send_retry_at = r.rejection_retry;
            }
        }
        else
        {
            r.next_send = std::max(r.next_send, r.rejection_retry);
            if (send_retry_at == never || send_retry_at <= now)
            {
                send_retry_at = now + micros(1000);
            }
        }
        if (undersized && r.size_rejections >= max_size_rejections)
        {
            r.send_rejections = r.size_rejections = 0;
            if (sole || !usable(id))
            {
                fail(std::make_exception_ptr(wire::error(0x10, "QUIC path cannot carry a 1200-byte datagram")));
                return;
            }
            retire_data_path(id, "socket_error");
            return;
        }
    }
    schedule();
}

micros path_recovery::rejection_backoff(stamp now, bool undersized)
{
    const auto delay = [](unsigned round) { return micros(1000) * (1U << std::min(round, 7U)); }; // To 128 ms.
    // The retry after `send_rejections` rounds waited delay(send_rejections - 1). A rejection well past that did
    // not come from the retry: sends succeeded, or there was nothing to send, in between.
    if (send_rejections && now - last_send_rejection > 4 * delay(send_rejections - 1))
    {
        send_rejections = size_rejections = 0;
    }
    last_send_rejection = now;
    size_rejections = undersized ? size_rejections + 1 : 0;
    return delay(send_rejections++);
}

void reordering_window::lost(std::uint64_t number, stamp now)
{
    losses.emplace(number, now);
    if (losses.size() > 256)
    {
        losses.erase(losses.begin());
    }
}

void reordering_window::observe(std::uint64_t number, std::uint64_t previous, stamp now)
{
    // Give the next flight some headroom, but keep a bound on both loss timers
    // and packet distance. Return to the usual thresholds after quiet periods.
    const auto depth = std::min<std::uint64_t>(128, std::max(previous, number) - number);
    threshold = std::max<std::uint64_t>({now < until ? threshold : initial, 16, 2 * depth});
    until = now + lifetime;
}

void reordering_window::feedback(const wire::ack_frame& ack, std::uint64_t previous, stamp now)
{
    // Do not keep searching old loss records on every ACK after a burst of real loss.
    while (!losses.empty() && now - losses.begin()->second >= lifetime)
    {
        losses.erase(losses.begin());
    }
    for (const auto& range : ack.ranges)
    {
        if (losses.empty() || range.last < losses.begin()->first)
        {
            break;
        }
        if (range.first > losses.rbegin()->first)
        {
            continue;
        }
        for (auto it = losses.lower_bound(range.first); it != losses.end() && it->first <= range.last;)
        {
            if (now - it->second < lifetime)
            {
                observe(it->first, previous, now);
            }
            it = losses.erase(it);
        }
    }
}

template <bool tracing>
void connection_state::detect_loss(packet_space& s, stamp now, std::uint32_t id)
{
    auto& transport = recovery_for(id);
    const auto& binding = controller_for(id);
    s.loss_at = never;
    if (!s.largest_ack)
    {
        return;
    }
    const auto normal_delay = std::max(micros(1000), std::max(transport.latest, transport.srtt) * 9 / 8);
    // A run of fast out-of-order ACKs can depress both RTT estimates. On a
    // proven reordering path include RTT variance and the peer ACK delay,
    // bounded by the probe timer and a 250 ms cap on the adaptive threshold.
    const auto& reorder = transport.reordering;
    const auto adaptive_delay =
        now < reorder.until ? std::max(normal_delay, std::min(micros(250000), pto(true, id))) : normal_delay;
    const bool has_pending = !s.awaiting_send.empty() && s.awaiting_send.front() <= *s.largest_ack;
    retransmission_batch batch{id ? spaces[2] : s};
    std::size_t smallest_large_loss = 0;
    bool expired = false;
    for (auto it = s.sent.begin(); it != s.sent.end() && it->first <= *s.largest_ack;)
    {
        const auto pending = has_pending ? std::ranges::lower_bound(s.awaiting_send, it->first) : s.awaiting_send.end();
        if ((pending != s.awaiting_send.end() && *pending == it->first)
            || (!s.acked_submitting.empty()
                && std::ranges::find(s.acked_submitting, it->first) != s.acked_submitting.end()))
        {
            ++it;
            continue;
        }
        const auto& p = it->second;
        const bool eligible =
            p.packet_type == kind::application && !p.filtered && (id || p.route_id == active_route_id);
        const bool adaptive = eligible && now < reorder.until;
        const auto threshold = adaptive ? reorder.threshold : reordering_window::initial;
        const auto delay = adaptive ? adaptive_delay : normal_delay;
        // With older gaps pruned, count only the suffix whose send history is known.
        const auto start = std::max(it->first + 1, s.skipped_floor);
        auto distance = start <= *s.largest_ack ? *s.largest_ack - start + 1 : 0;
        for (auto next = pending; distance >= threshold && next != s.awaiting_send.end() && *next <= *s.largest_ack;
             ++next)
        {
            distance -= *next >= start;
        }
        if (distance >= threshold && !s.skipped.empty())
        {
            auto gap = s.skipped.lower_bound(start);
            if (gap != s.skipped.begin() && std::prev(gap)->second >= start)
            {
                --gap;
            }
            for (; distance >= threshold && gap != s.skipped.end() && gap->first <= *s.largest_ack; ++gap)
            {
                distance -= std::min(gap->second, *s.largest_ack) - std::max(gap->first, start) + 1;
            }
        }
        const bool reordered = distance >= threshold;
        if (!reordered && p.time + delay > now)
        {
            s.loss_at = std::min(s.loss_at, p.time + delay);
            ++it;
            continue;
        }
        transport.flight -= p.size;
        cc::sample event{now, p.time, p.size, transport.flight};
        ++transport.traffic.packets_lost;
        if (p.content && p.content->datagram)
        {
            ++datagram_counts.lost;
        }
        if (eligible)
        {
            transport.reordering.lost(it->first, now);
        }
        if constexpr (tracing)
        {
            if (log)
            {
                log->packet(
                    "packet_lost",
                    p.packet_type,
                    it->first,
                    0,
                    {},
                    reordered ? "reordering_threshold" : "time_threshold",
                    {},
                    false,
                    id
                );
            }
        }
        if (id || p.route_id == active_route_id)
        {
            binding.loss(binding.controller, event);
            if (p.size > base_mtu && (!smallest_large_loss || p.size < smallest_large_loss))
            {
                smallest_large_loss = p.size;
            }
            if (p.ect0 && transport.ecn != ecn_state::failed)
            {
                transport.lost_ect0.emplace(it->first, p.time);
                if (transport.lost_ect0.size() > 256)
                {
                    transport.lost_ect0.erase(transport.lost_ect0.begin());
                }
            }
            if (p.ect0 && transport.ecn == ecn_state::capable && ++transport.marked_losses >= 10)
            {
                set_ecn(id, ecn_state::failed, "marked_packets_lost");
            }
        }
        resolve(p, loss_history::outcome::lost, now, id);
        if constexpr (tracing)
        {
            if (log)
            {
                log->metrics(*this, id, p.time);
            }
        }
        batch.prepend(p.content, [&](const item& frame) { expired = retransmitted(*frame, now) || expired; });
        it = s.sent.erase(it);
    }
    batch.finish();
    // One ACK or loss timer can declare an entire burst lost. Count it once
    // for path MTU discovery, but retain per-packet loss and recovery above.
    if (smallest_large_loss)
    {
        lost_large_packet(id, smallest_large_loss);
    }
    if (expired)
    {
        throw unacknowledged("QUIC peer acknowledged no copy of a frame");
    }
}

void connection_state::acknowledge_sent(
    kind level,
    packet_space& s,
    sent_history<sent_packet>::const_iterator it,
    std::uint32_t id,
    bool on_active_path,
    stamp now,
    bool fresh_rtt
)
{
    auto& transport = recovery_for(id);
    const auto& binding = controller_for(id);
    const auto& p = it->second;
    last_acknowledged = now;
    transport.unanswered_probes = 0;
    s.ack_confirmed_through = std::max(s.ack_confirmed_through, p.ack_through);
    transport.flight -= p.size;
    transport.backoff = 0;
    transport.pending_pto.reset();
    if (!transport.history.try_acknowledge(p.send_order))
    {
        resolve(p, loss_history::outcome::acknowledged, now, id);
    }
    if (id || (p.route_id == active_route_id && (on_active_path || has_validated_extra())))
    {
        if (transport.pmtu.large_losses && p.size >= transport.pmtu.smallest_loss)
        {
            transport.pmtu.large_losses = 0;
        }
        transport.delivered += p.size;
        auto elapsed = std::max(now - p.delivery_time, p.time - p.delivery_sent);
        auto interval = std::max(micros(1), std::chrono::duration_cast<micros>(elapsed));
        const auto rate = static_cast<std::uint64_t>(
            static_cast<double>(transport.delivered - p.delivered) * 1e6 / static_cast<double>(interval.count())
        );
        cc::sample event{
            now,
            p.time,
            p.size,
            transport.flight,
            transport.delivered,
            p.delivered,
            rate,
            transport.srtt,
            transport.latest,
            transport.validated_ecn,
            p.limited,
            fresh_rtt
        };
        binding.ack(binding.controller, event);
        if (log)
        {
            log->metrics(*this, id, p.time);
        }
        transport.last_delivery = now;
        transport.last_delivery_sent = std::max(transport.last_delivery_sent, p.time);
    }
    if (level == kind::application && p.phase == sent_phase)
    {
        phase_acked = true;
    }
    settle(p.content);
    s.sent.erase(it);
}

template <bool tracing>
void connection_state::ack(kind level, const wire::ack_frame& f, bool on_active_path, std::uint32_t id)
{
    auto& s = id ? paths.at(id).packets : space(level);
    auto& transport = recovery_for(id);
    const auto largest = f.ranges.front().last;
    if (largest >= s.next
        || ((!s.skipped.empty() || (!s.awaiting_send.empty() && s.awaiting_send.front() <= largest))
            && std::ranges::any_of(
                f.ranges,
                [&](const auto& range)
                {
                    const auto pending = std::ranges::lower_bound(s.awaiting_send, range.first);
                    const auto gap = s.skipped.upper_bound(range.last);
                    if ((pending != s.awaiting_send.end() && *pending <= range.last)
                        || (gap != s.skipped.begin() && std::prev(gap)->second >= range.first))
                    {
                        return true;
                    }
                    if (range.first >= s.skipped_floor)
                    {
                        return false;
                    }
                    // Filtered packets retain loss records even though they never reached the writer.
                    const auto first = s.sent.lower_bound(range.first);
                    const auto end = s.sent.upper_bound(std::min(range.last, s.skipped_floor - 1));
                    return std::ranges::any_of(
                        std::ranges::subrange(first, end),
                        [](const auto& e) { return e.second.filtered; }
                    );
                }
            )))
    {
        throw wire::error(10, "QUIC ACK for an unsent packet");
    }
    if (level == kind::handshake)
    {
        peer_validated = true;
    }
    const auto now = this->now();
    if (level == kind::application)
    {
        // Retained sends can still be settled, but pruned gaps cannot validate ECN feedback.
        if (!s.skipped_floor
            || std::ranges::all_of(f.ranges, [&](const auto& range) { return range.first >= s.skipped_floor; }))
        {
            validate_ecn(id, s, f, now);
        }
        ack_mtu(id, f, now);
    }
    const auto previous = s.largest_ack.value_or(0);
    const bool learn = level == kind::application && on_active_path;
    if (learn && !transport.reordering.losses.empty())
    {
        transport.reordering.feedback(f, previous, now);
    }
    // An old ACK can still settle a retained send. Only advance loss detection
    // when the largest acknowledged number can be checked against our history.
    const auto largest_sent = s.sent.find(largest);
    if (largest >= s.skipped_floor || largest_sent != s.sent.end())
    {
        s.largest_ack = std::max(s.largest_ack.value_or(0), largest);
    }
    if (on_active_path && largest_sent != s.sent.end() && (id || largest_sent->second.route_id == active_route_id))
    {
        transport.latest = std::max(micros(1), std::chrono::duration_cast<micros>(now - largest_sent->second.time));
        if (transport.minimum == micros::max())
        {
            transport.srtt = transport.latest;
            transport.variance = transport.latest / 2;
            transport.minimum = transport.latest;
        }
        else
        {
            transport.minimum = std::min(transport.minimum, transport.latest);
            auto adjusted = transport.latest;
            if (level == kind::application && confirmed)
            {
                const auto cap = remote.ack_delay * 1000;
                auto delay = micros(std::min(cap, std::min(f.delay, cap) << remote.ack_exponent));
                if (transport.latest - transport.minimum >= delay)
                {
                    adjusted -= delay;
                }
            }
            transport.variance = (3 * transport.variance + std::chrono::abs(transport.srtt - adjusted)) / 4;
            transport.srtt = (7 * transport.srtt + adjusted) / 8;
        }
    }
    for (auto r : f.ranges)
    {
        for (auto it = s.sent.lower_bound(r.first); it != s.sent.end() && it->first <= r.last;)
        {
            const auto number = it->first;
            // Only refresh an already proven window for a newly acknowledged gap
            // below an earlier ACK. In-order packets in the same range do not count.
            if (learn && now < transport.reordering.until && number + reordering_window::initial <= previous
                && it->second.packet_type == kind::application && !it->second.filtered
                && (id || it->second.route_id == active_route_id))
            {
                transport.reordering.observe(number, previous, now);
            }
            // Advance before settlement erases this record. The ordered list
            // keeps both iterators stable if a callback sends more packets.
            const auto current = it++;
            if (!s.submitting.empty() && std::ranges::find(s.submitting, number) != s.submitting.end())
            {
                // Its write has not completed: output_finished() settles it once the write reports its result.
                if (std::ranges::find(s.acked_submitting, number) == s.acked_submitting.end())
                {
                    s.acked_submitting.push_back(number);
                }
                continue;
            }
            // Only the largest newly acknowledged packet supplied the RTT
            // measurement above (RFC 9002, 5.1). Each packet still earns credit.
            acknowledge_sent(level, s, current, id, on_active_path, now, on_active_path && number == largest);
        }
    }
    detect_loss<tracing>(s, now, id);
}

void connection_state::abandon_output(stream_buffer& stream)
{
    // Nothing is queued or in flight for a stream whose bytes, and FIN if it sent one, were all acknowledged.
    if (stream.acknowledged == stream.total && (!stream.finish || stream.fin_acked))
    {
        return;
    }
    stream.backlog.reset();
    buffered_send -= stream.unsettled;
    stream.unsettled = 0;
    abandon_floor = frames_queued;
}

std::pair<item, std::size_t> connection_state::bundle(
    const packet_space& s,
    std::size_t room,
    std::size_t* ready_bytes
) const
{
    // Coalesce the reliable frames at the front of the queue that fit one packet. Every frame
    // but DATAGRAM without a length is self-delimiting, and those stay out of bundles.
    const auto& first = s.pending.front();
    std::size_t size = first->encoded_size();
    std::size_t count = 1;
    std::size_t ready = 1;
    for (; count < s.pending.size(); ++count)
    {
        const auto& next = s.pending[count];
        if (next->done || drop_abandoned(*next))
        {
            continue;
        }
        if (next->unreliable || size + next->encoded_size() > room)
        {
            break;
        }
        size += next->encoded_size();
        ++ready;
    }
    if (ready_bytes)
    {
        *ready_bytes = ready > 1 && ready == count ? size : 0;
    }
    if (ready == 1)
    {
        return {first, 1};
    }
    // Skipped slots are still retired in wire order. Size the ownership
    // list for the live frames only, including across abandoned streams.
    auto combined = item::make();
    combined->parts.reserve(ready);
    if (ready_bytes && *ready_bytes)
    {
        // No gaps or callback in this path. Seal from the queue, then
        // transfer its references directly to the sent packet.
        return {std::move(combined), count};
    }
    for (std::size_t i = 0; i < count; ++i)
    {
        if (!s.pending[i]->done)
        {
            combined->parts.push_back(s.pending[i]);
        }
    }
    return {std::move(combined), count};
}

void connection_state::schedule()
{
    if (queued || !open || !owner->live())
    {
        return;
    }
    queued = owner->host->defer(*this);
}

void connection_state::run_scheduled()
{
    run_scheduled([this] { flush_now(); });
}

void connection_state::flush_now()
{
    if (log)
    {
        flush<true>();
    }
    else
    {
        flush<false>();
    }
}

stamp connection_state::batch_deadline(const packet_space& packets) const
{
    // On an established backlogged path, wake for several earned datagrams together. Bound the
    // wait by both the observed RTT and the controller's remaining send window. Short writes
    // and probes use their ordinary deadlines.
    if (packets.pending.size() < 8 || !confirmed || !primary_port()->batched || has_validated_extra()
        || responding_to_migration() || !delivered || packets.pending.front()->encoded_size() < base_mtu / 2)
    {
        return next_send;
    }
    const auto mtu = send_mtu(0);
    const auto window = path.window(path.controller);
    const auto rate = path.rate(path.controller);
    const auto delay = std::clamp<std::int64_t>(srtt.count() / 4, 0, 100);
    const auto quantum = std::min<std::uint64_t>(
        {pacing_batch(rate, delivered, mtu),
         (rate / 1'000'000) * static_cast<std::uint64_t>(delay),
         window - std::min(window, in_flight()),
         std::min<std::size_t>(packets.pending.size(), 64) * mtu}
    );
    return quantum > mtu ? next_send + pacing_interval(quantum - mtu, rate) : next_send;
}

template <bool tracing>
void connection_state::flush()
{
    auto now = this->now();
    application_send_at = never;
    if (((output_blocked || zero_abandoned) && !has_validated_extra())
        || (send_retry_at != never && send_retry_at > now))
    {
        refresh();
        return;
    }
    send_retry_at = never;
    if (pending_pto)
    {
        send_pending_pto<tracing>(0);
    }
    for (const auto& [id, p] : paths)
    {
        if (p.recovery.pending_pto)
        {
            send_pending_pto<tracing>(id);
        }
    }
    if (!zero_abandoned && confirmed && pmtu.state == mtu_discovery::phase::idle)
    {
        // Confirmation proves delivery of our padded Initial on the original path.
        start_mtu(0, false, true);
        if (!multipath() && pmtu.due != never)
        {
            // Give streams from the initial flight time to complete before spending congestion
            // credit on MTU probes. Resumed connections may have a full window of early data.
            pmtu.due = now + (early_sent ? 3 : 1) * pto(true);
            pmtu.waiting_initial_flight = !early_sent;
        }
    }
    // A confirmed, backlogged transfer that has delivered its first window no longer
    // needs the startup delay. The probe still needs its own pacing and congestion credit.
    if (pmtu.waiting_initial_flight && delivered >= 10 * base_mtu && buffered_send >= 10 * base_mtu)
    {
        pmtu.due = std::min(pmtu.due, now);
        pmtu.waiting_initial_flight = false;
    }
    probe_mtu<tracing>(0, now);
    for (const auto& [id, p] : paths)
    {
        if (usable(id))
        {
            probe_mtu<tracing>(id, now);
        }
    }
    for (auto& [id, p] : paths)
    {
        if (!p.abandoned && !p.recovery.output_blocked && p.packets.ack_at <= now)
        {
            const auto via = usable(id) ? id : selected_path;
            // Feedback that no path can carry is dropped, not retried every millisecond.
            p.packets.ack_at =
                !usable(via) || send_on<tracing>(via, p.packets.ack_frame(now, id), {}, packet_probe::none, id)
                    ? never
                    : now + micros(1000);
        }
    }
    for (auto level : {kind::initial, kind::handshake, kind::application})
    {
        auto& s = space(level);
        auto tx_level = level == kind::application && !key(level).tx && early_sent ? kind::early : level;
        if (!key(tx_level).tx)
        {
            continue;
        }
        auto send_due_ack = [&]
        {
            if (output_blocked || s.ack_at > now || tx_level == kind::early)
            {
                return;
            }
            // A 1-RTT ACK counts in its ACK Delay the time it waits for the socket. Behind other datagrams or a busy
            // writer, its ACK Delay is written as the socket takes it, into a field wide enough for any wait.
            const auto& port = *primary_port();
            const bool restamp = level == kind::application && !port.transformed;
            // An ACK that has already waited most of the field's 131 ms takes its delay now, in a minimal field.
            const bool behind = restamp && (port.writing || !port.packets.empty())
                                && now - s.largest_time < std::chrono::milliseconds(100);
            ack_delay_slot slot{.largest_time = s.largest_time};
            auto frame = s.ack_frame(
                now,
                level == kind::application && multipath() ? std::optional<std::uint32_t>(0) : std::nullopt,
                level == kind::initial ? initial_payload_limit() : std::numeric_limits<std::size_t>::max(),
                behind ? &slot.offset : nullptr
            );
            if (send_packet<tracing>(
                    level,
                    frame,
                    {},
                    nullptr,
                    {},
                    packet_probe::none,
                    nullptr,
                    0,
                    restamp ? std::optional<ack_delay_slot>(slot) : std::nullopt
                ))
            {
                s.sent_ack(now);
            }
        };
        // Preserve application ACK priority when the socket has only one slot left.
        const auto& output = *primary_port();
        if (level == kind::application && output.packets.size() + output.jumbo_slots + 1 >= local_port::limit)
        {
            send_due_ack();
        }
        pacing_turn turn{.time = now};
        auto* pacing = tx_level == kind::application && s.pending.size() > 1 && now != never ? &turn : nullptr;
        if (pacing)
        {
            const auto deadline = batch_deadline(s);
            if (deadline > now && deadline > next_send)
            {
                application_send_at = deadline;
                send_due_ack();
                continue;
            }
            // Hand a lone bulk stream to the socket one UDP_SEGMENT message at a time.
            // A short leading stream (e.g. QPACK feedback) can share the first packet.
            // Check the ready slots, not their backing: a resumed write can begin with
            // a copied prefix. Timer-driven and inline flushes use the same port hint.
            constexpr auto slots = stream_buffer::ready_limit;
            if (output.segment_payload_limit && owner->connection_count == 1 && confirmed && !multipath() && !candidate
                && send_mtu(0) <= ethernet_payload && s.pending.size() >= slots && s.pending.size() <= slots + 1
                && s.pending.back()->shared_payload)
            {
                const auto& head = *s.pending.front();
                const auto* stream = s.pending.back()->stream.get();
                if (stream && stream->ready_frames == slots && stream->backlog && !stream->send_reset && head.scheduled
                    && !head.transmitted()
                    && (s.pending.size() == slots || head.encoded_size() < send_mtu(0) - short_header_budget))
                {
                    turn.payload_limit = output.segment_payload_limit;
                    // Expose the start of a window-limited write to the peer early enough
                    // for its first ACK to overlap the remaining packet construction.
                    const auto& start = *s.pending[s.pending.size() - slots];
                    if (!stream->finish && stream->total == owner->config->stream_window
                        && stream->total >= std::uint64_t{2} * output.segment_payload_limit && !start.offset
                        && start.stream.get() == stream)
                    {
                        turn.payload_limit /= 2;
                    }
                }
            }
        }
        const auto fixed_room = !tracing && pacing && confirmed && connected && !closing && !multipath() && !candidate
                                        && !zero_abandoned && !has_validated_extra() && output.batched
                                        && !output.transformed && send_mtu(0) <= ethernet_payload
                                    ? send_mtu(0) - short_header_budget
                                    : 0;
        while (!s.pending.empty())
        {
            auto& first = *s.pending.front();
            if (first.done || drop_abandoned(first))
            {
                s.pop_pending();
                continue;
            }
            // A scheduled full STREAM on the primary path will neither
            // split nor bundle. Keep its reference in the ready queue until
            // sent history takes it. No transfer occurs on a blocked send.
            bool handoff = fixed_room && first.scheduled && first.encoded_size() == fixed_room;
            auto content = handoff ? item{} : s.pending.front();
            if (tx_level == kind::initial && !token.empty())
            {
                fit_initial_frame(s, content);
            }
            // Send the first congestion window as one flight so a fragmented ClientHello and its
            // 0-RTT stream data can leave before the peer returns its handshake.
            const bool paced = connected || sent_bytes >= 10 * base_mtu;
            bool single_stream = false;
            std::size_t frame_budget = 0;
            if (handoff)
            {
                if (!send_stream_run(s, turn, fixed_room))
                {
                    break;
                }
                single_stream = true;
            }
            else if (tx_level == kind::application && has_validated_extra())
            {
                const auto budget = std::max(base_mtu, content->encoded_size() + short_header_budget);
                if (content->unreliable && !fit_application_frame(s, content, largest_send_mtu()))
                {
                    continue;
                }
                const auto choice = select_path(budget, now, content->unreliable);
                if (choice.ready_at > now)
                {
                    application_send_at = choice.ready_at;
                    break;
                }
                if (!fit_application_frame(
                        s,
                        content,
                        content->unreliable ? send_mtu(choice.id) : packetization_mtu(choice.id)
                    ))
                {
                    continue;
                }
                auto pn = application_space(choice.id).next;
                if (!send_on<tracing>(choice.id, content->data, content))
                {
                    const auto& recovery = recovery_for(choice.id);
                    if (recovery.output_blocked || recovery.batch_blocked)
                    {
                        continue;
                    }
                    break;
                }
                switch_path(choice.id, "scheduler");
                if constexpr (tracing)
                {
                    log->selection(
                        choice.id,
                        pn,
                        choice.smoothed_rtt,
                        path.policy_name,
                        recovery_for(choice.id).qlog_tuple.value_or(0)
                    );
                }
            }
            else
            {
                if (paced && next_send > now)
                {
                    break;
                }
                std::size_t count = 1;
                std::size_t ready_bytes = 0;
                if (tx_level == kind::application)
                {
                    const auto mtu = content->unreliable ? send_mtu(0) : packetization_mtu(0);
                    if (!fit_application_frame(s, content, mtu))
                    {
                        continue;
                    }
                    // A full STREAM frame already occupies the whole packet. Avoid
                    // probing the next stream and retaining another frame reference.
                    const auto room = mtu - short_header_budget;
                    if (pacing && output.batched && mtu <= ethernet_payload)
                    {
                        frame_budget = room;
                    }
                    if (!content->unreliable && content->encoded_size() < room && s.pending.size() > 1)
                    {
                        auto [group, slots] = bundle(s, room, fixed_room ? &ready_bytes : nullptr);
                        if (slots > 1
                            && in_flight() + pending_packet_size(tx_level, group, ready_bytes)
                                   <= path.window(path.controller))
                        {
                            content = std::move(group);
                            count = slots;
                        }
                    }
                }
                // The writer sends this burst after flush. Use the eligibility timestamp for
                // pacing, so the time spent building earlier packets cannot shrink its credit.
                // The ready queue owns a single STREAM until pop_pending, including on
                // failure. Transfer our reference directly to recovery. Bundles and
                // datagrams still need their local owner for post-send bookkeeping.
                single_stream = count == 1 && !content->datagram && (content->bytes || content->fin);
                auto packet = single_stream ? std::exchange(content, {}) : content;
                const auto payload = bytes{packet->data};
                if (count > 1 && ready_bytes)
                {
                    if (!send_bundle(std::move(packet), *pacing, count, ready_bytes, frame_budget))
                    {
                        break;
                    }
                    handoff = true;
                }
                else
                {
                    if (!send_packet<
                            tracing>(tx_level, payload, std::move(packet), nullptr, {}, packet_probe::none, pacing))
                    {
                        break;
                    }
                    // Retire slots in wire order, including abandoned frames skipped by bundle().
                    for (std::size_t i = 1; i < count; ++i)
                    {
                        s.pop_pending(frame_budget);
                    }
                }
                if (count > 1)
                {
                    content->queued = false;
                }
            }
            if (!handoff)
            {
                s.pop_pending(frame_budget);
            }
            // A full last STREAM packet may leave no room for the ACK. A peer
            // waiting for both directions to finish then sits idle for the
            // entire delayed ACK interval. Use the ordinary ACK writer here.
            if (s.ack_at != never && s.ack_at > now && s.eliciting && s.pending.empty() && tx_level == kind::application
                && !ack_rate.received_sequence && !multipath() && (single_stream || content->carries_stream_data()))
            {
                s.ack_at = now;
            }
            // The first eligible packet had its chance to carry the ACK. Emit any remaining due
            // feedback before further data can exhaust socket or anti-amplification credit.
            if (level == kind::application && s.ack_at <= now)
            {
                send_due_ack();
            }
            if (!single_stream && content->datagram)
            {
                release_datagram(*content);
                buffer{}.swap(content->data); // ACK and loss accounting only need packet metadata.
            }
        }
        // Send any due ACK that did not fit alongside data, even when the congestion window or pacer is blocked.
        send_due_ack();
    }
    if constexpr (tracing)
    {
        if (log)
        {
            log->flush_counters(*this);
        }
    }
    refresh();
}

stamp connection_state::idle_deadline() const
{
    auto timeout = local.idle ? local.idle : remote.idle;
    if (remote.idle)
    {
        timeout = std::min(timeout, remote.idle);
    }
    if (!timeout
        || std::cmp_greater(timeout, std::chrono::duration_cast<std::chrono::milliseconds>(never - idle_since).count()))
    {
        return never;
    }
    auto longest = zero_abandoned ? micros{} : pto(true);
    for (const auto& [id, p] : paths)
    {
        if (p.validation.validated)
        {
            longest = std::max(longest, pto(true, id));
        }
    }
    return idle_since + std::max(std::chrono::duration_cast<micros>(std::chrono::milliseconds(timeout)), 3 * longest);
}

stamp connection_state::keep_alive_deadline() const
{
    const auto& period = owner->config->keep_alive;
    if (!period || keep_alive_sent || !connected || closing || !open)
    {
        return never;
    }
    auto interval = std::chrono::duration_cast<micros>(*period);
    auto timeout = local.idle ? local.idle : remote.idle;
    if (remote.idle)
    {
        timeout = std::min(timeout, remote.idle);
    }
    if (timeout)
    {
        // At least twice per idle timeout, so that one PING and its acknowledgement fit in it.
        interval = std::min(interval, std::chrono::duration_cast<micros>(std::chrono::milliseconds(timeout)) / 2);
    }
    if (interval >= never - last_received)
    {
        return never;
    }
    return last_received + interval;
}

stamp connection_state::ack_deadline() const
{
    // The oldest ack-eliciting packet that awaits an acknowledgment, on a path whose writer is not waiting (its packets
    // have not all left, and those that wait are restamped when they do) and that has run unanswered_probe_limit
    // probe timeouts since its last new acknowledgment that the peer followed with packets of its own.
    auto oldest = never;
    const auto consider = [&](const packet_space& s, const path_recovery& r)
    {
        if (!s.sent.empty() && r.stalled_since == never && r.unanswered_probes >= unanswered_probe_limit)
        {
            oldest = std::min(oldest, s.sent.begin()->second.time);
        }
    };
    consider(spaces[0], *this);
    consider(spaces[1], *this);
    if (!zero_abandoned)
    {
        consider(spaces[2], *this);
    }
    for (const auto& [id, p] : paths)
    {
        if (p.validation.validated)
        {
            consider(p.packets, p.recovery);
        }
    }
    if (oldest == never)
    {
        return never;
    }
    // The peer must still be sending: one that went quiet is the idle timeout's, or waited for without one.
    const auto period = retransmission_period();
    return now() - last_received < period / 2 ? std::max(oldest, last_acknowledged) + period : never;
}

namespace
{
// The probe timeout after `backoff` rounds without an acknowledgment: doubled each round, up to a minute (or one probe
// timeout where that is longer). A peer that has gone is the idle timeout's to give up on; one that comes back after
// a long outage hears from us within a minute, and the bound on a peer that keeps sending without acknowledging
// (ack_deadline) counts a round at least every minute.
micros backed_off(micros pto, unsigned backoff)
{
    return std::min(pto * (1U << std::min(backoff, 16U)), std::max(pto, micros(std::chrono::minutes(1))));
}
} // namespace

stamp connection_state::validation_deadline() const
{
    if (pending_pto || (!key(kind::initial).tx && !key(kind::handshake).tx) || server() || confirmed || peer_validated
        || !spaces[0].sent.empty() || !spaces[1].sent.empty())
    {
        return never;
    }
    return std::max({idle_since, spaces[0].last_sent, spaces[1].last_sent}) + backed_off(pto(false), backoff);
}

namespace
{
stamp probe_time(const packet_space& space, micros pto, unsigned backoff)
{
    return space.sent.empty() ? never : space.last_sent + backed_off(pto, backoff);
}
} // namespace

void connection_state::refresh()
{
    auto now = this->now();
    auto when = std::min(
        {idle_deadline(),
         ack_deadline(),
         keep_alive_deadline(),
         validation_deadline(),
         connected ? never : handshake_deadline,
         ecn_deadline,
         mtu_deadline(0),
         previous_expiry,
         early_expiry}
    );
    if (candidate)
    {
        when = std::min({when, candidate->deadline, candidate->retry_at});
    }
    for (const auto& [id, p] : paths)
    {
        when = std::min({when, p.validation.deadline, p.validation.retry_at});
        if (p.validation.validated)
        {
            when = std::min(
                {when,
                 p.recovery.ecn_deadline,
                 mtu_deadline(id),
                 p.packets.loss_at,
                 stall_limit(id),
                 p.recovery.pending_pto || p.recovery.stalled_since != never
                     ? never
                     : probe_time(p.packets, pto(true, id), p.recovery.backoff)}
            );
        }
    }
    if (has_validated_extra())
    {
        when = std::min(when, stall_limit(0));
    }
    const bool output_available = (!output_blocked && !zero_abandoned) || has_validated_extra();
    const bool can_send = output_available && send_retry_at == never;
    if (can_send)
    {
        when = std::min(when, application_send_at);
        for (const auto& [id, p] : paths)
        {
            if (!p.abandoned && !p.recovery.output_blocked)
            {
                when = std::min(when, p.packets.ack_at);
            }
        }
    }
    else if (output_available)
    {
        when = std::min(when, send_retry_at);
    }
    const bool candidate_credit =
        !responding_to_migration()
        || (candidate->sent + base_mtu <= 10 * base_mtu
            && (candidate->reachable || candidate->sent + base_mtu <= 3 * candidate->received));
    const bool permitted =
        candidate_credit && (!server() || address_valid || sent_bytes + base_mtu <= 3 * received_bytes);
    if (permitted)
    {
        for (auto level : {kind::initial, kind::handshake, kind::application})
        {
            auto& s = space(level);
            if (!key(level).tx && (level != kind::application || !key(kind::early).tx))
            {
                continue;
            }
            when = std::min(when, s.loss_at);
            if (can_send && !output_blocked)
            {
                when = std::min(when, s.ack_at);
            }
            // No probe timeout while the writer waits for the socket: nothing it holds has left yet.
            if (!pending_pto && stalled_since == never && !s.sent.empty()
                && (level != kind::application || (confirmed && !zero_abandoned)))
            {
                when = std::min(when, s.last_sent + backed_off(pto(level == kind::application), backoff));
            }
            const auto tx_level = level == kind::application && !key(level).tx && early_sent ? kind::early : level;
            if (can_send && !output_blocked && key(tx_level).tx
                && (level != kind::application || (!has_validated_extra() && !batch_blocked)) && !s.pending.empty())
            {
                const auto size = pending_packet_size(tx_level, s.pending.front());
                if (in_flight() + size <= path.window(path.controller)
                    && (!server() || address_valid || sent_bytes + size <= 3 * received_bytes)
                    && (!responding_to_migration()
                        || (candidate->sent + size <= 10 * base_mtu
                            && (candidate->reachable || candidate->sent + size <= 3 * candidate->received))))
                {
                    const auto paced = level == kind::application && application_send_at != never
                                           ? std::max(next_send, application_send_at)
                                           : next_send;
                    when = std::min(when, std::max(now, paced));
                }
            }
        }
    }
    if (when == never)
    {
        owner->host->disarm(*this);
        expiry = armed_expiry = never;
        return;
    }
    expiry = when;
    // Postponing a deadline can reuse an earlier alarm. The callback checks the latest
    // deadline before running recovery. Earlier deadlines still replace the existing alarm.
    if (armed_expiry <= when)
    {
        return;
    }
    armed_expiry = when;
    owner->host->arm(*this, when);
}

void connection_state::on_timer()
{
    const auto alarm = std::exchange(armed_expiry, never);
    try
    {
        if (expiry > alarm && expiry > now())
        {
            refresh();
            return;
        }
        expiry = never;
        if (log)
        {
            timeout<true>();
        }
        else
        {
            timeout<false>();
        }
    }
    catch (...)
    {
        fail(std::current_exception());
    }
}

template <bool tracing>
void connection_state::timeout()
{
    auto now = this->now();
    if (previous_expiry <= now)
    {
        previous_rx.reset();
        previous_expiry = never;
    }
    for (auto& [id, p] : paths)
    {
        if (p.validation.deadline <= now)
        {
            abandon_extra(id);
            if (!open)
            {
                return;
            }
        }
        else if (p.validation.validated)
        {
            check_ecn_timer(id, now);
        }
        else if (p.validation.retry_at <= now)
        {
            probe_path(p.validation, id);
        }
    }
    check_ecn_timer(0, now);
    if (early_expiry <= now)
    {
        key(kind::early).rx.reset();
        early_expiry = never;
    }
    if (now >= idle_deadline())
    {
        failure = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::connection_aborted)));
        if constexpr (tracing)
        {
            finish_log("local", "idle_timeout");
        }
        stop();
        return;
    }
    if (now >= ack_deadline())
    {
        throw unacknowledged("QUIC peer acknowledged nothing");
    }
    if (now >= keep_alive_deadline())
    {
        keep_alive_sent = true;
        enqueue(kind::application, wire::encode(wire::ping_frame{}));
    }
    if (!connected && now >= handshake_deadline)
    {
        // Abandon the handshake silently, like an idle timeout: the peer may never have sent more than one Initial.
        // qlog has no handshake timeout trigger; stop() records the close as aborted.
        failure = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::timed_out)));
        stop();
        return;
    }
    if (candidate)
    {
        if (now >= candidate->deadline)
        {
            abandon_path();
        }
        else
        {
            probe_path(*candidate);
        }
    }
    if (now >= validation_deadline())
    {
        const auto level = key(kind::handshake).tx ? kind::handshake : kind::initial;
        select_pto(level, 0, true);
    }
    if (has_validated_extra())
    {
        auto service = [&](std::uint32_t id)
        {
            if (!usable(id))
            {
                return;
            }
            auto& s = application_space(id);
            auto& r = recovery_for(id);
            if (s.loss_at <= now)
            {
                detect_loss<tracing>(s, now, id);
            }
            if (stall_limit(id) <= now && has_alternative(id))
            {
                // A writer that cannot write for three probe timeouts fails the path; the others carry its data.
                retire_data_path(id, "socket_error");
                return;
            }
            if (r.pending_pto || r.stalled_since != never || probe_time(s, pto(true, id), r.backoff) > now)
            {
                return;
            }
            if (has_alternative(id) && path.abandon_after_pto(path.state.get(), id, r.backoff))
            {
                retire_data_path(id, "probe_timeout");
                return;
            }
            select_pto(kind::application, id, true);
        };
        service(0);
        for (const auto& [id, p] : paths)
        {
            service(id);
        }
    }
    for (auto level : {kind::initial, kind::handshake, kind::application})
    {
        if (level == kind::application && (has_validated_extra() || zero_abandoned))
        {
            continue;
        }
        auto& s = space(level);
        if (s.loss_at <= now)
        {
            detect_loss<tracing>(s, now);
        }
        else if (
            !pending_pto && stalled_since == never && key(level).tx && (level != kind::application || confirmed)
            && probe_time(s, pto(level == kind::application), backoff) <= now
        )
        {
            select_pto(level, 0, false);
            break;
        }
    }
    flush<tracing>();
    notify();
}

template void connection_state::send_pending_pto<false>(std::uint32_t);
template void connection_state::send_pending_pto<true>(std::uint32_t);
template void connection_state::detect_loss<false>(packet_space&, stamp, std::uint32_t);
template void connection_state::detect_loss<true>(packet_space&, stamp, std::uint32_t);
template void connection_state::flush<false>();
template void connection_state::flush<true>();
template void connection_state::timeout<false>();
template void connection_state::timeout<true>();
template void connection_state::ack<false>(kind, const wire::ack_frame&, bool, std::uint32_t);
template void connection_state::ack<true>(kind, const wire::ack_frame&, bool, std::uint32_t);
} // namespace pace::quic::detail
