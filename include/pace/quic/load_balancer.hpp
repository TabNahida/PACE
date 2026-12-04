#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/crypto/primitives.hpp>

#include <optional>

namespace pace::quic::cid
{
// One immutable QUIC-LB routing configuration. A 16-byte key enables encryption.
// encode() lets a caller with its own nonce allocator produce a CID.
// decode() accepts a complete wire CID, including any optional server-use suffix.
class lb_config
{
public:
    lb_config(
        unsigned rotation,
        std::size_t server_id_size,
        std::size_t nonce_size,
        std::span<const std::byte> key = {},
        bool encode_length = true
    );
    unsigned rotation() const noexcept;
    std::size_t cid_size() const noexcept;
    std::vector<std::byte> encode(std::span<const std::byte> server_id, std::span<const std::byte> nonce) const;
    std::optional<std::vector<std::byte>> decode(std::span<const std::byte> cid) const;

private:
    friend class quic_lb;
    struct parameters;
    std::shared_ptr<const parameters> params_;
};

// Copies share one nonce sequence and rotation state across listeners and workers.
class quic_lb
{
public:
    quic_lb(lb_config config, std::vector<std::byte> server_id);
    std::vector<std::byte> operator()() const;
    // Keep the wire CID length stable on a live listener. Subsequent issues use the new slot.
    void rotate(lb_config next, std::vector<std::byte> server_id);

private:
    struct state;
    std::shared_ptr<state> state_;
};
} // namespace pace::quic::cid
#endif
