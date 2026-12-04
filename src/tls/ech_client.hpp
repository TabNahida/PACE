#pragma once
#include <pace/tls/ech.hpp>

#include <functional>

namespace pace::tls
{
struct ech_parameters
{
    std::uint8_t id;
    crypto::cipher suite;
    crypto::buffer key;
    std::string name;
    std::uint8_t max_name;
    crypto::buffer info;
};

std::optional<ech_parameters> select_ech(crypto::bytes encoded);
// The second ClientHelloOuter after a HelloRetryRequest that rejected ECH. `template_layout` is true when the
// first one followed a fingerprint template.
crypto::buffer retry_outer_hello(
    crypto::bytes first,
    crypto::bytes key_shares,
    crypto::bytes cookie,
    bool template_layout = false
);
crypto::buffer grease_ech(std::size_t inner_length);
// A GREASE ECH value with the given HPKE AEAD, config_id and payload size.
crypto::buffer grease_ech(std::uint16_t aead, std::uint8_t config_id, std::size_t payload_size);
// Random identities, ages and binders with the shape of a pre_shared_key value.
crypto::buffer grease_psk(crypto::bytes inner);

class ech_client
{
public:
    // Builds the ClientHelloOuter body from the ECH extension value (with a zero payload) and the inner
    // pre_shared_key value. It must carry the ECH value unchanged.
    using outer_layout = std::function<crypto::buffer(crypto::bytes ech_value, crypto::bytes inner_psk)>;

    explicit ech_client(ech_parameters config);
    // Without a layout, the outer hello carries only the extensions that ECH needs.
    crypto::buffer seal(crypto::bytes inner, std::size_t name_length, const outer_layout& layout = {});

    const std::string& public_name() const noexcept
    {
        return config_.name;
    }

private:
    ech_parameters config_;
    crypto::hpke context_;
    bool first_ = true;
    std::array<std::uint8_t, 32> outer_random_{};
};
} // namespace pace::tls
