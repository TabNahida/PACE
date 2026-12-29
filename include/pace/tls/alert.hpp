#pragma once

#include <cstdint>
#include <system_error>

namespace pace::tls
{
/// IANA TLS AlertDescription numbers, including values retained for older protocols.
/// Peer values outside this list are preserved in the underlying byte.
enum class alert : std::uint8_t
{
    close_notify = 0,
    unexpected_message = 10,
    bad_record_mac = 20,
    decryption_failed = 21,
    record_overflow = 22,
    decompression_failure = 30,
    handshake_failure = 40,
    no_certificate = 41,
    bad_certificate = 42,
    unsupported_certificate = 43,
    certificate_revoked = 44,
    certificate_expired = 45,
    certificate_unknown = 46,
    illegal_parameter = 47,
    unknown_ca = 48,
    access_denied = 49,
    decode_error = 50,
    decrypt_error = 51,
    too_many_cids_requested = 52,
    export_restriction = 60,
    protocol_version = 70,
    insufficient_security = 71,
    internal_error = 80,
    inappropriate_fallback = 86,
    user_canceled = 90,
    no_renegotiation = 100,
    missing_extension = 109,
    unsupported_extension = 110,
    certificate_unobtainable = 111,
    unrecognized_name = 112,
    bad_certificate_status_response = 113,
    bad_certificate_hash_value = 114,
    unknown_psk_identity = 115,
    certificate_required = 116,
    general_error = 117,
    no_application_protocol = 120,
    ech_required = 121,
};

/// A TLS session or stream failed with an alert. The code remains std::errc::protocol_error.
/// Peer alerts are diagnostic hints and can arrive before the handshake authenticates the peer.
class alert_error : public std::system_error
{
public:
    [[nodiscard]] alert description() const noexcept
    {
        return description_;
    }

    /// True for an alert received from the peer, false for a locally detected failure.
    [[nodiscard]] bool from_peer() const noexcept
    {
        return peer_;
    }

private:
    friend class session;
    friend class stream;

    alert_error(const std::system_error& error, alert description, bool peer) noexcept
        : std::system_error(error)
        , description_(description)
        , peer_(peer)
    {
    }

    alert description_;
    bool peer_;
};
} // namespace pace::tls
