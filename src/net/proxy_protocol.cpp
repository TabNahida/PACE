#include "net/proxy_protocol.hpp"

#include "net/socket_address.hpp"
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "runtime/owned_wait.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <system_error>

namespace pace
{
namespace
{
constexpr std::string_view signature{"\r\n\r\n\0\r\nQUIT\n", 12};
constexpr std::string_view text_prefix = "PROXY ";
constexpr std::size_t fixed_size = 16;
constexpr std::size_t text_limit = 107;

// An encoder argument PACE cannot encode.
[[noreturn]] void invalid_header()
{
    throw std::invalid_argument("invalid PROXY protocol header");
}

// Peer bytes that are not a valid header.
[[noreturn]] void malformed_header()
{
    throw std::system_error(std::make_error_code(std::errc::protocol_error), "invalid PROXY protocol header");
}

std::uint16_t read16(std::string_view bytes, std::size_t offset)
{
    return static_cast<std::uint16_t>(
        (static_cast<unsigned char>(bytes[offset]) << 8) | static_cast<unsigned char>(bytes[offset + 1])
    );
}

void write16(std::string& bytes, std::uint16_t value)
{
    bytes.push_back(static_cast<char>(value >> 8));
    bytes.push_back(static_cast<char>(value));
}

std::string_view ip_bytes(const net::socket_address& address)
{
    if (address.family() == address_family::ipv4)
    {
        return {reinterpret_cast<const char*>(&reinterpret_cast<const sockaddr_in*>(address.data())->sin_addr), 4};
    }
    return {reinterpret_cast<const char*>(&reinterpret_cast<const sockaddr_in6*>(address.data())->sin6_addr), 16};
}

tcp::endpoint binary_endpoint(std::string_view ip, std::uint16_t port)
{
    const auto family = ip.size() == 4 ? address_family::ipv4 : address_family::ipv6;
    char address[INET6_ADDRSTRLEN]{};
    if (!::inet_ntop(net::native_address_family(family), ip.data(), address, sizeof(address)))
    {
        malformed_header();
    }
    return {address, port, family};
}

tcp::endpoint text_endpoint(std::string_view host, std::string_view service, address_family family)
{
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(service.data(), service.data() + service.size(), port);
    if (error != std::errc{} || end != service.data() + service.size())
    {
        malformed_header();
    }
    try
    {
        const auto native = net::parse_socket_address(std::string(host), port, family);
        return net::socket_endpoint<tcp::endpoint>(native.data(), native.length);
    }
    catch (const std::invalid_argument&)
    {
        malformed_header();
    }
}

proxy_protocol::header parse_text(std::string_view line)
{
    proxy_protocol::header result{.format = proxy_protocol::version::v1};
    line.remove_prefix(text_prefix.size());
    std::array<std::string_view, 5> fields{};
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        const auto space = line.find(' ');
        fields[i] = line.substr(0, space);
        if (i == 0 && fields[i] == "UNKNOWN")
        {
            return result;
        }
        if (fields[i].empty() || (space == std::string_view::npos) != (i == fields.size() - 1))
        {
            malformed_header();
        }
        if (space != std::string_view::npos)
        {
            line.remove_prefix(space + 1);
        }
    }
    if (fields[0] != "TCP4" && fields[0] != "TCP6")
    {
        malformed_header();
    }
    const auto family = fields[0] == "TCP4" ? address_family::ipv4 : address_family::ipv6;
    result.source = text_endpoint(fields[1], fields[3], family);
    result.destination = text_endpoint(fields[2], fields[4], family);
    return result;
}

proxy_protocol::header parse_binary(std::string_view bytes)
{
    const auto family = static_cast<std::uint8_t>(bytes[13]);
    auto payload = bytes.substr(fixed_size);
    proxy_protocol::header result;
    if (bytes[12] == '\x20')
    {
        result.local = true;
        result.local_family = family;
        result.local_payload.assign(as_bytes(payload).begin(), as_bytes(payload).end());
        return result;
    }
    std::size_t width = 0;
    switch (family)
    {
        case 0x00:
            break;
        case 0x11:
            width = 4;
            break;
        case 0x21:
            width = 16;
            break;
        default:
            malformed_header();
    }
    if (width)
    {
        if (payload.size() < 2 * width + 4)
        {
            malformed_header();
        }
        result.source = binary_endpoint(payload.substr(0, width), read16(payload, 2 * width));
        result.destination = binary_endpoint(payload.substr(width, width), read16(payload, 2 * width + 2));
        payload.remove_prefix(2 * width + 4);
    }
    while (!payload.empty())
    {
        if (payload.size() < 3 || read16(payload, 1) > payload.size() - 3)
        {
            malformed_header();
        }
        const auto length = read16(payload, 1);
        const auto value = as_bytes(payload.substr(3, length));
        result.tlvs.push_back({static_cast<std::uint8_t>(payload[0]), {value.begin(), value.end()}});
        payload.remove_prefix(3 + length);
    }
    return result;
}

std::optional<proxy_protocol::parsed_header> parse_header(std::string_view bytes, std::size_t maximum)
{
    if (bytes.starts_with(text_prefix))
    {
        const auto end = bytes.find_first_of("\r\n");
        const auto limit = std::min(maximum, text_limit);
        if (end == std::string_view::npos)
        {
            if (bytes.size() >= limit)
            {
                malformed_header();
            }
            return {};
        }
        if (end + 2 > limit || bytes[end] != '\r')
        {
            malformed_header();
        }
        if (end + 1 == bytes.size())
        {
            return {};
        }
        if (bytes[end + 1] != '\n')
        {
            malformed_header();
        }
        return proxy_protocol::parsed_header{parse_text(bytes.substr(0, end)), end + 2};
    }
    if (bytes.starts_with(signature))
    {
        if (maximum < fixed_size || (bytes.size() > 12 && bytes[12] != '\x20' && bytes[12] != '\x21'))
        {
            malformed_header();
        }
        if (bytes.size() < fixed_size)
        {
            return {};
        }
        const auto size = fixed_size + read16(bytes, 14);
        if (size > maximum)
        {
            malformed_header();
        }
        if (bytes.size() < size)
        {
            return {};
        }
        return proxy_protocol::parsed_header{parse_binary(bytes.substr(0, size)), size};
    }
    if (bytes.size() >= maximum || (!text_prefix.starts_with(bytes) && !signature.starts_with(bytes)))
    {
        malformed_header();
    }
    return {};
}
} // namespace

