#pragma once
#include <pace/net/proxy_protocol.hpp>
#include <pace/net/relay.hpp>
#include <pace/proxy/client.hpp>

namespace pace::proxy
{
struct access_request
{
    tcp::endpoint source;
    std::string user;
    command cmd = command::connect;
    address target;
};

struct access_decision
{
    bool allow = true;
    std::optional<address> target{};
    socket_options socket{};
};

struct server_options
{
    handshake_limits limits{};
    std::chrono::milliseconds handshake_timeout{30000}, bind_timeout{60000}, udp_idle_timeout{120000};
    /// Shared across both directions and all active connections of each authenticated user. Zero disables.
    std::uint64_t bytes_per_second = 0;
    std::size_t max_connections = 256;
    std::function<access_decision(const access_request&)> authorize{};
    std::function<task<void>(std::string_view, relay_direction, std::size_t)> before_write{};
    std::function<void(const access_request&, relay_result, std::error_code)> report{};
    /// Owns the TCP socket and every consumed byte when the listener receives another protocol.
    std::function<task<void>(tcp::stream, std::vector<std::byte>)> handoff{};
    relay_options relay{.splice = true};
    /// Opt in to serving a non-loopback listener without authentication or an authorization policy.
    bool allow_open_relay = false;
    /// Checks numeric endpoints after rewriting and resolution, or the accepted BIND peer.
    /// An empty callback uses the allow result from authorize.
    std::function<bool(const access_request&)> authorize_endpoint{};
    /// Send this PROXY header version on outbound CONNECT streams before relaying bytes.
    std::optional<proxy_protocol::version> upstream_proxy_protocol{};
};

task<void> serve_listener(
    tcp::listener& listener,
    server_options options,
    authenticator auth,
    bool requires_authentication = false
);

template <class Auth = authentication<no_auth>>
task<void> serve(tcp::listener& listener, server_options options = {}, Auth auth = Auth(no_auth{}))
{
    constexpr bool requires_authentication = []
    {
        if constexpr (requires { std::bool_constant<Auth::requires_authentication>{}; })
        {
            return Auth::requires_authentication;
        }
        return false;
    }();
    return serve_listener(
        listener,
        std::move(options),
        [auth = std::move(auth)](stream& conn, side role, handshake_limits limits)
        { return auth.negotiate(conn, role, limits); },
        requires_authentication
    );
}
} // namespace pace::proxy
