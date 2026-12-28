#include "net/socket_address.hpp"
#include "quic/core/state.hpp"

namespace pace::quic::detail
{
micros probe_interval(const connection_state& c)
{
    // RFC 9000 section 8.2.4 uses the larger of the current and initial PTO.
    return std::max(micros(999000), c.pto(true));
}

udp::endpoint canonical(const udp::endpoint& input)
{
    const auto a = net::parse_socket_address(input.address, input.port, input.family, input.scope_id);
    return net::socket_endpoint<udp::endpoint>(a.data(), a.length);
}

bool connection_state::allow(path_view route, kind level) const
{
    if (!path.accept(path.state.get(), peer, route.peer))
    {
        return false;
    }
    if (route.path_id)
    {
        const auto& p = paths.at(route.path_id);
        if (!multipath() || !confirmed || level != kind::application || p.abandoned)
        {
            return false;
        }
        return p.validation.socket ? p.validation.matches(route) : server() && !local.disable_migration;
    }
    if (zero_abandoned)
    {
        return false;
    }
    if (active(route))
    {
        return true;
    }
    if (!confirmed || level != kind::application)
    {
        return false;
    }
    // A client only probes server addresses explicitly supplied by its application. A route it left without
    // validation still takes the server's packets, answers to what it sent before it left, until the route closes.
    return server() || (candidate && candidate->matches(route)) || owner->lingering(*route.socket, route.peer);
}

void connection_state::path_event(const path_validation& p, std::string_view state) const
{
    if (log)
    {
        log->migration(p.socket->local, p.peer, state);
    }
}

bool connection_state::observe(path_view route, std::size_t size, const wire::plaintext& plain)
{
    if (!server() && owner->lingering(*route.socket, route.peer))
    {
        // A route the client left (switch_route): its packets count, but they never move the connection back.
        return true;
    }
    if (!candidate || !candidate->matches(route))
    {
        const bool reordered = latest_nonprobing && plain.number <= *latest_nonprobing;
        if (reordered || candidate)
        {
            // Keep delayed STREAM data. A delayed challenge still needs a response on
            // its original tuple, but only newer non-probing traffic can displace a probe.
            bool challenge = false;
            bool nonprobing = false;
            wire::reader reader{plain.payload};
            while (!reader.rest.empty())
            {
                const auto frame = wire::read_frame(reader, kind::application);
                challenge |= std::holds_alternative<wire::path_challenge_frame>(frame);
                nonprobing |= !wire::probing(frame);
            }
            if (reordered && !challenge)
            {
                return true;
            }
            if (candidate && (candidate->initiated || reordered || !nonprobing))
            {
                return false;
            }
        }
        if (!server())
        {
            return false;
        }
        const bool reused_cid = packet_destination == (active_dcid.empty() ? source : active_dcid);
        if (local.disable_migration && !reused_cid && !(owner->preferred_port && owner->preferred_port == route.socket))
        {
            return false;
        }
        auto id = current_id;
        if (!reused_cid && !destination.empty())
        {
            const auto spare = peer_ids.upper_bound(used_peer_id);
            if (spare == peer_ids.end())
            {
                return false;
            }
            id = spare->first;
        }
        if (candidate)
        {
            abandon_path();
        }
        auto next = std::make_shared<path_validation>();
        next->peer = route.peer;
        next->source = route.source ? *route.source : udp::packet_info{};
        next->socket = route.socket;
        next->id = ++next_route_id;
        next->cid = id;
        next->deadline = now() + 3 * probe_interval(*this);
        next->retry_at = now();
        used_peer_id = std::max(used_peer_id, id);
        candidate = std::move(next);
        path_event(*candidate, "probing_started");
    }
    candidate->received += size;
    return true;
}

std::size_t connection_state::send_probe(path_view route, bytes frame, bool response)
{
    path_validation* validation = nullptr;
    bytes cid = destination;
    // A challenge on a route the client left (switch_route) is answered there while the route lingers (RFC 9000,
    // Section 8.2.2), with the connection ID that route used: the new route's would link the two.
    const auto* left = response && !route.path_id && !server() && !active(route)
                           ? owner->lingering(*route.socket, route.peer)
                           : nullptr;
    if (left)
    {
        const auto it = peer_ids.find(left->cid);
        if (it == peer_ids.end())
        {
            return 0;
        }
        cid = it->second.id;
    }
    else if (route.path_id)
    {
        auto& p = paths.at(route.path_id);
        if (p.abandoned || p.peer_ids.empty() || !p.validation.matches(route))
        {
            return 0;
        }
        validation = &p.validation;
        cid = p.peer_ids.begin()->second.id;
    }
    else if (!active(route))
    {
        if (!candidate || !candidate->matches(route))
        {
            return 0;
        }
        validation = candidate.get();
        if (candidate->cid != current_id)
        {
            auto it = peer_ids.find(candidate->cid);
            if (it == peer_ids.end())
            {
                return 0;
            }
            cid = it->second.id;
        }
    }
    const auto overhead = 1 + cid.size() + 4 + 16;
    std::size_t size = base_mtu;
    if (validation && !validation->initiated && !validation->reachable)
    {
        // Only fresh authenticated packet bytes on this tuple provide amplification credit.
        const auto credit = 3 * validation->received - validation->sent;
        if (credit < overhead + frame.size())
        {
            return 0;
        }
        if (credit < base_mtu)
        {
            size = overhead + frame.size();
        }
    }
    buffer payload(frame.begin(), frame.end());
    payload.resize(size - overhead);
    // A PATH_RESPONSE on a validated path goes out as unreliable congestion-controlled data, so it waits for
    // congestion window, is paced and counts in flight (RFC 9000, Section 8.2.2 lets congestion control delay it;
    // RFC 9002, Section 7). A dropped one costs nothing: the peer repeats its challenge. Responses on a path under
    // validation stay bounded by its anti-amplification credit instead, and belong to no congestion controller yet.
    item charged;
    if (response && (!validation || (route.path_id && validation->validated)))
    {
        charged = std::make_shared<transmission>(transmission{.queued = false, .unreliable = true});
    }
    const bool sent =
        log ? send_packet<true>(kind::application, payload, charged, &route, cid, packet_probe::validation)
            : send_packet<false>(kind::application, payload, charged, &route, cid, packet_probe::validation);
    if (!sent)
    {
        return 0;
    }
    if (route.path_id)
    {
        validation->sent += size;
    }
    return size;
}

bool connection_state::probe_path(path_validation& p, std::uint32_t id, bytes response)
{
    if (p.validated || p.retry_at > now())
    {
        return false;
    }
    path_validation::probe probe{};
    probe.sent = now();
    crypto::random_bytes(probe.token);
    auto challenge = wire::encode(wire::path_challenge_frame{probe.token});
    wire::append(challenge, response);
    if (id && !p.probes.empty() && !application_space(id).received.empty()
        && (p.initiated || p.reachable || 3 * p.received - p.sent >= base_mtu))
    {
        // The old ACK route may be gone. Return credit on this path so a peer with
        // a full congestion window can send the PATH_RESPONSE to our retry.
        wire::append(
            challenge,
            application_space(id).ack_frame(probe.sent, id, base_mtu - short_header_budget - challenge.size())
        );
    }
    const auto size = send_probe({p.socket, p.peer, 0, id}, challenge);
    if (size)
    {
        probe.padded = size >= base_mtu;
        p.probes.push_back(probe);
    }
    p.retry_at = now() + probe_interval(*this);
    return size != 0;
}

void connection_state::path_challenge(path_view route, bytes data)
{
    const auto response = wire::encode(wire::path_response_frame{data});
    // Validate both directions on a new tuple in the same datagram when credit permits.
    if (candidate && candidate->matches(route) && probe_path(*candidate, 0, response))
    {
        return;
    }
    send_probe(route, response, true);
}

void connection_state::path_response(bytes data)
{
    if (!candidate || candidate->validated)
    {
        return;
    }
    // A response received on any path validates the path on which its challenge was sent.
    auto& p = *candidate;
    auto it = std::ranges::find_if(p.probes, [&](const auto& sent) { return same(sent.token, data); });
    if (it == p.probes.end())
    {
        return;
    }
    p.reachable = true;
    if (it->padded)
    {
        p.validated = true;
        p.retry_at = never;
        path_event(p, "probing_successful");
    }
    else
    {
        // A short probe proved reachability. Confirm the minimum datagram size now
        // that the address has been validated and the amplification limit is lifted.
        p.probes.erase(it);
        p.retry_at = now();
    }
}

void connection_state::finish_observation(path_view route, std::uint64_t number, bool nonprobing)
{
    if (nonprobing && (!latest_nonprobing || number > *latest_nonprobing))
    {
        latest_nonprobing = number;
        if (active(route))
        {
            active_dcid = packet_destination;
            if (candidate && !candidate->initiated && candidate->migrating)
            {
                abandon_path();
            }
        }
        else if (candidate && candidate->matches(route))
        {
            candidate->incoming_cid = packet_destination;
            if (!candidate->migrating)
            {
                candidate->migrating = true;
                if (responding_to_migration())
                {
                    clear_output_waiter();
                }
                path_event(*candidate, "migration_started");
            }
        }
    }
    if (!candidate)
    {
        return;
    }
    if (candidate->validated && (candidate->initiated || candidate->migrating))
    {
        activate_path();
    }
    else
    {
        probe_path(*candidate);
    }
}

void connection_state::retire_peer_id(std::uint64_t id)
{
    auto it = peer_ids.find(id);
    if (it == peer_ids.end())
    {
        return;
    }
    if (open)
    {
        retire_peer_cid(0, id, false);
    }
    owner->reset_routes.erase(it->second.reset_index);
    peer_ids.erase(it);
}

void connection_state::abandon_path()
{
    if (responding_to_migration())
    {
        clear_output_waiter();
    }
    auto p = std::move(candidate);
    if (!p)
    {
        return;
    }
    path_event(*p, p->migrating ? "migration_abandoned" : "probing_abandoned");
    if (owner->alternate && p->socket == owner->alternate)
    {
        owner->alternate.reset();
        owner->retire_port(p->socket, now() + probe_interval(*this));
    }
    if (p->cid != current_id)
    {
        retire_peer_id(p->cid);
    }
    notify();
    if (open)
    {
        schedule();
    }
}

void connection_state::activate_path(std::optional<stamp> linger_until)
{
    auto p = std::move(candidate);
    clear_output_waiter();
    // A client's route, as it leaves it without validation.
    lingering_route left{primary_port(), peer, current_id, linger_until.value_or(never), weak_from_this()};
    const auto old_local = primary_port()->local;
    const auto new_local = p->socket->local;
    const bool port_only = old_local.address == new_local.address && old_local.scope_id == new_local.scope_id
                           && peer.address == p->peer.address && peer.scope_id == p->peer.scope_id;
    if (p->initiated && !p->migrating)
    {
        path_event(*p, "migration_started");
    }
    if (!port_only)
    {
        restart_recovery();
    }
    if (server())
    {
        using_preferred_port = owner->preferred_port && owner->preferred_port == p->socket;
        home_port = using_preferred_port || p->socket == owner->port ? nullptr : p->socket;
    }
    else if (p->socket != owner->port)
    {
        auto old = std::exchange(owner->port, p->socket);
        owner->alternate.reset();
        if (!linger_until)
        {
            owner->retire_port(std::move(old), now() + probe_interval(*this));
        }
    }
    active_route_id = p->id;
    reordering = {};
    if (!p->incoming_cid.empty())
    {
        active_dcid = p->incoming_cid;
    }
    peer = p->peer;
    local_source = p->source;
    if (log)
    {
        qlog_tuple = log->assign_tuple(new_local, peer);
    }
    start_mtu();
    start_ecn();
    if (log)
    {
        log->metrics(*this, 0);
    }
    if (p->cid != current_id)
    {
        const auto old = current_id;
        current_id = p->cid;
        destination = peer_ids.at(current_id).id;
        if (!linger_until)
        {
            retire_peer_id(old);
        }
    }
    if (server())
    {
        enqueue(kind::application, wire::encode(wire::new_token_frame{owner->new_token(peer, version)}));
    }
    else
    {
        enqueue(kind::application, wire::encode(wire::ping_frame{}));
    }
    p->completed = true;
    path_event(*p, "migration_complete");
    if (linger_until && !server())
    {
        owner->linger(std::move(left));
    }
    notify();
    schedule();
}

std::shared_ptr<path_validation> connection_state::start_migration(port_ref socket, const udp::endpoint& remote)
{
    auto p = std::make_shared<path_validation>();
    p->initiated = true;
    p->id = ++next_route_id;
    p->peer = remote;
    p->deadline = now() + 3 * probe_interval(*this);
    p->retry_at = now();
    p->cid = destination.empty() ? current_id : peer_ids.upper_bound(used_peer_id)->first;
    p->socket = std::move(socket);
    candidate = p;
    used_peer_id = std::max(used_peer_id, p->cid);
    return p;
}

void connection_state::switch_route(port_ref socket, const udp::endpoint& remote, stamp linger_until)
{
    if (candidate)
    {
        abandon_path();
    }
    // A route the client returns to before it has closed is no longer a lingering one: its connection ID retires
    // once the new one is in use.
    for (auto& route : owner->lingering_routes)
    {
        if (route.socket == socket && same_endpoint(route.peer, remote))
        {
            route.deadline = now();
        }
    }
    auto p = std::make_shared<path_validation>();
    p->initiated = true;
    p->validated = true;
    p->id = ++next_route_id;
    p->peer = remote;
    p->socket = std::move(socket);
    // RFC 9000, Section 9.5: a fresh connection ID keeps the routes unlinkable, when the peer has issued a spare one.
    const auto spare = peer_ids.upper_bound(used_peer_id);
    p->cid = destination.empty() || spare == peer_ids.end() ? current_id : spare->first;
    used_peer_id = std::max(used_peer_id, p->cid);
    candidate = std::move(p);
    activate_path(linger_until);
    // Each lingering route keeps the connection ID it used until it closes, out of the few this client lets the
    // server issue (active_connection_id_limit). When no spare one is left for the next switch, the routes that hold
    // the oldest such ID close early: it retires, and the server issues another in its place.
    if (!destination.empty() && peer_ids.upper_bound(used_peer_id) == peer_ids.end())
    {
        const auto oldest = std::ranges::find_if(
            owner->lingering_routes,
            [&](const auto& route) { return route.connection.lock().get() == this && route.cid != current_id; }
        );
        if (oldest != owner->lingering_routes.end())
        {
            const auto cid = oldest->cid;
            for (auto& route : owner->lingering_routes)
            {
                if (route.connection.lock().get() == this && route.cid == cid)
                {
                    route.deadline = now();
                }
            }
        }
    }
    owner->close_lingering();
}
} // namespace pace::quic::detail
