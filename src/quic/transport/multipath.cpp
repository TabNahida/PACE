#include "quic/transport/state.hpp"

namespace pace::quic::detail
{
namespace
{
void release_socket(engine& owner, std::uint32_t id)
{
    auto entry = owner.path_sockets.extract(id);
    if (!entry.empty() && !owner.holds(entry.mapped()))
    {
        auto& s = entry.mapped();
        s.close(s.state.get());
    }
}

/// The ID of an unused path whose CIDs both sides hold, or zero while one is still on its way.
/// Not part of add_path: when a coroutine throws right after enqueue(), MSVC x86 release builds unwind it with a
/// stale EH state and destroy enqueue()'s by-value weak_ptr argument a second time.
std::uint32_t claim_path(connection_state& c, stamp end)
{
    bool available = false;
    std::uint32_t id{};
    std::uint32_t missing_cid{};
    for (auto& [n, p] : c.paths)
    {
        if (p.abandoned || p.validation.socket.state || p.local_ids.empty())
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
        if (!p.peer_ids.empty() && c.confirmed
            && std::ranges::any_of(p.local_ids, [](const auto& cid) { return cid.second.announcement->done; }))
        {
            id = n;
            break;
        }
    }
    if (!available)
    {
        if (c.peer_path_limit <= c.local_path_limit && c.reported_path_limit != c.peer_path_limit)
        {
            c.enqueue(kind::application, control({wire::paths_blocked, c.peer_path_limit}));
            c.reported_path_limit = c.peer_path_limit;
        }
        throw std::system_error(std::make_error_code(std::errc::no_space_on_device));
    }
    if (clock::now() >= end)
    {
        throw std::system_error(std::make_error_code(std::errc::timed_out));
    }
    if (id)
    {
        return id;
    }
    if (missing_cid && c.confirmed)
    {
        c.paths.at(missing_cid).requested_peer_cid = true;
        c.enqueue(kind::application, control({wire::path_cids_blocked, missing_cid, 0}));
    }
    return 0;
}
} // namespace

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
        enqueue(kind::application, control({wire::path_abandon, 0, 0}));
    }
    // Abandoning the last path closes the connection. Otherwise move off any unusable selection, also one an
    // earlier retirement had to leave behind while its replacement was still validating.
    if (open && !usable(selected_path) && has_alternative(id))
    {
        switch_path(select_path(0, clock::now()).id, reason);
    }
    schedule();
    events.notify();
}

} // namespace pace::quic::detail

namespace pace::quic
{
void connection_base::set_path_backup(std::uint32_t id, bool backup)
{
    auto& c = *state_;
    c.check();
    if (!c.multipath() || !c.usable(id))
    {
        throw std::invalid_argument("QUIC path is unavailable");
    }
    c.advertise_backup(id, backup);
}
} // namespace pace::quic

