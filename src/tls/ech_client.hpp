#pragma once
#include <pace/tls/ech.hpp>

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
crypto::buffer retry_outer_hello(crypto::bytes first, crypto::bytes key_shares, crypto::bytes cookie);
crypto::buffer grease_ech(std::size_t inner_length);

class ech_client
{
public:
    explicit ech_client(ech_parameters config);
    crypto::buffer seal(crypto::bytes inner, std::size_t name_length);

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
