#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace pace::proxy
{
/// Whether a numeric IPv4/IPv6 address falls in a CIDR block. Invalid input throws std::invalid_argument.
bool in_subnet(const std::string& host, std::string_view cidr);

struct address
{
    std::string host = "0.0.0.0";
    std::uint16_t port = 0;
    bool operator==(const address&) const = default;
};
enum class command : std::uint8_t
{
    connect = 1,
    bind,
    udp_associate
};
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
std::error_code make_error_code(reply value) noexcept;
reply to_reply(std::error_code error) noexcept;
enum class phase
{
    greeting,
    selection,
    credentials,
    auth_status,
    request,
    response,
    gss
};
/// Minimum prefix needed for the next decoding step, or total frame size once known.
/// Malformed fields throw std::system_error. Extra bytes belong to the next frame.
std::size_t frame_size(phase kind, std::span<const std::byte> wire);

struct credentials
{
    std::string username, password;
};

std::vector<std::byte> greeting(std::span<const std::byte> methods);
std::uint8_t select_method(std::span<const std::byte> offer, std::span<const std::byte> preference);
std::vector<std::byte> encode_credentials(const credentials& value);
credentials decode_credentials(std::span<const std::byte> wire);
std::vector<std::byte> encode_request(command cmd, const address& target);
std::vector<std::byte> encode_reply(reply status, const address& bound);

struct request
{
    command cmd = command::connect;
    address target;
};

struct response
{
    reply status = reply::failure;
    address bound;
};

request decode_request(std::span<const std::byte> wire);
response decode_reply(std::span<const std::byte> wire);

struct udp_fragment
{
    address target;
    std::uint8_t sequence{};
    std::span<const std::byte> data;
};

udp_fragment decode_udp(std::span<const std::byte> packet);
std::vector<std::vector<std::byte>> encode_udp(
    const address& target,
    std::span<const std::byte> data,
    std::size_t mtu = 65535
);

struct datagram
{
    address target;
    std::vector<std::byte> data;
};

/// One fragment queue per association and direction. Supply a monotonic clock for deterministic expiry.
class reassembler
{
public:
    using clock = std::chrono::steady_clock;
    explicit reassembler(std::size_t limit = 65535, std::chrono::seconds timeout = std::chrono::seconds(5));
    std::optional<datagram> push(const udp_fragment& fragment, clock::time_point now = clock::now());
    void expire(clock::time_point now = clock::now());

private:
    std::size_t limit_;
    std::chrono::seconds timeout_;
    std::optional<datagram> pending_;
    clock::time_point deadline_{};
    unsigned next_ = 1;
};
} // namespace pace::proxy
