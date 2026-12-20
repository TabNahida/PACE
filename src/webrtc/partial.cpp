#include "tls/wire.hpp"
#include "webrtc/sctp.hpp"

#include <algorithm>

namespace pace::webrtc::detail
{
using namespace tls::wire;

void sctp_engine::abandon(policy& delivery)
{
    if (delivery.abandoned)
    {
        return;
    }
    delivery.abandoned = true;
    ++stats.abandoned_messages;
    // Retain only sequence information until the peer confirms the skip.
    // This includes fragments which have not reached the send window yet.
    for (auto& entry : tx_)
    {
        if (entry.delivery.get() == &delivery)
        {
            stats.buffered_bytes -= entry.size;
            entry.size = 0;
            buffer{}.swap(entry.packet);
        }
    }
    std::erase_if(
        output,
        [&](const buffer& wire)
        {
            if (wire[12] != std::byte{0})
            {
                return false;
            }
            reader input(bytes(wire).subspan(16));
            return input.integer(4) - delivery.first <= delivery.last - delivery.first;
        }
    );
}

void sctp_engine::expire(time now)
{
    if (now < next_expiry_)
    {
        return;
    }
    next_expiry_ = time::max();
    for (auto& entry : tx_)
    {
        if (entry.delivery && !entry.abandoned())
        {
            if (entry.delivery->deadline <= now)
            {
                abandon(*entry.delivery);
            }
            else
            {
                next_expiry_ = std::min(next_expiry_, entry.delivery->deadline);
            }
        }
    }
}

void sctp_engine::forward(time now)
{
    if (tx_.empty() || !tx_.front().abandoned())
    {
        forward_timer_ = {};
        return;
    }

    // RFC 3758 section 3.5. Never skip a reliable or merely gap-acked
    // message. Include only the last abandoned ordered SSN per stream.
    std::array<std::optional<std::uint16_t>, streams> last{};
    std::size_t count = 0;
    for (const auto& entry : tx_)
    {
        if (!entry.abandoned())
        {
            break;
        }
        if (entry.delivery->ordered)
        {
            last[entry.delivery->id] = entry.delivery->ssn;
        }
        ++count;
    }
    const auto target = tx_[count - 1].tsn;
    if (!forward_timer_.packet.empty() && target == forwarded_)
    {
        if (now >= forward_timer_.due)
        {
            retry(forward_timer_, now);
            ++stats.forward_tsns_sent;
        }
        return;
    }

    buffer body;
    integer(body, 4, target);
    for (std::size_t i = 0; i < last.size(); ++i)
    {
        if (const auto& sequence = last[i])
        {
            integer(body, 2, i);
            integer(body, 2, *sequence);
        }
    }
    sent_ = std::max(sent_, count);
    forwarded_ = target;
    start(forward_timer_, packet(192, 0, body), now);
    ++stats.forward_tsns_sent;
}

void sctp_engine::skip(bytes body)
{
    reader input(body);
    const auto target = input.integer(4);
    if (input.remaining() % 4)
    {
        reject("invalid FORWARD TSN length");
    }
    if (static_cast<std::int32_t>(target - received_) <= 0)
    {
        // Still SACK stale retransmissions in case the last ACK was lost.
        return;
    }
    std::array<std::optional<std::uint16_t>, streams> through{};
    while (!input.empty())
    {
        const auto id = input.integer(2);
        const auto ssn = static_cast<std::uint16_t>(input.integer(2));
        if (id >= negotiated_)
        {
            reject("invalid FORWARD TSN stream");
        }
        const auto distance = static_cast<std::uint16_t>(ssn - expected_[id]);
        auto& latest = through[id];
        if (distance < 0x8000 && (!latest || distance > static_cast<std::uint16_t>(*latest - expected_[id])))
        {
            latest = ssn;
        }
    }

    ++stats.forward_tsns_received;
    std::erase_if(gaps_, [&](auto tsn) { return static_cast<std::int32_t>(tsn - target) <= 0; });
    received_ = target;
    while (gaps_.erase(received_ + 1))
    {
        ++received_;
    }
    // Unordered DATA has no usable SSN. Fully assembled messages have
    // already been delivered. Discard abandoned fragments by TSN only.
    for (auto it = unordered_.begin(); it != unordered_.end();)
    {
        if (static_cast<std::int32_t>(it->first - target) <= 0)
        {
            stats.received_bytes -= it->second.payload.size();
            --fragments_;
            it = unordered_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    for (std::uint16_t id = 0; id < negotiated_; ++id)
    {
        if (through[id])
        {
            assemble(id, through[id]);
        }
    }
}

void sctp_engine::unordered_data(std::uint32_t tsn, std::uint16_t id, unsigned flags, std::uint32_t ppid, bytes payload)
{
    // Classic DATA fragments occupy consecutive TSNs. SSN is undefined
    // for unordered messages, including adjacent messages on one stream.
    if ((flags & 3) == 3)
    {
        if (payload.size() > receive_limit_)
        {
            reject("SCTP message exceeds limit");
        }
        deliver(id, ppid, copy(payload), true);
        return;
    }
    unordered_.emplace(tsn, unordered_piece{id, flags, ppid, copy(payload)});
    stats.received_bytes += payload.size();
    ++fragments_;
    auto first = tsn;
    while (!(unordered_.at(first).flags & 2))
    {
        const auto prev = unordered_.find(first - 1);
        if (prev == unordered_.end())
        {
            return;
        }
        if (prev->second.flags & 1)
        {
            reject("unordered SCTP fragment without beginning");
        }
        --first;
    }

    std::size_t size = 0;
    auto last = first;
    for (;; ++last)
    {
        const auto it = unordered_.find(last);
        if (it == unordered_.end())
        {
            return;
        }
        const auto& piece = it->second;
        if (piece.id != id || piece.ppid != ppid || (last != first && (piece.flags & 2)))
        {
            reject("conflicting unordered SCTP fragments");
        }
        size += piece.payload.size();
        if (size > receive_limit_)
        {
            reject("SCTP message exceeds limit");
        }
        if (piece.flags & 1)
        {
            break;
        }
    }

    buffer message;
    message.reserve(size);
    for (auto current = first;; ++current)
    {
        auto piece = unordered_.find(current);
        append(message, piece->second.payload);
        unordered_.erase(piece);
        --fragments_;
        if (current == last)
        {
            break;
        }
    }
    stats.received_bytes -= size;
    deliver(id, ppid, std::move(message), true);
}
} // namespace pace::webrtc::detail
