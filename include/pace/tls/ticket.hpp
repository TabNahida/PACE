#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>

#include <chrono>
#include <optional>
#include <string>

namespace pace::tls
{
struct session_ticket
{
    crypto::buffer identity, secret;
    crypto::cipher cipher_suite{};
    std::chrono::steady_clock::time_point received;
    std::chrono::seconds lifetime{};
    std::uint32_t age_add{}, max_early_data{};
    std::string peer_name, alpn;
    crypto::certificate_chain chain;
    crypto::buffer ocsp;
    bool ech = false, quic = false;
    std::uint16_t tls12_suite = 0, peer_record_limit = 0;
    crypto::buffer peer_quic_parameters;

    session_ticket() = default;
    session_ticket(const session_ticket&) = default;
    session_ticket(session_ticket&&) noexcept = default;
    session_ticket& operator=(const session_ticket&) = default;
    session_ticket& operator=(session_ticket&&) noexcept = default;

    ~session_ticket()
    {
        crypto::erase(secret);
    }

private:
    friend struct ticket_verification;
    std::shared_ptr<const struct ticket_verification> verification_;
};

// Share one ring across connections in the same resumption domain. Rotation retains one previous
// key for decryption. Replay state is local to this ring and shared across its concurrent users.
class ticket_keys
{
public:
    explicit ticket_keys(std::chrono::seconds ttl = std::chrono::hours(1));
    ~ticket_keys();
    void rotate();
    std::chrono::seconds lifetime() const noexcept;

    crypto::buffer seal(crypto::bytes contents);
    std::optional<crypto::buffer> open(crypto::bytes ticket) const;
    bool use_once(crypto::bytes ticket, std::chrono::steady_clock::time_point expires);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
