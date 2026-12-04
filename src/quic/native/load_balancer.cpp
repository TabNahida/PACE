#include <pace/crypto/primitives.hpp>
#include <pace/quic/load_balancer.hpp>
#include "crypto/bytes.hpp"

#include <algorithm>
#include <mutex>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace pace::quic::cid
{
namespace
{
using crypto::aes_block;
using crypto::direction;
using crypto::detail::as_uint;
using crypto::detail::buffer;
using crypto::detail::bytes;
using block = std::array<std::byte, 16>;

// draft-ietf-quic-load-balancers-22 section 5.4.2. The halves overlap by a nibble
// for odd lengths. Each pass XORs only its own half, so reversing pass order decrypts.
void permute(std::span<std::byte> data, const block& key, direction mode)
{
    if (data.size() == 16)
    {
        block input;
        std::ranges::copy(data, input.begin());
        aes_block cipher(mode, key);
        std::ranges::copy(cipher(input), data.begin());
        return;
    }
    aes_block cipher(direction::encrypt, key);
    const auto half = (data.size() + 1) / 2;
    const bool odd = data.size() % 2 != 0;
    auto left = data.first(half);
    auto right = data.last(half);
    for (unsigned round = 0; round < 4; ++round)
    {
        const auto pass = mode == direction::encrypt ? round + 1 : 4 - round;
        bool from_left = pass % 2 != 0;
        block input{};
        std::ranges::copy(from_left ? left : right, input.begin());
        if (odd)
        {
            if (from_left)
            {
                input[half - 1] &= std::byte{0xf0};
            }
            else
            {
                input[0] &= std::byte{0x0f};
            }
        }
        input[14] = static_cast<std::byte>(data.size());
        input[15] = static_cast<std::byte>(pass);
        auto mask = cipher(input);
        if (odd)
        {
            if (from_left)
            {
                mask[0] &= std::byte{0x0f};
            }
            else
            {
                mask[half - 1] &= std::byte{0xf0};
            }
        }
        auto target = from_left ? right : left;
        for (std::size_t i = 0; i < half; ++i)
        {
            target[i] ^= mask[i];
        }
    }
}
} // namespace

struct lb_config::parameters
{
    unsigned rotation;
    std::size_t sid, nonce;
    bool encode_length;
    std::optional<block> key;

    parameters(unsigned slot, std::size_t sid_len, std::size_t nonce_len, bytes secret, bool length)
        : rotation(slot)
        , sid(sid_len)
        , nonce(nonce_len)
        , encode_length(length)
    {
        if (slot >= 7 || sid == 0 || sid > 15 || nonce < 4 || nonce > 19 - sid)
        {
            throw std::invalid_argument("invalid QUIC-LB configuration");
        }
        if (!secret.empty())
        {
            if (secret.size() != 16)
            {
                throw std::invalid_argument("QUIC-LB requires an AES-128 key");
            }
            std::ranges::copy(secret, key.emplace().begin());
        }
    }

    parameters(const parameters&) = delete;
    parameters(parameters&&) = delete;
    parameters& operator=(const parameters&) = delete;
    parameters& operator=(parameters&&) = delete;

    ~parameters()
    {
        if (key)
        {
            crypto::erase(*key);
        }
    }
};

lb_config::lb_config(const lb_options& options)
    : params_(
          std::make_shared<parameters>(
              options.rotation,
              options.server_id_size,
              options.nonce_size,
              options.key,
              options.encode_length
          )
      )
{
}

unsigned lb_config::rotation() const noexcept
{
    return params_->rotation;
}

std::size_t lb_config::cid_size() const noexcept
{
    return 1 + params_->sid + params_->nonce;
}

buffer lb_config::encode(bytes server_id, bytes nonce) const
{
    if (server_id.size() != params_->sid || nonce.size() != params_->nonce)
    {
        throw std::invalid_argument("incorrect QUIC-LB server ID or nonce size");
    }
    buffer result(cid_size());
    if (params_->encode_length)
    {
        result.front() = static_cast<std::byte>(result.size() - 1);
    }
    else
    {
        crypto::random_bytes(std::span(result).first(1));
        result.front() &= std::byte{31};
    }
    result.front() |= static_cast<std::byte>(rotation() << 5);
    auto payload = std::span(result).subspan(1);
    std::ranges::copy(nonce, std::ranges::copy(server_id, payload.begin()).out);
    if (params_->key)
    {
        permute(payload, *params_->key, direction::encrypt);
    }
    return result;
}

std::optional<buffer> lb_config::decode(bytes cid) const
{
    if (cid.size() < cid_size() || cid.size() > 20 || (as_uint(cid.front()) >> 5) != rotation()
        || (params_->encode_length && (as_uint(cid.front()) & 31U) + 1 != cid.size()))
    {
        return std::nullopt;
    }
    auto payload = cid.subspan(1, cid_size() - 1);
    if (!params_->key)
    {
        return buffer(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(params_->sid));
    }
    buffer result(payload.begin(), payload.end());
    permute(result, *params_->key, direction::decrypt);
    result.resize(params_->sid);
    return result;
}

struct quic_lb::state
{
    struct sequence
    {
        lb_config config;
        buffer server_id, first, next;
        block nonce_key{};
        bool exhausted{};

        sequence(lb_config cfg, buffer sid)
            : config(std::move(cfg))
            , server_id(std::move(sid))
            , first(config.params_->nonce)
        {
            if (server_id.size() != config.params_->sid)
            {
                throw std::invalid_argument("incorrect QUIC-LB server ID size");
            }
            crypto::random_bytes(first);
            next = first;
            if (!config.params_->key)
            {
                crypto::random_bytes(nonce_key);
            }
        }

        sequence(const sequence&) = delete;
        sequence(sequence&&) = delete;
        sequence& operator=(const sequence&) = delete;
        sequence& operator=(sequence&&) = delete;

        ~sequence()
        {
            crypto::erase(nonce_key);
        }

        buffer issue()
        {
            if (exhausted)
            {
                buffer cid(config.cid_size());
                crypto::random_bytes(cid);
                if (config.params_->encode_length)
                {
                    cid.front() = static_cast<std::byte>(cid.size() - 1);
                }
                cid.front() |= std::byte{0xe0}; // Reserved slot requests fallback routing.
                return cid;
            }
            buffer nonce = next;
            if (!config.params_->key)
            {
                // Permute the counter under a private per-issuer key to keep cleartext nonces unlinkable.
                permute(nonce, nonce_key, direction::encrypt);
            }
            auto result = config.encode(server_id, nonce);
            for (auto& byte : std::views::reverse(next))
            {
                byte = static_cast<std::byte>(as_uint(byte) + 1);
                if (byte != std::byte{0})
                {
                    break;
                }
            }
            exhausted = next == first;
            return result;
        }
    };

    std::mutex mutex;
    std::unique_ptr<sequence> active;

    state(lb_config cfg, buffer sid)
        : active(std::make_unique<sequence>(std::move(cfg), std::move(sid)))
    {
    }
};

quic_lb::quic_lb(lb_config config, buffer server_id)
    : state_(std::make_shared<state>(std::move(config), std::move(server_id)))
{
}

buffer quic_lb::operator()() const
{
    std::scoped_lock lock(state_->mutex);
    return state_->active->issue();
}

void quic_lb::rotate(lb_config next, buffer server_id)
{
    std::scoped_lock lock(state_->mutex);
    const auto& old = state_->active->config;
    if (next.cid_size() != old.cid_size() || next.rotation() == old.rotation())
    {
        throw std::invalid_argument("QUIC-LB rotation requires a different slot and the same CID length");
    }
    if (next.params_->key && next.params_->key == old.params_->key)
    {
        throw std::invalid_argument("QUIC-LB encrypted rotation requires a fresh key");
    }
    state_->active = std::make_unique<state::sequence>(std::move(next), std::move(server_id));
}
} // namespace pace::quic::cid
