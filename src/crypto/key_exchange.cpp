#include <pace/crypto/key_exchange.hpp>
#include "crypto/bytes.hpp"
#include "crypto/cleanse.hpp"
#include "crypto/ike_vectors.hpp"
#include "crypto/modp.hpp"
#include "crypto/provider_access.hpp"

#include <algorithm>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#ifndef OPENSSL_IS_AWSLC
#include <openssl/core_names.h>
#include <openssl/param_build.h>
#endif

namespace pace::crypto
{
using detail::buffer;
using detail::bytes;
using detail::raw;

namespace
{
using key_ptr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using ctx_ptr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;

// Peer shares are validated here, so a failure is reported as peer input: std::system_error(protocol_error).
void need(bool ok)
{
    if (!ok)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "key exchange failed");
    }
}

key_ptr key(EVP_PKEY* raw)
{
    need(raw != nullptr);
    return {raw, EVP_PKEY_free};
}

ctx_ptr ctx(EVP_PKEY_CTX* raw)
{
    need(raw != nullptr);
    return {raw, EVP_PKEY_CTX_free};
}

key_ptr generate(named_group group)
{
    int id = EVP_PKEY_X25519;
    int curve = 0;
    switch (group)
    {
        case named_group::p256:
            id = EVP_PKEY_EC;
            curve = NID_X9_62_prime256v1;
            break;
        case named_group::p384:
            id = EVP_PKEY_EC;
            curve = NID_secp384r1;
            break;
        case named_group::x25519:
        case named_group::x25519_mlkem768:
            break;
        default:
            throw std::invalid_argument("unsupported TLS group");
    }
    auto context = ctx(EVP_PKEY_CTX_new_id(id, nullptr));
    need(EVP_PKEY_keygen_init(context.get()) == 1);
    if (curve)
    {
        need(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), curve) == 1);
    }
    EVP_PKEY* raw = nullptr;
    need(EVP_PKEY_keygen(context.get(), &raw) == 1);
    return key(raw);
}

key_ptr generate_kem()
{
#ifdef OPENSSL_IS_AWSLC
    auto context = ctx(EVP_PKEY_CTX_new_id(EVP_PKEY_KEM, nullptr));
    need(EVP_PKEY_CTX_kem_set_params(context.get(), NID_MLKEM768) == 1);
#else
    auto context = ctx(EVP_PKEY_CTX_new_from_name(nullptr, "ML-KEM-768", nullptr));
#endif
    need(EVP_PKEY_keygen_init(context.get()) == 1);
    EVP_PKEY* raw = nullptr;
    need(EVP_PKEY_keygen(context.get(), &raw) == 1);
    return key(raw);
}

buffer public_bytes(EVP_PKEY* key)
{
    if (EVP_PKEY_id(key) == EVP_PKEY_EC)
    {
        unsigned char* output = nullptr;
        auto size = EVP_PKEY_get1_tls_encodedpoint(key, &output);
        auto release = [](unsigned char* p) { OPENSSL_free(p); };
        std::unique_ptr<unsigned char, decltype(release)> owner(output, release);
        need(size != 0);
        const auto* first = reinterpret_cast<const std::byte*>(output);
        return {first, first + size};
    }
    std::size_t size{};
    need(EVP_PKEY_get_raw_public_key(key, nullptr, &size) == 1);
    buffer output(size);
    need(EVP_PKEY_get_raw_public_key(key, raw(output.data()), &size) == 1);
    return output;
}

secret_buffer agree(EVP_PKEY* local, bytes remote)
{
    key_ptr peer(nullptr, EVP_PKEY_free);
    if (EVP_PKEY_id(local) == EVP_PKEY_EC)
    {
        const std::size_t size = EVP_PKEY_bits(local) == 256 ? 65 : 97;
        need(remote.size() == size && remote.front() == std::byte{4});
        peer = key(EVP_PKEY_new());
        need(EVP_PKEY_copy_parameters(peer.get(), local) == 1);
        need(EVP_PKEY_set1_tls_encodedpoint(peer.get(), raw(remote.data()), remote.size()) == 1);
    }
    else
    {
        need(remote.size() == 32);
        peer = key(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, raw(remote.data()), remote.size()));
    }
    auto context = ctx(EVP_PKEY_CTX_new(local, nullptr));
    need(EVP_PKEY_derive_init(context.get()) == 1);
    need(EVP_PKEY_derive_set_peer(context.get(), peer.get()) == 1);
    std::size_t size{};
    need(EVP_PKEY_derive(context.get(), nullptr, &size) == 1);
    secret_buffer output(size);
    if (EVP_PKEY_derive(context.get(), raw(output.data()), &size) != 1)
    {
        erase(output);
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "key exchange failed");
    }
    output.resize(size);
    return output;
}

