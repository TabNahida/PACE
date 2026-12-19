#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/net/proxy_protocol.hpp>
#include <pace/net/relay.hpp>
#include <pace/proxy/client.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace pace::proxy
{
/// Which step of a SOCKS5 exchange a policy is asked about.
enum class access_phase
{
    /// The client's command: CONNECT, BIND, or the setup of a UDP association.
    request,
    /// One datagram a client sends through an established UDP association.
    datagram
};

/// What an authorization policy decides on.
struct access_request
{
    /// The client: the socket peer, or the client a trusted PROXY header reports.
    tcp::endpoint source{};
    /// The authenticated identity, or empty.
    std::string user{};
    command cmd = command::connect;
    /// The requested destination. For UDP ASSOCIATE it depends on `phase`: the source endpoint the client declared
    /// (often 0.0.0.0:0) during access_phase::request, and the datagram's destination during
    /// access_phase::datagram.
    address target{};
    /// The step being decided. Only UDP ASSOCIATE reaches access_phase::datagram, once for every datagram the
    /// client sends; a destination allow-list applies there and lets the access_phase::request call pass.
    access_phase phase = access_phase::request;
};

/// An authorization answer. A default-constructed decision denies: set `allow = true` to grant.
struct access_decision
{
    bool allow = false;
    /// Replaces the requested target (CONNECT, BIND) when set.
    std::optional<address> target{};
    /// Outbound socket settings, such as the interface.
    socket_options socket{};
};

/// SOCKS5 server settings. Invalid values throw std::invalid_argument when serving starts.
struct server_options
{
    /// Concurrent connections, at least 1. Further connections are closed at once.
    std::size_t max_connections = 256;
    /// The commands served; others are answered with reply::command_unsupported. CONNECT only by default: BIND opens
    /// listening sockets on the server and UDP ASSOCIATE a UDP relay, so enable them deliberately. Must not be
    /// empty.
    std::vector<command> allowed_commands{command::connect};

    /// Per-phase frame bounds and timeouts.
    handshake_options handshake{};
    /// The whole handshake, from acceptance through the reply to the command.
    std::chrono::milliseconds handshake_timeout{30000};

    /// Decides each request after authentication, and each datagram of a UDP association (see
    /// access_request::phase). May be a plain function or a coroutine. Empty: allow every request that reaches it.
    /// That is safe only because serving refuses to start without authentication or this callback unless the
    /// listener is bound to loopback or `allow_open_relay` is set.
    policy_callback<access_decision(const access_request&)> authorize{};
    /// Checks numeric endpoints after rewriting and resolution, and the accepted BIND peer. Its request carries the
    /// phase of the step that named the endpoint. May be a plain function or a coroutine. Empty: the `allow` result
    /// of authorize.
    policy_callback<bool(const access_request&)> authorize_endpoint{};
    /// Opt in to serving a non-loopback listener with a policy that admits unauthenticated clients and no
    /// authorize callback.
    bool allow_open_relay = false;

    /// Established TCP relays: idle for 5 minutes ends them; an empty idle_timeout disables that.
    relay_options relay{.idle_timeout = std::chrono::minutes(5), .splice = true};
    /// Waiting for BIND's incoming connection. Connections from other peers are closed and do not end the wait.
    std::chrono::milliseconds bind_timeout{60000};
    /// A UDP association without traffic.
    std::chrono::milliseconds udp_idle_timeout{120000};
    /// Shared across both directions and all active connections of each authenticated user. Empty: no limit; must
    /// be positive.
    std::optional<std::uint64_t> bytes_per_second{};
    /// Awaited before each relayed write; may suspend to throttle. a_to_b is client to target.
    std::function<task<void>(const access_request&, relay_direction, std::size_t)> before_write{};
    /// Send this PROXY header version on outbound CONNECT streams before relaying bytes.
    std::optional<proxy_protocol::version> upstream_proxy_protocol{};

    /// Called when a connection ends, with its request, transfer counters and error.
    std::function<void(const access_request&, relay_result, std::error_code)> report{};
    /// Owns the TCP socket and every consumed byte when the listener receives another protocol.
    std::function<task<void>(tcp::stream, std::vector<std::byte>)> handoff{};
};

namespace detail
{
// A type-erased server policy. Built only from a policy type, so requires_authentication cannot be set by hand.
struct server_authenticator
{
    std::function<task<std::string>(stream&, handshake_options)> negotiate;
    bool requires_authentication = false;
};

template <class Policy>
server_authenticator make_server_authenticator(Policy policy)
{
    static_assert(check_authentication_policy<Policy>());
    if constexpr (!authentication_policy<Policy>)
    {
        throw std::logic_error("invalid SOCKS5 authentication policy"); // Reported by the check above.
    }
    else
    {
        return {
            [auth = std::move(policy)](stream& conn, handshake_options options)
            { return auth.negotiate(conn, role::server, options, command::connect); },
            Policy::requires_authentication
        };
    }
}

task<void> serve(tcp::listener& listener, server_options options, server_authenticator auth);
} // namespace detail

/// Accepts and serves SOCKS5 connections on the listener's context until cancelled. `auth` is an
/// authentication_policy; its requires_authentication decides whether the open-relay check applies.
template <class Auth = authentication<no_auth>>
task<void> serve(tcp::listener& listener, server_options options = {}, Auth auth = Auth(no_auth{}))
{
    return detail::serve(listener, std::move(options), detail::make_server_authenticator(std::move(auth)));
}

/// A SOCKS5 request accepted up to its reply: the method negotiated, the client authenticated and the command read.
/// Nothing has been connected or bound for it; answer it with send_reply() or server_udp_association::open().
struct server_request
{
    /// The client connection. After a success reply to CONNECT it carries the tunnel's data.
    stream control;
    command cmd = command::connect;
    /// The destination as the client sent it: a host name, or an IPv4 or IPv6 literal, and a port. For UDP
    /// ASSOCIATE, the source endpoint the client declared (often 0.0.0.0:0).
    address target{};
    /// The identity the authentication method returned, or empty.
    std::string user{};
    /// The client: the socket peer, or the client a trusted PROXY header reports, with IPv4-mapped IPv6 in IPv4
    /// form. Empty over a transport other than TCP; set it before opening a UDP association there.
    tcp::endpoint source{};
};

namespace detail
{
// The control stream of an accepted socket, after a trusted PROXY header the listener expects.
task<stream> accepted_stream(tcp::stream client, std::span<const std::byte> pre_read);
// Reads the command after authentication within `expires` and options.request_timeout. A failure is answered with
// its reply code (unless cancelled) and rethrown.
task<server_request> read_request(stream control, std::string user, handshake_options options, deadline expires = {});
// Throws std::invalid_argument for frame bounds below the protocol minimum or non-positive timeouts.
void check_handshake_options(const handshake_options& options);

template <class Auth>
task<server_request> accept_handshake(stream control, Auth auth, handshake_options options)
{
    std::string user;
    if constexpr (authentication_policy<Auth>)
    {
        user = co_await auth.negotiate(control, role::server, options, command::connect);
    }
    co_return co_await read_request(std::move(control), std::move(user), options);
}
} // namespace detail

/// Runs the server side of a SOCKS5 handshake on an accepted connection: replays a copy of `pre_read` (bytes a
/// shared port already consumed, such as the version byte, copied when the task starts) before reading, negotiates
/// `auth` (an authentication_policy) and reads the command, each within `options`' bounds and timeouts. Nothing is
/// connected: the caller answers with send_reply() or server_udp_association::open(). A client offering no acceptable
/// method gets 0xFF and a rejected password status 1, and both throw std::system_error(reply::denied). A malformed
/// request, an unknown command or address type, or a timeout after authentication is answered with its reply code
/// (reply::command_unsupported, reply::address_unsupported, ...) and thrown with it. A listener that trusts PROXY
/// headers has the header read first. Invalid options throw std::invalid_argument.
template <class Auth = authentication<no_auth>>
task<server_request> accept_request(
    tcp::stream client,
    std::span<const std::byte> pre_read = {},
    Auth auth = Auth(no_auth{}),
    handshake_options options = {}
)
{
    static_assert(detail::check_authentication_policy<Auth>());
    detail::check_handshake_options(options);
    auto control = co_await detail::accepted_stream(std::move(client), pre_read);
    co_return co_await detail::accept_handshake(std::move(control), std::move(auth), std::move(options));
}

/// The same handshake over any transport an inbound holds, such as a tunnel or a TLS stream. The request's `source`
/// is empty unless `client` holds a tcp::stream.
template <class Auth = authentication<no_auth>>
task<server_request> accept_request(
    any_stream client,
    std::span<const std::byte> pre_read = {},
    Auth auth = Auth(no_auth{}),
    handshake_options options = {}
)
{
    static_assert(detail::check_authentication_policy<Auth>());
    detail::check_handshake_options(options);
    stream control(std::move(client), pre_read);
    co_return co_await detail::accept_handshake(std::move(control), std::move(auth), std::move(options));
}

/// Sends the reply to an accepted request: reply::success with the `bound` address (CONNECT's local address of the
/// outbound, or empty for 0.0.0.0:0), or a failure code, for example to_reply(error.code()) of the outbound's
/// error. BIND sends a second reply for its peer. A failure reply leaves the connection open; close it after.
task<void> send_reply(stream& control, reply status, address bound = {});

/// Explicit legacy CONNECT handshake only. SOCKS5 listeners never select it automatically.
struct socks4_options
{
    std::chrono::milliseconds timeout{10000};
    std::size_t max_userid = 255, max_domain = 255;
    /// Reject every legacy request with code 91. USERID cannot authenticate a user.
    bool require_authentication = false;
};

struct socks4_request
{
    stream control;
    address target;
    /// Unverified metadata. Never an authenticated identity.
    std::string userid;
};

/// Owns the connected stream. The borrowed prefix is copied when the task starts.
/// On success, the application authorizes and sends the reply. No DNS or dialing.
task<socks4_request> accept_socks4(
    tcp::stream client,
    std::span<const std::byte> pre_read = {},
    socks4_options options = {}
);
task<socks4_request> accept_socks4(
    any_stream client,
    std::span<const std::byte> pre_read = {},
    socks4_options options = {}
);
/// Send an eight-byte grant (90) or rejection (91). Optional bound address must be IPv4.
task<void> send_socks4_reply(stream& control, bool grant, address bound = {});

/// Settings of a server_udp_association.
struct udp_relay_options
{
    /// Where the relay socket is bound. Empty: the control connection's local address with an ephemeral port.
    std::optional<udp::endpoint> local{};
    /// Reassemble fragmented datagrams (RFC 1928 FRAG, at most 127 fragments within 5 seconds); false drops every
    /// fragment, as many servers do.
    bool reassemble = true;
    /// Resolving a declared host name and writing the reply, success or failure. Must be positive.
    std::chrono::milliseconds setup_timeout{10000};
};

class server_udp_association;

namespace detail
{
struct server_udp_access;
} // namespace detail

/// One datagram a client sent through a server_udp_association.
struct client_datagram
{
    /// The destination the client named, as sent.
    address target{};
    std::vector<std::byte> data{};
    /// The client endpoint it came from; accept_client() it to fix the association's client.
    udp::endpoint source{};
};

/// The relay of an accepted UDP ASSOCIATE request, as a datagram source and sink for an application that forwards
/// the datagrams itself. It owns the control connection and the relay socket. Datagrams are accepted only from the
/// client: the request's source address (or the address it declared) and its declared port, if not zero. Within
/// that, the client's endpoint is the one the request declared when that is an IP literal with a port (RFC 1928);
/// otherwise the application fixes it with accept_client(), usually for the source of the first datagram its policy
/// lets through, so that a neighbour behind the same address cannot take the association over with a datagram the
/// application drops. Once fixed, datagrams from other endpoints are dropped. GSS-API protection negotiated on the
/// control connection is removed and applied. The association ends when either end of the control connection closes
/// or close() is called: pending and later receive() calls then throw std::system_error(operation_canceled).
/// receive_from(), send_to(), close() and context() make it a datagram_transport<server_udp_association, address>
/// whose peers are the destinations the client names. A moved-from association may only be destroyed, assigned to,
/// or closed.
class server_udp_association
{
public:
    /// Binds the relay socket, sends the success reply with its address, and takes over `request.control`.
    /// `request.cmd` must be command::udp_associate (std::invalid_argument otherwise). A declared host name is
    /// resolved here. A failure before the reply is answered with its reply code and thrown, leaving the control
    /// connection in `request`.
    static task<server_udp_association> open(server_request& request, udp_relay_options options = {});
    ~server_udp_association();
    server_udp_association(server_udp_association&&) noexcept = default;
    server_udp_association& operator=(server_udp_association&& other) noexcept;
    server_udp_association(const server_udp_association&) = delete;
    server_udp_association& operator=(const server_udp_association&) = delete;

    /// The next complete datagram from the client, with its destination and sender. Malformed packets and packets
    /// from other senders are dropped. It does not fix the client's endpoint; see accept_client(). One receive may be
    /// outstanding.
    task<client_datagram> receive();
    /// Fixes the client's endpoint to `source`, normally that of a datagram the application forwarded. Returns false,
    /// changing nothing, for an endpoint the filter does not admit or when another one is already fixed.
    bool accept_client(const udp::endpoint& source);
    /// The endpoint send_to() reaches: the accepted one, or the declared one; empty while neither is known. A declared
    /// IPv6 link-local address takes the scope of `request.source`. A declared endpoint is the authenticated client's
    /// choice, so it also chooses where datagrams the application sends unsolicited go (RFC 1928's intent).
    [[nodiscard]] std::optional<udp::endpoint> client_endpoint() const;
    /// receive() into `buffer`, borrowed until completion: the payload's size, its destination as `sender`, and
    /// whether it was larger than `buffer` (the rest is discarded). As a relay without a policy of its own would, it
    /// accept_client()s the source of each datagram it returns, so the first one fixes the client's endpoint.
    task<received_datagram<address>> receive_from(std::span<std::byte> buffer);
    /// Sends `bytes` to the client as a datagram from `peer`, and returns its size. Any number of sends may be
    /// outstanding; they leave in the order they start. While client_endpoint() is empty it throws
    /// std::system_error(not_connected). A payload that does not fit one packet is fragmented.
    task<std::size_t> send_to(std::span<const std::byte> bytes, address peer);
    /// The relay socket's address, as sent in the reply.
    [[nodiscard]] udp::endpoint local_endpoint() const;
    /// False once the association has ended.
    [[nodiscard]] bool is_open() const noexcept;
    /// The control connection's context; a moved-from association still reports it.
    [[nodiscard]] io_context& context() const noexcept;
    /// Closes the relay socket and the control connection. Idempotent.
    void close() noexcept;

private:
    friend struct detail::server_udp_access;
    struct state;
    explicit server_udp_association(std::shared_ptr<state> shared);
    std::shared_ptr<state> state_;
    io_context* io_ = nullptr;
};
} // namespace pace::proxy
#endif
