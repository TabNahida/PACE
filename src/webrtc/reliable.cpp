#include "tls/wire.hpp"
#include "webrtc/sctp.hpp"

#include <algorithm>

namespace pace::webrtc::detail
{
using namespace tls::wire;
using namespace std::chrono_literals;

bool sctp_engine::can_queue(std::size_t size) const
{
    return stats.buffered_bytes + size <= capacity && tx_.size() + (size + mtu - 1) / mtu <= queue_limit;
}

void sctp_engine::enqueue(channel_state& channel, std::uint32_t ppid, bytes payload, time now)
{
    // OPEN and ACK always use ordered, fully reliable DATA, independent
    // of the user-data policy advertised in OPEN (RFC 8832 section 6).
    const auto& options = channel.options;
    const bool ordered = ppid == 50 || options.ordered;
    const std::uint16_t ssn = ordered ? channel.next_send++ : 0;
    std::shared_ptr<policy> delivery;
    if (ppid != 50 && (options.max_packet_lifetime || options.max_retransmits))
    {
        const auto expiry = options.max_packet_lifetime ? now + *options.max_packet_lifetime : time::max();
        const auto last = next_ + static_cast<std::uint32_t>((payload.size() - 1) / mtu);
        delivery =
            std::make_shared<policy>(policy{channel.id, ssn, ordered, options.max_retransmits, expiry, next_, last});
        next_expiry_ = std::min(next_expiry_, expiry);
    }
    std::size_t offset = 0;
    while (offset < payload.size())
    {
        auto part = payload.subspan(offset, std::min(mtu, payload.size() - offset));
        const auto flags = (ordered ? 0 : 4) | (offset ? 0 : 2) | (offset + part.size() == payload.size() ? 1 : 0);
        buffer data;
        integer(data, 4, next_);
        integer(data, 2, channel.id);
        integer(data, 2, ssn);
        integer(data, 4, ppid);
        append(data, part);
        channel.last_assigned = next_;
        tx_.push_back({next_++, part.size(), packet(0, flags, data)});
        tx_.back().delivery = delivery;
        stats.buffered_bytes += part.size();
        offset += part.size();
    }
}

void sctp_engine::retransmit(transmission& data, time now)
{
    if (data.delivery
        && ((data.delivery->retries && data.retries >= *data.delivery->retries) || data.delivery->deadline <= now))
    {
        abandon(*data.delivery);
        return;
    }
    if (++data.unanswered > 8)
    {
        throw std::system_error(std::make_error_code(std::errc::timed_out), "SCTP data");
    }
    ++data.retries;
    data.sent = now;
    data.missing = 0;
    ++stats.retransmissions;
    output.push_back(data.packet);
}

void sctp_engine::transmit(time now)
{
    // An outstanding window probe is the only packet in flight. Back off
    // independently of congestion control and resume on fresh credit.
    if (sent_ && !tx_.front().abandoned() && tx_.front().probe_interval.count())
    {
        auto& probe = tx_.front();
        if (peer_window_ >= probe.size)
        {
            probe.probe_interval = {};
            retransmit(probe, now);
        }
        else if (probe.sent + probe.probe_interval <= now)
        {
            probe.probe_interval = std::min(60000ms, probe.probe_interval * 2);
            retransmit(probe, now);
        }
        return;
    }
    if (sent_ && !tx_.front().abandoned() && tx_.front().sent + rto_ <= now)
    {
        threshold_ = std::max(cwnd_ / 2, 4 * mtu);
        cwnd_ = mtu;
        credit_ = 0;
        rto_ = std::min(60000ms, rto_ * 2);
        retransmit(tx_.front(), now);
        return;
    }
    // Limit each flight to the ICE datagram queue. Selectively acknowledged
    // chunks stay in memory until the cumulative ACK passes them.
    std::size_t flight = 0;
    for (std::size_t i = 0; i < sent_; ++i)
    {
        if (!tx_[i].gap)
        {
            flight += tx_[i].size;
        }
    }
    while (sent_ < tx_.size() && sent_ < flight_limit)
    {
        auto& chunk = tx_[sent_];
        if (chunk.abandoned())
        {
            ++sent_;
            continue;
        }
        if (flight + chunk.size > std::min(peer_window_, cwnd_))
        {
            if (sent_ || chunk.size > cwnd_)
            {
                probe_due_ = time::max();
                break;
            }
            // Allow the receiver to advertise a larger window before probing.
            // Probe on timeout in case that window update was lost.
            if (probe_due_ == time::max())
            {
                probe_due_ = now + rto_;
            }
            if (now < probe_due_)
            {
                break;
            }
            chunk.probe_interval = std::min(60000ms, rto_ * 2);
        }
        probe_due_ = time::max();
        flight += chunk.size;
        chunk.sent = now;
        output.push_back(chunk.packet);
        ++sent_;
        ++stats.data_sent;
    }
    if (sent_ == tx_.size() || sent_ >= flight_limit)
    {
        probe_due_ = time::max();
    }
}

void sctp_engine::acknowledge(bytes body, time now)
{
    reader input(body);
    const auto cumulative = input.integer(4);
    const auto window = input.integer(4);
    const auto ranges = input.integer(2);
    const auto duplicates = input.integer(2);
    if (input.remaining() != std::size_t{4} * (ranges + duplicates))
    {
        reject("invalid SCTP SACK length");
    }
    const auto advance = cumulative - cumulative_;
    if (advance > sent_)
    {
        return; // stale or acknowledges data we never sent
    }
    std::array<bool, queue_limit> gaps{};
    unsigned highest = 0;
    for (unsigned i = 0; i < ranges; ++i)
    {
        auto start = input.integer(2);
        auto end = input.integer(2);
        if (start <= highest || end < start || end > sent_ - advance)
        {
            return;
        }
        highest = end;
        for (auto n = start; n <= end; ++n)
        {
            gaps[n - 1] = true;
        }
    }
    peer_window_ = window;
    if (!advance && sent_ && tx_.front().probe_interval.count())
    {
        // RFC 9260 section 6.1. A SACK with a closed window confirms
        // liveness, but cannot replenish a PR-SCTP retransmission budget.
        tx_.front().unanswered = 0;
    }
    std::size_t acknowledged = 0;
    for (std::size_t i = 0; i < advance; ++i)
    {
        auto& entry = tx_.front();
        if (!entry.gap)
        {
            acknowledged += entry.size;
        }
        if (!i && !entry.retries && !entry.gap && !entry.abandoned())
        {
            const auto elapsed = std::max(1ms, std::chrono::duration_cast<std::chrono::milliseconds>(now - entry.sent));
            if (!srtt_.count())
            {
                srtt_ = elapsed;
                variation_ = elapsed / 2;
            }
            else
            {
                variation_ = (3 * variation_ + std::chrono::abs(srtt_ - elapsed)) / 4;
                srtt_ = (7 * srtt_ + elapsed) / 8;
            }
            rto_ = std::clamp(srtt_ + 4 * variation_, 1000ms, 60000ms);
        }
        stats.buffered_bytes -= entry.size;
        tx_.pop_front();
    }
    cumulative_ = cumulative;
    sent_ -= advance;
    // Only new gap acknowledgements count as loss reports.
    bool later = false;
    bool loss = false;
    for (std::size_t i = sent_; i > 0; --i)
    {
        auto& data = tx_[i - 1];
        if (data.abandoned())
        {
            continue;
        }
        if (gaps[i - 1] && !data.gap)
        {
            acknowledged += data.size;
            later = true;
        }
        else if (!gaps[i - 1] && later && ++data.missing == 3)
        {
            retransmit(data, now);
            loss = true;
        }
        data.gap = gaps[i - 1];
    }
    if (loss)
    {
        cwnd_ = threshold_ = std::max(4 * mtu, cwnd_ / 2);
        credit_ = 0;
    }
    else if (advance && cwnd_ < capacity)
    {
        if (cwnd_ <= threshold_)
        {
            cwnd_ += std::min(mtu, acknowledged);
        }
        else
        {
            credit_ += acknowledged;
            if (credit_ >= cwnd_)
            {
                credit_ -= cwnd_;
                cwnd_ += mtu;
            }
        }
    }
}

std::size_t sctp_engine::window() const
{
    const auto used = stats.received_bytes + messages_ * 128;
    return used < capacity ? capacity - used : 0;
}

void sctp_engine::update_window()
{
    // A burst of local reads changes only the advertised credit. Replace
    // the last unsent SACK with the same gap information and fresh credit.
    // DATA arrivals still queue separate loss reports for fast retransmit.
    if (!output.empty() && output.back()[12] == std::byte{3})
    {
        output.pop_back();
    }
    sack();
}

void sctp_engine::sack()
{
    std::vector<std::uint32_t> distances;
    distances.reserve(gaps_.size());
    for (auto tsn : gaps_)
    {
        distances.push_back(tsn - received_);
    }
    std::ranges::sort(distances);
    buffer ranges;
    for (std::size_t i = 0; i < distances.size() && ranges.size() < 1100;)
    {
        const auto start = distances[i++];
        while (i < distances.size() && distances[i] == distances[i - 1] + 1)
        {
            ++i;
        }
        integer(ranges, 2, start);
        integer(ranges, 2, distances[i - 1]);
    }
    buffer body;
    integer(body, 4, received_);
    integer(body, 4, window());
    integer(body, 2, ranges.size() / 4);
    integer(body, 2, 0);
    append(body, ranges);
    output.push_back(packet(3, 0, body));
}

void sctp_engine::data(unsigned flags, bytes body)
{
    reader input(body);
    const auto tsn = input.integer(4);
    const auto id = static_cast<std::uint16_t>(input.integer(2));
    const auto ssn = static_cast<std::uint16_t>(input.integer(2));
    const auto ppid = input.integer(4);
    auto payload = input.take(input.remaining());
    const auto distance = tsn - received_;
    if (!distance || distance > 4096 || gaps_.contains(tsn))
    {
        return;
    }
    if (id >= negotiated_ || payload.empty())
    {
        reject("invalid SCTP DATA");
    }
    if (payload.size() > window() || fragments_ >= 4096)
    {
        return;
    }
    if (distance > 1 && payload.size() + mtu > window())
    {
        return;
    }
    ++stats.data_received;
    gaps_.insert(tsn);
    while (gaps_.erase(received_ + 1))
    {
        ++received_;
    }
    if (flags & 4)
    {
        unordered_data(tsn, id, flags, ppid, payload);
        return;
    }

    // Reassembly is independent for each stream and SSN. With classic DATA,
    // all fragments of a user message must occupy consecutive TSNs.
    if (static_cast<std::uint16_t>(ssn - expected_[id]) >= 4096)
    {
        reject("SCTP stream sequence outside receive window");
    }
    auto [it, inserted] = partial_.try_emplace({id, ssn});
    auto& message = it->second;
    if (inserted)
    {
        message.ppid = ppid;
    }
    if (message.ppid != ppid || ((flags & 2) && message.first) || ((flags & 1) && message.last))
    {
        reject("conflicting SCTP fragments");
    }
    if (flags & 2)
    {
        message.first = tsn;
    }
    if (flags & 1)
    {
        message.last = tsn;
    }
    message.size += payload.size();
    if (message.size > (ppid == 50 ? 131082 : receive_limit_))
    {
        reject("SCTP message exceeds limit");
    }
    message.pieces.emplace(tsn, copy(payload));
    stats.received_bytes += payload.size();
    ++fragments_;
    // A new OPEN can overtake the response to our reciprocal reset. Keep
    // these SSNs for the next generation until the old handle is retired.
    if (auto current = channels_.find(id); current != channels_.end() && current->second->incoming_reset)
    {
        return;
    }
    assemble(id);
}

void sctp_engine::assemble(std::uint16_t id, std::optional<std::uint16_t> through)
{
    for (;;)
    {
        const bool skipping = through && static_cast<std::uint16_t>(*through - expected_[id]) < 0x8000;
        auto next = partial_.find({id, expected_[id]});
        if (next == partial_.end())
        {
            if (!skipping)
            {
                break;
            }
            // Jump across empty ranges, including SSN wrap. The work done
            // for a FORWARD TSN depends on buffered entries, not the gap.
            const auto start = expected_[id];
            auto pending = partial_.lower_bound({id, start});
            if (*through < start && (pending == partial_.end() || pending->first.first != id))
            {
                pending = partial_.lower_bound({id, 0});
            }
            expected_[id] = static_cast<std::uint16_t>(*through + 1);
            if (pending != partial_.end() && pending->first.first == id
                && static_cast<std::uint16_t>(pending->first.second - start)
                       <= static_cast<std::uint16_t>(*through - start))
            {
                expected_[id] = pending->first.second;
            }
            continue;
        }
        auto& entry = next->second;
        const bool ends = entry.first && entry.last;
        const auto count = ends ? *entry.last - *entry.first : 0;
        if (ends && (count >= 4096 || entry.pieces.size() > count + 1))
        {
            reject("invalid SCTP fragment range");
        }
        if (!ends || entry.pieces.size() != count + 1)
        {
            if (!skipping)
            {
                break;
            }
            fragments_ -= entry.pieces.size();
            stats.received_bytes -= entry.size;
            partial_.erase(next);
            ++expected_[id];
            continue;
        }
        buffer joined;
        joined.reserve(entry.size);
        for (std::uint32_t n = 0; n <= count; ++n)
        {
            auto piece = entry.pieces.find(*entry.first + n);
            if (piece == entry.pieces.end())
            {
                reject("nonconsecutive SCTP fragments");
            }
            append(joined, piece->second);
        }
        const auto kind = entry.ppid;
        fragments_ -= entry.pieces.size();
        stats.received_bytes -= entry.size;
        partial_.erase(next);
        ++expected_[id];
        deliver(id, kind, std::move(joined));
    }
}
} // namespace pace::webrtc::detail
