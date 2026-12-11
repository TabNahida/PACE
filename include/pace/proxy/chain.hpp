#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/net/client_options.hpp>
#include <pace/proxy/client.hpp>
#include <pace/proxy/ip.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/quic/connection.hpp>
#endif

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::proxy
{
/// An ordered route of proxies: socks5://, socks5h://, http://, https:// and masque:// URLs in connection order. An
/// empty chain connects directly. A chain is a value: copy it freely, and keep it alive (with its borrowed TLS
/// configurations) through every operation that uses it.
class chain
{
public:
    chain() = default;
    /// Appends each URL; see append().
    explicit chain(const std::vector<std::string>& urls);
    /// The proxy the environment selects for `destination` when reached with `scheme` ("http", "https", or another
    /// URL scheme in lowercase): `<scheme>_proxy`, then `<SCHEME>_PROXY`, then `all_proxy`/`ALL_PROXY`, unless
    /// `no_proxy`/`NO_PROXY` bypasses the destination (an empty, direct chain). Lowercase names win. Uppercase
    /// HTTP_PROXY is ignored while REQUEST_METHOD is set, because a CGI request controls it through its Proxy header
    /// (httpoxy). Reads the environment only at this call. Throws std::invalid_argument for an invalid scheme.
    [[nodiscard]] static chain from_environment(const address& destination, std::string_view scheme = "http");

    [[nodiscard]] bool empty() const noexcept
    {
        return hops_.empty();
    }

    /// Adds a hop. SOCKS URLs default to port 1080, http:// to 80, https:// and masque:// to 443; percent-encoded
    /// userinfo supplies SOCKS credentials or HTTP Basic proxy authorization. Throws std::invalid_argument for a
    /// missing or unsupported scheme, a path, query or fragment, or userinfo without a password.
    void append(std::string_view url);

    /// Adds a SOCKS hop that negotiates with `policy` (an authentication_policy, such as authentication<...>).
    /// Throws std::invalid_argument when the URL is not socks5:// or socks5h:// or carries userinfo.
    template <class Policy>
    void append(std::string_view url, Policy policy)
    {
        static_assert(detail::check_authentication_policy<Policy>());
        if constexpr (authentication_policy<Policy>)
        {
            append_hop(
                url,
                [auth = std::move(policy)](stream& conn, handshake_options options, command cmd)
                { return auth.negotiate(conn, role::client, options, cmd); }
            );
        }
    }

    /// Connects through every hop to `destination`. `options.transport` applies to the first hop's socket, and
    /// `options.context`, when set, must be the running context.
    task<stream> connect(address destination, client_options options = {}) const;
    /// Opens a SOCKS UDP ASSOCIATE chain.
    task<udp_association> associate(client_options options = {}) const;
    /// Opens a target-bound CONNECT-UDP session for a final https:// or masque:// hop, or an ordinary SOCKS UDP
    /// association.
    task<udp_association> associate(address destination, client_options options = {}) const;
    /// Opens a CONNECT-IP tunnel (RFC 9484) for `scope` through a final https:// or masque:// hop, as associate()
    /// opens CONNECT-UDP. Answer statuses other than 2xx throw std::system_error(proxy::reply::denied); a proxy whose
    /// QUIC path cannot carry 1280-byte packets throws std::system_error(message_size); connection, TLS and response
    /// failures throw std::system_error (http::protocol_error for a malformed response). A tunnel the proxy ends right
    /// after its 2xx response (a malformed capsule, a reset, the end of the stream) is returned ended, on every HTTP
    /// version: its calls report how it ended.
    task<ip_tunnel> connect_ip(ip_scope scope = {}, client_options options = {}) const;
    /// Optional CONNECT-UDP URI template path and query, validated when a CONNECT-UDP session opens. Empty uses the
    /// well-known path.
    std::string connect_udp_path{};
#ifdef PACE_HAS_HTTP3
    /// TLS configuration for masque:// hops, borrowed like `trust`. Use ALPN {"h3"}. Null uses verified system
    /// trust.
    const tls::config* quic_trust = nullptr;
    /// Transport settings for the outer MASQUE connection.
    quic::transport_options quic_transport;
#endif
    /// TLS configuration for https:// hops. Borrowed until every operation using the chain completes. Null uses
    /// verified system trust.
    const tls::config* trust = nullptr;
    /// Bounds of each SOCKS hop's handshake, and of HTTP CONNECT exchanges (request_timeout).
    handshake_options handshake{};
    /// Optional CONNECT-IP URI template path and query (connect_ip_template), validated when a tunnel opens. Empty
    /// uses the well-known path.
    std::string connect_ip_path{};

private:
    friend struct http_forward;
    friend struct datagram_route;
    using client_authenticator = std::function<task<std::string>(stream&, handshake_options, command)>;

    struct hop
    {
        std::string scheme{};
        address proxy{};
        std::optional<credentials> login{};
        client_authenticator auth{};
    };

    void append_hop(std::string_view url, client_authenticator auth);
    static task<http::datagram_tunnel> upgrade_datagrams(
        stream transport,
        const std::string& authority,
        const http::request& request,
        std::string_view protocol
    );
    std::vector<hop> hops_;
    task<connection> establish(
        std::size_t count,
        command cmd,
        address target,
        tcp::connect_options options,
        bool forward_http = false
    ) const;
};

/// Options of the proxied tcp::connect, tls::connect and websocket::connect overloads.
// NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): `proxy` has no default on purpose (see below)
struct connect_options
{
    /// The route, borrowed: it must outlive the operation. Binds only an lvalue (`.proxy = route`), so a temporary
    /// chain is rejected at compile time, and has no default, so `{}` still selects the direct overloads.
    std::reference_wrapper<const chain> proxy;
    pace::client_options client{};
};
} // namespace pace::proxy

namespace pace::tcp
{
/// Connects through `options.proxy`; the same as `options.proxy.get().connect({host, port}, options.client)`.
task<proxy::stream> connect(endpoint target, proxy::connect_options options);
task<proxy::stream> connect(std::string hostname, std::uint16_t port, proxy::connect_options options);
} // namespace pace::tcp
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>

namespace pace::tls
{
/// TLS to `target` through `options.proxy`, verifying `peer_name` with `options.client.tls` (null: system trust).
task<stream> connect(tcp::endpoint target, std::string peer_name, proxy::connect_options options);
} // namespace pace::tls
#endif
#endif
