#pragma once
#include <pace/crypto/provider.hpp>

#include <openssl/evp.h>

namespace pace::crypto::detail
{
// A single AES-128 permutation with no padding or chaining, for QUIC-LB.
using block = std::array<std::uint8_t, 16>;

class aes_block
{
public:
    aes_block(const block& key, direction mode);
    block operator()(const block& input);

private:
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context_;
};
} // namespace pace::crypto::detail
