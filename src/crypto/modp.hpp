#pragma once

#include <pace/crypto/provider.hpp>

#include <openssl/bn.h>

namespace pace::crypto
{
// Group 14's modulus and base are public. The exponent has a public byte width.
secret_buffer modp2048_power(const BIGNUM* base, bytes exponent, const BIGNUM* prime, BN_CTX* context);
} // namespace pace::crypto
