#pragma once
#ifdef PACE_HAS_DNS
#include <cstdint>
#include <string>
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
    std::uint16_t preference;
    std::string exchange;
};

struct service_location
{
    std::uint16_t priority, weight, port;
    std::string target;
};

struct service_parameter
{
    std::uint16_t key;
    std::string value; ///< Binary SvcParamValue in network byte order (RFC 9460).
};

struct service_binding
{
    std::uint16_t priority;
    std::string target;
    std::vector<service_parameter> parameters;
};

/// Address and domain-name RDATA use presentation text. TXT retains individual binary strings.
struct record
{
    std::string owner;
    record_type type;
    std::uint32_t ttl;
    std::variant<std::string, std::vector<std::string>, mail_exchange, service_location, service_binding> data;
};

struct answer
{
    std::string canonical_name;
    std::vector<record> records;
};
} // namespace pace::dns
#endif
