#include "net/udp_batch.hpp"
#include "quic/transport/state.hpp"

namespace pace::quic::detail
{
using phase = mtu_discovery::phase;

void connection_state::log_mtu(std::uint32_t id, std::optional<std::size_t> old) const
{
    if (log)
    {
        const auto route = route_for(id);
        const auto& port = route.socket;
        const auto& mtu = recovery_for(id).pmtu;
        const auto tuple = log->assign_tuple(port.local(port.state.get()), route.peer);
        log->mtu_updated(tuple, id, old, mtu.current, mtu.state == phase::complete);
    }
}

void connection_state::start_mtu(std::uint32_t id, bool same_path, bool base_validated)
{
    auto& mtu = recovery_for(id).pmtu;
    const auto route = route_for(id);
    const auto old = mtu.current;
    mtu = {};
    unsigned link_mtu = 1500;
#if defined(__linux__)
    if (route.socket.can_probe_mtu && route.socket.native_udp)
    {
        if (const auto size = udp::batch_access::interface_mtu(*route.socket.native_udp, route.peer, route.source))
        {
            link_mtu = size;
        }
    }
#endif
    const auto overhead = route.peer.family == address_family::ipv6 ? 48U : 28U;
    // No IP jumbograms. Ordinary IPv6 payloads may carry up to 65527 UDP payload bytes.
    const auto maximum = overhead == 48 ? 65527U : 65507U;
    const auto payload = std::clamp(link_mtu - std::min(link_mtu, overhead), static_cast<unsigned>(base_mtu), maximum);
    mtu.ceiling = std::min<std::uint64_t>(payload, remote.max_udp);
    mtu.ethernet = 1500U - overhead;
    // Probe enough UDP payload for a 1200-byte QUIC packet inside a CONNECT-UDP DATAGRAM.
    // 1252 needs a 1280-byte IPv4 path or a 1300-byte IPv6 path.
    mtu.first_probe = std::min(mtu.ceiling, std::size_t{1252});
    mtu.upper = mtu.ceiling;
    mtu.state = route.socket.can_probe_mtu ? phase::base : phase::complete;
    if (base_validated && route.socket.can_probe_mtu)
    {
        mtu.state = mtu.ceiling > base_mtu ? phase::search : phase::complete;
        mtu.target = mtu.first_probe;
    }
    mtu.due = mtu.state == phase::complete ? never : clock::now();
    log_mtu(id, same_path ? std::optional(old) : std::nullopt);
}

stamp connection_state::mtu_deadline(std::uint32_t id) const
{
    const auto& r = recovery_for(id);
    const auto& mtu = r.pmtu;
    if (!usable(id) || !confirmed || closing || (!id && candidate) || mtu.state == phase::idle || mtu.due == never
        || r.output_blocked || (send_retry_at != never && send_retry_at > clock::now()) || r.batch_blocked)
    {
        return never;
    }
    if (mtu.packet_number || mtu.state == phase::complete)
    {
        return mtu.due;
    }
    const auto& binding = id ? paths.at(id).controller : path;
    if (r.flight + mtu.target > binding.window(binding.controller))
    {
        return never;
    }
    return std::max(mtu.due, r.next_send);
}

static void next_mtu(mtu_discovery& mtu, stamp now)
{
    mtu.attempts = 0;
    mtu.packet_number.reset();
    // A 16-byte search resolution avoids spending several probe windows on a few bytes.
    if (mtu.upper == mtu.current || (mtu.upper < mtu.ceiling && mtu.upper - mtu.current < 16))
    {
        mtu.state = phase::complete;
        mtu.due = mtu.current < mtu.ceiling ? now + std::chrono::minutes(10) : never;
        return;
    }
    if (mtu.state == phase::base && mtu.first_probe > mtu.current)
    {
        mtu.target = mtu.first_probe;
    }
    else
    {
        // Confirm the Ethernet plateau before growing, and keep each probe within twice the last confirmed size.
        const auto step = mtu.current < mtu.ethernet ? mtu.ethernet : 2 * mtu.current;
        mtu.target =
            mtu.upper == mtu.ceiling ? std::min(mtu.upper, step) : mtu.current + (mtu.upper - mtu.current + 1) / 2;
    }
    mtu.state = phase::search;
    mtu.due = now;
}

void connection_state::ack_mtu(std::uint32_t id, const wire::frame& ack, stamp now)
{
    auto& mtu = recovery_for(id).pmtu;
    if (!mtu.packet_number
        || std::ranges::none_of(
            ack.ranges,
            [&](const auto& r) { return r.first <= *mtu.packet_number && *mtu.packet_number <= r.last; }
        ))
    {
        return;
    }
    const auto old = mtu.current;
    mtu.current = mtu.target;
    mtu.large_losses = 0;
    next_mtu(mtu, now);
    if (log)
    {
        log->metrics(*this, id);
    }
    if (old != mtu.current || mtu.state == phase::complete)
    {
        log_mtu(id, old);
    }
}

void connection_state::reject_mtu(std::uint32_t id, stamp now, bool too_large)
{
    auto& r = recovery_for(id);
    auto& mtu = r.pmtu;
    r.next_send = std::max(now, r.next_send - mtu.pacing_charge);
    mtu.packet_number.reset();
    if (mtu.due != never)
    {
        --mtu.attempts;
    }
    mtu.due = now;
    if (!too_large)
    {
        return;
    }
    if (mtu.state != phase::base)
    {
        mtu.upper = mtu.target - 1;
        next_mtu(mtu, now);
        if (mtu.state == phase::complete)
        {
            log_mtu(id, mtu.current);
        }
    }
    else if (has_alternative(id) || validating_extra())
    {
        retire_data_path(id, "mtu_failure");
    }
    else
    {
        fail(std::make_exception_ptr(wire::error(0x10, "QUIC path cannot support a 1200-byte datagram")));
    }
}

void connection_state::lost_large_packet(std::uint32_t id, std::size_t size)
{
    auto& mtu = recovery_for(id).pmtu;
    if (size <= base_mtu || mtu.current == base_mtu)
    {
        return;
    }
    mtu.smallest_loss = mtu.large_losses ? std::min(mtu.smallest_loss, size) : size;
    if (++mtu.large_losses >= mtu_discovery::max_probes)
    {
        start_mtu(id, true);
    }
}

template <bool tracing>
void connection_state::probe_mtu(std::uint32_t id, stamp now)
{
    if (mtu_deadline(id) > now)
    {
        return;
    }
    auto& r = recovery_for(id);
    auto& mtu = r.pmtu;
    mtu.waiting_initial_flight = false;
    if (mtu.packet_number)
    {
        if constexpr (tracing)
        {
            const auto route = route_for(id);
            const auto& port = route.socket;
            const auto tuple = log->assign_tuple(port.local(port.state.get()), route.peer);
            log->packet("packet_lost", kind::application, mtu.packet_number, 0, {}, "time_threshold", tuple, true, id);
        }
        ++r.traffic.packets_lost;
        mtu.packet_number.reset();
        if constexpr (tracing)
        {
            log->metrics(*this, id);
        }
        if (mtu.attempts == mtu_discovery::max_probes)
        {
            if (mtu.state == phase::base)
            {
                // A missing ACK can mean the route or its return path is down. Keep sending at
                // the base size and let path recovery decide reachability. A local size error
                // is handled separately in reject_mtu.
                mtu.attempts = 0;
                mtu.due = now + std::chrono::minutes(1);
                return;
            }
            mtu.upper = mtu.target - 1;
            next_mtu(mtu, now);
            if (mtu.state == phase::complete)
            {
                log_mtu(id, mtu.current);
                return;
            }
        }
    }
    else if (mtu.state == phase::complete)
    {
        mtu.upper = mtu.ceiling;
        next_mtu(mtu, now);
    }
    if (mtu_deadline(id) > now)
    {
        return;
    }
    const auto number = application_space(id).next;
    const auto cid_size = id ? paths.at(id).peer_ids.begin()->second.id.size() : destination.size();
    buffer payload(mtu.target - (1 + cid_size + 4 + 16));
    payload.front() = std::byte{1}; // PING followed by PADDING. Never carry retransmittable data in a probe.
    if (!send_on<tracing>(id, payload, {}, packet_probe::mtu))
    {
        mtu.due = now + std::chrono::seconds(1);
        return;
    }
    mtu.packet_number = number;
    if constexpr (tracing)
    {
        log->metrics(*this, id);
    }
    mtu.due = never; // Start the attempt's timer when the writer submits the probe.
    const auto& binding = controller_for(id);
    const auto rate = std::max<std::uint64_t>(1, binding.rate(binding.controller));
    mtu.pacing_charge = pacing_interval(mtu.target, rate);
    r.next_send = now + mtu.pacing_charge;
}

template void connection_state::probe_mtu<true>(std::uint32_t, stamp);
template void connection_state::probe_mtu<false>(std::uint32_t, stamp);
} // namespace pace::quic::detail
