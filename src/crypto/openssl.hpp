#pragma once
#include <pace/crypto/primitives.hpp>
#include "crypto/bytes.hpp"

#include <climits>
#include <stdexcept>

#include <openssl/evp.h>

namespace pace::crypto::openssl
{
inline void check(int result)
{
    if (result != 1)
    {
        throw std::runtime_error("cryptographic provider operation failed");
    }
}

inline int length(std::size_t size)
{
    if (size > INT_MAX)
    {
        throw std::length_error("cryptographic provider input too large");
    }
    return static_cast<int>(size);
}

inline const EVP_MD* sha_md(hash algorithm)
{
    switch (algorithm)
    {
        case hash::sha256:
            return EVP_sha256();
        case hash::sha384:
            return EVP_sha384();
        case hash::sha512:
            return EVP_sha512();
        default:
            throw std::invalid_argument("expected a SHA-2 hash");
    }
}

using cipher_ptr = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
using digest_ptr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

inline cipher_ptr new_cipher()
{
    cipher_ptr context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context)
    {
        throw std::bad_alloc();
    }
    return context;
}

inline digest_ptr new_digest()
{
    digest_ptr context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context)
    {
        throw std::bad_alloc();
    }
    return context;
}

// Some provider APIs interpret a null pointer as a request to reuse a key.
inline const unsigned char* data(detail::bytes input)
{
    static constexpr unsigned char empty{};
    return input.empty() ? &empty : detail::raw(input.data());
}
} // namespace pace::crypto::openssl
