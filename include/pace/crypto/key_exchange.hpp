#pragma once

#include <pace/crypto/provider.hpp>

#ifdef PACE_HAS_CRYPTO
namespace pace::crypto
{
enum class group : std::uint16_t
{
    p256 = 23,
    p384 = 24,
    x25519 = 29,
    x25519_mlkem768 = 0x11ec
};

struct exchange_result
{
    buffer share;
    buffer secret;
};

class key_exchange
{
public:
    explicit key_exchange(group named_group);
    ~key_exchange();

    buffer offer() const;
    buffer finish(bytes server_share) const;
    static exchange_result accept(group named_group, bytes client_share);

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};

std::array<std::uint8_t, 32> x25519_public(std::span<const std::uint8_t, 32> private_key);
buffer x25519_shared(std::span<const std::uint8_t, 32> private_key, bytes public_key);
} // namespace pace::crypto
#endif
