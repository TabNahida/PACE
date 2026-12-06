#include "net/socket_address.hpp"
#include "quic/transport/state.hpp"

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
        return p.validation.socket.state ? p.validation.matches(route) : server() && !local.disable_migration;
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
    // A client only probes server addresses explicitly supplied by its application.
    return server() || (candidate && candidate->matches(route));
}

void connection_state::path_event(const path_validation& p, std::string_view state) const
{
    if (log)
    {
        log->migration(p.socket.local(p.socket.state.get()), p.peer, state);
    }
}

bool connection_state::observe(path_view route, std::size_t size, const wire::plaintext& plain)
{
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
                challenge |= frame.type == 0x1a;
                nonprobing |= !probing_frame(frame.type);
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
        if (local.disable_migration && !reused_cid
            && !(owner->preferred_port && owner->preferred_port->state == route.socket.state))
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
        next->deadline = clock::now() + 3 * probe_interval(*this);
        next->retry_at = clock::now();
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
    if (route.path_id)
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
    if (p.validated || p.retry_at > clock::now())
    {
        return false;
    }
    path_validation::probe probe{};
    probe.sent = clock::now();
    crypto::random_bytes(probe.token);
    auto challenge = buffer_of(0x1a);
    wire::append(challenge, probe.token);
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
    p.retry_at = clock::now() + probe_interval(*this);
    return size != 0;
}

void connection_state::path_frame(path_view route, const wire::frame& frame)
{
    if (frame.type == 0x1a)
    {
        auto response = buffer_of(0x1b);
        wire::append(response, frame.data);
        // Validate both directions on a new tuple in the same datagram when credit permits.
        if (candidate && candidate->matches(route) && probe_path(*candidate, 0, response))
        {
            return;
        }
        send_probe(route, response, true);
        return;
    }
    if (!candidate || candidate->validated)
    {
        return;
    }
    // A response received on any path validates the path on which its challenge was sent.
    auto& p = *candidate;
    auto it = std::ranges::find_if(p.probes, [&](const auto& sent) { return same(sent.token, frame.data); });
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
        p.retry_at = clock::now();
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
    if (owner->alternate && p->socket.state == owner->alternate->state)
    {
        owner->alternate.reset();
        p->socket.close(p->socket.state.get());
    }
    if (p->cid != current_id)
    {
        retire_peer_id(p->cid);
    }
    events.notify();
    if (open)
    {
        schedule();
    }
}

void connection_state::activate_path()
{
    auto p = std::move(candidate);
    clear_output_waiter();
    const auto old_local = primary_port().local(primary_port().state.get());
    const auto new_local = p->socket.local(p->socket.state.get());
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
        using_preferred_port = owner->preferred_port && owner->preferred_port->state == p->socket.state;
    }
    else if (p->socket.state != owner->port.state)
    {
        auto old = std::exchange(owner->port, p->socket);
        owner->alternate.reset();
        if (!owner->holds(old))
        {
            old.close(old.state.get());
        }
    }
    active_route_id = p->id;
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
        retire_peer_id(old);
    }
    if (server())
    {
        auto frame = buffer_of(7);
        wire::vector(frame, owner->new_token(peer, version));
        enqueue(kind::application, std::move(frame));
    }
    else
    {
        enqueue(kind::application, control({1}));
    }
    p->completed = true;
    path_event(*p, "migration_complete");
    events.notify();
    schedule();
}

} // namespace pace::quic::detail

