#include "quic/core/state.hpp"

namespace pace::quic::detail
{
std::uint32_t connection_state::claim_path()
{
    bool available = false;
    std::uint32_t id{};
    std::uint32_t missing_cid{};
    for (auto& [n, p] : paths)
    {
        if (p.abandoned || p.validation.socket || p.local_ids.empty())
        {
            continue;
        }
        available = true;
        if (p.peer_ids.empty() && !missing_cid && !p.requested_peer_cid)
        {
            missing_cid = n;
        }
        // A queued CID might not even have left path zero yet. Its ACK proves
        // the peer has a return CID before it sees our first challenge.
        if (!p.peer_ids.empty() && confirmed
            && std::ranges::any_of(p.local_ids, [](const auto& cid) { return cid.second.announcement->done; }))
        {
            id = n;
            break;
        }
    }
    if (!available)
    {
        if (peer_path_limit <= local_path_limit && reported_path_limit != peer_path_limit)
        {
            enqueue(kind::application, wire::encode(wire::paths_blocked_frame{peer_path_limit}));
            reported_path_limit = peer_path_limit;
        }
        throw std::system_error(std::make_error_code(std::errc::no_space_on_device));
    }
    if (id)
    {
        return id;
    }
    if (missing_cid && confirmed)
    {
        paths.at(missing_cid).requested_peer_cid = true;
        enqueue(kind::application, wire::encode(wire::path_cids_blocked_frame{missing_cid, 0}));
    }
    return 0;
}

void connection_state::start_path(std::uint32_t id, port_ref socket, const udp::endpoint& remote)
{
    auto& v = paths.at(id).validation;
    v.initiated = true;
    v.retry_at = now();
    v.socket = std::move(socket);
    v.peer = remote;
    v.deadline = now() + 3 * probe_interval(*this);
}

multipath_route& connection_state::path_entry(std::uint32_t id)
{
    auto [it, added] = paths.try_emplace(id);
    if (added)
    {
        auto& r = it->second.recovery;
        r.last_delivery = r.last_delivery_sent = now();
    }
    return it->second;
}

bool connection_state::has_validated_extra() const
{
    return std::ranges::any_of(paths, [](const auto& entry) { return entry.second.validation.validated; });
}

bool connection_state::validating_extra() const
{
    return std::ranges::any_of(paths, [](const auto& entry) { return entry.second.validation.deadline != never; });
}

bool connection_state::has_alternative(std::uint32_t id) const
{
    return (id && usable(0))
           || std::ranges::any_of(paths, [&](const auto& entry) { return entry.first != id && usable(entry.first); });
}

bool connection_state::usable(std::uint32_t id) const
{
    if (!id)
    {
        return !zero_abandoned;
    }
    auto it = paths.find(id);
    return it != paths.end() && it->second.validation.validated && !it->second.peer_ids.empty();
}

path_view connection_state::route_for(std::uint32_t id) const
{
    if (!id)
    {
        const auto& socket = primary_port();
        return {socket, peer, 0, 0, primary_source(socket)};
    }
    const auto& v = paths.at(id).validation;
    return {v.socket, v.peer, 0, id, v.source.local_address.empty() ? nullptr : &v.source};
}

std::size_t connection_state::largest_send_mtu() const
{
    auto mtu = zero_abandoned ? base_mtu : send_mtu(0);
    for (const auto& [id, p] : paths)
    {
        if (usable(id))
        {
            mtu = std::max(mtu, send_mtu(id));
        }
    }
    return mtu;
}

sched::path_candidate connection_state::select_path(std::size_t budget, stamp now, bool indivisible)
{
    std::array<sched::path_candidate, max_additional_paths + 1> candidates;
    std::size_t count{};
    auto add = [&](std::uint32_t id)
    {
        if (!usable(id) || (indivisible && budget > send_mtu(id)))
        {
            return;
        }
        auto& r = recovery_for(id);
        const auto& cc = controller_for(id);
        const auto packet_bytes = indivisible ? budget : std::min(budget, packetization_mtu(id));
        auto ready = r.next_send <= now ? stamp{} : r.next_send;
        if (budget && (r.output_blocked || r.batch_blocked || r.in_flight() + packet_bytes > cc.window(cc.controller)))
        {
            ready = never;
        }
        candidates[count++] = {id, r.srtt, ready, r.backup};
    };
    // A server answering a migration probe may have limited credit on the new tuple.
    // Keep scheduled data on the validated alternatives until validation finishes.
    if (!responding_to_migration() || !has_validated_extra())
    {
        add(0);
    }
    for (const auto& [id, p] : paths)
    {
        add(id);
    }
    if (!count)
    {
        throw wire::error(0x10, "no usable QUIC path");
    }
    auto choices = std::span(candidates).first(count);
    auto selected = path.select(path.state.get(), choices);
    auto found = std::ranges::find(choices, selected, &sched::path_candidate::id);
    if (found == choices.end())
    {
        throw std::logic_error("QUIC scheduler selected an unavailable path");
    }
    return *found;
}

void connection_state::switch_path(std::uint32_t id, std::string_view reason)
{
    if (selected_path == id)
    {
        return;
    }
    auto old = std::exchange(selected_path, id);
    if (log)
    {
        log->switched(old, id, reason, path.policy_name, recovery_for(id).qlog_tuple);
    }
}

void connection_state::retire_data_path(std::uint32_t id, std::string_view reason)
{
    if (!usable(id))
    {
        return;
    }
    // The peer can retire its primary after validating the backup in just one direction.
    // Keep the existing validation deadline and hold data until our own challenge returns.
    const bool alternative = has_alternative(id);
    if (!alternative && !validating_extra())
    {
        close(0x10, false);
        return;
    }
    evacuate(id);
    if (id)
    {
        abandon_extra(id);
    }
    else
    {
        zero_abandoned = true;
        clear_output_waiter();
        abandon_path();
        pmtu = {};
        ecn_deadline = never;
        for (auto& [seq, cid] : peer_ids)
        {
            owner->reset_routes.erase(cid.reset_index);
        }
        if (log)
        {
            log->multipath(0, "abandoned", qlog_tuple);
        }
        enqueue(kind::application, wire::encode(wire::path_abandon_frame{0, 0}));
    }
    // Abandoning the last path closes the connection. Otherwise move off any unusable selection, also one an
    // earlier retirement had to leave behind while its replacement was still validating.
    if (open && !usable(selected_path) && has_alternative(id))
    {
        switch_path(select_path(0, now()).id, reason);
    }
    schedule();
    notify();
}

void connection_state::advertise_backup(std::uint32_t id, bool backup)
{
    auto& r = recovery_for(id);
    if (r.local_backup != backup)
    {
        enqueue(kind::application, wire::encode(wire::path_status_frame{id, r.next_status_sequence++, backup}));
        r.local_backup = backup;
    }
}

void connection_state::release_extra_sockets()
{
    if (!server())
    {
        for (const auto& [id, p] : paths)
        {
            owner->release_path_port(id);
        }
    }
}

void connection_state::extra_event(std::uint32_t id, std::string_view state)
{
    if (!log)
    {
        return;
    }
    auto& p = paths.at(id);
    if (!p.recovery.qlog_tuple && p.validation.socket)
    {
        p.recovery.qlog_tuple = log->assign_tuple(p.validation.socket->local, p.validation.peer);
    }
    log->multipath(id, state, p.recovery.qlog_tuple);
}

void connection_state::provision_paths()
{
    if (!multipath())
    {
        return;
    }
    const auto limit = std::min(local_path_limit, peer_path_limit);
    for (std::uint32_t id = 1; id <= limit; ++id)
    {
        auto& p = path_entry(id);
        if (!p.next_id && !p.abandoned)
        {
            issue_path_id(id);
        }
    }
}

void connection_state::issue_path_id(std::uint32_t id)
{
    auto& p = paths.at(id);
    auto cid = owner->cid();
    const auto reset = owner->reset_token(cid);
    auto frame = wire::encode(wire::path_new_connection_id_frame{id, {p.next_id, 0, cid, reset}});
    path_cids[cid] = id;
    owner->routes[cid] = weak_from_this();
    p.local_ids.emplace(p.next_id++, issued_path_cid{cid, enqueue(kind::application, std::move(frame))});
}

void connection_state::path_abandon(const wire::path_abandon_frame& f)
{
    const auto id = static_cast<std::uint32_t>(f.path_id);
    if (usable(id))
    {
        retire_data_path(id, "peer_abandoned");
        return;
    }
    if (!id)
    {
        return;
    }
    if (auto& p = path_entry(id); !p.abandoned)
    {
        abandon_extra(id);
    }
}

void connection_state::path_status(const wire::path_status_frame& f)
{
    const auto id = static_cast<std::uint32_t>(f.path_id);
    if (id)
    {
        path_entry(id);
    }
    auto& r = recovery_for(id);
    if (!r.status_sequence || f.sequence > *r.status_sequence)
    {
        r.status_sequence = f.sequence;
        r.backup = f.backup;
    }
}

void connection_state::path_retire_connection_id(const wire::path_retire_connection_id_frame& f)
{
    const auto id = static_cast<std::uint32_t>(f.path_id);
    auto& p = path_entry(id);
    if (p.abandoned)
    {
        return;
    }
    const auto sequence = f.retire.sequence;
    if (sequence >= p.next_id)
    {
        throw wire::error(10, "retired unissued path CID");
    }
    auto it = p.local_ids.find(sequence);
    if (it != p.local_ids.end())
    {
        // As for RETIRE_CONNECTION_ID (RFC 9000, Section 19.16), only a CID already sent may be retired.
        if (!it->second.announcement->latest_packet)
        {
            throw wire::error(10, "retired unsent path CID");
        }
        if (it->second.id == packet_destination)
        {
            throw wire::error(10, "retired enclosing packet CID");
        }
        it->second.announcement->done = true;
        owner->routes.erase(it->second.id);
        path_cids.erase(it->second.id);
        p.local_ids.erase(it);
        issue_path_id(id);
    }
}

void connection_state::path_cids_blocked(const wire::path_cids_blocked_frame& f)
{
    if (!f.path_id)
    {
        if (f.next_sequence > next_id)
        {
            throw wire::error(10, "PATH_CIDS_BLOCKED exceeds next CID sequence");
        }
        return;
    }
    const auto id = static_cast<std::uint32_t>(f.path_id);
    auto& p = path_entry(id);
    if (p.abandoned)
    {
        return;
    }
    if (f.next_sequence > p.next_id)
    {
        throw wire::error(10, "PATH_CIDS_BLOCKED exceeds next CID sequence");
    }
    if (id <= peer_path_limit && f.next_sequence == p.next_id
        && p.local_ids.size() < std::min<std::uint64_t>(2, remote.cid_limit))
    {
        issue_path_id(id);
    }
}

void connection_state::path_new_connection_id(const wire::path_new_connection_id_frame& frame)
{
    const auto id = static_cast<std::uint32_t>(frame.path_id);
    auto& p = path_entry(id);
    if (p.abandoned)
    {
        return;
    }
    const auto& f = frame.id;
    p.retire_before = std::max(p.retire_before, f.retire_prior_to);
    if (f.sequence < p.retire_before)
    {
        retire_peer_cid(id, f.sequence, true);
        return;
    }
    auto [it, added] = p.peer_ids.try_emplace(f.sequence);
    auto& cid = it->second;
    if (added)
    {
        auto reused = [&](const auto& entry)
        { return same(entry.second.id, f.connection_id) || same(entry.second.token, f.reset_token); };
        if (std::ranges::any_of(peer_ids, reused)
            || std::ranges::any_of(
                paths,
                [&](const auto& entry) { return std::ranges::any_of(entry.second.peer_ids, reused); }
            ))
        {
            throw wire::error(10, "reused multipath connection ID");
        }
        cid.reset_index = owner->register_reset(f.reset_token, shared_from_this());
        cid.id.assign(f.connection_id.begin(), f.connection_id.end());
        cid.token.assign(f.reset_token.begin(), f.reset_token.end());
    }
    else if (!same(cid.id, f.connection_id) || !same(cid.token, f.reset_token))
    {
        throw wire::error(10, "inconsistent path CID");
    }
    while (p.peer_ids.begin()->first < p.retire_before)
    {
        auto old = p.peer_ids.extract(p.peer_ids.begin());
        owner->reset_routes.erase(old.mapped().reset_index);
        retire_peer_cid(id, old.key(), true);
    }
    if (p.peer_ids.size() > local.cid_limit)
    {
        throw wire::error(9, "too many CIDs on path");
    }
}

void connection_state::observe_extra(path_view route, std::size_t size)
{
    auto& v = paths.at(route.path_id).validation;
    if (!v.socket)
    {
        v.peer = route.peer;
        v.source = route.source ? *route.source : udp::packet_info{};
        v.socket = route.socket;
        v.retry_at = now();
        v.deadline = v.retry_at + 3 * probe_interval(*this);
        extra_event(route.path_id, "validating");
    }
    v.received += size;
}

void connection_state::extra_challenge(path_view route, bytes data)
{
    auto& p = paths.at(route.path_id);
    if (p.abandoned)
    {
        return;
    }
    send_probe(route, wire::encode(wire::path_response_frame{data}), true);
    probe_path(p.validation, route.path_id);
}

void connection_state::extra_response(path_view route, bytes data)
{
    auto& p = paths.at(route.path_id);
    if (p.abandoned)
    {
        return;
    }
    auto& v = p.validation;
    auto it = std::ranges::find_if(v.probes, [&](const auto& probe) { return same(probe.token, data); });
    if (it == v.probes.end())
    {
        return;
    }
    v.reachable = true;
    if (!it->padded)
    {
        v.probes.erase(it);
        v.retry_at = now();
        probe_path(v, route.path_id);
        return;
    }
    p.recovery.latest = p.recovery.srtt = p.recovery.minimum =
        std::max(micros(1), std::chrono::duration_cast<micros>(now() - it->sent));
    p.recovery.variance = p.recovery.srtt / 2;
    p.controller = owner->make_path();
    v.validated = true;
    v.deadline = v.retry_at = never;
    v.probes.clear();
    advertise_backup(route.path_id, path.initially_backup(path.state.get(), route.path_id, v.socket->local, v.peer));
    extra_event(route.path_id, "validated");
    if (log)
    {
        log->metrics(*this, route.path_id);
    }
    if (!usable(selected_path))
    {
        switch_path(select_path(0, now()).id, "scheduler");
    }
    // The matching response proves delivery of our padded challenge on this path.
    start_mtu(route.path_id, false, true);
    start_ecn(route.path_id);
    notify();
}

void connection_state::abandon_extra(std::uint32_t id)
{
    auto& p = paths.at(id);
    if (std::exchange(p.abandoned, true))
    {
        return;
    }
    clear_output_waiter(id);
    if (open)
    {
        extra_event(id, "abandoned");
    }
    p.validation.deadline = p.validation.retry_at = never;
    p.validation.validated = false;
    p.validation.probes.clear();
    for (const auto& [seq, cid] : p.peer_ids)
    {
        owner->reset_routes.erase(cid.reset_index);
    }
    p.peer_ids.clear();
    if (!server())
    {
        owner->release_path_port(id);
    }
    if (open)
    {
        if (zero_abandoned && !has_validated_extra() && !validating_extra())
        {
            close(0x10, false);
            return;
        }
        enqueue(kind::application, wire::encode(wire::path_abandon_frame{id, 0}));
    }
    notify();
}

} // namespace pace::quic::detail
