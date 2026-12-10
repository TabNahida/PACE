#include "net/socket_address.hpp"
#include "quic/transport/engine.hpp"

// The path API of connections and listeners: addresses, migration and multipath. The engine opens the sockets and
// waits; the protocol core validates the paths.

namespace pace::quic
{
using namespace detail;

udp::endpoint connection_base::local_endpoint() const
{
    state_->check(false);
    const auto& socket = state_->route_for(state_->zero_abandoned ? state_->selected_path : 0).socket;
    return socket->local;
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
    if (e.preferred_port || !engine::binding(*e.port).receive || e.group)
    {
        throw std::logic_error("preferred UDP port unavailable");
    }
    local = canonical(local);
    if (local.address == "0.0.0.0" || local.address == "::" || local.scope_id)
    {
        throw std::invalid_argument("expected a concrete unscoped preferred address");
    }
    auto socket = e.open_port(local);
    const auto bound = socket->local;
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

udp::endpoint listener_base::add_port(udp::endpoint local)
{
    auto& e = *state_;
    e.check();
    if (!engine::binding(*e.port).receive || e.group)
    {
        throw std::logic_error("additional UDP port unavailable");
    }
    local = canonical(local);
    auto socket = e.open_port(std::move(local));
    e.extra_ports.push_back(socket);
    e.listen_on(socket);
    return socket->local;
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
            co_await io_of(*c).events.wait(deadline);
            c->check();
        }
        auto peer = active.remote_endpoint();
        peer.port = port;
        co_await active.migrate(active.local_endpoint(), std::move(peer));
    }
}

task<void> connection_base::switch_ports(
    std::vector<std::uint16_t> ports,
    std::chrono::milliseconds interval,
    std::chrono::milliseconds linger
)
{
    auto c = state_;
    c->check();
    if (ports.empty() || std::ranges::find(ports, 0) != ports.end() || interval.count() <= 0 || linger.count() < 0)
    {
        throw std::invalid_argument("invalid QUIC port hopping schedule");
    }
    if (c->server() || c->remote.disable_migration || c->zero_abandoned
        || !engine::binding(*engine_of(*c).port).receive)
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
            co_await io_of(*c).events.wait(deadline);
            c->check();
        }
        // A new socket on the same local address at every hop, as a port-hopping client's own UDP layer opens one.
        auto local = active.local_endpoint();
        local.port = 0;
        auto peer = active.remote_endpoint();
        peer.port = port;
        co_await active.switch_route(std::move(local), std::move(peer), linger);
    }
}

task<void> connection_base::switch_route(udp::endpoint local, udp::endpoint remote, std::chrono::milliseconds linger)
{
    auto c = state_;
    c->check();
    guard exclusive(c->migrating);
    if (c->server())
    {
        throw std::logic_error("only QUIC clients initiate migration");
    }
    if (linger.count() < 0)
    {
        throw std::invalid_argument("negative QUIC route linger");
    }
    auto& owner = engine_of(*c);
    // The application owns an injected port's one socket, and its address.
    if (c->zero_abandoned || !engine::binding(*owner.port).receive)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    // Without active migration even a preferred address must be validated first (RFC 9000, Section 9.6): migrate().
    if (c->remote.disable_migration)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    local = canonical(local);
    remote = canonical(remote);
    if (!remote.port || local.family != remote.family)
    {
        throw std::invalid_argument("invalid QUIC target path");
    }
    // RFC 9000 lets a client move its own address without validation, but never the server's: an unvalidated switch
    // changes the server port alone, as within a port range forwarded to one server socket.
    if (remote.family != c->peer.family || remote.address != c->peer.address || remote.scope_id != c->peer.scope_id)
    {
        throw std::invalid_argument("a QUIC route switch keeps the server address and may change only its port");
    }
    if (!c->path.accept(c->path.state.get(), c->peer, remote))
    {
        throw std::system_error(std::make_error_code(std::errc::permission_denied));
    }
    while (!c->confirmed)
    {
        co_await io_of(*c).events.wait();
        c->check();
    }
    const auto old_local = local_endpoint();
    if (same_endpoint(old_local, local) && same_endpoint(c->peer, remote))
    {
        co_return;
    }
    port_ref socket;
    bool fresh = false;
    if (same_endpoint(old_local, local))
    {
        socket = owner.port;
    }
    else if (
        auto left = std::ranges::find_if(
            owner.lingering_routes,
            [&](const auto& route) { return same_endpoint(route.socket->local, local); }
        );
        left != owner.lingering_routes.end()
    )
    {
        // Still open and receiving: the connection returns to it.
        socket = left->socket;
    }
    else
    {
        socket = owner.open_port(local);
        fresh = true;
    }
    const auto now = c->now();
    const auto room = std::chrono::duration_cast<std::chrono::milliseconds>(never - now);
    c->switch_route(socket, remote, linger >= room ? never : now + linger);
    if (fresh)
    {
        owner.listen_on(socket);
    }
    c->refresh();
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
    auto& owner = engine_of(*c);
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
        co_await io_of(*c).events.wait();
        c->check();
    }
    auto p = c->start_migration(same_endpoint(old_local, local) ? owner.port : owner.open_port(local), remote);
    try
    {
        if (p->socket != owner.port)
        {
            owner.alternate = p->socket;
            owner.listen_on(p->socket);
        }
        c->path_event(*p, "probing_started");
        c->probe_path(*p);
        c->refresh();
        while (c->candidate == p && clock::now() < p->deadline)
        {
            co_await io_of(*c).events.wait(p->deadline);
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

namespace pace::quic
{
using namespace detail;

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
    c.enqueue(kind::application, wire::encode(wire::max_path_id_frame{limit}));
    c.local_path_limit = limit;
    c.provision_paths();
    c.notify();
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
    auto id = c->claim_path();
    while (!id)
    {
        co_await io_of(*c).events.wait();
        c->check();
        id = c->claim_path();
    }
    auto& owner = engine_of(*c);
    auto& v = c->paths.at(id).validation;
    auto existing = std::ranges::find_if(
        owner.path_sockets,
        [&](const auto& entry) { return same_endpoint(local, entry.second->local); }
    );
    auto socket = !interface_index && !c->zero_abandoned && same_endpoint(local, local_endpoint()) ? owner.port
                  : !interface_index && existing != owner.path_sockets.end() ? existing->second
                                                                             : owner.open_port(local, interface_index);
    const bool listen = !owner.holds(*socket);
    c->start_path(id, socket, remote);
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
            co_await io_of(*c).events.wait(v.deadline);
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
