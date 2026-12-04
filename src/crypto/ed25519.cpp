#include <pace/crypto/ed25519.hpp>
#include "crypto/bytes.hpp"
#include "crypto/openssl.hpp"

#include <algorithm>

#include <openssl/bn.h>

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

namespace
{
using key_ptr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

using number_ptr = std::unique_ptr<BIGNUM, decltype(&BN_free)>;

number_ptr parameter(const char* hex)
{
    BIGNUM* value = nullptr;
    const int digits = BN_hex2bn(&value, hex);
    number_ptr result(value, BN_free);
    openssl::check(digits > 0);
    return result;
}

struct edwards_parameters
{
    number_ptr prime = parameter("7FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFED");
    static constexpr int order_bits = 253;
    number_ptr order = parameter("1000000000000000000000000000000014DEF9DEA2F79CD65812631A5CF5D3ED");
    number_ptr d = parameter("52036CEE2B6FFE738CC740797779E89800700A4D4141D8AB75EB4DCA135978A3");
    number_ptr sqrt_exponent = parameter("0FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFE");
    number_ptr sqrt_minus_one = parameter("2B8324804FC1DF0B2B4D00993DFBD7A72F431806AD2FE478C4EE1B274A0EA0B0");
};

struct edwards_point
{
    BIGNUM* x;
    BIGNUM* y;
    BIGNUM* z;
    BIGNUM* t;

    explicit edwards_point(BN_CTX* context)
        : x(BN_CTX_get(context))
        , y(BN_CTX_get(context))
        , z(BN_CTX_get(context))
        , t(BN_CTX_get(context))
    {
        openssl::check(t != nullptr);
    }
};

// RFC 8032 section 5.1.4, complete addition in extended Edwards coordinates.
// This arithmetic only handles public point coordinates and the public subgroup order.
class edwards_addition
{
public:
    edwards_addition(BN_CTX* context, const edwards_parameters& params)
        : ctx_(context)
        , prime_(params.prime.get())
        , d_(params.d.get())
    {
        for (auto& value : scratch_)
        {
            value = BN_CTX_get(ctx_);
            openssl::check(value != nullptr);
        }
    }

    void operator()(edwards_point& sum, const edwards_point& left, const edwards_point& right) const
    {
        const auto [a, b, c, d, e, f, g, h, temp] = scratch_;
        sub(a, left.y, left.x);
        sub(temp, right.y, right.x);
        mul(a, a, temp);
        add(b, left.y, left.x);
        add(temp, right.y, right.x);
        mul(b, b, temp);
        mul(c, left.t, right.t);
        mul(c, c, d_);
        add(c, c, c);
        mul(d, left.z, right.z);
        add(d, d, d);
        sub(e, b, a);
        sub(f, d, c);
        add(g, d, c);
        add(h, b, a);
        mul(sum.x, e, f);
        mul(sum.y, g, h);
        mul(sum.z, f, g);
        mul(sum.t, e, h);
    }

private:
    void add(BIGNUM* out, const BIGNUM* a, const BIGNUM* b) const
    {
        openssl::check(BN_mod_add(out, a, b, prime_, ctx_));
    }

    void sub(BIGNUM* out, const BIGNUM* a, const BIGNUM* b) const
    {
        openssl::check(BN_mod_sub(out, a, b, prime_, ctx_));
    }

    void mul(BIGNUM* out, const BIGNUM* a, const BIGNUM* b) const
    {
        openssl::check(BN_mod_mul(out, a, b, prime_, ctx_));
    }