exchange_result encapsulate(bytes public_key)
{
#ifdef OPENSSL_IS_AWSLC
    auto peer = key(EVP_PKEY_kem_new_raw_public_key(NID_MLKEM768, raw(public_key.data()), public_key.size()));
#else
    auto peer =
        key(EVP_PKEY_new_raw_public_key_ex(nullptr, "ML-KEM-768", nullptr, raw(public_key.data()), public_key.size()));
#endif
    auto context = ctx(EVP_PKEY_CTX_new(peer.get(), nullptr));
#ifndef OPENSSL_IS_AWSLC
    need(EVP_PKEY_encapsulate_init(context.get(), nullptr) == 1);
#endif
    exchange_result result{buffer(1088), secret_buffer(32)};
    auto ct_size = result.share.size();
    auto ss_size = result.secret.size();
    need(
        EVP_PKEY_encapsulate(context.get(), raw(result.share.data()), &ct_size, raw(result.secret.data()), &ss_size)
        == 1
    );
    need(ct_size == result.share.size() && ss_size == result.secret.size());
    return result;
}

secret_buffer decapsulate(EVP_PKEY* private_key, bytes ciphertext)
{
    auto context = ctx(EVP_PKEY_CTX_new(private_key, nullptr));
#ifndef OPENSSL_IS_AWSLC
    need(EVP_PKEY_decapsulate_init(context.get(), nullptr) == 1);
#endif
    secret_buffer output(32);
    auto size = output.size();
    need(
        EVP_PKEY_decapsulate(context.get(), raw(output.data()), &size, raw(ciphertext.data()), ciphertext.size()) == 1
    );
    need(size == output.size());
    return output;
}

secret_buffer hybrid_secret(secret_buffer kem, secret_buffer ecdh)
{
    secret_buffer output(kem.size() + ecdh.size());
    auto* const tail = std::ranges::copy(kem, output.begin()).out;
    std::ranges::copy(ecdh, tail);
    return output;
}
} // namespace

struct key_exchange::implementation
{
    key_ptr dh;
    key_ptr kem{nullptr, EVP_PKEY_free};

    explicit implementation(named_group group)
        : dh(generate(group))
    {
        if (group == named_group::x25519_mlkem768)
        {
            kem = generate_kem();
        }
    }
};

key_exchange::key_exchange(named_group group)
    : impl_(std::make_unique<implementation>(group))
{
}

key_exchange::~key_exchange() = default;
key_exchange::key_exchange(key_exchange&&) noexcept = default;
key_exchange& key_exchange::operator=(key_exchange&&) noexcept = default;

buffer key_exchange::offer() const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from key exchange");
    }
    auto dh = public_bytes(impl_->dh.get());
    if (!impl_->kem)
    {
        return dh;
    }
    auto output = public_bytes(impl_->kem.get());
    output.insert(output.end(), dh.begin(), dh.end());
    return output;
}

secret_buffer key_exchange::finish(bytes peer_share) const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from key exchange");
    }
    if (!impl_->kem)
    {
        return agree(impl_->dh.get(), peer_share);
    }
    need(peer_share.size() == 1088 + 32);
    return hybrid_secret(
        decapsulate(impl_->kem.get(), peer_share.first(1088)),
        agree(impl_->dh.get(), peer_share.last(32))
    );
}

secret_buffer provider_access::ephemeral_private_key(const key_exchange& exchange)
{
    return exchange.private_key();
}

