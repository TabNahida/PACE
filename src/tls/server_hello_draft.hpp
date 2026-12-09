#pragma once

#include <pace/crypto/key_exchange.hpp>
#include <pace/tls/handshake.hpp>

#include <array>
#include <map>
#include <optional>
#include <vector>

namespace pace::tls::detail
{
// The schemes PACE signs and verifies in TLS 1.3 CertificateVerify, in a server's order of preference.
inline constexpr std::array tls13_signatures{
    crypto::signature_scheme::ed25519,
    crypto::signature_scheme::ecdsa_p256_sha256,
    crypto::signature_scheme::ecdsa_p384_sha384,
    crypto::signature_scheme::rsa_pss_rsae_sha256,
    crypto::signature_scheme::rsa_pss_rsae_sha384,
    crypto::signature_scheme::rsa_pss_pss_sha256,
    crypto::signature_scheme::rsa_pss_pss_sha384
};

// What config::finalize_server_hello changes through server_hello_builder. handshake13 fills it after negotiating
// with the ClientHello and reads it back after the hook returns.
struct server_hello_draft
{
    // The ServerHello handshake message with its four-byte header.
    std::vector<std::byte> message;
    // The client's legacy_session_id, cipher suites and key shares by group.
    std::span<const std::byte> session_id;
    std::vector<std::uint16_t> offered_suites;
    const std::map<crypto::named_group, std::span<const std::byte>>* client_shares = nullptr;
    // The server's configured cipher suites and groups, and its current choices.
    std::vector<crypto::cipher> suites;
    std::vector<crypto::named_group> groups;
    crypto::cipher suite{};
    crypto::named_group group = crypto::named_group::x25519;
    crypto::exchange_result agreement;
    bool retried = false, resumed = false;
    // The largest TLSInnerPlaintext the client accepts: its record_size_limit, or 2^14 + 1.
    std::size_t record_limit = 16385;
    const crypto::credentials* identity = nullptr;
    // The CertificateVerify scheme; unset when the client offers none that the credentials support and the hook
    // has not forced one, or when resumed.
    std::optional<crypto::signature_scheme> signature;
    // EncryptedExtensions, any CertificateRequest and any Certificate, with their exact sizes.
    std::vector<flight_message> leading;
    // The largest CertificateVerify message for the credentials' key, or zero when resumed.
    std::size_t verify_size = 0;
    std::vector<flight_record> layout;
    std::vector<std::size_t> after_finished, after_client_finished;

    server_hello_builder builder()
    {
        return server_hello_builder(*this);
    }

    [[nodiscard]] std::size_t max_record_size() const noexcept
    {
        return record_limit + server_hello_builder::record_overhead - 1;
    }

    [[nodiscard]] std::vector<flight_message> flight() const;
    // Throws std::invalid_argument when `records` do not carry the current flight.
    void check_layout(const std::vector<flight_record>& records) const;
};
} // namespace pace::tls::detail