    BN_CTX* ctx_;
    const BIGNUM* prime_;
    const BIGNUM* d_;
    std::array<BIGNUM*, 9> scratch_{};
};

bool prime_order_key(std::span<const std::byte, 32> encoded)
{
    static const edwards_parameters params;
    const auto* prime = params.prime.get();
    const auto release = [](BN_CTX* context)
    {
        BN_CTX_end(context);
        BN_CTX_free(context);
    };
    const std::unique_ptr<BN_CTX, decltype(release)> context(BN_CTX_new(), release);
    openssl::check(context != nullptr);
    auto* ctx = context.get();
    BN_CTX_start(ctx);
    edwards_point point(ctx);
    edwards_point multiple(ctx);
    const edwards_addition add(ctx, params);
    auto* x_squared = BN_CTX_get(ctx);
    auto* denominator = BN_CTX_get(ctx);
    auto* check_square = BN_CTX_get(ctx);
    openssl::check(check_square != nullptr);

    std::array<std::byte, 32> big_endian{};
    std::ranges::reverse_copy(encoded, big_endian.begin());
    big_endian.front() &= std::byte{0x7f};
    openssl::check(BN_bin2bn(raw(big_endian.data()), static_cast<int>(big_endian.size()), point.y) != nullptr);
    if (BN_cmp(point.y, prime) >= 0)
    {
        return false;
    }

    // Recover a square root of (y² - 1)/(d*y² + 1) per RFC 8032 section 5.1.3.
    openssl::check(BN_mod_sqr(x_squared, point.y, prime, ctx));
    openssl::check(BN_mod_mul(denominator, params.d.get(), x_squared, prime, ctx));
    openssl::check(BN_add_word(denominator, 1));
    openssl::check(BN_mod_sub(x_squared, x_squared, BN_value_one(), prime, ctx));
    if (BN_is_zero(x_squared))
    {
        // x = 0 gives either the identity or a point of order 2.
        return false;
    }
    // The denominator is nonzero because -1/d is a nonsquare.
    openssl::check(BN_mod_inverse(denominator, denominator, prime, ctx) != nullptr);
    openssl::check(BN_mod_mul(x_squared, x_squared, denominator, prime, ctx));
    openssl::check(BN_mod_exp(point.x, x_squared, params.sqrt_exponent.get(), prime, ctx));
    openssl::check(BN_mod_sqr(check_square, point.x, prime, ctx));
    if (BN_cmp(check_square, x_squared) != 0)
    {
        openssl::check(BN_mod_mul(point.x, point.x, params.sqrt_minus_one.get(), prime, ctx));
        openssl::check(BN_mod_sqr(check_square, point.x, prime, ctx));
        if (BN_cmp(check_square, x_squared) != 0)
        {
            return false;
        }
    }

    // Both signs of a nonzero x have the same order. Test [L]P = (0:1:1:0).
    openssl::check(BN_one(point.z));
    openssl::check(BN_mod_mul(point.t, point.x, point.y, prime, ctx));
    BN_zero(multiple.x);
    openssl::check(BN_one(multiple.y));
    openssl::check(BN_one(multiple.z));
    BN_zero(multiple.t);
    for (int bit = edwards_parameters::order_bits - 1; bit >= 0; --bit)
    {
        add(multiple, multiple, multiple);
        if (BN_is_bit_set(params.order.get(), bit))
        {
            add(multiple, multiple, point);
        }
    }
    return !BN_is_zero(multiple.z) && BN_is_zero(multiple.x) && BN_cmp(multiple.y, multiple.z) == 0;
}

key_ptr seed_key(std::span<const std::byte, 32> seed)
{
    key_ptr key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, raw(seed.data()), seed.size()), EVP_PKEY_free);
    openssl::check(key != nullptr);
    return key;
}
} // namespace

std::array<std::byte, 32> ed25519_public(std::span<const std::byte, 32> seed)
{
    auto key = seed_key(seed);
    std::array<std::byte, 32> output{};
    auto size = output.size();
    openssl::check(EVP_PKEY_get_raw_public_key(key.get(), raw(output.data()), &size));
    openssl::check(size == output.size());
    return output;
}

std::array<std::byte, 64> ed25519_sign(std::span<const std::byte, 32> seed, bytes message)
{
    auto key = seed_key(seed);
    auto ctx = openssl::new_digest();
    openssl::check(EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key.get()));
    std::array<std::byte, 64> output{};
    auto size = output.size();
    openssl::check(EVP_DigestSign(ctx.get(), raw(output.data()), &size, openssl::data(message), message.size()));
    openssl::check(size == output.size());
    return output;
}

bool ed25519_verify(std::span<const std::byte, 32> public_key, bytes message, bytes signature)
{
    if (signature.size() != 64 || !prime_order_key(public_key))
    {
        return false;
    }
    const key_ptr key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, raw(public_key.data()), public_key.size()),
        EVP_PKEY_free
    );
    openssl::check(key != nullptr);
    auto ctx = openssl::new_digest();
    openssl::check(EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()));
    return EVP_DigestVerify(ctx.get(), raw(signature.data()), signature.size(), openssl::data(message), message.size())
           == 1;
}
} // namespace pace::crypto
