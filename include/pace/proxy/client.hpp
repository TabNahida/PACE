#pragma once
#include <pace/net/udp.hpp>
#include <pace/proxy/auth.hpp>

namespace pace::proxy
{
struct connection
{
    stream transport;
    address bound;
};

/// Open the transport to a proxy or destination, racing IPv4 and IPv6 for hostnames.
task<stream> dial(address peer, tcp::connect_options options = {});
task<address> request_command(stream& control, command cmd, address target, handshake_limits limits = {});
/// Await BIND's second reply. Its address identifies the accepted peer.
task<address> receive_reply(stream& control, handshake_limits limits = {});

template <class Auth = authentication<no_auth>>
task<connection> open(
    address proxy,
    command cmd,
    address target,
    Auth auth = Auth(no_auth{}),
    handshake_limits limits = {}
)
{
    auto control = co_await dial(std::move(proxy));
    if constexpr (requires { auth.negotiate(control, side::client, limits, cmd); })
    {
        co_await auth.negotiate(control, side::client, limits, cmd);
    }
    else
    {
        co_await auth.negotiate(control, side::client, limits);
    }
    auto bound = co_await request_command(control, cmd, std::move(target), limits);
    co_return connection{std::move(control), std::move(bound)};
}

class udp_association
{
public:
    /// Takes an established UDP ASSOCIATE control connection and its first reply.
    static task<udp_association> attach(connection control);
    /// Uses an already bound socket on the same context, for example the endpoint declared in the request.
    static task<udp_association> attach(connection control, udp::socket socket);
    ~udp_association();
    udp_association(udp_association&&) noexcept = default;
    udp_association& operator=(udp_association&&) noexcept;
    udp_association(const udp_association&) = delete;
    udp_association& operator=(const udp_association&) = delete;
    udp::endpoint local_endpoint() const;
    /// The maximum unfragmented CONNECT-UDP payload, or 65507 for SOCKS with reassembly.
    std::size_t max_payload_size() const;
    /// True when this association sends HTTP/3 datagrams as QUIC DATAGRAM frames.
    bool uses_quic_datagrams() const;
    task<std::size_t> send_to(std::span<const std::byte> bytes, address target, std::size_t mtu = 65507);
    task<datagram> receive_from();
    void close() noexcept;

private:
    friend class chain;
    friend struct udp_association_access;
    static task<udp_association> attach(
        std::vector<connection> controls,
        bool resolve_local,
        std::optional<udp::socket> socket
    );
    udp_association(std::vector<connection> controls, bool resolve_local, udp::socket socket, udp::endpoint relay);
    struct masque_state;
    explicit udp_association(std::shared_ptr<masque_state> tunnel);
    std::shared_ptr<masque_state> masque_;
    struct state;
    std::shared_ptr<state> state_;
};
} // namespace pace::proxy