namespace proxy_protocol
{
std::optional<parsed_header> parse(std::span<const std::byte> bytes, std::size_t maximum)
{
    return parse_header(as_string_view(bytes), maximum);
}

std::vector<std::byte> encode(const header& value)
{
    if (value.source.has_value() != value.destination.has_value()
        || (value.local && (value.source || !value.tlvs.empty())))
    {
        invalid_header();
    }
    const auto convert = [](const tcp::endpoint& endpoint)
    { return net::parse_socket_address(endpoint.address, endpoint.port, endpoint.family, endpoint.scope_id); };
    std::string payload;
    std::uint8_t family = value.local ? value.local_family : 0;
    if (value.source)
    {
        const auto source = convert(*value.source);
        const auto destination = convert(*value.destination);
        if (source.family() != destination.family())
        {
            invalid_header();
        }
        const bool v4 = source.family() == address_family::ipv4;
        if (value.format == version::v1)
        {
            const auto line = std::string(v4 ? "PROXY TCP4 " : "PROXY TCP6 ")
                              + net::socket_endpoint<tcp::endpoint>(source.data(), source.length).address + " "
                              + net::socket_endpoint<tcp::endpoint>(destination.data(), destination.length).address
                              + " " + std::to_string(value.source->port) + " " + std::to_string(value.destination->port)
                              + "\r\n";
            const auto encoded = as_bytes(line);
            return {encoded.begin(), encoded.end()};
        }
        family = v4 ? 0x11 : 0x21;
        payload.append(ip_bytes(source)).append(ip_bytes(destination));
        write16(payload, value.source->port);
        write16(payload, value.destination->port);
    }
    if (value.format == version::v1)
    {
        const auto unknown = as_bytes("PROXY UNKNOWN\r\n");
        return {unknown.begin(), unknown.end()};
    }
    if (value.local)
    {
        payload = as_string_view(value.local_payload);
    }
    for (const auto& field : value.tlvs)
    {
        if (field.value.size() > UINT16_MAX || 3 + field.value.size() > UINT16_MAX - payload.size())
        {
            invalid_header();
        }
        payload.push_back(static_cast<char>(field.type));
        write16(payload, static_cast<std::uint16_t>(field.value.size()));
        payload += as_string_view(field.value);
    }
    if (payload.size() > UINT16_MAX)
    {
        invalid_header();
    }
    std::string wire(signature);
    wire.push_back(value.local ? '\x20' : '\x21');
    wire.push_back(static_cast<char>(family));
    write16(wire, static_cast<std::uint16_t>(payload.size()));
    wire += payload;
    const auto encoded = as_bytes(wire);
    return {encoded.begin(), encoded.end()};
}

header forward(version format, tcp::endpoint source, tcp::endpoint destination, const header* previous)
{
    if (previous)
    {
        auto result = *previous;
        result.format = format;
        return result;
    }
    return {.format = format, .source = std::move(source), .destination = std::move(destination)};
}
} // namespace proxy_protocol

