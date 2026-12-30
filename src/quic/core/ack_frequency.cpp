#include "quic/core/state.hpp"

#include <algorithm>

// The sending side of draft-ietf-quic-ack-frequency-14: when this endpoint asks its peer to acknowledge less often
// (transport_options::request_ack_frequency). The receiving side is in frame_handlers.cpp.
namespace pace::quic::detail
{
namespace
{
// Every tenth ack-eliciting packet at most, and at least four acknowledgements per congestion window.
constexpr std::uint64_t max_ack_interval = 10, acks_per_window = 4;
// With only a few dozen packets in flight, waiting for a coalesced ACK
// after a loss can leave the sender without enough credit for another packet.
constexpr std::uint64_t small_window = 32;
// The packet threshold of loss detection (RFC 9002, Section 6.1.1): the peer acknowledges once a gap could be
// declared lost (draft-ietf-quic-ack-frequency-14, Section 9).
constexpr std::uint64_t packet_threshold = 3;
} // namespace

void connection_state::update_ack_frequency(stamp now)
{
    // Only path zero of a single-path connection, after the handshake and a first RTT sample. A peer that did not
    // advertise min_ack_delay cannot receive the frame.
    if (!remote.min_ack_delay || !confirmed || closing || multipath() || zero_abandoned || !key(kind::application).tx
        || minimum == micros::max())
    {
        return;
    }
    // At most one request per round trip (Section 8).
    if (ack_rate.next_sequence && now - ack_rate.requested_at < srtt)
    {
        return;
    }
    const auto mtu = std::max<std::uint64_t>(base_mtu, send_mtu(0));
    const auto packets = path.window(path.controller) / mtu;
    // Use the existing 1-RTT loss history. A late ACK removes the loss and
    // opens the reordering window, so a reordered flight need not cost more ACKs.
    const auto& losses = reordering.losses;
    const bool prompt = packets <= small_window && now >= reordering.until && !losses.empty()
                        && now - losses.rbegin()->second < reordering_window::lifetime;
    const auto threshold = std::clamp<std::uint64_t>(packets / acks_per_window, 2, max_ack_interval) - 1;
    // No longer than the RTT (Section 8.1) nor the peer's own max_ack_delay, so that the probe timeout, which counts
    // the peer's max_ack_delay, stays valid without tracking requested values in flight (Section 8.2).
    const auto floor = micros(*remote.min_ack_delay);
    const auto ceiling = std::max<micros>(floor, std::chrono::milliseconds(remote.ack_delay));
    const auto delay = std::clamp<micros>(srtt / (prompt ? 8 : 4), floor, ceiling);
    const auto reorder_threshold = threshold > 1 ? packet_threshold : 1;
    if (!ack_rate.next_sequence && threshold == 1 && (!prompt || delay == ceiling))
    {
        return; // The peer already acknowledges as often as this policy would ask.
    }
    const auto drift = std::chrono::abs(delay - ack_rate.requested_delay);
    if (ack_rate.next_sequence && threshold == ack_rate.requested_threshold
        && reorder_threshold == ack_rate.requested_reordering && 4 * drift <= ack_rate.requested_delay)
    {
        return;
    }
    enqueue(
        kind::application,
        wire::encode(
            wire::ack_frequency_frame{
                ack_rate.next_sequence++,
                threshold,
                static_cast<std::uint64_t>(delay.count()),
                reorder_threshold
            }
        )
    );
    ack_rate.requested_threshold = threshold;
    ack_rate.requested_reordering = reorder_threshold;
    ack_rate.requested_delay = delay;
    ack_rate.requested_at = now;
}

item connection_state::immediate_probe(const item& probe) const
{
    // IMMEDIATE_ACK needs no retransmission (Section 5): it travels as an unreliable part of the probe, whose other
    // frames are retransmitted or settled as usual.
    auto immediate = std::make_shared<transmission>(
        transmission{.data = wire::encode(wire::immediate_ack_frame{}), .queued = false, .unreliable = true}
    );
    auto wrapped = std::make_shared<transmission>(transmission{.queued = false});
    probe->append_to(wrapped->data);
    wire::append(wrapped->data, immediate->data);
    if (probe->parts.empty())
    {
        wrapped->parts = {probe, std::move(immediate)};
    }
    else
    {
        wrapped->parts = probe->parts;
        wrapped->parts.push_back(std::move(immediate));
    }
    return wrapped;
}
} // namespace pace::quic::detail
