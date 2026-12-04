#pragma once

#include <pace/http/body.hpp>

namespace pace::http
{
struct datagram_inbox;
struct datagram_access;

/// An accepted extended CONNECT or Upgrade carrying RFC 9297 HTTP Datagrams.
/// Supports one pending receive and one send. Overlapping sends are dropped.
class datagram_tunnel
{
public:
    /// Use the Capsule Protocol on an already negotiated byte tunnel.
    explicit datagram_tunnel(tunnel stream);
    datagram_tunnel(datagram_tunnel&&) noexcept;
    datagram_tunnel& operator=(datagram_tunnel&&) noexcept;
    ~datagram_tunnel();

    /// Sends one datagram or returns false when it is dropped locally.
    /// Throws std::length_error when bytes exceed max_payload_size().
    task<bool> send(std::span<const std::byte> bytes);
    /// An engaged empty vector represents an empty datagram. Nullopt marks end of stream.
    task<std::optional<std::vector<std::byte>>> receive();
    /// The limit can change when the underlying QUIC path changes.
    [[nodiscard]] std::size_t max_payload_size() const;
    [[nodiscard]] bool uses_quic_datagrams() const;
    [[nodiscard]] io_context& context() const noexcept;
    void close() noexcept;

private:
    friend struct datagram_access;
    datagram_tunnel(tunnel stream, std::shared_ptr<datagram_inbox> inbox);
    struct state;
    std::unique_ptr<state> state_;
};
} // namespace pace::http
