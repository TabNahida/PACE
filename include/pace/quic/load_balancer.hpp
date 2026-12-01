#pragma once
#ifdef PACE_QUIC_NATIVE
#include <pace/crypto/provider.hpp>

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
        crypto::bytes key = {},
        bool encode_length = true
    );
    unsigned rotation() const noexcept;
    std::size_t cid_size() const noexcept;
    crypto::buffer encode(crypto::bytes server_id, crypto::bytes nonce) const;
    std::optional<crypto::buffer> decode(crypto::bytes cid) const;

private:
    friend class quic_lb;
    struct parameters;
    std::shared_ptr<const parameters> params_;
};

// Copies share one nonce sequence and rotation state across listeners and workers.
class quic_lb
{
public:
    quic_lb(lb_config config, crypto::buffer server_id);
    crypto::buffer operator()() const;
    // Keep the wire CID length stable on a live listener. Subsequent issues use the new slot.
    void rotate(lb_config next, crypto::buffer server_id);

private:
    struct state;
    std::shared_ptr<state> state_;
};
} // namespace pace::quic::cid
#endif
