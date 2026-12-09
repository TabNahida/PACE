#pragma once

#include <pace/tls/ticket.hpp>

#ifdef PACE_HAS_TLS
#include <string>

namespace pace::tls
{
struct ticket_verification;
} // namespace pace::tls

namespace pace::tls::detail
{
// What a session_ticket holds. Only the handshake reads and writes it.
struct ticket_state
{
    std::vector<std::byte> identity, secret;
    crypto::cipher cipher_suite{};
    std::chrono::steady_clock::time_point received;
    std::chrono::seconds lifetime{};
    std::uint32_t age_add{}, max_early_data{};
    std::string peer_name, alpn;
    crypto::certificate_chain chain;
    std::vector<std::byte> ocsp;
    bool ech = false, quic = false;
    std::uint16_t tls12_suite = 0, peer_record_limit = 0;
    std::vector<std::byte> peer_quic_parameters;
    // The client's cached verification of `chain`, valid while the ticket's fields are unchanged.
    std::shared_ptr<const ticket_verification> verification;

    ticket_state() = default;
    ticket_state(const ticket_state&) = default;
    ticket_state(ticket_state&&) noexcept = default;
    ticket_state& operator=(const ticket_state&) = default;
    ticket_state& operator=(ticket_state&&) noexcept = default;

    ~ticket_state()
    {
        crypto::erase(secret);
    }
};

struct ticket_access
{
    static std::shared_ptr<session_ticket> make()
    {
        return std::shared_ptr<session_ticket>(new session_ticket(std::make_unique<ticket_state>()));
    }

    static ticket_state& state(session_ticket& ticket) noexcept
    {
        return *ticket.state_;
    }

    static const ticket_state& state(const session_ticket& ticket) noexcept
    {
        return *ticket.state_;
    }
};

struct ticket_keys_access
{
    static std::vector<std::byte> seal(ticket_keys& keys, std::span<const std::byte> contents)
    {
        return keys.seal(contents);
    }

    static std::optional<std::vector<std::byte>> open(const ticket_keys& keys, std::span<const std::byte> ticket)
    {
        return keys.open(ticket);
    }

    static bool use_once(
        ticket_keys& keys,
        std::span<const std::byte> ticket,
        std::chrono::steady_clock::time_point expires
    )
    {
        return keys.use_once(ticket, expires);
    }

    // Whether use_once would accept `ticket` now, without spending it.
    static bool unused(
        ticket_keys& keys,
        std::span<const std::byte> ticket,
        std::chrono::steady_clock::time_point expires
    );

    // For tests: counts `seals` more tickets against the current key without sealing them.
    static void skip_seals(ticket_keys& keys, std::uint64_t seals);

    // The time at which a test stopped the ring's ticket clock (ticket_time), in milliseconds, or 0 when it runs.
    static std::uint64_t fixed_clock(const ticket_keys& keys) noexcept;
    // For tests: stops the ring's ticket clock at `time` (positive), so that tickets age without waiting.
    static void fix_clock(ticket_keys& keys, std::chrono::milliseconds time) noexcept;
};
} // namespace pace::tls::detail
#endif
