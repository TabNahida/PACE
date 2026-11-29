#include <pace/crypto/key_exchange.hpp>
#include "crypto/provider_access.hpp"

#include <stdexcept>
#include <utility>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#ifndef OPENSSL_IS_AWSLC
#include <openssl/core_names.h>
#include <openssl/param_build.h>
#endif

namespace pace::crypto
{
namespace
{
using key_ptr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using ctx_ptr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;

void need(bool ok)
{
    if (!ok)
    {
        throw std::runtime_error("key exchange failed");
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

key_ptr generate(group named_group)
{
    int id = EVP_PKEY_X25519;
    int curve = 0;
    switch (named_group)
    {
        case group::p256:
            id = EVP_PKEY_EC;
            curve = NID_X9_62_prime256v1;
            break;
        case group::p384:
            id = EVP_PKEY_EC;
            curve = NID_secp384r1;
            break;
        case group::x25519:
        case group::x25519_mlkem768:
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
        return {output, output + size};
    }
    std::size_t size{};
    need(EVP_PKEY_get_raw_public_key(key, nullptr, &size) == 1);
    buffer output(size);
    need(EVP_PKEY_get_raw_public_key(key, output.data(), &size) == 1);
    return output;
}

buffer agree(EVP_PKEY* local, bytes remote)
{
    key_ptr peer(nullptr, EVP_PKEY_free);
    if (EVP_PKEY_id(local) == EVP_PKEY_EC)
    {
        const std::size_t size = EVP_PKEY_bits(local) == 256 ? 65 : 97;
        need(remote.size() == size && remote.front() == 4);
        peer = key(EVP_PKEY_new());
        need(EVP_PKEY_copy_parameters(peer.get(), local) == 1);
        need(EVP_PKEY_set1_tls_encodedpoint(peer.get(), remote.data(), remote.size()) == 1);
    }
    else
    {
        need(remote.size() == 32);
        peer = key(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, remote.data(), remote.size()));
    }
    auto context = ctx(EVP_PKEY_CTX_new(local, nullptr));
    need(EVP_PKEY_derive_init(context.get()) == 1);
    need(EVP_PKEY_derive_set_peer(context.get(), peer.get()) == 1);
    std::size_t size{};
    need(EVP_PKEY_derive(context.get(), nullptr, &size) == 1);
    buffer output(size);
    need(EVP_PKEY_derive(context.get(), output.data(), &size) == 1);
    output.resize(size);
    return output;
}

exchange_result encapsulate(bytes public_key)
{
#ifdef OPENSSL_IS_AWSLC
    auto peer = key(EVP_PKEY_kem_new_raw_public_key(NID_MLKEM768, public_key.data(), public_key.size()));
#else
    auto peer =
        key(EVP_PKEY_new_raw_public_key_ex(nullptr, "ML-KEM-768", nullptr, public_key.data(), public_key.size()));
#endif
    auto context = ctx(EVP_PKEY_CTX_new(peer.get(), nullptr));
#ifndef OPENSSL_IS_AWSLC
    need(EVP_PKEY_encapsulate_init(context.get(), nullptr) == 1);
#endif
    exchange_result result{buffer(1088), buffer(32)};
    auto ct_size = result.share.size();
    auto ss_size = result.secret.size();
    need(EVP_PKEY_encapsulate(context.get(), result.share.data(), &ct_size, result.secret.data(), &ss_size) == 1);
    need(ct_size == result.share.size() && ss_size == result.secret.size());
    return result;
}

buffer decapsulate(EVP_PKEY* private_key, bytes ciphertext)
{
    auto context = ctx(EVP_PKEY_CTX_new(private_key, nullptr));
#ifndef OPENSSL_IS_AWSLC
    need(EVP_PKEY_decapsulate_init(context.get(), nullptr) == 1);
#endif
    buffer output(32);
    auto size = output.size();
    need(EVP_PKEY_decapsulate(context.get(), output.data(), &size, ciphertext.data(), ciphertext.size()) == 1);
    need(size == output.size());
    return output;
}

buffer hybrid_secret(buffer kem, buffer ecdh)
{
    buffer output;
    output.reserve(64);
    output.insert(output.end(), kem.begin(), kem.end());
    output.insert(output.end(), ecdh.begin(), ecdh.end());
    erase(kem);
    erase(ecdh);
    return output;
}
} // namespace

struct key_exchange::implementation
{
    key_ptr dh;
    key_ptr kem{nullptr, EVP_PKEY_free};

    explicit implementation(group named_group)
        : dh(generate(named_group))
    {
        if (named_group == group::x25519_mlkem768)
        {
            kem = generate_kem();
        }
    }
};

key_exchange::key_exchange(group named_group)
    : impl_(std::make_unique<implementation>(named_group))
{
}

key_exchange::~key_exchange() = default;

buffer key_exchange::offer() const
{
    auto dh = public_bytes(impl_->dh.get());
    if (!impl_->kem)
    {
        return dh;
    }
    auto output = public_bytes(impl_->kem.get());
    output.insert(output.end(), dh.begin(), dh.end());
    return output;
}

buffer key_exchange::finish(bytes server_share) const
{
    if (!impl_->kem)
    {
        return agree(impl_->dh.get(), server_share);
    }
    need(server_share.size() == 1088 + 32);
    return hybrid_secret(
        decapsulate(impl_->kem.get(), server_share.first(1088)),
        agree(impl_->dh.get(), server_share.last(32))
    );
}

exchange_result key_exchange::accept(group named_group, bytes client_share)
{
    auto dh = generate(named_group);
    auto share = public_bytes(dh.get());
    if (named_group != group::x25519_mlkem768)
    {
        return {std::move(share), agree(dh.get(), client_share)};
    }
    need(client_share.size() == 1184 + 32);
    auto agreed = agree(dh.get(), client_share.last(32));
    auto result = encapsulate(client_share.first(1184));
    result.share.insert(result.share.end(), share.begin(), share.end());
    result.secret = hybrid_secret(std::move(result.secret), std::move(agreed));
    return result;
}

std::array<std::uint8_t, 32> x25519_public(std::span<const std::uint8_t, 32> private_key)
{
    auto local = key(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, private_key.data(), private_key.size()));
    std::array<std::uint8_t, 32> output{};
    auto size = output.size();
    need(EVP_PKEY_get_raw_public_key(local.get(), output.data(), &size) == 1 && size == output.size());
    return output;
}

buffer x25519_shared(std::span<const std::uint8_t, 32> private_key, bytes public_key)
{
    auto local = key(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, private_key.data(), private_key.size()));
    return agree(local.get(), public_key);
}

buffer detail::ecdh_with_private_key(group named_group, bytes private_scalar, bytes peer_point)
{
    if (named_group != group::p256 && named_group != group::p384)
    {
        throw std::invalid_argument("ECDH test vectors use P-256 or P-384");
    }
    const int curve = named_group == group::p256 ? NID_X9_62_prime256v1 : NID_secp384r1;
    std::unique_ptr<BIGNUM, decltype(&BN_clear_free)> scalar(
        BN_bin2bn(private_scalar.data(), static_cast<int>(private_scalar.size()), nullptr),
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
    return agree(local.get(), peer_point);
}
} // namespace pace::crypto
