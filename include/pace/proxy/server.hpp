#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/net/proxy_protocol.hpp>
#include <pace/net/relay.hpp>
#include <pace/proxy/client.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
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
} // namespace pace::proxy
#endif
