#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/http/body.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/tcp.hpp>
#include <pace/proxy/protocol.hpp>

#include <concepts>
#include <functional>
#include <memory>

namespace pace::detail
{
struct interruptible_access;
} // namespace pace::detail

namespace pace::tls::detail
{
template <byte_stream Transport>
class transport_model;
} // namespace pace::tls::detail

namespace pace::proxy
{
class udp_association;

namespace detail
{
struct stream_access;
} // namespace detail

/// A connected SOCKS or HTTP CONNECT tunnel, or a server's side of an accepted SOCKS connection. Satisfies
/// pace::byte_stream: one reader and one writer may be outstanding at once, through every layer (TLS, HTTP/2 and
/// HTTP/3 tunnels included). Move only while idle. A moved-from stream may only be destroyed, assigned to, or asked
/// is_open(), close() and context().
class stream
{
public:
    /// Wraps an accepted or connected socket and replays a copy of `pre_read` before reading from it.
    explicit stream(tcp::stream socket, std::span<const std::byte> pre_read = {});

    /// Wraps any connected transport (a tunnel of another proxy, a TLS stream, an application stream) for a SOCKS5
    /// or HTTP CONNECT exchange over it, and replays a copy of `pre_read` before reading from it. remote_endpoint()
    /// and local_endpoint() are those of a wrapped tcp::stream, and empty for any other transport. Only an
    /// any_stream argument selects it (move a stream into an any_stream first), so that a proxy::stream stays a
    /// byte_stream that an any_stream can hold.
    template <std::same_as<any_stream> Transport>
    explicit stream(Transport transport, std::span<const std::byte> pre_read = {})
        : stream(adopt_tag{}, std::move(transport), pre_read)
    {
    }

    ~stream();
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;
    task<std::size_t> read_some(std::span<std::byte> bytes);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    /// Half-closes, then discards peer input until EOF, `linger` or 64 KiB, and closes (see tcp::stream). A zero
    /// linger closes without waiting; a negative one throws std::invalid_argument.
    task<void> close_gracefully(std::chrono::milliseconds linger = std::chrono::milliseconds(100));
    /// Abortive and idempotent; never flushes.
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept;
    /// True when a reader and a writer may be outstanding at once; every stream PACE builds allows it.
    [[nodiscard]] bool supports_concurrent_io() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    /// The ALPN protocol of the outermost TLS layer, or empty.
    [[nodiscard]] std::string selected_protocol() const;
    /// The first hop's socket peer: the proxy for a tunnel, the client for an accepted connection (the reported
    /// client when the listener trusts PROXY headers).
    [[nodiscard]] tcp::endpoint remote_endpoint() const;
    [[nodiscard]] tcp::endpoint local_endpoint() const;
    /// TLS client handshake inside the tunnel, verifying the certificate and hostname `peer`. A null `trust` uses
    /// verified system trust; otherwise it is borrowed until the handshake completes.
    task<void> start_tls(std::string peer, const tls::config* trust = nullptr);

private:
    friend class chain;
    friend class udp_association;
    friend struct datagram_route;
    friend struct detail::stream_access;
    friend struct pace::relay_access;
    using relay_socket_opt_in = relay_access::socket_opt_in;
    friend struct pace::detail::interruptible_access;
    template <byte_stream Transport>
    friend class pace::tls::detail::transport_model;
    tcp::stream* relay_socket(bool reading) noexcept;
    task<std::size_t> read_interruptible(std::span<std::byte> bytes);
    task<std::size_t> read_impl(std::span<std::byte> bytes, bool interruptible);
    friend struct gss_method;
    struct implementation;
    std::unique_ptr<implementation> impl_;
    io_context* io_;
    stream(http::tunnel transport, tcp::endpoint local, tcp::endpoint peer);

    struct adopt_tag
    {
    };

    stream(adopt_tag, any_stream transport, std::span<const std::byte> pre_read);
    task<void> start_proxy_tls(
        std::string peer,
        const tls::config* trust,
        bool negotiate_http2,
        bool http1_only = false
    );
    void replay(std::string_view bytes);
    void protect(
        std::function<std::string(std::string_view)> wrap,
        std::function<std::string(std::string_view, bool datagram)> unwrap,
        std::function<std::size_t(std::size_t)> capacity
    );
    // RFC 1961 protection for datagrams attached to this control stream.
    [[nodiscard]] std::size_t packet_capacity(std::size_t mtu) const;
    std::vector<std::byte> protect_packet(std::span<const std::byte> plain);
    std::vector<std::byte> unprotect_packet(std::span<const std::byte> wire);
};

namespace detail
{
// Reads one complete SOCKS frame of at most `maximum` bytes.
task<std::vector<std::byte>> read_frame(stream& transport, socks5::wire::phase kind, std::size_t maximum = 65539);
} // namespace detail
} // namespace pace::proxy
#endif
