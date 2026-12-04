#include <pace/proxy/client.hpp>
#include "proxy/connect_udp.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/fragment_queue.hpp"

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

struct udp_association::state
{
    std::vector<connection> controls;
    bool resolve_local;
    udp::socket socket;
    udp::endpoint relay;
    std::vector<fragment_queue> assemblies;

    void close() noexcept
    {
        for (auto& ctl : controls)
        {
            ctl.transport.close();
        }
        socket.close();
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
    udp::socket socket,
    udp::endpoint relay
)
{
    auto count = controls.size();
    state_ = std::make_shared<state>(state{
        std::move(controls),
        resolve_local,
        std::move(socket),
        std::move(relay),
        std::vector<fragment_queue>(count)
    });
    try
    {
        for (std::size_t i = 0; i < count; ++i)
        {
            state_->socket.context().spawn(state::monitor(state_, i));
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
    }
    return *this;
}

udp::endpoint udp_association::local_endpoint() const
{
    return masque_ ? masque_->local : state_->socket.local_endpoint();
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
    if (bound.host.empty() || bound.host == "0.0.0.0" || bound.host == "::")
    {
        bound.host = control.transport.remote_endpoint().address;
    }
    auto addresses = co_await resolve_addresses(std::move(bound.host));
    const bool ipv6 = addresses.front().find(':') != std::string::npos;
    if (!socket)
    {
        socket.emplace(control.transport.context(), udp::endpoint{ipv6 ? "::" : "0.0.0.0", 0});
    }
    co_return udp_association(
        std::move(controls),
        resolve_local,
        std::move(*socket),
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
        co_await state_->socket.send_to(wire, state_->relay);
    }
    co_return bytes.size();
}

task<datagram> udp_association::receive_from()
{
    if (auto association = masque_)
    {
        co_return co_await association->receive();
    }
    for (;;)
    {
        auto packet = co_await state_->socket.receive();
        if (packet.truncated || packet.sender.address != state_->relay.address
            || packet.sender.port != state_->relay.port)
        {
            continue;
        }
        try
        {
            for (std::size_t i = 0; i < state_->controls.size(); ++i)
            {
                auto plain = state_->controls[i].transport.unprotect_packet(packet.data);
                auto item = state_->assemblies[i].push(state_->socket.context(), decode_udp(plain));
                if (!item)
                {
                    break;
                }
                if (i + 1 == state_->controls.size())
                {
                    co_return std::move(*item);
                }
                if (item->target != state_->controls[i + 1].bound)
                {
                    break;
                }
                packet.data = std::move(item->data);
            }
        }
        catch (const std::system_error&)
        {
            continue;
        }
    }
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
} // namespace pace::proxy