namespace detail
{
proxy_policy::proxy_policy(const tcp::proxy_protocol_options& options)
    : timeout(options.timeout)
    , maximum(options.max_header_bytes)
{
    if (options.trusted_sources.empty() || timeout.count() <= 0 || maximum < fixed_size
        || maximum > fixed_size + UINT16_MAX)
    {
        throw std::invalid_argument("invalid TCP PROXY protocol options");
    }
    for (const auto& cidr : options.trusted_sources)
    {
        const auto slash = cidr.find('/');
        const auto address = net::parse_socket_address(cidr.substr(0, slash), 0);
        const auto bytes = ip_bytes(address);
        auto prefix = static_cast<unsigned>(bytes.size() * 8);
        if (slash != std::string::npos)
        {
            const auto [end, error] = std::from_chars(cidr.data() + slash + 1, cidr.data() + cidr.size(), prefix);
            if (error != std::errc{} || end != cidr.data() + cidr.size() || prefix > bytes.size() * 8)
            {
                throw std::invalid_argument("invalid trusted PROXY network");
            }
        }
        network entry{address.family(), {}, prefix};
        std::memcpy(entry.bytes.data(), bytes.data(), bytes.size());
        trusted.push_back(entry);
    }
}

bool proxy_policy::trusts(const tcp::endpoint& peer) const
{
    const auto address = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
    const auto bytes = ip_bytes(address);
    const auto mapped = bytes.size() == 16 && bytes.starts_with(std::string_view("\0\0\0\0\0\0\0\0\0\0\xff\xff", 12));
    return std::ranges::any_of(
        trusted,
        [&](const network& entry)
        {
            auto ip = bytes;
            if (mapped && entry.family == address_family::ipv4)
            {
                ip.remove_prefix(12);
            }
            else if (entry.family != address.family())
            {
                return false;
            }
            const auto whole = entry.prefix / 8;
            const auto rest = entry.prefix % 8;
            return std::memcmp(entry.bytes.data(), ip.data(), whole) == 0
                   && (rest == 0 || ((entry.bytes[whole] ^ static_cast<unsigned char>(ip[whole])) >> (8 - rest)) == 0);
        }
    );
}
} // namespace detail

namespace net
{
namespace
{
task<std::size_t> receive_header_bytes(tcp::stream& stream, std::span<char> buffer, int flags = 0)
{
    auto& io = stream.context();
    for (;;)
    {
        if (const auto error = socket_state(io, stream.native_handle()))
        {
            throw std::system_error(error, "TCP PROXY header");
        }
        const auto count = ::recv(stream.native_handle(), buffer.data(), static_cast<int>(buffer.size()), flags);
        if (count > 0)
        {
            co_return static_cast<std::size_t>(count);
        }
        if (count == 0)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_reset), "EOF in TCP PROXY header");
        }
        const auto error = last_socket_error();
        if (interrupted(error))
        {
            continue;
        }
        if (!would_block(error))
        {
            throw std::system_error(socket_error_code(error), "read TCP PROXY header");
        }
        co_await owned_wait(io.wait_readable(stream.native_handle()));
    }
}

task<void> append_header_bytes(tcp::stream& stream, std::string& wire, std::size_t count)
{
    const auto offset = wire.size();
    wire.resize(offset + count);
    auto bytes = std::span(wire).subspan(offset);
    while (!bytes.empty())
    {
        bytes = bytes.subspan(co_await receive_header_bytes(stream, bytes));
    }
}
} // namespace

task<std::shared_ptr<const proxy_protocol::header>> read_proxy_header(tcp::stream& stream, const proxy_policy& policy)
{
    std::string wire;
    co_await append_header_bytes(stream, wire, 1);
    if (wire.front() == signature.front())
    {
        co_await append_header_bytes(stream, wire, fixed_size - 1);
        (void)parse_header(wire, policy.maximum);
        co_await append_header_bytes(stream, wire, read16(wire, 14));
    }
    else
    {
        const auto maximum = std::min(policy.maximum, text_limit);
        std::array<char, text_limit> peek{};
        while (!parse_header(wire, maximum))
        {
            // A TLS ClientHello or an HTTP request can share a packet with the end of the header.
            const auto count =
                co_await receive_header_bytes(stream, std::span(peek).first(maximum - wire.size()), MSG_PEEK);
            const auto chunk = std::string_view(peek.data(), count);
            const auto end = chunk.find('\n');
            co_await append_header_bytes(stream, wire, end == std::string_view::npos ? count : end + 1);
        }
    }
    auto result = parse_header(wire, policy.maximum);
    if (!result)
    {
        malformed_header();
    }
    co_return std::make_shared<proxy_protocol::header>(std::move(result->value));
}

} // namespace net
} // namespace pace
