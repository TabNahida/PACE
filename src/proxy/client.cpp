#include <pace/dns.hpp>
#include <pace/proxy/client.hpp>
#include "proxy/connect_udp.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/fragment_queue.hpp"

#include <algorithm>

namespace pace::proxy
{
using namespace socks5::wire;

task<stream> detail::dial(address peer, tcp::connect_options options)
{
    client_options settings{.transport = std::move(options)};
    if (numeric(peer.host))
    {
        co_return stream(co_await tcp::connect({std::move(peer.host), peer.port}, std::move(settings)));
    }
    co_return stream(co_await tcp::connect(std::move(peer.host), peer.port, std::move(settings)));
}

task<address> receive_reply(stream& control, handshake_options options)
{
    auto wire = co_await with_deadline(
        deadline::after(options.request_timeout),
        detail::read_frame(control, phase::response, options.max_request_bytes)
    );
    auto result = decode_reply(wire);
    if (result.status != reply::success)
    {
        throw std::system_error(make_error_code(result.status));
    }
    co_return std::move(result.bound);
}

task<address> detail::request_command(stream& control, command cmd, address target, handshake_options options)
{
    auto wire = encode_request(cmd, target);
    if (wire.size() > options.max_request_bytes)
    {
        throw std::invalid_argument("SOCKS5 request exceeds max_request_bytes");
    }
    auto budget = deadline::after(options.request_timeout);
    co_await with_deadline(budget, pace::write(control, std::move(wire)));
    co_return co_await with_deadline(budget, receive_reply(control, options));
}

namespace
{
bool wildcard(const std::string& host)
{
    return host.empty() || host == "0.0.0.0" || host == "::";
}

// Two SOCKS addresses name the same peer: equal ports and equal hosts, numeric hosts compared by value (an
// IPv4-mapped IPv6 address equals its IPv4 form).
bool same_peer(const address& left, const address& right)
{
    if (left.port != right.port)
    {
        return false;
    }
    if (left.host == right.host)
    {
        return true;
    }
    const auto first = parse_ip(left.host);
    return first.family != AF_UNSPEC && first == parse_ip(right.host);
}
} // namespace

struct udp_association::state
{
    std::vector<connection> controls;
    bool resolve_local;
    any_datagram_transport<address> path;
    address relay;
    std::vector<fragment_queue> assemblies;
    std::vector<address> trusted_senders;

    void close() noexcept
    {
        for (auto& ctl : controls)
        {
            ctl.transport.close();
        }
        path.close();
    }

    static task<void> monitor(std::shared_ptr<state> owner, std::size_t index)
    {
        try
        {
            std::array<std::byte, 1> byte{};
            (void)co_await owner->controls[index].transport.read_some(byte);
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): reset ends this association
        {                                /* Control EOF and reset both end the association. */
        }
        owner->close();
    }
};

udp_association::udp_association(
    std::vector<connection> controls,
    bool resolve_local,
    any_datagram_transport<address> path,
    address relay,
    std::vector<address> trusted_senders
)
    : io_(&path.context())
{
    auto count = controls.size();
    state_ = std::make_shared<state>(state{
        std::move(controls),
        resolve_local,
        std::move(path),
        std::move(relay),
        std::vector<fragment_queue>(count),
        std::move(trusted_senders)
    });
    try
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            io_->spawn(state::monitor(state_, i));
        }
    }
    catch (...)
    {
        close();
        throw;
    }
}

udp_association::udp_association(std::shared_ptr<masque_state> tunnel)
    : masque_(std::move(tunnel))
    , io_(&masque_->tunnel.context())
{
}

udp_association::~udp_association()
{
    close();
}

udp_association& udp_association::operator=(udp_association&& other) noexcept
{
    if (this != &other)
    {
        close();
        state_ = std::move(other.state_);
        masque_ = std::move(other.masque_);
        io_ = other.io_;
    }
    return *this;
}

io_context& udp_association::context() const noexcept
{
    return *io_;
}

udp::endpoint udp_association::local_endpoint() const
{
    if (masque_)
    {
        return masque_->local;
    }
    if (const auto* socket = state_->path.target<udp_path>())
    {
        return socket->local_endpoint();
    }
    if (const auto* inner = state_->path.target<udp_association>())
    {
        return inner->local_endpoint();
    }
    return {.address = {}};
}

