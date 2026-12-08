#pragma once

#include <pace/proxy/ip.hpp>
#include "http/capsule.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The CONNECT-IP wire format (RFC 9484): its capsules, and what a tunnel reads from and writes into IP headers.
namespace pace::proxy::ip_wire
{
inline constexpr std::uint64_t address_assign = 1;
inline constexpr std::uint64_t address_request = 2;
inline constexpr std::uint64_t route_advertisement = 3;
inline constexpr std::uint8_t icmp = 1;
inline constexpr std::uint8_t icmpv6 = 58;
// The IPv6 minimum link MTU, which a tunnel over QUIC DATAGRAM frames must carry (section 7.2).
inline constexpr std::size_t minimum_mtu = 1280;
// Entries one ADDRESS_ASSIGN, ADDRESS_REQUEST or ROUTE_ADVERTISEMENT capsule may carry; more aborts the tunnel.
inline constexpr std::size_t max_entries = 256;

inline bool capsule(std::uint64_t type) noexcept
{
    return type <= route_advertisement;
}

inline std::size_t address_size(std::uint8_t version) noexcept
{
    return version == 4 ? 4 : 16;
}

inline bool valid_version(std::uint8_t version) noexcept
{
    return version == 4 || version == 6;
}

// Whether the bits of `address` after the first `length` are zero (for IPv4 also the unused twelve bytes).
inline bool host_bits_zero(const std::array<std::uint8_t, 16>& address, unsigned length) noexcept
{
    for (std::size_t bit = length; bit < 128; ++bit)
    {
        if (address[bit / 8] & (0x80U >> (bit % 8)))
        {
            return false;
        }
    }
    return true;
}

inline bool valid_prefix(const ip_prefix& prefix) noexcept
{
    return valid_version(prefix.version) && prefix.length <= address_size(prefix.version) * 8
           && host_bits_zero(prefix.address, prefix.length);
}

inline bool all_zero(const ip_prefix& prefix) noexcept
{
    return std::ranges::all_of(prefix.address, [](std::uint8_t byte) { return byte == 0; });
}

// The answer to a request the sender rejects (section 4.7.1).
inline bool rejection(const ip_prefix& prefix) noexcept
{
    return all_zero(prefix) && prefix.length == address_size(prefix.version) * 8;
}

inline int compare(const std::array<std::uint8_t, 16>& a, const std::array<std::uint8_t, 16>& b) noexcept
{
    const auto order = a <=> b;
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

inline bool valid_route(const ip_route& route) noexcept
{
    if (!valid_version(route.version) || compare(route.start, route.end) > 0)
    {
        return false;
    }
    const auto size = address_size(route.version);
    for (std::size_t i = size; i < 16; ++i)
    {
        if (route.start[i] || route.end[i])
        {
            return false;
        }
    }
    return true;
}

// Section 4.7.3: ordered by version, then protocol, then start, without overlap for one protocol; and a route for
// every protocol does not overlap a protocol-specific one.
inline bool ordered_routes(const std::vector<ip_route>& routes)
{
    for (std::size_t i = 1; i < routes.size(); ++i)
    {
        const auto& a = routes[i - 1];
        const auto& b = routes[i];
        if (a.version != b.version)
        {
            if (a.version > b.version)
            {
                return false;
            }
            continue;
        }
        if (a.protocol != b.protocol)
        {
            if (a.protocol > b.protocol)
            {
                return false;
            }
            continue;
        }
        if (compare(a.end, b.start) >= 0)
        {
            return false;
        }
    }
    for (const auto& specific : routes)
    {
        if (!specific.protocol)
        {
            continue;
        }
        // The all-protocol ranges of the version are sorted and disjoint: find the last one starting at or before
        // the end of `specific`.
        const auto first = std::ranges::find_if(
            routes,
            [&](const ip_route& route) { return route.version == specific.version && route.protocol == 0; }
        );
        auto last = first;
        while (last != routes.end() && last->version == specific.version && last->protocol == 0)
        {
            ++last;
        }
        const auto after = std::upper_bound(
            first,
            last,
            specific.end,
            [](const std::array<std::uint8_t, 16>& value, const ip_route& route)
            { return compare(value, route.start) < 0; }
        );
        if (after != first && compare(std::prev(after)->end, specific.start) >= 0)
        {
            return false;
        }
    }
    return true;
}

inline void sort_routes(std::vector<ip_route>& routes)
{
    std::ranges::sort(
        routes,
        [](const ip_route& a, const ip_route& b)
        {
            if (a.version != b.version)
            {
                return a.version < b.version;
            }
            if (a.protocol != b.protocol)
            {
                return a.protocol < b.protocol;
            }
            return compare(a.start, b.start) < 0;
        }
    );
}

namespace detail
{
inline void put_prefix(std::string& out, std::uint64_t id, const ip_prefix& prefix)
{
    http::append_varint(out, id);
    out.push_back(static_cast<char>(prefix.version));
    out.append(reinterpret_cast<const char*>(prefix.address.data()), address_size(prefix.version));
    out.push_back(static_cast<char>(prefix.length));
}

inline std::optional<std::uint8_t> take_byte(std::string_view& input)
{
    if (input.empty())
    {
        return std::nullopt;
    }
    const auto value = static_cast<std::uint8_t>(input.front());
    input.remove_prefix(1);
    return value;
}

inline bool take_address(std::string_view& input, std::uint8_t version, std::array<std::uint8_t, 16>& address)
{
    const auto size = address_size(version);
    if (input.size() < size)
    {
        return false;
    }
    address = {};
    std::copy_n(input.begin(), size, reinterpret_cast<char*>(address.data()));
    input.remove_prefix(size);
    return true;
}

// One Assigned or Requested Address: Request ID, IP Version, IP Address, IP Prefix Length.
inline std::optional<std::pair<std::uint64_t, ip_prefix>> take_prefix(std::string_view& input)
{
    const auto id = http::take_varint(input);
    const auto version = take_byte(input);
    if (!id || !version || !valid_version(*version))
    {
        return std::nullopt;
    }
    ip_prefix prefix{.version = *version};
    const auto length = take_address(input, *version, prefix.address) ? take_byte(input) : std::nullopt;
    if (!length)
    {
        return std::nullopt;
    }
    prefix.length = *length;
    if (!valid_prefix(prefix))
    {
        return std::nullopt;
    }
    return std::pair{*id, prefix};
}
} // namespace detail

// Empty when malformed: truncated, a version other than 4 or 6, a prefix longer than the address, or address bits
// beyond the prefix that are not zero (section 4.7.1); or more than max_entries entries.
inline std::optional<std::vector<ip_assignment>> parse_assign(std::string_view value)
{
    std::vector<ip_assignment> entries;
    while (!value.empty())
    {
        auto entry = detail::take_prefix(value);
        if (!entry || entries.size() == max_entries)
        {
            return std::nullopt;
        }
        entries.push_back({entry->first, entry->second});
    }
    return entries;
}

// Also empty for an empty list, a Request ID of 0, or one ID twice (section 4.7.2).
inline std::optional<std::vector<ip_address_request>> parse_request(std::string_view value)
{
    std::vector<ip_address_request> entries;
    std::set<std::uint64_t> ids;
    while (!value.empty())
    {
        auto entry = detail::take_prefix(value);
        if (!entry || !entry->first || !ids.insert(entry->first).second || entries.size() == max_entries)
        {
            return std::nullopt;
        }
        entries.push_back({entry->first, entry->second});
    }
    if (entries.empty())
    {
        return std::nullopt;
    }
    return entries;
}

// Empty when malformed, when a range starts after it ends, or when the ranges break the ordering rules.
inline std::optional<std::vector<ip_route>> parse_routes(std::string_view value)
{
    std::vector<ip_route> routes;
    while (!value.empty())
    {
        const auto version = detail::take_byte(value);
        if (!version || !valid_version(*version) || routes.size() == max_entries)
        {
            return std::nullopt;
        }
        ip_route route{.version = *version};
        if (!detail::take_address(value, *version, route.start) || !detail::take_address(value, *version, route.end))
        {
            return std::nullopt;
        }
        const auto protocol = detail::take_byte(value);
        if (!protocol)
        {
            return std::nullopt;
        }
        route.protocol = *protocol;
        if (!valid_route(route))
        {
            return std::nullopt;
        }
        routes.push_back(route);
    }
    if (!ordered_routes(routes))
    {
        return std::nullopt;
    }
    return routes;
}

inline std::string encode_assign(const std::vector<ip_assignment>& entries)
{
    std::string value;
    for (const auto& entry : entries)
    {
        detail::put_prefix(value, entry.request_id, entry.prefix);
    }
    return value;
}

inline std::string encode_request(const std::vector<ip_address_request>& entries)
{
    std::string value;
    for (const auto& entry : entries)
    {
        detail::put_prefix(value, entry.request_id, entry.prefix);
    }
    return value;
}

inline std::string encode_routes(const std::vector<ip_route>& routes)
{
    std::string value;
    for (const auto& route : routes)
    {
        const auto size = address_size(route.version);
        value.push_back(static_cast<char>(route.version));
        value.append(reinterpret_cast<const char*>(route.start.data()), size);
        value.append(reinterpret_cast<const char*>(route.end.data()), size);
        value.push_back(static_cast<char>(route.protocol));
    }
    return value;
}

// What a tunnel reads from an IP packet.
struct packet_info
{
    std::uint8_t version = 0;
    std::array<std::uint8_t, 16> source{}, destination{};
    // The upper-layer protocol after IPv6 extension headers.
    std::uint8_t protocol = 0;
    // An ICMP or ICMPv6 error message, to which no ICMP error is sent back.
    bool icmp_error = false;
    // A fragment after the first, whose upper-layer header is not in this packet.
    bool later_fragment = false;
};

inline std::uint16_t read16(std::span<const std::uint8_t> bytes, std::size_t at) noexcept
{
    return static_cast<std::uint16_t>((bytes[at] << 8) | bytes[at + 1]);
}

// The Internet checksum of `bytes`, continuing from `sum`.
inline std::uint32_t checksum_add(std::uint32_t sum, std::span<const std::uint8_t> bytes) noexcept
{
    for (std::size_t i = 0; i + 1 < bytes.size(); i += 2)
    {
        sum += read16(bytes, i);
    }
    if (bytes.size() % 2)
    {
        sum += static_cast<std::uint32_t>(bytes.back()) << 8;
    }
    return sum;
}

inline std::uint16_t checksum_finish(std::uint32_t sum) noexcept
{
    while (sum >> 16)
    {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return static_cast<std::uint16_t>(~sum & 0xffff);
}

// Empty for anything that is not one whole, well-formed IPv4 or IPv6 packet: the length fields must match the
// datagram, an IPv4 header checksum must hold, and IPv6 extension headers must be complete.
inline std::optional<packet_info> parse_packet(std::span<const std::byte> packet)
{
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(packet.data()), packet.size());
    if (bytes.empty())
    {
        return std::nullopt;
    }
    packet_info info;
    info.version = bytes[0] >> 4;
    if (info.version == 4)
    {
        const std::size_t header = std::size_t{bytes[0] & 0x0fU} * 4;
        if (bytes.size() < 20 || header < 20 || header > bytes.size() || read16(bytes, 2) != bytes.size()
            || checksum_finish(checksum_add(0, bytes.first(header))) != 0)
        {
            return std::nullopt;
        }
        std::copy_n(bytes.begin() + 12, 4, info.source.begin());
        std::copy_n(bytes.begin() + 16, 4, info.destination.begin());
        info.protocol = bytes[9];
        info.later_fragment = (read16(bytes, 6) & 0x1fffU) != 0;
        if (info.protocol == icmp && !info.later_fragment && bytes.size() > header)
        {
            const auto type = bytes[header];
            info.icmp_error = type == 3 || type == 4 || type == 5 || type == 11 || type == 12;
        }
        return info;
    }
    if (info.version != 6 || bytes.size() < 40 || read16(bytes, 4) + 40U != bytes.size())
    {
        return std::nullopt;
    }
    std::copy_n(bytes.begin() + 8, 16, info.source.begin());
    std::copy_n(bytes.begin() + 24, 16, info.destination.begin());
    auto next = bytes[6];
    std::size_t offset = 40;
    for (unsigned count = 0;; ++count)
    {
        if (count == 16)
        {
            return std::nullopt;
        }
        if (next == 0 || next == 43 || next == 60)
        {
            if (offset + 8 > bytes.size())
            {
                return std::nullopt;
            }
            const auto length = (bytes[offset + 1] + 1U) * 8U;
            next = bytes[offset];
            offset += length;
        }
        else if (next == 51)
        {
            if (offset + 8 > bytes.size())
            {
                return std::nullopt;
            }
            const auto length = (bytes[offset + 1] + 2U) * 4U;
            next = bytes[offset];
            offset += length;
        }
        else if (next == 44)
        {
            if (offset + 8 > bytes.size())
            {
                return std::nullopt;
            }
            info.later_fragment = (read16(bytes, offset + 2) & 0xfff8U) != 0;
            next = bytes[offset];
            offset += 8;
            if (info.later_fragment)
            {
                break;
            }
        }
        else
        {
            break;
        }
        if (offset > bytes.size())
        {
            return std::nullopt;
        }
    }
    info.protocol = next;
    if (next == icmpv6 && !info.later_fragment && offset < bytes.size())
    {
        info.icmp_error = bytes[offset] < 128;
    }
    return info;
}

// Whether the address may be answered with ICMP: not unspecified, multicast, or IPv4 limited broadcast.
inline bool unicast(std::uint8_t version, const std::array<std::uint8_t, 16>& address) noexcept
{
    const auto size = address_size(version);
    const bool zero = std::all_of(
        address.begin(),
        address.begin() + static_cast<std::ptrdiff_t>(size),
        [](auto b) { return b == 0; }
    );
    if (zero)
    {
        return false;
    }
    if (version == 4)
    {
        const bool broadcast =
            std::all_of(address.begin(), address.begin() + 4, [](std::uint8_t b) { return b == 0xff; });
        return address[0] < 224 && !broadcast;
    }
    return address[0] != 0xff;
}

// ICMP Destination Unreachable (`code`), or Packet Too Big with `mtu` when it is set, about `invoking`, from
// `source` to the invoking packet's source. The quoted part keeps the reply within the IPv4 576-byte or IPv6
// 1280-byte minimum.
inline std::vector<std::byte> icmp_error(
    const packet_info& info,
    std::span<const std::byte> invoking,
    const std::array<std::uint8_t, 16>& source,
    std::uint8_t code,
    std::optional<std::uint32_t> mtu = std::nullopt
)
{
    const bool v4 = info.version == 4;
    const std::size_t header = v4 ? 20 : 40;
    const std::size_t quoted = std::min(invoking.size(), (v4 ? 576U : 1280U) - header - 8);
    const std::size_t total = header + 8 + quoted;
    std::vector<std::uint8_t> out(total);
    std::uint8_t* icmp_header = out.data() + header;
    if (v4)
    {
        out[0] = 0x45;
        out[2] = static_cast<std::uint8_t>(total >> 8);
        out[3] = static_cast<std::uint8_t>(total);
        out[8] = 64;
        out[9] = icmp;
        std::copy_n(source.begin(), 4, out.begin() + 12);
        std::copy_n(info.source.begin(), 4, out.begin() + 16);
        const auto sum = checksum_finish(checksum_add(0, std::span(out).first(20)));
        out[10] = static_cast<std::uint8_t>(sum >> 8);
        out[11] = static_cast<std::uint8_t>(sum);
        icmp_header[0] = 3;
        icmp_header[1] = mtu ? 4 : code;
        if (mtu)
        {
            icmp_header[6] = static_cast<std::uint8_t>(*mtu >> 8);
            icmp_header[7] = static_cast<std::uint8_t>(*mtu);
        }
    }
    else
    {
        const auto payload = total - 40;
        out[0] = 0x60;
        out[4] = static_cast<std::uint8_t>(payload >> 8);
        out[5] = static_cast<std::uint8_t>(payload);
        out[6] = icmpv6;
        out[7] = 64;
        std::copy_n(source.begin(), 16, out.begin() + 8);
        std::copy_n(info.source.begin(), 16, out.begin() + 24);
        icmp_header[0] = mtu ? 2 : 1;
        icmp_header[1] = mtu ? 0 : code;
        if (mtu)
        {
            for (int i = 0; i < 4; ++i)
            {
                icmp_header[4 + i] = static_cast<std::uint8_t>(*mtu >> (24 - 8 * i));
            }
        }
    }
    std::copy_n(reinterpret_cast<const std::uint8_t*>(invoking.data()), quoted, icmp_header + 8);
    std::uint32_t sum = 0;
    if (!v4)
    {
        // The ICMPv6 pseudo-header: source, destination, upper-layer length and next header.
        sum = checksum_add(sum, std::span(out).subspan(8, 32));
        sum += static_cast<std::uint32_t>(total - 40);
        sum += icmpv6;
    }
    sum = checksum_add(sum, std::span(out).subspan(header));
    const auto value = checksum_finish(sum);
    icmp_header[2] = static_cast<std::uint8_t>(value >> 8);
    icmp_header[3] = static_cast<std::uint8_t>(value);
    std::vector<std::byte> result(out.size());
    std::copy_n(reinterpret_cast<const std::byte*>(out.data()), out.size(), result.data());
    return result;
}
} // namespace pace::proxy::ip_wire
