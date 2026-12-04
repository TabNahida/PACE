#pragma once
#ifdef PACE_HAS_PROXY
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

namespace pace::proxy
{
/// Whether a numeric IPv4 or IPv6 address falls in a CIDR block, matching IPv4-mapped IPv6 against IPv4 blocks.
/// A `host` that is not a numeric address (a hostname) returns false. A malformed `cidr` throws
/// std::invalid_argument.
[[nodiscard]] bool in_subnet(std::string_view host, std::string_view cidr);

/// A SOCKS destination or bound address: an IPv4 or unbracketed IPv6 literal, or an ASCII hostname, and a port.
/// An empty host is encoded as the IPv4 wildcard 0.0.0.0.
struct address
{
    std::string host{};
    std::uint16_t port = 0;
    bool operator==(const address&) const = default;
};

enum class command : std::uint8_t
{
    connect = 1,
    bind,
    udp_associate
};

/// SOCKS5 reply codes, in wire order. `std::error_code error = reply::denied;` converts through make_error_code.
enum class reply : std::uint8_t
{
    success,
    failure,
    denied,
    network_unreachable,
    host_unreachable,
    connection_refused,
    ttl_expired,
    command_unsupported,
    address_unsupported
};

/// Maps a reply to the generic code with the same meaning: success to no error, then io_error, permission_denied,
/// network_unreachable, host_unreachable, connection_refused, timed_out, operation_not_supported and
/// address_family_not_supported. An unknown value maps to protocol_error.
[[nodiscard]] std::error_code make_error_code(reply value) noexcept;
/// The reply for an error: the inverse of make_error_code, DNS failures as host_unreachable,
/// operation_not_permitted as denied, anything else as failure.
[[nodiscard]] reply to_reply(std::error_code error) noexcept;

/// RFC 1929 username and password, each 1 to 255 bytes on the wire. Both travel in cleartext.
struct credentials
{
    std::string username{}, password{};
};

/// A complete UDP datagram and its SOCKS destination or source.
struct datagram
{
    address target{};
    std::vector<std::byte> data{};
};

/// The SOCKS5 wire format (RFC 1928, RFC 1929, RFC 1961) as pure functions over bytes, for tools and custom relays.
/// The client and server in this module use it; most applications never need it. Peer input that is malformed
/// throws std::system_error (std::errc::protocol_error, or the mapped reply code); invalid arguments throw
/// std::invalid_argument.
namespace socks5::wire
{
/// Which message a frame is.
enum class phase
{
    greeting,    ///< Client method offer.
    selection,   ///< Server method choice.
    credentials, ///< RFC 1929 username and password.
    auth_status, ///< RFC 1929 result.
    request,     ///< Client command.
    response,    ///< Server reply.
    gss          ///< RFC 1961 GSS-API message.
};

/// The minimum prefix needed for the next decoding step, or the total frame size once known. Does not consume
/// input; extra bytes belong to the next frame. Malformed fields throw std::system_error.
[[nodiscard]] std::size_t frame_size(phase kind, std::span<const std::byte> wire);

/// A greeting offering `methods` (1 to 255 method IDs, none 255).
[[nodiscard]] std::vector<std::byte> greeting(std::span<const std::byte> methods);
/// The first method of `preference` that the greeting `offer` contains, or 255 when none is.
[[nodiscard]] std::uint8_t select_method(std::span<const std::byte> offer, std::span<const std::byte> preference);
[[nodiscard]] std::vector<std::byte> encode_credentials(const credentials& value);
[[nodiscard]] credentials decode_credentials(std::span<const std::byte> wire);

/// A decoded command.
struct request_frame
{
    command cmd = command::connect;
    address target{};
};

/// A decoded reply.
struct reply_frame
{
    reply status = reply::failure;
    address bound{};
};

[[nodiscard]] std::vector<std::byte> encode_request(command cmd, const address& target);
[[nodiscard]] std::vector<std::byte> encode_reply(reply status, const address& bound);
[[nodiscard]] request_frame decode_request(std::span<const std::byte> wire);
[[nodiscard]] reply_frame decode_reply(std::span<const std::byte> wire);

/// One UDP relay packet. `data` borrows from the packet passed to decode_udp.
struct udp_fragment
{
    address target{};
    std::uint8_t sequence{};
    std::span<const std::byte> data{};
};

/// Decodes a UDP relay packet of at most 65,535 bytes. The fragment borrows `packet`.
[[nodiscard]] udp_fragment decode_udp(std::span<const std::byte> packet);
/// Encodes `data` for `target` as one packet, or as at most 127 fragments of at most `mtu` bytes. An `mtu` that
/// cannot hold the header or exceeds 65,535 throws std::invalid_argument; data that does not fit throws
/// std::system_error with std::errc::message_size.
[[nodiscard]] std::vector<std::vector<std::byte>> encode_udp(
    const address& target,
    std::span<const std::byte> data,
    std::size_t mtu = 65535
);

/// Reassembles fragmented UDP datagrams: one queue per association and direction. A gap, a changed destination, an
/// expired deadline or a datagram above `limit` discards the queue. Supply a monotonic clock for deterministic
/// expiry. `limit` is at most 65,535 and `timeout` in [5 s, 24 h] (std::invalid_argument otherwise).
class reassembler
{
public:
    using clock = std::chrono::steady_clock;
    explicit reassembler(std::size_t limit = 65535, std::chrono::seconds timeout = std::chrono::seconds(5));
    /// The completed datagram, owned, or nothing while the sequence is incomplete or after a discard.
    [[nodiscard]] std::optional<datagram> push(const udp_fragment& fragment, clock::time_point now = clock::now());
    void expire(clock::time_point now = clock::now());

private:
    std::size_t limit_;
    std::chrono::seconds timeout_;
    std::optional<datagram> pending_;
    clock::time_point deadline_{};
    unsigned next_ = 1;
};
} // namespace socks5::wire
} // namespace pace::proxy

template <>
struct std::is_error_code_enum<pace::proxy::reply> : std::true_type
{
};
#endif
