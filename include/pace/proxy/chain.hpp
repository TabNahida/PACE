#pragma once
#include <pace/proxy/client.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/quic/connection.hpp>
#endif

namespace pace::proxy
{
class chain
{
public:
    chain() = default;
    explicit chain(const std::vector<std::string>& urls);
    /// Reads the environment only at this call. A bypassed destination produces an empty (direct) chain.
    static chain from_environment(const address& destination, bool secure = false);

    bool empty() const noexcept
    {
        return hops_.empty();
    }

    void append(std::string_view url);

    template <authentication_method... Methods>
    void append(std::string_view url, authentication<Methods...> policy)
    {
        append(
            url,
            [auth = std::move(policy)](stream& conn, handshake_limits limits, command cmd)
            { return auth.negotiate(conn, side::client, limits, cmd); }
        );
    }

    task<stream> connect(address destination, tcp::connect_options options = {}) const;
    task<udp_association> associate() const;
    /// Open a target-bound CONNECT-UDP session or an ordinary SOCKS UDP association.
    task<udp_association> associate(address destination) const;
    /// Optional CONNECT-UDP URI template path and query. Empty uses the well-known path.
    std::string connect_udp_path{};
#ifdef PACE_HAS_HTTP3
    /// TLS configuration for masque:// hops. Use ALPN {"h3"}. Null uses verified system trust.
    const tls::config* quic_trust = nullptr;
    /// Transport settings for the outer MASQUE connection.
    quic::transport_options quic_transport;
#endif
    /// Borrow until every operation using the chain completes. Null uses verified system trust.
    const tls::context* trust = nullptr;
    handshake_limits limits{};

private:
    friend struct http_forward;
    using client_authenticator = std::function<task<std::string>(stream&, handshake_limits, command)>;

    struct hop
    {
        std::string scheme;
        address proxy;
        std::optional<credentials> login;
        client_authenticator auth;
    };

    void append(std::string_view url, client_authenticator auth);
    static task<http::datagram_tunnel> upgrade_udp(
        stream transport,
        const std::string& authority,
        const http::request& request
    );
    static task<void> http_connect(stream& conn, const address& dest, const std::optional<credentials>& login);
    std::vector<hop> hops_;
    task<connection> establish(
        std::size_t count,
        command cmd,
        address target,
        tcp::connect_options options,
        bool forward_http = false
    ) const;
};

/// The chain is borrowed until connect completes.
struct connect_options
{
    const chain& proxy;
    pace::client_options client{};
};
} // namespace pace::proxy

namespace pace::tcp
{
task<proxy::stream> connect(endpoint target, proxy::connect_options options);
task<proxy::stream> connect(std::string hostname, std::uint16_t port, proxy::connect_options options);
} // namespace pace::tcp
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>

namespace pace::tls
{
task<stream> connect(tcp::endpoint target, std::string peer_name, proxy::connect_options options);
} // namespace pace::tls
#endif
