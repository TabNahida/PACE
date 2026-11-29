#pragma once

#ifdef PACE_HAS_NATIVE_TLS
#include <pace/crypto/hpke.hpp>

#include <optional>
#include <stdexcept>
#include <string>

namespace pace::tls
{
// One X25519 ECH key and its exact serialized RFC 9849 configuration.
class ech_key
{
public:
    ech_key(
        std::uint8_t id,
        const std::string& public_name,
        std::uint8_t maximum_name_length,
        std::span<const std::uint8_t, 32> private_key
    );
    // Import a provisioned ECHConfig exactly as distributed, validating its X25519 public key.
    ech_key(crypto::bytes encoded, std::span<const std::uint8_t, 32> private_key);
    ~ech_key();
    ech_key(const ech_key&) = delete;
    ech_key& operator=(const ech_key&) = delete;
    crypto::bytes encoded() const noexcept;

private:
    friend class ech_frontend;
    std::array<std::uint8_t, 32> private_key_{};
    std::uint8_t id_, suites_ = (1 << 1) | (1 << 3);
    crypto::buffer config_;
};

using ech_keys = std::vector<std::shared_ptr<const ech_key>>;
crypto::buffer ech_config_list(const ech_keys& keys);

// One instance per connection. A split frontend forwards the returned complete ClientHelloInner
// to its TLS backend and retains this object until the HelloRetryRequest exchange is complete.
class ech_frontend
{
public:
    explicit ech_frontend(ech_keys keys);
    std::optional<crypto::buffer> open(crypto::bytes client_hello);

private:
    ech_keys keys_;
    std::optional<crypto::hpke> context_;
    std::uint8_t id_{};
    std::uint16_t aead_{};
    unsigned count_{};
};

class ech_retry : public std::runtime_error
{
public:
    explicit ech_retry(crypto::buffer authenticated_configs);
    const crypto::buffer& configs() const noexcept;

private:
    crypto::buffer configs_;
};
} // namespace pace::tls
#endif
