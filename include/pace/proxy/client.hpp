#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/http/header_map.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/datagram_transport.hpp>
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

// The SOCKS5 client handshake on an established control stream: negotiation, authentication and the command.
template <class Auth>
task<connection> socks5_handshake(stream control, command cmd, address target, Auth auth, handshake_options options)
{
    if constexpr (authentication_policy<Auth>)
    {
        co_await auth.negotiate(control, role::client, options, cmd);
    }
    auto bound = co_await request_command(control, cmd, std::move(target), options);
    co_return connection{std::move(control), std::move(bound)};
}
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
    co_return co_await detail::socks5_handshake(
        std::move(control),
        cmd,
        std::move(target),
        std::move(auth),
        std::move(options)
    );
}

/// The same SOCKS5 client handshake as above over `transport`, an established connection to a SOCKS5 server that
/// the caller holds: a tunnel through another proxy, a TLS stream, a stream from a userspace TCP stack. The
/// returned connection owns the transport inside a proxy::stream, which a later TLS handshake, HTTP client or
/// udp_association::attach can use as any other. A failure reply throws std::system_error with the reply's code;
/// any failure closes the transport.
template <class Auth = authentication<no_auth>>
task<connection> open(
    any_stream transport,
    command cmd,
    address target,
    Auth auth = Auth(no_auth{}),
    handshake_options options = {}
)
{
    static_assert(detail::check_authentication_policy<Auth>());
    stream control(std::move(transport));
    co_return co_await detail::socks5_handshake(
        std::move(control),
        cmd,
        std::move(target),
        std::move(auth),
        std::move(options)
    );
}

/// A final CONNECT refusal. Retains reply::denied for std::system_error handlers.
class connect_refused : public std::system_error
{
public:
    explicit connect_refused(unsigned status)
        : std::system_error(make_error_code(reply::denied), "proxy returned " + std::to_string(status))
        , status_(status)
    {
    }

    [[nodiscard]] unsigned status() const noexcept
    {
        return status_;
    }

private:
    unsigned status_;
};

/// Sends an HTTP/1.1 CONNECT for `target` over `transport`, an established connection to an HTTP proxy (TLS to an
/// HTTPS proxy is the caller's: pass the tls::stream), with Basic proxy authorization when `login` is set, and
/// returns the tunnel. A transport whose ALPN selected h2 gets an HTTP/2 CONNECT instead (with the http2 module; a
/// transport without concurrent I/O then throws std::system_error(operation_not_supported)). Bytes the proxy sent
/// after the final response head are replayed first. Basic credentials are cleartext unless the transport is TLS. The
/// exchange is bounded by `options.request_timeout` and 16 KiB of response heads; a status other than 2xx throws
/// connect_refused (reply::denied), a malformed head std::system_error(protocol_error). Any failure closes the
/// transport.
task<stream> http_connect(
    any_stream transport,
    address target,
    std::optional<credentials> login = {},
    handshake_options options = {}
);

/// Additional application fields for this hop only. Authority, framing, connection
/// fields and Proxy-Authorization are reserved. Invalid fields throw before I/O.
task<stream> http_connect(
    any_stream transport,
    address target,
    std::optional<credentials> login,
    handshake_options options,
    http::header_map fields
);

/// A named SOCKS relay reachable through an application path. The application
/// vouches for each complete numeric reply endpoint under its own routing policy.
struct udp_relay_route
{
    address relay;
    std::vector<address> trusted_senders{};
    /// Instead of listing numeric peers, a path bound to this relay may itself
    /// verify the sender and report its logical address. Never use on a raw socket.
    bool path_verifies_name = false;
};