secret_buffer key_exchange::private_key() const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from key exchange");
    }
    auto* local = impl_->dh.get();
    if (EVP_PKEY_id(local) != EVP_PKEY_EC)
    {
        std::size_t size{};
        need(EVP_PKEY_get_raw_private_key(local, nullptr, &size) == 1);
        secret_buffer output(size);
        need(EVP_PKEY_get_raw_private_key(local, raw(output.data()), &size) == 1 && size == output.size());
        return output;
    }
    const auto width = static_cast<std::size_t>((EVP_PKEY_bits(local) + 7) / 8);
#ifdef OPENSSL_IS_AWSLC
    const auto* scalar = EC_KEY_get0_private_key(EVP_PKEY_get0_EC_KEY(local));
    need(scalar != nullptr);
#else
    BIGNUM* number = nullptr;
    need(EVP_PKEY_get_bn_param(local, OSSL_PKEY_PARAM_PRIV_KEY, &number) == 1);
    const std::unique_ptr<BIGNUM, decltype(&BN_clear_free)> owner(number, BN_clear_free);
    const auto* scalar = owner.get();
#endif
    secret_buffer output(width);
    need(BN_bn2binpad(scalar, raw(output.data()), static_cast<int>(width)) == static_cast<int>(width));
    return output;
}

exchange_result key_exchange::accept(named_group group, bytes peer_share)
{
    auto dh = generate(group);
    auto share = public_bytes(dh.get());
    if (group != named_group::x25519_mlkem768)
    {
        return {std::move(share), agree(dh.get(), peer_share)};
    }
    need(peer_share.size() == 1184 + 32);
    auto agreed = agree(dh.get(), peer_share.last(32));
    auto result = encapsulate(peer_share.first(1184));
    result.share.insert(result.share.end(), share.begin(), share.end());
    result.secret = hybrid_secret(std::move(result.secret), std::move(agreed));
    return result;
}

std::array<std::byte, 32> x25519_public(std::span<const std::byte, 32> private_key)
{
    auto local =
        key(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, raw(private_key.data()), private_key.size()));
    std::array<std::byte, 32> output{};
    auto size = output.size();
    need(EVP_PKEY_get_raw_public_key(local.get(), raw(output.data()), &size) == 1 && size == output.size());
    return output;
}

secret_buffer x25519_shared(std::span<const std::byte, 32> private_key, bytes public_key)
{
    auto local =
        key(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, raw(private_key.data()), private_key.size()));
    return agree(local.get(), public_key);
}

namespace
{
key_ptr import_ec_private_key(named_group group, bytes private_scalar)
{
    if (group != named_group::p256 && group != named_group::p384)
    {
        throw std::invalid_argument("ECDH test vectors use P-256 or P-384");
    }
    const int curve = group == named_group::p256 ? NID_X9_62_prime256v1 : NID_secp384r1;
    std::unique_ptr<BIGNUM, decltype(&BN_clear_free)> scalar(
        BN_bin2bn(raw(private_scalar.data()), static_cast<int>(private_scalar.size()), nullptr),
        BN_clear_free
    );
    need(scalar != nullptr);
#ifdef OPENSSL_IS_AWSLC
    std::unique_ptr<EC_KEY, decltype(&EC_KEY_free)> ec(EC_KEY_new_by_curve_name(curve), EC_KEY_free);
    need(ec && EC_KEY_set_private_key(ec.get(), scalar.get()) == 1);
    std::unique_ptr<EC_POINT, decltype(&EC_POINT_free)> point(EC_POINT_new(EC_KEY_get0_group(ec.get())), EC_POINT_free);
    need(point && EC_POINT_mul(EC_KEY_get0_group(ec.get()), point.get(), scalar.get(), nullptr, nullptr, nullptr) == 1);
    need(EC_KEY_set_public_key(ec.get(), point.get()) == 1);
    auto local = key(EVP_PKEY_new());
    need(EVP_PKEY_assign_EC_KEY(local.get(), ec.release()) == 1);
#else
    std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    need(builder != nullptr);
    need(OSSL_PARAM_BLD_push_utf8_string(builder.get(), OSSL_PKEY_PARAM_GROUP_NAME, OBJ_nid2sn(curve), 0) == 1);
    need(OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_PRIV_KEY, scalar.get()) == 1);
    std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(
        OSSL_PARAM_BLD_to_param(builder.get()),
        OSSL_PARAM_free
    );
    auto context = ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    EVP_PKEY* raw = nullptr;
    need(params && EVP_PKEY_fromdata_init(context.get()) == 1);
    need(EVP_PKEY_fromdata(context.get(), &raw, EVP_PKEY_KEYPAIR, params.get()) == 1);
    auto local = key(raw);
#endif
    return local;
}

