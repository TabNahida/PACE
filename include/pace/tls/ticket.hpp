#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace pace::tls
{
namespace detail
{
struct ticket_state;
struct ticket_access;
struct ticket_keys_access;
} // namespace detail

/// A resumption ticket a client received through config::on_ticket, offered again through config::resume. Its
/// contents are opaque: only PACE's handshake reads them. Copies are independent, and every copy wipes its secret
/// when it is destroyed. A moved-from ticket may only be destroyed or assigned to; its accessors return empty values.
class session_ticket
{
public:
    session_ticket(const session_ticket& other);
    session_ticket(session_ticket&& other) noexcept;
    session_ticket& operator=(const session_ticket& other);
    session_ticket& operator=(session_ticket&& other) noexcept;
    ~session_ticket();

    /// The name the server was authenticated for when the ticket was received.
    [[nodiscard]] std::string_view peer_name() const noexcept;
    /// The ALPN protocol of the connection that received the ticket, or an empty string.
    [[nodiscard]] std::string_view alpn() const noexcept;
    /// The lifetime the server granted, counted from when the ticket was received.
    [[nodiscard]] std::chrono::seconds lifetime() const noexcept;
    /// The largest early data the server accepts with this ticket; 0 when it accepts none.
    [[nodiscard]] std::uint32_t max_early_data() const noexcept;

private:
    friend struct detail::ticket_access;
    explicit session_ticket(std::unique_ptr<detail::ticket_state> state) noexcept;
    std::unique_ptr<detail::ticket_state> state_;
};

/// The key ring that seals and opens a server's session tickets. Share one ring (through config::tickets) across
/// the connections of one resumption domain; it is safe to use from several threads. Rotation keeps the previous
/// key for decryption. The ring also remembers each ticket whose early data it accepted for as long as a replay of
/// that ClientHello could pass the ticket age check (at most 20 s), and refuses the ticket's early data until then:
/// a ClientHello's early data is accepted once per ring, and a ticket carries early data again only in a new
/// ClientHello after that window. While the ring holds 65,536 such tickets it refuses early data.
class ticket_keys
{
public:
    /// Tickets live for `ttl`, which must be positive and at most seven days. Throws std::invalid_argument otherwise.
    explicit ticket_keys(std::chrono::seconds ttl = std::chrono::hours(1));
    ~ticket_keys();
    ticket_keys(const ticket_keys&) = delete;
    ticket_keys& operator=(const ticket_keys&) = delete;
    /// Starts a new key; tickets sealed with the previous key still open until the next rotation.
    void rotate();
    /// The lifetime given at construction.
    [[nodiscard]] std::chrono::seconds lifetime() const noexcept;

private:
    friend struct detail::ticket_keys_access;
    std::vector<std::byte> seal(std::span<const std::byte> contents);
    [[nodiscard]] std::optional<std::vector<std::byte>> open(std::span<const std::byte> ticket) const;
    bool use_once(std::span<const std::byte> ticket, std::chrono::steady_clock::time_point expires);
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