/// A SOCKS UDP association or a CONNECT-UDP tunnel. It owns its control connections and its local socket or datagram
/// path; closing either end of a control connection ends it. A moved-from association may only be destroyed, assigned
/// to or closed.
class udp_association
{
public:
    /// Takes an established UDP ASSOCIATE control connection and its first reply. This overload and the next send
    /// the datagrams from a local socket straight to the relay, outside the control stream even when that runs
    /// through a tunnel; use attach(connection, path) to route them. A wildcard relay address with a control stream
    /// whose remote endpoint is unknown throws std::invalid_argument.
    static task<udp_association> attach(connection control);
    /// Uses an already bound socket on the same context, for example the endpoint declared in the request.
    static task<udp_association> attach(connection control, udp::socket socket);
    /// Sends and receives the relay's packets through `path` on the control connection's context: another
    /// association, a udp_path over a socket the caller bound, or an application transport. `control.bound` is the
    /// relay. It must be numeric unless `path` is a udp_path (which resolves names itself): nothing is resolved
    /// here, where a lookup would leave outside the path's route, so a host name throws std::invalid_argument and
    /// the caller resolves it under its own policy and sets `control.bound.host`. A wildcard host is replaced by the
    /// control stream's remote endpoint when that is known (a TCP connection), and otherwise throws
    /// std::invalid_argument as well. Only packets whose sender is the relay are accepted. The association owns
    /// `path` and closes it when it ends.
    static task<udp_association> attach(connection control, any_datagram_transport<address> path);
    /// Send the original name through a custom path, never a local udp_path.
    /// A wildcard reply uses route.relay.host. The bound port must match.
    /// Select exactly one of trusted_senders and path_verifies_name.
    static task<udp_association> attach(
        connection control,
        any_datagram_transport<address> path,
        udp_relay_route route
    );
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
    /// receive_from() into `buffer`, borrowed until completion: the payload's size, its source, and whether it was
    /// larger than `buffer` (the rest is discarded). With send_to(), close() and context(), this makes an association
    /// a datagram_transport<udp_association, address>, which another association can attach over.
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    /// The context of the control connections and the datagram path; a moved-from association still reports it.
    [[nodiscard]] io_context& context() const noexcept;
    void close() noexcept;

private:
    friend class chain;
    friend struct udp_association_access;
    static task<udp_association> attach(
        std::vector<connection> controls,
        bool resolve_local,
        std::optional<udp::socket> socket
    );
    udp_association(
        std::vector<connection> controls,
        bool resolve_local,
        any_datagram_transport<address> path,
        address relay,
        std::vector<address> trusted_senders = {}
    );
    struct pending_route;
    static task<udp_association> attach_named(pending_route pending, udp_relay_route route);
    struct masque_state;
    explicit udp_association(std::shared_ptr<masque_state> tunnel);
    std::shared_ptr<masque_state> masque_;
    struct state;
    std::shared_ptr<state> state_;
    io_context* io_ = nullptr;
};

namespace detail
{
// A host name a udp_path resolved, and the endpoint it sends to for it.
struct resolved_peer
{
    address name{};
    udp::endpoint endpoint{};
};
} // namespace detail

/// A udp::socket as a datagram path to SOCKS addresses: a datagram_transport<udp_path, address> for
/// udp_association::attach, for example a socket the application bound to an egress interface. send_to() resolves
/// a host name on its first use with the system resolver configuration (dns::async_resolve, not through the
/// socket's interface), preferring the socket's address family, and keeps the answer for later sends;
/// receive_from() reports a datagram from such a resolved endpoint as coming from the name, so that the
/// association's sender check matches a relay named by a host name. One send and one receive may be outstanding.
class udp_path
{
public:
    /// Takes the socket, which may be unbound (it then binds on the first send, as udp::socket does).
    explicit udp_path(udp::socket socket);
    task<std::size_t> send_to(std::span<const std::byte> bytes, address peer);
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    [[nodiscard]] udp::endpoint local_endpoint() const;
    /// The socket, for options; its operations count against the same limits.
    [[nodiscard]] udp::socket& socket() noexcept;

private:
    udp::socket socket_;
    std::vector<detail::resolved_peer> names_;
};
} // namespace pace::proxy
#endif
