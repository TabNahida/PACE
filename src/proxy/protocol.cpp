#include <pace/dns/resolver.hpp>
#include <pace/net/buffer.hpp>
#include <pace/proxy/protocol.hpp>
#include "proxy/endpoints.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <stdexcept>
#include <utility>

namespace pace::proxy
{
using namespace socks5::wire;

namespace
{
constexpr std::array errors{
    std::errc{},
    std::errc::io_error,
    std::errc::permission_denied,
    std::errc::network_unreachable,
    std::errc::host_unreachable,
    std::errc::connection_refused,
    std::errc::timed_out,
    std::errc::operation_not_supported,
    std::errc::address_family_not_supported
};

[[noreturn]] void malformed()
{
    throw std::system_error(std::make_error_code(std::errc::protocol_error), "invalid SOCKS5 frame");
}

// Encoders reject the caller's own invalid values.
[[noreturn]] void invalid(const char* what)
{
    throw std::invalid_argument(what);
}

bool valid_domain(std::string_view host)
{
    if (host.empty() || host.size() > 255 || host.front() == '.' || host.find("..") != std::string_view::npos)
    {
        return false;
    }
    return std::ranges::all_of(
        host,
        [](char ch)
        {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-'
                   || ch == '_' || ch == '.';
        }
    );
}

unsigned octet(char value)
{
    return static_cast<unsigned char>(value);
}

std::vector<std::byte> owned(std::string_view text)
{
    const auto bytes = as_bytes(text);
    return {bytes.begin(), bytes.end()};
}

std::size_t frame_length(phase kind, std::string_view wire);

void check_domain(std::string_view host)
{
    if (!valid_domain(host))
    {
        malformed();
    }
}

std::size_t address_size(std::string_view wire)
{
    if (wire.empty())
    {
        return 1;
    }
    switch (octet(wire.front()))
    {
        case 1:
            return 7;
        case 4:
            return 19;
        case 3:
            if (wire.size() < 2)
            {
                return 2;
            }
            if (!wire[1])
            {
                malformed();
            }
            return 4 + octet(wire[1]);
        default:
            throw std::system_error(make_error_code(reply::address_unsupported));
    }
}

address read_address(std::string_view wire)
{
    const auto length = address_size(wire);
    if (wire.size() < length || length <= 2)
    {
        malformed();
    }
    address result;
    result.port = static_cast<std::uint16_t>(octet(wire[length - 2]) * 256 + octet(wire[length - 1]));
    if (wire.front() == 3)
    {
        const auto host = wire.substr(2, length - 4);
        check_domain(host);
        result.host = host;
    }
    else
    {
        std::array<char, INET6_ADDRSTRLEN> text{};
        if (!::inet_ntop(wire.front() == 1 ? AF_INET : AF_INET6, wire.data() + 1, text.data(), text.size()))
        {
            malformed();
        }
        result.host = text.data();
    }
    return result;
}

std::string encode_address(const address& dest)
{
    std::string out;
    std::array<char, 16> raw{};
    if (dest.host.find('\0') != std::string_view::npos)
    {
        invalid("invalid SOCKS5 address");
    }
    if (dest.host.empty())
    {
        out.append({1, 0, 0, 0, 0});
    }
    else if (::inet_pton(AF_INET, dest.host.c_str(), raw.data()) == 1)
    {
        out.push_back(1);
        out.append(raw.data(), 4);
    }
    else if (::inet_pton(AF_INET6, dest.host.c_str(), raw.data()) == 1)
    {
        out.push_back(4);
        out.append(raw.data(), 16);
    }
    else
    {
        if (!valid_domain(dest.host))
        {
            invalid("invalid SOCKS5 host name");
        }
        out.push_back(3);
        out.push_back(static_cast<char>(dest.host.size()));
        out += dest.host;
    }
    out.push_back(static_cast<char>(dest.port >> 8));
    out.push_back(static_cast<char>(dest.port));
    return out;
}

void require_frame(phase kind, std::string_view wire)
{
    if (wire.size() != frame_length(kind, wire))
    {
        malformed();
    }
}
} // namespace

bool in_subnet(std::string_view host, std::string_view cidr)
{
    const auto slash = cidr.find('/');
    if (slash == std::string_view::npos)
    {
        throw std::invalid_argument("missing prefix length");
    }
    std::string network(cidr.substr(0, slash));
    auto prefix = cidr.substr(slash + 1);
    unsigned bits{};
    auto [end, error] = std::from_chars(prefix.data(), prefix.data() + prefix.size(), bits);
    const int family = network.find(':') == std::string_view::npos ? AF_INET : AF_INET6;
    if (error != std::errc{} || end != prefix.data() + prefix.size() || bits > (family == AF_INET ? 32U : 128U))
    {
        throw std::invalid_argument("invalid CIDR prefix length");
    }
    const auto base = parse_ip(network, false);
    if (base.family == AF_UNSPEC)
    {
        throw std::invalid_argument("invalid CIDR address");
    }
    // Retain explicit mapped IPv6 CIDRs while also matching mapped hosts against IPv4 rules.
    auto candidate = parse_ip(std::string(host), family == AF_INET);
    if (candidate.family == AF_UNSPEC)
    {
        return false;
    }
    if (family != candidate.family)
    {
        return false;
    }
    auto bytes = bits / 8;
    if (!std::equal(base.bytes.begin(), base.bytes.begin() + bytes, candidate.bytes.begin()))
    {
        return false;
    }
    const auto remainder = bits % 8;
    return !remainder || ((base.bytes[bytes] ^ candidate.bytes[bytes]) >> (8 - remainder)) == 0;
}

std::error_code make_error_code(reply value) noexcept
{
    auto index = static_cast<std::size_t>(value);
    return std::make_error_code(index < errors.size() ? errors[index] : std::errc::protocol_error);
}

reply to_reply(std::error_code error) noexcept
{
    if (!error)
    {
        return reply::success;
    }
    for (std::size_t i = 1; i < errors.size(); ++i)
    {
        if (error == errors[i])
        {
            return static_cast<reply>(i);
        }
    }
    if (error.category() == dns::error_category())
    {
        return reply::host_unreachable;
    }
    if (error == std::errc::operation_not_permitted)
    {
        return reply::denied;
    }
    return reply::failure;
}

namespace
{
std::size_t frame_length(phase kind, std::string_view wire)
{
    const auto version = kind == phase::credentials || kind == phase::auth_status || kind == phase::gss ? 1 : 5;
    if (!wire.empty() && wire.front() != version)
    {
        malformed();
    }
    if (wire.size() < 2)
    {
        return 2;
    }
    const auto code = octet(wire[1]);
    switch (kind)
    {
        case phase::greeting:
            if (!code)
            {
                malformed();
            }
            return 2 + code;
        case phase::selection:
        case phase::auth_status:
            return 2;
        case phase::credentials:
            if (!code)
            {
                malformed();
            }
            if (wire.size() < 3 + code)
            {
                return 3 + code;
            }
            if (!wire[2 + code])
            {
                malformed();
            }
            return 3 + code + octet(wire[2 + code]);
        case phase::request:
        case phase::response:
            if (kind == phase::request && (code < 1 || code > 3))
            {
                throw std::system_error(make_error_code(reply::command_unsupported));
            }
            if (kind == phase::response && code > 8)
            {
                malformed();
            }
            if (wire.size() < 4)
            {
                return 4;
            }
            if (wire[2])
            {
                malformed();
            }
            return 3 + address_size(wire.substr(3));
        case phase::gss:
            if (code == 255)
            {
                return 2;
            }
            if (code < 1 || code > 3)
            {
                malformed();
            }
            if (wire.size() < 4)
            {
                return 4;
            }
            return 4 + octet(wire[2]) * 256 + octet(wire[3]);
    }
    malformed();
}
} // namespace

namespace socks5::wire
{
std::size_t frame_size(phase kind, std::span<const std::byte> wire)
{
    return frame_length(kind, as_string_view(wire));
}

std::vector<std::byte> greeting(std::span<const std::byte> methods)
{
    const auto ids = as_string_view(methods);
    if (ids.empty() || ids.size() > 255 || ids.find(static_cast<char>(255)) != std::string_view::npos)
    {
        invalid("invalid SOCKS5 method list");
    }
    return owned(std::string{5, static_cast<char>(ids.size())}.append(ids));
}

std::uint8_t select_method(std::span<const std::byte> offer, std::span<const std::byte> preference)
{
    const auto offered = as_string_view(offer);
    require_frame(phase::greeting, offered);
    for (char method : as_string_view(preference))
    {
        if (offered.substr(2).find(method) != std::string_view::npos)
        {
            return static_cast<std::uint8_t>(method);
        }
    }
    return 255;
}

std::vector<std::byte> encode_credentials(const credentials& value)
{
    if (value.username.empty() || value.password.empty() || value.username.size() > 255 || value.password.size() > 255)
    {
        invalid("SOCKS5 credentials need 1 to 255 bytes each");
    }
    return owned(
        std::string{1, static_cast<char>(value.username.size())} + value.username
        + static_cast<char>(value.password.size()) + value.password
    );
}

credentials decode_credentials(std::span<const std::byte> wire)
{
    const auto text = as_string_view(wire);
    require_frame(phase::credentials, text);
    auto user = text.substr(2, octet(text[1]));
    return {std::string(user), std::string(text.substr(3 + user.size()))};
}

std::vector<std::byte> encode_request(command cmd, const address& target)
{
    return owned(std::string{5, static_cast<char>(cmd), 0} + encode_address(target));
}

std::vector<std::byte> encode_reply(reply status, const address& bound)
{
    return owned(std::string{5, static_cast<char>(status), 0} + encode_address(bound));
}

request_frame decode_request(std::span<const std::byte> wire)
{
    const auto text = as_string_view(wire);
    require_frame(phase::request, text);
    return {static_cast<command>(text[1]), read_address(text.substr(3))};
}

reply_frame decode_reply(std::span<const std::byte> wire)
{
    const auto text = as_string_view(wire);
    require_frame(phase::response, text);
    return {static_cast<reply>(text[1]), read_address(text.substr(3))};
}

udp_fragment decode_udp(std::span<const std::byte> packet)
{
    const auto text = as_string_view(packet);
    if (text.size() < 4 || text.size() > 65535 || text[0] || text[1] || octet(text[2]) == 128)
    {
        malformed();
    }
    const auto field = text.substr(3);
    return {read_address(field), static_cast<std::uint8_t>(text[2]), as_bytes(field.substr(address_size(field)))};
}

std::vector<std::vector<std::byte>> encode_udp(const address& target, std::span<const std::byte> data, std::size_t mtu)
{
    auto text = as_string_view(data);
    const auto header = std::string(3, '\0') + encode_address(target);
    if (mtu < header.size() || mtu > 65535)
    {
        invalid("invalid SOCKS5 packet MTU");
    }
    if (text.size() > 65535)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size), "SOCKS5 datagram exceeds 65535 bytes");
    }
    if (text.size() <= mtu - header.size())
    {
        return {owned(header + std::string(text))};
    }
    const auto chunk = mtu - header.size();
    if (!chunk)
    {
        invalid("invalid SOCKS5 packet MTU");
    }
    if (text.size() > 127 * chunk)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size), "too many SOCKS5 fragments");
    }
    std::vector<std::vector<std::byte>> out;
    while (!text.empty())
    {
        auto part = header;
        part[2] = static_cast<char>((out.size() + 1) | (text.size() <= chunk ? 128U : 0U));
        const auto n = std::min(text.size(), chunk);
        part.append(text.substr(0, n));
        text.remove_prefix(n);
        out.push_back(owned(part));
    }
    return out;
}

