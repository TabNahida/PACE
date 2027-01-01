#include "quic/core/state.hpp"

namespace pace::quic::detail
{
void connection_state::set_ecn(std::uint32_t id, ecn_state next, std::string_view trigger)
{
    auto& r = recovery_for(id);
    if (r.ecn == next)
    {
        return;
    }
    if (log)
    {
        constexpr std::array<std::string_view, 5> names{"", "testing", "unknown", "capable", "failed"};
        auto route = route_for(id);
        const auto& port = route.socket;
        const auto tuple = log->assign_tuple(port->local, route.peer);
        log->ecn_updated(tuple, id, names[static_cast<unsigned>(r.ecn)], names[static_cast<unsigned>(next)], trigger);
    }
    r.ecn = next;
    r.ecn_deadline = never;
    if (next == ecn_state::failed)
    {
        r.validated_ecn = {};
    }
}

void connection_state::start_ecn(std::uint32_t id)
{
    auto& r = recovery_for(id);
    r.ecn = ecn_state::idle;
    r.trial_packets = r.marked_losses = 0;
    r.lost_ect0.clear();
    r.ecn_baseline = !id && active_route_id ? r.peer_ecn : ecn_counts{};
    r.validated_ecn = {};
    // Old-path packets can still arrive. Do not reset cumulative ACK_ECN counters.
    r.accounted_before_path = std::min(r.sent_ect0, r.ecn_baseline[0] + r.ecn_baseline[1] + r.ecn_baseline[2]);
    r.route_start_pn = !id && active_route_id ? space(kind::application).next : 0;
    const auto route = route_for(id);
    const auto& port = route.socket;
    if (port->can_mark())
    {
        set_ecn(id, ecn_state::testing, "new_path");
    }
    else
    {
        set_ecn(id, ecn_state::failed, "socket_ecn_unavailable");
    }
}

micros connection_state::ecn_trial_duration(std::uint32_t id) const
{
    // 1-RTT packets can receive delayed ACKs before the client sees HANDSHAKE_DONE.
    return 3 * (pto(false, id) + std::chrono::milliseconds(remote.ack_delay));
}

void connection_state::check_ecn_timer(std::uint32_t id, stamp now)
{
    auto& r = recovery_for(id);
    if (now < r.ecn_deadline)
    {
        return;
    }
    if (r.ecn == ecn_state::testing)
    {
        set_ecn(id, ecn_state::unknown, "testing_period_ended");
        r.ecn_deadline = now + ecn_trial_duration(id);
    }
    else if (r.ecn == ecn_state::unknown)
    {
        set_ecn(id, ecn_state::failed, "no_validated_feedback");
    }
}

bool connection_state::mark_ecn(std::uint32_t id, const local_port& port)
{
    auto& r = recovery_for(id);
    if (r.ecn == ecn_state::idle)
    {
        start_ecn(id);
    }
    if (r.ecn == ecn_state::failed)
    {
        return false;
    }
    if (!port.can_mark())
    {
        set_ecn(id, ecn_state::failed, "socket_ecn_unavailable");
    }
    // A validated path has no trial timer. The socket policy above can still
    // turn off marking between packets in the same batch.
    if (r.ecn_deadline != never)
    {
        check_ecn_timer(id, now());
    }
    return r.ecn == ecn_state::testing || r.ecn == ecn_state::capable;
}

void connection_state::sent_marked(std::uint32_t id)
{
    auto& r = recovery_for(id);
    ++r.sent_ect0;
    if (r.ecn == ecn_state::testing)
    {
        if (++r.trial_packets == 10)
        {
            set_ecn(id, ecn_state::unknown, "testing_packet_limit");
        }
        if (r.ecn_deadline == never)
        {
            r.ecn_deadline = now() + ecn_trial_duration(id);
        }
    }
}

void connection_state::validate_ecn(std::uint32_t id, packet_space& s, const wire::ack_frame& f, stamp now)
{
    auto& r = recovery_for(id);
    // A packet can arrive after recovery declared it lost. Consume that mark
    // only once, even if the ACK is reordered and cannot drive validation.
    std::uint64_t current_marks = 0;
    stamp newest{};
    if (!r.lost_ect0.empty())
    {
        for (const auto& range : f.ranges)
        {
            for (auto it = r.lost_ect0.lower_bound(range.first); it != r.lost_ect0.end() && it->first <= range.last;)
            {
                ++current_marks;
                newest = std::max(newest, it->second);
                it = r.lost_ect0.erase(it);
            }
        }
    }
    if (s.largest_ack && f.ranges.front().last <= *s.largest_ack)
    {
        return;
    }
    const bool has_counts = f.ecn.has_value();
    const auto previous = r.peer_ecn;
    if (has_counts)
    {
        r.peer_ecn = *f.ecn;
    }
    if (r.ecn == ecn_state::idle || r.ecn == ecn_state::failed || f.ranges.front().last < r.route_start_pn)
    {
        return;
    }
    std::uint64_t marked = current_marks;
    for (const auto& range : f.ranges)
    {
        for (auto it = s.sent.lower_bound(range.first); it != s.sent.end() && it->first <= range.last; ++it)
        {
            const auto& p = it->second;
            marked += p.ect0;
            if (id || p.route_id == active_route_id)
            {
                current_marks += p.ect0;
                newest = std::max(newest, p.time);
            }
        }
    }
    if (!current_marks && r.ecn != ecn_state::capable)
    {
        return;
    }
    if (!has_counts)
    {
        if (current_marks)
        {
            set_ecn(id, ecn_state::failed, "missing_ecn_counts");
        }
        return;
    }
    const auto& c = *f.ecn;
    if (c[0] < previous[0] || c[1] < previous[1] || c[2] < previous[2] || c[0] < r.ecn_baseline[0]
        || c[2] < r.ecn_baseline[2])
    {
        set_ecn(id, ecn_state::failed, "decreasing_ecn_counts");
        return;
    }
    if (c[1] != r.ecn_baseline[1])
    {
        set_ecn(id, ecn_state::failed, "unexpected_ect1");
        return;
    }
    if (c[0] - r.ecn_baseline[0] + c[2] - r.ecn_baseline[2] > r.sent_ect0 - r.accounted_before_path)
    {
        set_ecn(id, ecn_state::failed, "excess_ecn_counts");
        return;
    }
    if (c[0] - previous[0] + c[2] - previous[2] < marked)
    {
        set_ecn(id, ecn_state::failed, "insufficient_ecn_counts");
        return;
    }
    set_ecn(id, ecn_state::capable, "validated_feedback");
    if (current_marks)
    {
        r.marked_losses = 0;
    }
    r.validated_ecn = {c[0] - r.ecn_baseline[0], 0, c[2] - r.ecn_baseline[2]};
    if (c[2] > previous[2] && newest != stamp{})
    {
        cc::sample event{now, newest, 0, r.in_flight()};
        event.ecn = r.validated_ecn;
        const auto& binding = controller_for(id);
        binding.ce(binding.controller, event);
        if (log)
        {
            log->metrics(*this, id, newest);
        }
    }
}
} // namespace pace::quic::detail