namespace pace::quic
{
using namespace detail;

udp::endpoint connection_base::local_endpoint() const
{
    state_->check(false);
    const auto& socket = state_->route_for(state_->zero_abandoned ? state_->selected_path : 0).socket;
    return socket.local(socket.state.get());
}

udp::endpoint connection_base::remote_endpoint() const
{
    state_->check();
    return state_->route_for(state_->zero_abandoned ? state_->selected_path : 0).peer;
}

udp::endpoint listener_base::set_preferred_address(udp::endpoint local)
{
    auto& e = *state_;
    e.check();
    if (e.preferred_port || !e.port.receive)
    {
        throw std::logic_error("preferred UDP port unavailable");
    }
    local = canonical(local);
    if (local.address == "0.0.0.0" || local.address == "::" || local.scope_id)
    {
        throw std::invalid_argument("expected a concrete unscoped preferred address");
    }
    auto socket = e.policies.socket(e.io, local);
    const auto bound = socket.local(socket.state.get());
    auto& address = e.advertised;
    if (bound.family == address_family::ipv6)
    {
        ::inet_pton(AF_INET6, bound.address.c_str(), address.ipv6.data());
        address.port6 = bound.port;
    }
    else
    {
        ::inet_pton(AF_INET, bound.address.c_str(), address.ipv4.data());
        address.port4 = bound.port;
    }
    e.preferred_port = socket;
    e.listen_on(socket);
    return bound;
}

std::vector<udp::endpoint> connection_base::preferred_addresses() const
{
    state_->check();
    std::vector<udp::endpoint> addresses;
    if (const auto& preferred = state_->remote.preferred)
    {
        auto add = [&](int family, const auto& bytes, std::uint16_t port)
        {
            std::array<char, INET6_ADDRSTRLEN> text{};
            if (port && std::ranges::any_of(bytes, [](auto b) { return b != std::byte{0}; })
                && ::inet_ntop(family, bytes.data(), text.data(), text.size()))
            {
                addresses.push_back(canonical({text.data(), port}));
            }
        };
        add(AF_INET, preferred->ipv4, preferred->port4);
        add(AF_INET6, preferred->ipv6, preferred->port6);
        if (addresses.size() == 2 && addresses.front().family != state_->peer.family)
        {
            std::swap(addresses.front(), addresses.back());
        }
    }
    return addresses;
}

task<void> connection_base::rebind(udp::endpoint local)
{
    return migrate(std::move(local), remote_endpoint());
}

task<void> connection_base::hop_ports(std::vector<std::uint16_t> ports, std::chrono::milliseconds interval)
{
    auto c = state_;
    c->check();
    if (ports.empty() || std::ranges::find(ports, 0) != ports.end() || interval.count() <= 0)
    {
        throw std::invalid_argument("invalid QUIC port hopping schedule");
    }
    if (c->server() || c->remote.disable_migration || c->zero_abandoned)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    guard exclusive(c->hopping);
    connection_base active(c);
    for (const auto port : ports)
    {
        const auto start = clock::now();
        const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(never - start);
        const auto deadline = interval >= room ? never : start + interval;
        while (clock::now() < deadline)
        {
            co_await c->events.wait(deadline);
            c->check();
        }
        auto peer = active.remote_endpoint();
        peer.port = port;
        co_await active.migrate(active.local_endpoint(), std::move(peer));
    }
}

task<void> connection_base::migrate(udp::endpoint local, udp::endpoint remote)
{
    auto c = state_;
    c->check();
    guard exclusive(c->migrating);
    if (c->zero_abandoned)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    if (c->server())
    {
        throw std::logic_error("only QUIC clients initiate migration");
    }
    local = canonical(local);
    remote = canonical(remote);
    if (c->remote.disable_migration
        && !std::ranges::any_of(preferred_addresses(), [&](const auto& ep) { return same_endpoint(ep, remote); }))
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    if (!remote.port || local.family != remote.family)
    {
        throw std::invalid_argument("invalid QUIC target path");
    }
    auto& engine = *c->owner;
    if (!c->path.accept(c->path.state.get(), c->peer, remote))
    {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    }
    const auto old_local = local_endpoint();
    if (same_endpoint(old_local, local) && same_endpoint(c->peer, remote))
    {
        co_return;
    }
    while (!c->confirmed || (!c->destination.empty() && c->peer_ids.upper_bound(c->used_peer_id) == c->peer_ids.end()))
    {
        co_await c->events.wait();
        c->check();
    }
    auto p = std::make_shared<path_validation>();
    p->initiated = true;
    p->id = ++c->next_route_id;
    p->peer = remote;
    p->deadline = clock::now() + 3 * probe_interval(*c);
    p->retry_at = clock::now();
    p->cid = c->destination.empty() ? c->current_id : c->peer_ids.upper_bound(c->used_peer_id)->first;
    p->socket = same_endpoint(old_local, local) ? engine.port : engine.policies.socket(engine.io, local);
    c->candidate = p;
    c->used_peer_id = std::max(c->used_peer_id, p->cid);
    try
    {
        if (p->socket.state != engine.port.state)
        {
            engine.alternate = p->socket;
            engine.listen_on(p->socket);
        }
        c->path_event(*p, "probing_started");
        c->probe_path(*p);
        c->refresh();
        while (c->candidate == p && clock::now() < p->deadline)
        {
            co_await c->events.wait(p->deadline);
            c->check();
        }
        if (!p->completed)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out));
        }
    }
    catch (...)
    {
        if (c->candidate == p)
        {
            c->abandon_path();
        }
        throw;
    }
}
} // namespace pace::quic