std::size_t udp_association::max_payload_size() const
{
    return masque_ ? udp_limit(masque_->tunnel) : udp_payload_limit;
}

bool udp_association::uses_quic_datagrams() const
{
    return masque_ && masque_->tunnel.uses_quic_datagrams();
}

task<udp_association> udp_association::attach(connection control)
{
    std::vector<connection> controls;
    controls.push_back(std::move(control));
    co_return co_await attach(std::move(controls), false, std::nullopt);
}

task<udp_association> udp_association::attach(connection control, udp::socket socket)
{
    std::vector<connection> controls;
    controls.push_back(std::move(control));
    co_return co_await attach(std::move(controls), false, std::move(socket));
}

task<udp_association> udp_association::attach(connection control, any_datagram_transport<address> path)
{
    if (&path.context() != &control.transport.context())
    {
        throw std::invalid_argument("UDP ASSOCIATE needs a datagram path on the control context");
    }
    auto relay = control.bound;
    if (wildcard(relay.host))
    {
        relay.host = control.transport.remote_endpoint().address;
        if (relay.host.empty())
        {
            throw std::invalid_argument(
                "UDP ASSOCIATE relay is a wildcard address; set connection::bound to the SOCKS server's address"
            );
        }
    }
    // Resolving a relay's host name here would query this host's resolver, outside the route the path takes, and
    // fail for names only the far end knows: the caller resolves it under its own policy. A udp_path sends from
    // this host anyway and resolves names itself.
    if (!numeric(relay.host) && !path.target<udp_path>())
    {
        throw std::invalid_argument(
            "UDP ASSOCIATE relay is a host name; resolve it and set connection::bound.host to its address"
        );
    }
    std::vector<connection> controls;
    controls.push_back(std::move(control));
    co_return udp_association(std::move(controls), false, std::move(path), std::move(relay));
}

// Close even when the caller cancels before the lazy setup task starts.
// The erased transport's destructor alone need not call close().
struct udp_association::pending_route
{
    connection control;
    any_datagram_transport<address> path;

    pending_route(connection c, any_datagram_transport<address> p)
        : control(std::move(c))
        , path(std::move(p))
    {
    }

    pending_route(pending_route&&) noexcept = default;

    ~pending_route()
    {
        path.close();
        control.transport.close();
    }
};

task<udp_association> udp_association::attach(
    connection control,
    any_datagram_transport<address> path,
    udp_relay_route route
)
{
    return attach_named(pending_route{std::move(control), std::move(path)}, std::move(route));
}

task<udp_association> udp_association::attach_named(pending_route pending, udp_relay_route route)
{
    auto& [control, path] = pending;
    (co_await this_task::cancellation()).throw_if_cancelled();
    auto& relay = route.relay;
    if (&path.context() != &control.transport.context() || path.target<udp_path>() || !relay.port
        || relay.port != control.bound.port || wildcard(relay.host) || numeric(relay.host)
        || (!wildcard(control.bound.host) && !same_peer(control.bound, relay))
        || (route.trusted_senders.empty() != route.path_verifies_name))
    {
        throw std::invalid_argument("invalid named UDP relay route");
    }
    if (!valid_domain(relay.host))
    {
        throw std::invalid_argument("invalid named UDP relay");
    }
    for (const auto& sender : route.trusted_senders)
    {
        const auto ip = parse_ip(sender.host);
        if (!sender.port || ip.family == AF_UNSPEC || ip.bytes == ip_literal{}.bytes)
        {
            throw std::invalid_argument("expected a concrete UDP relay reply endpoint");
        }
    }
    std::vector<connection> controls;
    controls.push_back(std::move(control));
    co_return udp_association(
        std::move(controls),
        false,
        std::move(path),
        std::move(route.relay),
        std::move(route.trusted_senders)
    );
}

