#pragma once

#include <pace/crypto/provider.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
namespace detail
{
struct provider_access;
} // namespace detail

enum class group : std::uint16_t
{
    p256 = 23,
    p384 = 24,
    x25519 = 29,
    x25519_mlkem768 = 0x11ec
};

struct exchange_result
{
    std::vector<std::byte> share;
    secret_buffer secret;
};

class key_exchange
{
public:
    explicit key_exchange(group named_group);
    ~key_exchange();

    std::vector<std::byte> offer() const;
    secret_buffer finish(std::span<const std::byte> server_share) const;
    static exchange_result accept(group named_group, std::span<const std::byte> client_share);

private:
    friend struct detail::provider_access;
    // The classical private key: the X25519 scalar (for x25519_mlkem768, its X25519 component) or the
    // big-endian P-256 or P-384 scalar, padded to the field size. TLS clients expose it through
    // tls::client_hello_builder::ephemeral_private_key.
    secret_buffer private_key() const;

    struct implementation;
    std::unique_ptr<implementation> impl_;
};

enum class ike_group : std::uint16_t
{
    modp2048 = 14,
    ecp256 = 19,
    ecp384 = 20
};

// A fresh ephemeral exchange. MODP uses 256-byte big-endian integers; ECP offers X || Y and derives X.
class ike_key_exchange
{
public:
    explicit ike_key_exchange(ike_group named_group);
    ~ike_key_exchange();
    ike_key_exchange(ike_key_exchange&&) noexcept;
    ike_key_exchange& operator=(ike_key_exchange&&) noexcept;

    std::vector<std::byte> offer() const;
    secret_buffer finish(std::span<const std::byte> peer_share) const;

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

std::array<std::byte, 32> x25519_public(std::span<const std::byte, 32> private_key);
secret_buffer x25519_shared(std::span<const std::byte, 32> private_key, std::span<const std::byte> public_key);
} // namespace pace::crypto
#endif