namespace pace::quic::detail
{

void connection_state::advertise_backup(std::uint32_t id, bool backup)
{
    auto& r = recovery_for(id);
    if (r.local_backup != backup)
    {
        enqueue(
            kind::application,
            control({backup ? wire::path_status_backup : wire::path_status_available, id, r.next_status_sequence++})
        );
        r.local_backup = backup;
    }
}

void connection_state::release_extra_sockets()
{
    if (!server())
    {
        for (const auto& [id, p] : paths)
        {
            release_socket(*owner, id);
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
    if (!p.recovery.qlog_tuple && p.validation.socket.state)
    {
        p.recovery.qlog_tuple =
            log->assign_tuple(p.validation.socket.local(p.validation.socket.state.get()), p.validation.peer);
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
        auto& p = paths[id];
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
    auto frame = control({wire::path_new_cid, id, p.next_id, 0});
    wire::integer(frame, 1, cid.size());
    wire::append(frame, cid);
    wire::append(frame, owner->reset_token(cid));
    path_cids[cid] = id;
    owner->routes[cid] = weak_from_this();
    p.local_ids.emplace(p.next_id++, issued_path_cid{cid, enqueue(kind::application, std::move(frame))});
}

void connection_state::multipath_control(const wire::frame& f)
{
    if (f.type == wire::max_path_id)
    {
        if (f.path_id > UINT32_MAX || f.path_id < remote.initial_max_path_id.value_or(0))
        {
            throw wire::error(10, "MAX_PATH_ID out of range");
        }
        peer_path_limit = std::max(peer_path_limit, static_cast<std::uint32_t>(f.path_id));
        provision_paths();
        return;
    }
    const auto path_id = static_cast<std::uint32_t>(f.path_id);
    if (f.type == wire::path_status_backup || f.type == wire::path_status_available)
    {
        if (path_id)
        {
            paths.try_emplace(path_id);
        }
        auto& r = recovery_for(path_id);
        if (!r.status_sequence || f.value > *r.status_sequence)
        {
            r.status_sequence = f.value;
            r.backup = f.type == wire::path_status_backup;
        }
        return;
    }
    if (f.type == wire::path_abandon && usable(path_id))
    {
        retire_data_path(path_id, "peer_abandoned");
        return;
    }
    if (f.type == wire::path_cids_blocked && !f.path_id && f.value > next_id)
    {
        throw wire::error(10, "PATH_CIDS_BLOCKED exceeds next CID sequence");
    }
    if (!f.path_id || f.type == wire::paths_blocked)
    {
        return;
    }
    const auto id = static_cast<std::uint32_t>(f.path_id);
    auto& p = paths[id];
    if (p.abandoned)
    {
        return;
    }
    if (f.type == wire::path_abandon)
    {
        abandon_extra(id);
        return;
    }
    if (f.type == wire::path_retire_cid)
    {
        if (f.value >= p.next_id)
        {
            throw wire::error(10, "retired unissued path CID");
        }
        auto it = p.local_ids.find(f.value);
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
        return;
    }
    if (f.type == wire::path_cids_blocked)
    {
        if (f.value > p.next_id)
        {
            throw wire::error(10, "PATH_CIDS_BLOCKED exceeds next CID sequence");
        }
        if (id <= peer_path_limit && f.value == p.next_id
            && p.local_ids.size() < std::min<std::uint64_t>(2, remote.cid_limit))
        {
            issue_path_id(id);
        }
        return;
    }
    if (f.type != wire::path_new_cid)
    {
        return;
    }
    p.retire_before = std::max(p.retire_before, f.value);
    if (f.id < p.retire_before)
    {
        retire_peer_cid(id, f.id, true);
        return;
    }
    auto [it, added] = p.peer_ids.try_emplace(f.id);
    auto& cid = it->second;
    if (added)
    {
        auto reused = [&](const auto& entry)
        { return same(entry.second.id, f.data) || same(entry.second.token, f.token); };
        if (std::ranges::any_of(peer_ids, reused)
            || std::ranges::any_of(
                paths,
                [&](const auto& entry) { return std::ranges::any_of(entry.second.peer_ids, reused); }
            ))
        {
            throw wire::error(10, "reused multipath connection ID");
        }
        cid.reset_index = owner->register_reset(f.token, shared_from_this());
        cid.id.assign(f.data.begin(), f.data.end());
        cid.token.assign(f.token.begin(), f.token.end());
    }
    else if (!same(cid.id, f.data) || !same(cid.token, f.token))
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
    if (!v.socket.state)
    {
        v.peer = route.peer;
        v.source = route.source ? *route.source : udp::packet_info{};
        v.socket = route.socket;
        v.retry_at = clock::now();
        v.deadline = v.retry_at + 3 * probe_interval(*this);
        extra_event(route.path_id, "validating");
    }
    v.received += size;
}

void connection_state::extra_challenge(path_view route, const wire::frame& f)
{
    auto& p = paths.at(route.path_id);
    if (p.abandoned)
    {
        return;
    }
    auto& v = p.validation;
    if (f.type == 0x1a)
    {
        auto response = buffer_of(0x1b);
        wire::append(response, f.data);
        send_probe(route, response, true);
        probe_path(v, route.path_id);
        return;
    }
    auto it = std::ranges::find_if(v.probes, [&](const auto& probe) { return same(probe.token, f.data); });
    if (it == v.probes.end())
    {
        return;
    }
    v.reachable = true;
    if (!it->padded)
    {
        v.probes.erase(it);
        v.retry_at = clock::now();
        probe_path(v, route.path_id);
        return;
    }
    p.recovery.latest = p.recovery.srtt = p.recovery.minimum =
        std::max(micros(1), std::chrono::duration_cast<micros>(clock::now() - it->sent));
    p.recovery.variance = p.recovery.srtt / 2;
    p.controller = owner->policies.path();
    v.validated = true;
    v.deadline = v.retry_at = never;
    v.probes.clear();
    advertise_backup(
        route.path_id,
        path.initially_backup(path.state.get(), route.path_id, v.socket.local(v.socket.state.get()), v.peer)
    );
    extra_event(route.path_id, "validated");
    if (log)
    {
        log->metrics(*this, route.path_id);
    }
    if (!usable(selected_path))
    {
        switch_path(select_path(0, clock::now()).id, "scheduler");
    }
    // The matching response proves delivery of our padded challenge on this path.
    start_mtu(route.path_id, false, true);
    start_ecn(route.path_id);
    events.notify();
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
        release_socket(*owner, id);
    }
    if (open)
    {
        if (zero_abandoned && !has_validated_extra() && !validating_extra())
        {
            close(0x10, false);
            return;
        }
        enqueue(kind::application, control({wire::path_abandon, id, 0}));
    }
    events.notify();
}

} // namespace pace::quic::detail

namespace pace::quic
{
using namespace detail;

bool connection_base::multipath_negotiated() const noexcept
{
    return state_ && state_->multipath();
}

void connection_base::increase_max_path_id(std::uint32_t limit)
{
    auto& c = *state_;
    c.check();
    if (!c.multipath())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    if (limit < c.local_path_limit || limit > max_additional_paths)
    {
        throw std::invalid_argument("invalid QUIC path limit");
    }
    if (limit == c.local_path_limit)
    {
        return;
    }
    c.enqueue(kind::application, control({wire::max_path_id, limit}));
    c.local_path_limit = limit;
    c.provision_paths();
    c.events.notify();
}

std::vector<std::uint32_t> connection_base::validated_paths() const
{
    state_->check();
    std::vector<std::uint32_t> result;
    if (!state_->zero_abandoned)
    {
        result.push_back(0);
    }
    for (const auto& [id, p] : state_->paths)
    {
        if (p.validation.validated)
        {
            result.push_back(id);
        }
    }
    return result;
}

task<std::uint32_t> connection_base::add_path(udp::endpoint local, udp::endpoint remote)
{
    return add_path(std::move(local), std::move(remote), 0);
}

task<std::uint32_t> connection_base::add_path(udp::endpoint local, udp::endpoint remote, unsigned interface_index)
{
    auto c = state_;
    c->check();
    if (c->server() || !c->multipath())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    local = canonical(local);
    remote = canonical(remote);
    if (!remote.port || local.family != remote.family)
    {
        throw std::invalid_argument("invalid QUIC target path");
    }
    if ((c->remote.disable_migration && same_endpoint(c->peer, remote))
        || !c->path.accept(c->path.state.get(), c->peer, remote))
    {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    }
    auto id = claim_path(*c, never);
    while (!id)
    {
        co_await c->events.wait();
        c->check();
        id = claim_path(*c, never);
    }
    auto& owner = *c->owner;
    auto& v = c->paths.at(id).validation;
    auto existing = std::ranges::find_if(
        owner.path_sockets,
        [&](const auto& entry)
        {
            const auto& s = entry.second;
            return same_endpoint(local, s.local(s.state.get()));
        }
    );
    auto socket = !interface_index && !c->zero_abandoned && same_endpoint(local, local_endpoint()) ? owner.port
                  : !interface_index && existing != owner.path_sockets.end()
                      ? existing->second
                      : owner.policies.socket(owner.io, local, interface_index);
    const bool listen = !owner.holds(socket);
    v.initiated = true;
    v.retry_at = clock::now();
    v.socket = socket;
    v.peer = remote;
    v.deadline = clock::now() + 3 * probe_interval(*c);
    try
    {
        owner.path_sockets.emplace(id, socket);
        if (listen)
        {
            owner.listen_on(socket);
        }
        c->extra_event(id, "validating");
        c->probe_path(v, id);
        c->refresh();
        while (!v.validated && !c->paths.at(id).abandoned && clock::now() < v.deadline)
        {
            co_await c->events.wait(v.deadline);
            c->check();
        }
        if (!v.validated)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out));
        }
    }
    catch (...)
    {
        c->abandon_extra(id);
        throw;
    }
    co_return id;
}
} // namespace pace::quic
