#pragma once

#include <pace/net/ip.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pace::net
{
/// Numeric address in network byte order. No brackets, zone suffix, DNS or implicit unmapping.
class ip_address
{
public:
    [[nodiscard]] static std::optional<ip_address> parse(std::string_view text);
    /// Copy exactly four (IPv4) or sixteen (IPv6) network-order octets. Other lengths return nullopt.
    [[nodiscard]] static std::optional<ip_address> from_bytes(std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] static std::optional<ip_address> from_bytes(std::span<const std::byte> bytes) noexcept;
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] address_family family() const noexcept
    {
        return family_;
    }

    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept
    {
        return {bytes_.data(), family_ == address_family::ipv4 ? 4U : 16U};
    }

    /// Convert only ::ffff:0:0/96 to IPv4. All other addresses retain their family.
    [[nodiscard]] ip_address unmapped() const noexcept;
    friend bool operator==(const ip_address&, const ip_address&) = default;

private:
    friend class ip_prefix;
    address_family family_ = address_family::ipv4;
    std::array<std::uint8_t, 16> bytes_{};
};

/// Retains the input host bits. network() returns the masked address.
class ip_prefix
{
public:
    [[nodiscard]] static std::optional<ip_prefix> parse(std::string_view text);

    [[nodiscard]] ip_address address() const noexcept
    {
        return address_;
    }

    [[nodiscard]] unsigned length() const noexcept
    {
        return length_;
    }

    [[nodiscard]] ip_address network() const noexcept;
    [[nodiscard]] bool contains(const ip_address& candidate) const noexcept;
    [[nodiscard]] std::string to_string() const;

private:
    ip_address address_;
    unsigned length_ = 0;
};

enum class port_policy
{
    nonzero,
    allow_zero
};

/// Unresolved host and decimal port. IPv6 requires brackets on input and is stored without them.
struct host_port
{
    std::string host;
    std::uint16_t port = 0;
    [[nodiscard]] static std::optional<host_port> parse(
        std::string_view text,
        port_policy policy = port_policy::nonzero
    );
    [[nodiscard]] std::string to_string() const;
};
} // namespace pace::net
