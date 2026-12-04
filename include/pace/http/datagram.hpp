#pragma once

#include <pace/http/body.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace pace::http
{
namespace detail
{
struct datagram_inbox;
} // namespace detail
struct datagram_access;

/// An accepted or opened extended CONNECT or Upgrade carrying RFC 9297 HTTP Datagrams, over QUIC DATAGRAM frames or
/// the Capsule Protocol. HTTP Datagrams are unreliable: like UDP, a datagram can be lost on the way, and PACE drops
/// one locally rather than queue it without bound (send() reports it, dropped_incoming() counts received ones).
/// Supports one pending receive and one send at a time.
class datagram_tunnel
{
public:
    /// Use the Capsule Protocol on an already negotiated byte tunnel.
    explicit datagram_tunnel(tunnel stream);
    datagram_tunnel(datagram_tunnel&&) noexcept;
    datagram_tunnel& operator=(datagram_tunnel&&) noexcept;
    ~datagram_tunnel();

    /// Sends one datagram; `bytes` must stay valid until the task completes. Returns false when it was dropped
    /// locally: the QUIC send queue was full, or (over the Capsule Protocol) another send was still writing. True
    /// does not mean the peer received it. Throws std::system_error with message_size when `bytes` exceed
    /// max_payload_size(), and with connection_aborted once the tunnel has ended.
    task<bool> send(std::span<const std::byte> bytes);
    /// The next datagram; an engaged empty vector is an empty datagram, nullopt marks the end of the tunnel. Up to 16
    /// received datagrams wait for receive(); later ones are dropped and counted by dropped_incoming().
    task<std::optional<std::vector<std::byte>>> receive();
    /// The largest payload send() accepts now; it can change when the underlying QUIC path changes.
    [[nodiscard]] std::size_t max_payload_size() const;
    /// Whether datagrams travel in QUIC DATAGRAM frames rather than capsules.
    [[nodiscard]] bool uses_quic_datagrams() const;
    /// Received datagrams dropped because 16 were already waiting for receive().
    [[nodiscard]] std::uint64_t dropped_incoming() const noexcept;
    [[nodiscard]] io_context& context() const noexcept;
    void close() noexcept;

private:
    friend struct datagram_access;
    datagram_tunnel(tunnel stream, std::shared_ptr<detail::datagram_inbox> inbox);
    struct state;
    std::unique_ptr<state> state_;
};
} // namespace pace::http
