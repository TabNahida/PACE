#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/net/udp.hpp>
#include <pace/proxy/auth.hpp>

#include <memory>
#include <optional>
#include <vector>

namespace pace::proxy
{
/// An established SOCKS control connection and the address of the proxy's first reply.
struct connection
{
    stream transport;
    address bound{};
};

namespace detail
{
// Opens the transport to a proxy or destination, racing IPv4 and IPv6 for hostnames.
task<stream> dial(address peer, tcp::connect_options options = {});
// Sends a command and returns the bound address of the first reply.
task<address> request_command(stream& control, command cmd, address target, handshake_options options = {});
} // namespace detail

/// Awaits BIND's second reply. Its address identifies the accepted peer. A failure reply throws std::system_error
/// with the reply's code.
task<address> receive_reply(stream& control, handshake_options options = {});

/// Connects to the SOCKS5 server at `proxy`, negotiates `auth` and sends `cmd` for `target`. CONNECT makes the stream
/// ready for data, BIND returns the listening address (await receive_reply() for the peer), and UDP ASSOCIATE returns
/// the relay address for udp_association::attach().
template <class Auth = authentication<no_auth>>
task<connection> open(
    address proxy,
    command cmd,
    address target,
    Auth auth = Auth(no_auth{}),
    handshake_options options = {}
)
{
    static_assert(detail::check_authentication_policy<Auth>());
    auto control = co_await detail::dial(std::move(proxy));
    if constexpr (authentication_policy<Auth>)
    {
        co_await auth.negotiate(control, role::client, options, cmd);
    }
    auto bound = co_await detail::request_command(control, cmd, std::move(target), options);
    co_return connection{std::move(control), std::move(bound)};
}

/// A SOCKS UDP association or a CONNECT-UDP tunnel. It owns its control connections and local socket; closing either
/// end of a control connection ends it. A moved-from association may only be destroyed, assigned to or closed.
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
    [[nodiscard]] udp::endpoint local_endpoint() const;
    /// The maximum unfragmented CONNECT-UDP payload, or 65507 for SOCKS with reassembly.
    [[nodiscard]] std::size_t max_payload_size() const;
    /// True when this association sends HTTP/3 datagrams as QUIC DATAGRAM frames.
    [[nodiscard]] bool uses_quic_datagrams() const;
    /// Sends one datagram, fragmenting SOCKS packets at `mtu`. A payload that does not fit throws std::system_error
    /// with std::errc::message_size; an `mtu` above 65,535 or too small for the headers throws
    /// std::invalid_argument. CONNECT-UDP requires the original target.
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
#endif