task<udp_association> udp_association::attach(
    std::vector<connection> controls,
    bool resolve_local,
    std::optional<udp::socket> socket
)
{
    auto& control = controls.front();
    if (socket && (&socket->context() != &control.transport.context() || !socket->local_endpoint().port))
    {
        throw std::invalid_argument("UDP ASSOCIATE needs a bound socket on the control context");
    }
    auto bound = control.bound;
    if (wildcard(bound.host))
    {
        bound.host = control.transport.remote_endpoint().address;
        if (bound.host.empty())
        {
            throw std::invalid_argument(
                "UDP ASSOCIATE relay is a wildcard address; set connection::bound to the SOCKS server's address"
            );
        }
    }
    auto addresses = co_await resolve_addresses(std::move(bound.host));
    const bool ipv6 = addresses.front().find(':') != std::string::npos;
    if (!socket)
    {
        socket.emplace(control.transport.context(), udp::endpoint{ipv6 ? "::" : "0.0.0.0", 0});
    }
    udp_path path(std::move(*socket));
    co_return udp_association(
        std::move(controls),
        resolve_local,
        std::move(path),
        {std::move(addresses.front()), bound.port}
    );
}

task<std::size_t> udp_association::send_to(std::span<const std::byte> bytes, address target, std::size_t mtu)
{
    if (auto association = masque_)
    {
        if (target != association->target)
        {
            throw std::invalid_argument("CONNECT-UDP association is bound to one target");
        }
        if (bytes.size() > std::min(mtu, udp_limit(association->tunnel)))
        {
            throw std::system_error(
                std::make_error_code(std::errc::message_size),
                "CONNECT-UDP payload exceeds the tunnel MTU"
            );
        }
        co_return (co_await send_udp(association->tunnel, bytes)) ? bytes.size() : 0;
    }
    if (state_->resolve_local && !numeric(target.host))
    {
        auto hosts = co_await resolve_addresses(target.host);
        target.host = std::move(hosts.front());
    }
    if (mtu > 65535)
    {
        throw std::invalid_argument("invalid SOCKS5 packet MTU");
    }
    mtu = std::min<std::size_t>(mtu, 65507);
    auto capacity = mtu;
    std::vector<std::vector<std::byte>> headers;
    for (std::size_t i = 0; i + 1 < state_->controls.size(); ++i)
    {
        capacity = state_->controls[i].transport.packet_capacity(capacity);
        auto header = encode_udp(state_->controls[i + 1].bound, {});
        if (capacity < header.front().size())
        {
            throw std::invalid_argument("MTU cannot hold SOCKS5 UDP chain headers");
        }
        capacity -= header.front().size();
        headers.push_back(std::move(header.front()));
    }
    auto& last = state_->controls.back().transport;
    auto packets = encode_udp(target, bytes, last.packet_capacity(capacity));
    constexpr std::size_t max_wire_bytes = std::size_t{1024} * 1024;
    if (packets.size() * mtu > max_wire_bytes)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size), "SOCKS5 UDP send exceeds wire budget");
    }
    for (const auto& part : packets)
    {
        auto wire = last.protect_packet(part);
        for (std::size_t i = headers.size(); i > 0; --i)
        {
            auto packet = headers[i - 1];
            packet.insert(packet.end(), wire.begin(), wire.end());
            wire = state_->controls[i - 1].transport.protect_packet(packet);
        }
        if (wire.size() > mtu)
        {
            throw std::system_error(
                std::make_error_code(std::errc::message_size),
                "protected SOCKS5 packet exceeds MTU"
            );
        }
        co_await state_->path.send_to(wire, state_->relay);
    }
    co_return bytes.size();
}

