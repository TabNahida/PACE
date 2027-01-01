#include <pace/net/address.hpp>
#include "net/socket_address.hpp"
#include "net/socket_ops.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>

namespace pace::net
{
namespace
{
// Parse the unambiguous dotted-decimal form directly from the view.
// Leave other spellings, including IPv6 with an IPv4 tail, to inet_pton.
bool dotted_decimal(std::string_view text, std::array<std::uint8_t, 4>& octets) noexcept
{
    const auto* p = text.data();
    const auto* end = p + text.size();
    for (auto& octet : octets)
    {
        if (p != text.data())
        {
            if (p == end || *p != '.')
            {
                return false;
            }
            ++p;
        }
        if (p == end || *p < '0' || *p > '9')
        {
            return false;
        }
        auto value = static_cast<unsigned>(*p++ - '0');
        if (value && p != end && *p >= '0' && *p <= '9')
        {
            value = value * 10 + static_cast<unsigned>(*p++ - '0');
            if (p != end && *p >= '0' && *p <= '9')
            {
                value = value * 10 + static_cast<unsigned>(*p++ - '0');
                if (value > 255)
                {
                    return false;
                }
            }
        }
        octet = static_cast<std::uint8_t>(value);
    }
    return p == end;
}

bool decimal(std::string_view text, unsigned& value)
{
    if (text.empty())
    {
        return false;
    }
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool hostname(std::string_view text)
{
    if (text.ends_with('.'))
    {
        text.remove_suffix(1);
    }
    if (text.empty() || text.size() > 253 || text.ends_with('.'))
    {
        return false;
    }
    bool numeric = true;
    while (!text.empty())
    {
        auto dot = text.find('.');
        const auto label = text.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
        {
            return false;
        }
        for (char c : label)
        {
            if (c >= '0' && c <= '9')
            {
                continue;
            }
            if ((c < 'A' || c > 'Z') && (c < 'a' || c > 'z') && c != '-')
            {
                return false;
            }
            numeric = false;
        }
        if (dot == std::string_view::npos)
        {
            break;
        }
        text.remove_prefix(dot + 1);
    }
    return !numeric;
}
} // namespace

std::optional<ip_address> ip_address::parse(std::string_view text)
{
    std::array<std::uint8_t, 4> octets{};
    if (text.size() >= 7 && text.size() <= 15 && dotted_decimal(text, octets))
    {
        initialize_sockets();
        ip_address address;
        std::copy(octets.begin(), octets.end(), address.bytes_.begin());
        return address;
    }
    if (text.empty() || text.size() >= INET6_ADDRSTRLEN || text.find('\0') != std::string_view::npos
        || text.find('%') != std::string_view::npos)
    {
        return std::nullopt;
    }
    initialize_sockets();
    ip_address result;
    if (text.find(':') != std::string_view::npos)
    {
        result.family_ = address_family::ipv6;
    }
    std::array<char, INET6_ADDRSTRLEN> buffer{};
    std::copy(text.begin(), text.end(), buffer.begin());
    if (::inet_pton(native_address_family(result.family_), buffer.data(), result.bytes_.data()) != 1)
    {
        return std::nullopt;
    }
    return result;
}

std::optional<ip_address> ip_address::from_bytes(std::span<const std::uint8_t> bytes) noexcept
{
    return from_bytes(std::as_bytes(bytes));
}

std::optional<ip_address> ip_address::from_bytes(std::span<const std::byte> bytes) noexcept
{
    if (bytes.size() != 4 && bytes.size() != 16)
    {
        return std::nullopt;
    }
    ip_address result;
    result.family_ = bytes.size() == 4 ? address_family::ipv4 : address_family::ipv6;
    std::memcpy(result.bytes_.data(), bytes.data(), bytes.size());
    return result;
}

std::string ip_address::to_string() const
{
    initialize_sockets();
    std::array<char, INET6_ADDRSTRLEN> buffer{};
    if (!::inet_ntop(native_address_family(family_), bytes_.data(), buffer.data(), sizeof(buffer)))
    {
        throw_socket_error("inet_ntop");
    }
    return buffer.data();
}

ip_address ip_address::unmapped() const noexcept
{
    if (family_ != address_family::ipv6 || bytes_[10] != 255 || bytes_[11] != 255
        || !std::all_of(bytes_.begin(), bytes_.begin() + 10, [](auto octet) { return octet == 0; }))
    {
        return *this;
    }
    ip_address result;
    std::copy_n(bytes_.begin() + 12, 4, result.bytes_.begin());
    return result;
}

std::optional<ip_prefix> ip_prefix::parse(std::string_view text)
{
    const auto slash = text.find('/');
    if (slash == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto address = ip_address::parse(text.substr(0, slash));
    ip_prefix result;
    if (!address || !decimal(text.substr(slash + 1), result.length_) || result.length_ > address->bytes().size() * 8)
    {
        return std::nullopt;
    }
    result.address_ = *address;
    return result;
}

ip_address ip_prefix::network() const noexcept
{
    auto result = address_;
    auto* first = result.bytes_.data() + length_ / 8;
    if (length_ % 8)
    {
        *first++ &= static_cast<std::uint8_t>(0xffU << (8 - length_ % 8));
    }
    std::fill(first, result.bytes_.data() + result.bytes_.size(), 0);
    return result;
}

bool ip_prefix::contains(const ip_address& candidate) const noexcept
{
    if (address_.family() != candidate.family())
    {
        return false;
    }
    const auto count = length_ / 8;
    if (!std::equal(address_.bytes_.begin(), address_.bytes_.begin() + count, candidate.bytes_.begin()))
    {
        return false;
    }
    return length_ % 8 == 0 || ((address_.bytes_[count] ^ candidate.bytes_[count]) >> (8 - length_ % 8)) == 0;
}

std::string ip_prefix::to_string() const
{
    return address_.to_string() + "/" + std::to_string(length_);
}

std::optional<host_port> host_port::parse(std::string_view text, port_policy policy)
{
    const auto colon = text.rfind(':');
    unsigned value = 0;
    if (colon == std::string_view::npos || !decimal(text.substr(colon + 1), value) || value > 65535
        || (value == 0 && policy != port_policy::allow_zero))
    {
        return std::nullopt;
    }
    auto name = text.substr(0, colon);
    if (name.starts_with('[') && name.ends_with(']'))
    {
        name = name.substr(1, name.size() - 2);
        auto ip = ip_address::parse(name);
        if (!ip || ip->family() != address_family::ipv6)
        {
            return std::nullopt;
        }
    }
    else if (!hostname(name))
    {
        auto ip = ip_address::parse(name);
        if (!ip || ip->family() != address_family::ipv4)
        {
            return std::nullopt;
        }
    }
    return host_port{std::string(name), static_cast<std::uint16_t>(value)};
}

std::string host_port::to_string() const
{
    return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + std::to_string(port);
}
} // namespace pace::net