reassembler::reassembler(std::size_t limit, std::chrono::seconds timeout)
    : limit_(limit)
    , timeout_(timeout)
{
    if (timeout < std::chrono::seconds(5) || timeout > std::chrono::hours(24) || limit > 65535)
    {
        throw std::invalid_argument("invalid SOCKS5 reassembly limits");
    }
}

void reassembler::expire(clock::time_point now)
{
    if (pending_ && now >= deadline_)
    {
        pending_.reset();
    }
}

std::optional<datagram> reassembler::push(const udp_fragment& fragment, clock::time_point now)
{
    expire(now);
    if (fragment.sequence == 0)
    {
        pending_.reset();
        if (fragment.data.size() > limit_)
        {
            return {};
        }
        return datagram{fragment.target, {fragment.data.begin(), fragment.data.end()}};
    }
    const unsigned seq = fragment.sequence & 127U;
    if (seq == 1)
    {
        pending_.emplace(datagram{fragment.target, {}});
        next_ = 1;
        deadline_ = now + timeout_;
    }
    if (!pending_ || seq != next_ || pending_->target != fragment.target
        || fragment.data.size() > limit_ - pending_->data.size())
    {
        pending_.reset();
        return {};
    }
    pending_->data.insert(pending_->data.end(), fragment.data.begin(), fragment.data.end());
    ++next_;
    if ((fragment.sequence & 128U) != 0)
    {
        return std::exchange(pending_, {});
    }
    return {};
}
} // namespace socks5::wire
} // namespace pace::proxy
