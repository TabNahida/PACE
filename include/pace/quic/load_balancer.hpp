#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/crypto/primitives.hpp>

#include <optional>

namespace pace::quic::cid
{
/// The parameters of a QUIC-LB configuration (draft-ietf-quic-load-balancers).
struct lb_options
{
    /// The config rotation codepoint, 0 to 6.
    unsigned rotation = 0;
    /// Bytes of server ID and of nonce in each connection ID.
    std::size_t server_id_size = 0;
    std::size_t nonce_size = 0;
    /// Empty for plaintext CIDs, or a 16-byte AES key to encrypt them.
    std::vector<std::byte> key{};
    /// Whether the first octet encodes the CID length.
    bool encode_length = true;
};

/// One immutable QUIC-LB routing configuration. A 16-byte key enables encryption.
/// encode() lets a caller with its own nonce allocator produce a CID.
/// decode() accepts a complete wire CID, including any optional server-use suffix.
class lb_config
{
public:
    /// Throws std::invalid_argument for sizes or a key the draft does not allow.
    explicit lb_config(const lb_options& options);
    [[nodiscard]] unsigned rotation() const noexcept;
    [[nodiscard]] std::size_t cid_size() const noexcept;
    [[nodiscard]] std::vector<std::byte> encode(
        std::span<const std::byte> server_id,
        std::span<const std::byte> nonce
    ) const;
    [[nodiscard]] std::optional<std::vector<std::byte>> decode(std::span<const std::byte> cid) const;

private:
    friend class quic_lb;
    struct parameters;
    std::shared_ptr<const parameters> params_;
};

/// Issues routable connection IDs. Copies share one nonce sequence and rotation state across listeners and workers.
class quic_lb
{
public:
    quic_lb(lb_config config, std::vector<std::byte> server_id);
    [[nodiscard]] std::vector<std::byte> operator()() const;
    /// Keep the wire CID length stable on a live listener. Subsequent issues use the new slot.
    void rotate(lb_config next, std::vector<std::byte> server_id);

private:
    struct state;
    std::shared_ptr<state> state_;
};
} // namespace pace::quic::cid
#endif
