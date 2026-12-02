#include <pace/proxy/client.hpp>
#include "proxy/endpoints.hpp"
#include "proxy/fragment_queue.hpp"

namespace pace::proxy
{
task<stream> dial(address peer, tcp::connect_options options)
{
    client_options settings{.transport = std::move(options)};
    if (numeric(peer.host))
    {
        co_return stream(co_await tcp::connect({std::move(peer.host), peer.port}, std::move(settings)));
    }
    co_return stream(co_await tcp::connect(std::move(peer.host), peer.port, std::move(settings)));
}

task<address> receive_reply(stream& control, handshake_limits limits)
{
    auto wire = co_await with_deadline(
        deadline::after(limits.request),
        read_frame(control, phase::response, limits.request_bytes)
    );
    auto result = decode_reply(wire);
    if (result.status != reply::success)
    {
        throw std::system_error(make_error_code(result.status));
    }
    co_return std::move(result.bound);
}

task<address> request_command(stream& control, command cmd, address target, handshake_limits limits)
{
    auto wire = encode_request(cmd, target);
    if (wire.size() > limits.request_bytes)
    {
        throw std::length_error("SOCKS5 request exceeds limit");
    }
    auto budget = deadline::after(limits.request);
    co_await with_deadline(budget, pace::write(control, std::move(wire)));
    co_return co_await with_deadline(budget, receive_reply(control, limits));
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
    }
    return *this;
}

udp::endpoint udp_association::local_endpoint() const
{
    return state_->socket.local_endpoint();
}

task<udp_association> udp_association::attach(connection control)
{
    std::vector<connection> controls;
    controls.push_back(std::move(control));
    co_return co_await attach(std::move(controls), false);
}

task<udp_association> udp_association::attach(std::vector<connection> controls, bool resolve_local)
{
    auto& control = controls.front();
    auto bound = control.bound;
    if (bound.host == "0.0.0.0" || bound.host == "::")
    {
        bound.host = control.transport.peer_endpoint().address;
    }
    auto addresses = co_await resolve_addresses(std::move(bound.host));
    const bool ipv6 = addresses.front().find(':') != std::string::npos;
    udp::socket socket(control.transport.context(), {ipv6 ? "::" : "0.0.0.0", 0});
    co_return udp_association(
        std::move(controls),
        resolve_local,
        std::move(socket),
        {std::move(addresses.front()), bound.port}
    );
}

task<std::size_t> udp_association::send_to(std::span<const std::byte> bytes, address target, std::size_t mtu)
{
    const std::string_view data{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    if (state_->resolve_local && !numeric(target.host))
    {
        auto hosts = co_await resolve_addresses(target.host);
        target.host = std::move(hosts.front());
    }
    auto packets = encode_udp(target, data, state_->controls.back().transport.packet_capacity(mtu));
    for (std::size_t i = state_->controls.size(); i-- > 0;)
    {
        std::vector<std::string> outer;
        for (const auto& part : packets)
        {
            auto wire = state_->controls[i].transport.protect_packet(part);
            if (!i)
            {
                co_await state_->socket.send(std::move(wire), state_->relay);
            }
            else
            {
                auto nested =
                    encode_udp(state_->controls[i].bound, wire, state_->controls[i - 1].transport.packet_capacity(mtu));
                outer.insert(
                    outer.end(),
                    std::make_move_iterator(nested.begin()),
                    std::make_move_iterator(nested.end())
                );
            }
        }
        packets = std::move(outer);
    }
    co_return bytes.size();
}

task<datagram> udp_association::receive_from()
{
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
    if (state_)
    {
        state_->close();
    }
}
} // namespace pace::proxy
