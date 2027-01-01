#pragma once
#include <pace/crypto/primitives.hpp>
#include "crypto/bytes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace pace::quic::wire
{
using crypto::detail::as_uint;
using crypto::detail::buffer;
using crypto::detail::buffer_of;
using crypto::detail::bytes;
using crypto::detail::octets;
constexpr std::uint32_t v1 = 1, v2 = 0x6b3343cf;
constexpr std::uint64_t maximum = (std::uint64_t{1} << 62) - 1;
// The provisional min_ack_delay transport parameter of draft-ietf-quic-ack-frequency.
constexpr std::uint64_t min_ack_delay_parameter = 0xff04de1b;
// The reset_stream_at transport parameter of draft-ietf-quic-reliable-stream-reset-11.
constexpr std::uint64_t reset_stream_at_parameter = 0x1d;

struct error : std::system_error
{
    error(std::uint64_t transport_code, const char* reason)
        : std::system_error(std::make_error_code(std::errc::protocol_error), reason)
        , code(transport_code)
    {
    }

    std::uint64_t code;
};

struct reader
{
    bytes rest;
    bytes take(std::uint64_t length);
    std::uint64_t integer(unsigned width);
    std::uint64_t varint();

    bytes vector()
    {
        return take(varint());
    }
};

void integer(buffer&, unsigned width, std::uint64_t);

constexpr unsigned varint_width(std::uint64_t value)
{
    return value < 64 ? 1 : value < 16384 ? 2 : value < (1U << 30) ? 4 : 8;
}

void varint(buffer&, std::uint64_t);
void append(buffer&, bytes);
void vector(buffer&, bytes);

enum class kind : std::uint8_t
{
    initial,
    early,
    handshake,
    retry,
    application,
    negotiation,
    unknown
};

struct header
{
    kind type{};
    std::uint32_t version{};
    bytes destination, source, token;
    std::size_t number_offset{}, size{};
};

header inspect(bytes datagram, std::size_t short_cid_size);
buffer prefix(
    kind type,
    std::uint32_t version,
    bytes destination,
    bytes source,
    std::size_t tail_capacity = 0,
    buffer out = {}
);
std::uint64_t recover_number(std::uint64_t expected, std::uint32_t truncated, unsigned width);

struct plaintext
{
    buffer payload;
    std::uint64_t number{};
    std::uint8_t flags{};
};

class protection
{
public:
    protection(std::uint32_t version, crypto::cipher suite, crypto::direction mode, bytes secret, bytes hp_secret);
    static protection initial(std::uint32_t version, bytes destination, bool server_secret, crypto::direction mode);
    // Header includes the truncated packet number and its encoded width.
    buffer seal(buffer header, bytes payload, std::uint64_t number, std::uint32_t path_id = 0);
    // Packet already contains the header, plaintext and the 16-byte tag slot.
    void seal(std::span<std::byte> packet, std::size_t header_size, std::uint64_t number, std::uint32_t path_id);

    const std::shared_ptr<crypto::header_protection>& header_key() const noexcept
    {
        return hp_;
    }

    void seal_short_payload(
        std::span<std::byte> packet,
        bytes destination,
        std::byte flags,
        std::uint64_t number,
        bytes payload
    );
    std::optional<plaintext> open(bytes packet, std::size_t offset, std::uint64_t expected, std::uint32_t path_id = 0);

private:
    crypto::aead aead_;
    std::shared_ptr<crypto::header_protection> hp_;
    crypto::secret_buffer iv_;
    std::array<std::byte, 12> nonce(std::uint64_t number, std::uint32_t path_id) const;
};

crypto::secret_buffer update_secret(std::uint32_t version, crypto::cipher suite, bytes secret);
buffer retry_tag(std::uint32_t version, bytes original_destination, bytes packet);
bool valid_retry(std::uint32_t version, bytes original_destination, bytes packet);

struct range
{
    std::uint64_t first{}, last{};
};

struct preferred_address
{
    std::array<std::byte, 4> ipv4{};
    std::array<std::byte, 16> ipv6{};
    std::uint16_t port4{}, port6{};
    buffer cid, token;
};

struct parameters
{
    std::optional<preferred_address> preferred;
    std::optional<std::uint32_t> initial_max_path_id;
    std::optional<buffer> original, initial, retry, reset;
    std::uint64_t idle{}, max_udp = 65527, max_data{}, bidi_local{}, bidi_remote{}, uni{}, max_bidi{}, max_uni{};
    std::uint64_t ack_exponent = 3, ack_delay = 25, cid_limit = 2;
    // An explicit zero rules out a configured fallback for an omitted parameter.
    std::optional<std::uint64_t> max_datagram_frame_size;
    // draft-ietf-quic-ack-frequency, in microseconds; empty when the endpoint does not support ACK Frequency.
    std::optional<std::uint64_t> min_ack_delay;
    // draft-ietf-quic-reliable-stream-reset: the endpoint accepts RESET_STREAM_AT.
    bool reset_stream_at{};
    bool grease{}, disable_migration{};
    std::uint32_t chosen{};
    std::vector<std::uint32_t> versions;
    buffer encode() const;
    static parameters decode(bytes, bool from_server);
};
} // namespace pace::quic::wire
