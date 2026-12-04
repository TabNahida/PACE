#pragma once

#include <pace/tls/handshake.hpp>
#include "tls/wire.hpp"

#include <functional>
#include <utility>

namespace pace::tls
{
// RFC 8701 reserves 0x?a?a values with equal bytes.
constexpr bool is_grease(std::uint16_t value) noexcept
{
    return (value & 0x0f0f) == 0x0a0a && (value >> 8) == (value & 0xff);
}

// Per-connection GREASE values chosen as BoringSSL does: one value per list kind, the group value shared by
// supported_groups and key_share, and a second GREASE extension that differs from the first.
struct grease_values
{
    std::uint16_t cipher = 0, group = 0, extension1 = 0, extension2 = 0, version = 0, signature = 0;
    std::uint8_t psk_mode = 0;

    static grease_values generate();
};

// Validate a client's template and finalize_client_hello against its configuration and fill a zero
// record_size_limit from the template. `tls12` is true when the client may continue with TLS 1.2.
// Throws std::invalid_argument for an inconsistent template or a hook the configuration cannot run.
void prepare_fingerprint(config& configuration, bool tls12);

// The PACE TLS 1.3 groups that a template offers, in template order.
std::vector<crypto::named_group> fingerprint_groups(const client_hello_template& layout);

namespace detail
{
struct client_hello_draft
{
    std::span<std::byte, 32> random;
    std::vector<std::byte>* session_id = nullptr;
    bool retry = false;
    std::vector<std::pair<crypto::named_group, std::vector<std::byte>>> shares;
    std::function<crypto::secret_buffer(crypto::named_group)> private_key;
    // The message with the current random and a zeroed session ID of the current length.
    std::function<std::vector<std::byte>()> serialize;

    client_hello_builder builder()
    {
        return client_hello_builder(*this);
    }

    // Throws std::logic_error on the second ClientHello, whose random and session ID are fixed.
    void writable() const;
};
} // namespace detail
} // namespace pace::tls