task<datagram> udp_association::receive_from()
{
    if (auto association = masque_)
    {
        co_return co_await association->receive();
    }
    // The frame owns the state and the buffer, so moving the association while this waits is safe.
    const auto owner = state_;
    constexpr std::size_t capacity = 65536;
    const auto storage = std::make_unique_for_overwrite<std::byte[]>(capacity);
    const std::span<std::byte> buffer(storage.get(), capacity);
    auto& io = owner->path.context();
    for (;;)
    {
        const auto packet = co_await owner->path.receive_from(buffer);
        if (packet.truncated
            || (owner->trusted_senders.empty()
                    ? !same_peer(packet.sender, owner->relay)
                    : !std::ranges::any_of(
                          owner->trusted_senders,
                          [&](const address& allowed) { return same_peer(packet.sender, allowed); }
                      )))
        {
            continue;
        }
        try
        {
            std::vector<std::byte> carried;
            std::span<const std::byte> wire = buffer.first(packet.size);
            for (std::size_t i = 0; i < owner->controls.size(); ++i)
            {
                auto plain = owner->controls[i].transport.unprotect_packet(wire);
                auto item = owner->assemblies[i].push(io, decode_udp(plain));
                if (!item)
                {
                    break;
                }
                if (i + 1 == owner->controls.size())
                {
                    co_return std::move(*item);
                }
                if (item->target != owner->controls[i + 1].bound)
                {
                    break;
                }
                carried = std::move(item->data);
                wire = carried;
            }
        }
        catch (const std::system_error&)
        {
            continue;
        }
    }
}

task<received_datagram<address>> udp_association::receive_from(std::span<std::byte> buffer)
{
    auto item = co_await receive_from();
    const auto size = std::min(buffer.size(), item.data.size());
    std::copy_n(item.data.begin(), size, buffer.begin());
    co_return received_datagram<address>{size, std::move(item.target), size < item.data.size()};
}

void udp_association::close() noexcept
{
    if (masque_)
    {
        masque_->tunnel.close();
    }
    if (state_)
    {
        state_->close();
    }
}

udp_path::udp_path(udp::socket socket)
    : socket_(std::move(socket))
{
}

task<std::size_t> udp_path::send_to(std::span<const std::byte> bytes, address peer)
{
    if (numeric(peer.host))
    {
        const udp::endpoint destination{.address = std::move(peer.host), .port = peer.port};
        co_return co_await socket_.send_to(bytes, destination);
    }
    auto known = std::ranges::find_if(names_, [&](const auto& item) { return item.name == peer; });
    if (known == names_.end())
    {
        auto host = peer.host;
        auto resolved = co_await dns::async_resolve(socket_.context(), std::move(host));
        if (resolved.addresses.empty())
        {
            throw std::system_error(make_error_code(reply::host_unreachable));
        }
        // Prefer an address of the socket's current family. Otherwise the first: a dual-stack IPv6 socket maps an
        // IPv4 address, and an unbound socket of automatic family switches to IPv6.
        const auto wanted =
            socket_.local_endpoint().family == address_family::ipv6 ? dns::family::ipv6 : dns::family::ipv4;
        auto chosen = std::ranges::find_if(resolved.addresses, [&](const auto& item) { return item.type == wanted; });
        if (chosen == resolved.addresses.end())
        {
            chosen = resolved.addresses.begin();
        }
        constexpr std::size_t remembered = 16;
        if (names_.size() == remembered)
        {
            names_.erase(names_.begin());
        }
        auto target = udp::endpoint{.address = std::move(chosen->text), .port = peer.port};
        names_.push_back({std::move(peer), std::move(target)});
        known = names_.end() - 1;
    }
    const auto destination = known->endpoint;
    co_return co_await socket_.send_to(bytes, destination);
}

task<received_datagram<address>> udp_path::receive_from(std::span<std::byte> buffer)
{
    auto incoming = co_await socket_.receive_from(buffer);
    address sender{std::move(incoming.sender.address), incoming.sender.port};
    if (!names_.empty())
    {
        const auto origin = parse_ip(sender.host);
        for (const auto& item : names_)
        {
            if (origin.family != AF_UNSPEC && item.endpoint.port == sender.port
                && parse_ip(item.endpoint.address) == origin)
            {
                sender = item.name;
                break;
            }
        }
    }
    co_return received_datagram<address>{incoming.size, std::move(sender), incoming.truncated};
}

void udp_path::close() noexcept
{
    socket_.close();
}

bool udp_path::is_open() const noexcept
{
    return socket_.is_open();
}

io_context& udp_path::context() const noexcept
{
    return socket_.context();
}

udp::endpoint udp_path::local_endpoint() const
{
    return socket_.local_endpoint();
}

udp::socket& udp_path::socket() noexcept
{
    return socket_;
}
} // namespace pace::proxy