using number_ptr = std::unique_ptr<BIGNUM, decltype(&BN_clear_free)>;
using number_context = std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)>;

number_ptr new_number()
{
    number_ptr number(BN_secure_new(), BN_clear_free);
    need(number != nullptr);
    return number;
}

struct modp_parameters
{
    number_ptr prime = new_number();
    number_ptr upper_bound = new_number();
    number_ptr order = new_number();
    number_ptr generator = new_number();

    modp_parameters()
    {
        // RFC 3526 section 3. The safe prime is 2q + 1 and generator 2 has order q.
        constexpr auto prime_hex = "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD1"
                                   "29024E088A67CC74020BBEA63B139B22514A08798E3404DD"
                                   "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245"
                                   "E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
                                   "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3D"
                                   "C2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
                                   "83655D23DCA3AD961C62F356208552BB9ED529077096966D"
                                   "670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
                                   "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9"
                                   "DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
                                   "15728E5A8AACAA68FFFFFFFFFFFFFFFF";
        auto* p = prime.get();
        need(BN_hex2bn(&p, prime_hex) == 512);
        need(BN_copy(upper_bound.get(), prime.get()) != nullptr);
        need(BN_sub_word(upper_bound.get(), 1) == 1);
        need(BN_rshift1(order.get(), upper_bound.get()) == 1);
        need(BN_set_word(generator.get(), 2) == 1);
    }
};

const modp_parameters& group14()
{
    static const modp_parameters parameters;
    return parameters;
}

struct exponent_deleter
{
    std::size_t size;

    void operator()(std::byte* exponent) const noexcept
    {
#ifdef OPENSSL_IS_AWSLC
        erase({exponent, size});
        OPENSSL_free(exponent);
#else
        OPENSSL_secure_clear_free(exponent, size);
#endif
    }
};

using exponent_ptr = std::unique_ptr<std::byte, exponent_deleter>;

exponent_ptr new_exponent(std::size_t size)
{
    need(size <= 256);
#ifdef OPENSSL_IS_AWSLC
    auto* storage = OPENSSL_malloc(size);
#else
    auto* storage = OPENSSL_secure_malloc(size);
#endif
    need(storage != nullptr);
    return exponent_ptr(static_cast<std::byte*>(storage), exponent_deleter{size});
}

class modp_exchange
{
public:
    explicit modp_exchange(bytes fixed_private = {})
        : exponent_(new_exponent(fixed_private.empty() ? 33 : fixed_private.size()))
    {
        const std::span exponent(exponent_.get(), exponent_.get_deleter().size);
        if (fixed_private.empty())
        {
            // A fixed-width exponent with 256 bits of randomness.
            random_bytes(exponent.subspan(1));
            exponent.front() = std::byte{1};
        }
        else
        {
            const auto check_exponent = new_number();
            need(
                BN_bin2bn(raw(fixed_private.data()), static_cast<int>(fixed_private.size()), check_exponent.get())
                != nullptr
            );
            need(
                BN_cmp(check_exponent.get(), BN_value_one()) > 0
                && BN_cmp(check_exponent.get(), group14().order.get()) < 0
            );
            std::ranges::copy(fixed_private, exponent.begin());
        }
    }

    buffer offer() const
    {
        const number_context context(BN_CTX_secure_new(), BN_CTX_free);
        need(context != nullptr);
        auto share = calculate(group14().generator.get(), context.get());
        return {share.begin(), share.end()};
    }

