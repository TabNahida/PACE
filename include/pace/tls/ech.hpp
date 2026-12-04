#pragma once

#ifdef PACE_HAS_TLS
#include <pace/crypto/hpke.hpp>

#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

namespace pace::tls
{
/// One X25519 ECH key and its exact serialized RFC 9849 ECHConfig, for servers (config::decryption_keys) and
/// split-mode frontends. Not copyable or movable: share it through ech_keys.
class ech_key
{
public:
    /// A new configuration with config ID `id` and outer SNI `public_name` (a DNS name that the client-facing server
    /// can authenticate). `maximum_name_length` is the RFC 9849 padding hint (0 lets clients choose). The
    /// configuration offers HKDF-SHA256 with AES-128-GCM and ChaCha20-Poly1305. Throws std::invalid_argument for an
    /// invalid public name or private key.
    ech_key(
        std::uint8_t id,
        std::string_view public_name,
        std::uint8_t maximum_name_length,
        std::span<const std::byte, 32> private_key
    );
    /// Import a provisioned ECHConfig exactly as distributed, validating its X25519 public key. Throws
    /// std::invalid_argument for a malformed configuration or a private key that does not match it.
    ech_key(std::span<const std::byte> encoded, std::span<const std::byte, 32> private_key);
    ~ech_key();
    ech_key(const ech_key&) = delete;
    ech_key& operator=(const ech_key&) = delete;
    /// The serialized ECHConfig, valid while the key lives.
    [[nodiscard]] std::span<const std::byte> encoded() const noexcept;

private:
    friend class ech_frontend;
    std::array<std::byte, 32> private_key_{};
    std::uint8_t id_, suites_ = (1 << 1) | (1 << 3);
    std::vector<std::byte> config_;
};

/// The keys a server or frontend decrypts with. The first key's configuration is the one retry_configs advertise.
using ech_keys = std::vector<std::shared_ptr<const ech_key>>;
/// The ECHConfigList of `keys`, in order, as published in DNS (the HTTPS record's ech parameter).
[[nodiscard]] std::vector<std::byte> ech_config_list(const ech_keys& keys);

/// The client-facing half of split-mode ECH, for one connection: decrypts the ClientHelloOuter. serve_ech_frontend
/// uses it; a frontend that relays on its own can too. Retain the object until the HelloRetryRequest exchange is
/// complete, since the second ClientHello is decrypted with the same HPKE context.
class ech_frontend
{
public:
    explicit ech_frontend(ech_keys keys);
    /// The complete ClientHelloInner handshake message, or empty when the ClientHello offers no ECH that one of the
    /// keys decrypts. Throws std::system_error(protocol_error) for a malformed ECH extension.
    [[nodiscard]] std::optional<std::vector<std::byte>> open(std::span<const std::byte> client_hello);

private:
    ech_keys keys_;
    std::optional<crypto::hpke> context_;
    std::uint8_t id_{};
    std::uint16_t aead_{};
    unsigned count_{};
};

/// Thrown by a TLS client when the server rejected ECH and sent authenticated retry configurations. Its code is
/// std::errc::protocol_error. Retry once with retry_configs() as config::ech_configs (tls::connect does this).
class ech_retry_error : public std::system_error
{
public:
    explicit ech_retry_error(std::vector<std::byte> retry_configs);
    /// The server's ECHConfigList, authenticated under the public name.
    [[nodiscard]] const std::vector<std::byte>& retry_configs() const noexcept;

private:
    std::vector<std::byte> retry_configs_;
};
} // namespace pace::tls
#endif
