#pragma once
#ifdef PACE_HAS_DNS
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pace::dns
{
enum class record_type : std::uint16_t
{
    a = 1,
    cname = 5,
    ptr = 12,
    mx = 15,
    txt = 16,
    aaaa = 28,
    srv = 33,
    svcb = 64,
    https = 65
};

struct mail_exchange
{
    std::uint16_t preference{};
    std::string exchange{};
};

struct service_location
{
    std::uint16_t priority{}, weight{}, port{};
    std::string target{};
};

struct service_parameter
{
    std::uint16_t key{};
    std::vector<std::byte> value{}; ///< Binary SvcParamValue in network byte order (RFC 9460).
};

struct service_binding
{
    std::uint16_t priority{};
    std::string target{};
    std::vector<service_parameter> parameters{};

    /// The advertised ALPN IDs, in preference order. Empty when absent.
    [[nodiscard]] std::vector<std::string> alpn() const;
    /// The advertised port. Empty when absent.
    [[nodiscard]] std::optional<std::uint16_t> port() const;
    /// Numeric IPv4 and IPv6 addresses in wire order. Empty when absent.
    [[nodiscard]] std::vector<std::string> ipv4hint() const;
    [[nodiscard]] std::vector<std::string> ipv6hint() const;
    /// The binary ECHConfigList including its length prefix. Borrows from this record.
    [[nodiscard]] std::optional<std::span<const std::byte>> ech() const;
};

/// Address and domain-name RDATA use presentation text. TXT retains its character-strings as binary bytes.
struct record
{
    std::string owner{};
    record_type type = record_type::a;
    /// Time to live; on a cache hit, the remaining lifetime bounded by resolver_options::max_ttl.
    std::chrono::seconds ttl{};
    std::variant<std::string, std::vector<std::vector<std::byte>>, mail_exchange, service_location, service_binding>
        data{};

    /// Accessors borrow the matching RDATA or return nullptr for another record type.
    [[nodiscard]] const std::string* as_address() const noexcept
    {
        return type == record_type::a || type == record_type::aaaa ? std::get_if<std::string>(&data) : nullptr;
    }

    [[nodiscard]] const std::string* as_name() const noexcept
    {
        return type == record_type::cname || type == record_type::ptr ? std::get_if<std::string>(&data) : nullptr;
    }

    [[nodiscard]] const std::vector<std::vector<std::byte>>* as_txt() const noexcept
    {
        return type == record_type::txt ? std::get_if<std::vector<std::vector<std::byte>>>(&data) : nullptr;
    }

    [[nodiscard]] const mail_exchange* as_mx() const noexcept
    {
        return type == record_type::mx ? std::get_if<mail_exchange>(&data) : nullptr;
    }

    [[nodiscard]] const service_location* as_srv() const noexcept
    {
        return type == record_type::srv ? std::get_if<service_location>(&data) : nullptr;
    }

    [[nodiscard]] const service_binding* as_service_binding() const noexcept
    {
        return type == record_type::https || type == record_type::svcb ? std::get_if<service_binding>(&data) : nullptr;
    }
};

struct answer
{
    std::string canonical_name{};
    std::vector<record> records{};
};
} // namespace pace::dns
#endif