    secret_buffer finish(bytes share) const
    {
        need(share.size() == 256);
        const number_context context(BN_CTX_secure_new(), BN_CTX_free);
        const auto peer = new_number();
        const auto subgroup_check = new_number();
        const auto& params = group14();
        need(context && BN_bin2bn(raw(share.data()), static_cast<int>(share.size()), peer.get()) != nullptr);
        need(BN_cmp(peer.get(), BN_value_one()) > 0 && BN_cmp(peer.get(), params.upper_bound.get()) < 0);
        need(
            BN_mod_exp_mont(
                subgroup_check.get(),
                peer.get(),
                params.order.get(),
                params.prime.get(),
                context.get(),
                nullptr
            )
            == 1
        );
        need(BN_is_one(subgroup_check.get()) == 1);
        return calculate(peer.get(), context.get());
    }

private:
    secret_buffer calculate(const BIGNUM* base, BN_CTX* context) const
    {
        return modp2048_power(
            base,
            bytes(exponent_.get(), exponent_.get_deleter().size),
            group14().prime.get(),
            context
        );
    }

    exponent_ptr exponent_;
};

named_group ec_group(ike_group group)
{
    switch (group)
    {
        case ike_group::ecp256:
            return named_group::p256;
        case ike_group::ecp384:
            return named_group::p384;
        default:
            throw std::invalid_argument("unsupported IKE elliptic curve group");
    }
}

secret_buffer agree_ike_ec(EVP_PKEY* local, bytes peer_share)
{
    const std::size_t coordinate_size = EVP_PKEY_bits(local) == 256 ? 32 : 48;
    need(peer_share.size() == 2 * coordinate_size);
    // IKE uses fixed-width coordinates directly. Adapt to the provider's uncompressed point parser.
    std::array<std::byte, 97> point{std::byte{4}};
    std::copy(peer_share.begin(), peer_share.end(), point.begin() + 1);
    auto secret = agree(local, bytes(point).first(1 + peer_share.size()));
    if (secret.size() != coordinate_size)
    {
        erase(secret);
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "unexpected ECP shared secret length");
    }
    return secret;
}
} // namespace

struct ike_key_exchange::implementation
{
    std::unique_ptr<modp_exchange> modp;
    key_ptr ec{nullptr, EVP_PKEY_free};

    explicit implementation(ike_group group)
    {
        if (group == ike_group::modp2048)
        {
            modp = std::make_unique<modp_exchange>();
        }
        else
        {
            ec = generate(ec_group(group));
        }
    }
};

ike_key_exchange::ike_key_exchange(ike_group group)
    : impl_(std::make_unique<implementation>(group))
{
}

ike_key_exchange::~ike_key_exchange() = default;
ike_key_exchange::ike_key_exchange(ike_key_exchange&&) noexcept = default;
ike_key_exchange& ike_key_exchange::operator=(ike_key_exchange&&) noexcept = default;

buffer ike_key_exchange::offer() const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from IKE exchange");
    }
    if (impl_->modp)
    {
        return impl_->modp->offer();
    }
    auto point = public_bytes(impl_->ec.get());
    const std::size_t expected = EVP_PKEY_bits(impl_->ec.get()) == 256 ? 65 : 97;
    need(point.size() == expected && point.front() == std::byte{4});
    return {point.begin() + 1, point.end()};
}

secret_buffer ike_key_exchange::finish(bytes peer_share) const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from IKE exchange");
    }
    return impl_->modp ? impl_->modp->finish(peer_share) : agree_ike_ec(impl_->ec.get(), peer_share);
}

secret_buffer detail::ecdh_with_private_key(named_group group, bytes private_scalar, bytes peer_point)
{
    const auto local = import_ec_private_key(group, private_scalar);
    return agree(local.get(), peer_point);
}

exchange_result ike_vectors::modp2048(bytes private_value, bytes peer_share)
{
    const modp_exchange local(private_value);
    return {local.offer(), local.finish(peer_share)};
}

secret_buffer ike_vectors::ecp(ike_group group, bytes private_value, bytes peer_share)
{
    const auto local = import_ec_private_key(ec_group(group), private_value);
    return agree_ike_ec(local.get(), peer_share);
}
} // namespace pace::crypto
