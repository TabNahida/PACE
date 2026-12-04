#pragma once
#include <pace/http/body.hpp>
#include <pace/net/tcp.hpp>
#include <pace/proxy/protocol.hpp>

#include <functional>
#include <memory>

namespace pace::tls::detail
{
template <byte_stream Transport>
class transport_model;
} // namespace pace::tls::detail

namespace pace::proxy
{
/// Connected SOCKS or CONNECT tunnel. Move only while idle.
class stream
{
public:
    /// Replays a copy of `pre_read` before reading from `socket`.
    explicit stream(tcp::stream socket, std::span<const std::byte> pre_read = {});
    ~stream();
    stream(stream&&) noexcept;
    stream& operator=(stream&&) noexcept;
    stream(const stream&) = delete;
    stream& operator=(const stream&) = delete;
    task<std::size_t> read_some(std::span<std::byte> bytes);
    task<void> write_all(std::span<const std::byte> bytes);
    task<void> shutdown_write();
    task<void> close_gracefully(std::chrono::milliseconds timeout = std::chrono::milliseconds(100));
    void close() noexcept;
    bool is_open() const noexcept;
    bool supports_concurrent_io() const noexcept;
    io_context& context() const noexcept;
    std::string selected_protocol() const;
    tcp::endpoint peer_endpoint() const;
    tcp::endpoint local_endpoint() const;
    /// TLS handshake on the current tunnel, including certificate and hostname verification.
    task<void> start_tls(std::string peer, const tls::config* trust = nullptr);
    /// RFC 1961 protection for datagrams attached to this control stream.
    std::size_t packet_capacity(std::size_t mtu) const;
    std::vector<std::byte> protect_packet(std::span<const std::byte> plain);
    std::vector<std::byte> unprotect_packet(std::span<const std::byte> wire);

private:
    friend class chain;
    friend struct pace::relay_access;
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
};

task<std::vector<std::byte>> read_frame(stream& transport, phase kind, std::size_t maximum = 65539);
} // namespace pace::proxy
