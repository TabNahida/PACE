#pragma once
#include <pace/tls/ech.hpp>

#include <functional>

namespace pace::tls
{
struct ech_parameters
{
    std::uint8_t id;
    crypto::cipher suite;
    std::vector<std::byte> key;
    std::string name;
    std::uint8_t max_name;
    std::vector<std::byte> info;
};

std::optional<ech_parameters> select_ech(std::span<const std::byte> encoded);
// The second ClientHelloOuter after a HelloRetryRequest that rejected ECH. `template_layout` is true when the
// first one followed a fingerprint template.
std::vector<std::byte> retry_outer_hello(
    std::span<const std::byte> first,
    std::span<const std::byte> key_shares,
    std::span<const std::byte> cookie,
    bool template_layout = false
);
std::vector<std::byte> grease_ech(std::size_t inner_length);
// A GREASE ECH value with the given HPKE AEAD, config_id and payload size.
std::vector<std::byte> grease_ech(std::uint16_t aead, std::uint8_t config_id, std::size_t payload_size);
// Random identities, ages and binders with the shape of a pre_shared_key value.
std::vector<std::byte> grease_psk(std::span<const std::byte> inner);

class ech_client
{
public:
    // Builds the ClientHelloOuter body from the ECH extension value (with a zero payload) and the inner
    // pre_shared_key value. It must carry the ECH value unchanged.
    using outer_layout = std::function<
        std::vector<std::byte>(std::span<const std::byte> ech_value, std::span<const std::byte> inner_psk)>;

    explicit ech_client(ech_parameters config);
    // Without a layout, the outer hello carries only the extensions that ECH needs.
    std::vector<std::byte> seal(
        std::span<const std::byte> inner,
        std::size_t name_length,
        const outer_layout& layout = {}
    );

    const std::string& public_name() const noexcept
    {
        return config_.name;
    }

private:
    ech_parameters config_;
    crypto::hpke context_;
    bool first_ = true;
    std::array<std::byte, 32> outer_random_{};
};
} // namespace pace::tls
