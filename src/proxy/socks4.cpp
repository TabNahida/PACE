#include <pace/runtime/operation.hpp>
#include "proxy/endpoints.hpp"
#include "proxy/stream_access.hpp"

namespace pace::proxy
{
namespace
{
task<std::string> string_field(stream& control, std::size_t maximum)
{
    std::array<std::byte, 256> input{};
    std::string field;
    for (;;)
    {
        const auto count = co_await control.read_some(input);
        if (!count)
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "unterminated SOCKS4 field");
        }
        auto text = as_string_view(std::span(input).first(count));
        const auto end = text.find('\0');
        const auto part = text.substr(0, end);
        if (part.size() > maximum - field.size())
        {
            throw std::system_error(std::make_error_code(std::errc::message_size), "SOCKS4 field too long");
        }
        field += part;
        if (end != std::string_view::npos)
        {
            if (end + 1 < count)
            {
                detail::stream_access::replay(control, text.substr(end + 1));
            }
            co_return field;
        }
    }
}

task<socks4_request> parse(stream control, socks4_options options)
{
    std::array<std::byte, 8> head{};
    co_await read_exact(control, head);
    if (head[0] != std::byte{4})
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "expected SOCKS4");
    }
    if (options.require_authentication)
    {
        co_await send_socks4_reply(control, false);
        throw std::system_error(make_error_code(reply::denied));
    }
    if (head[1] != std::byte{1})
    {
        throw std::system_error(make_error_code(reply::command_unsupported));
    }
    address target;
    target.port =
        static_cast<std::uint16_t>(std::to_integer<unsigned>(head[2]) * 256 + std::to_integer<unsigned>(head[3]));
    if (!target.port)
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "zero SOCKS4 port");
    }
    auto userid = co_await string_field(control, options.max_userid);
    if (head[4] == std::byte{} && head[5] == std::byte{} && head[6] == std::byte{} && head[7] != std::byte{})
    {
        target.host = co_await string_field(control, options.max_domain);
        if (!valid_domain(target.host))
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "invalid SOCKS4a domain");
        }
    }
    else
    {
        char ip[INET_ADDRSTRLEN];
        if (!::inet_ntop(AF_INET, head.data() + 4, ip, sizeof(ip)))
        {
            throw std::system_error(make_error_code(reply::address_unsupported));
        }
        target.host = ip;
    }
    co_return socks4_request{std::move(control), std::move(target), std::move(userid)};
}

deadline expires(const socks4_options& options)
{
    if (options.timeout.count() <= 0 || options.max_domain > 255 || !options.max_domain || options.max_userid > 65535)
    {
        throw std::invalid_argument("invalid SOCKS4 handshake limits");
    }
    return deadline::after(options.timeout);
}
} // namespace

task<socks4_request> accept_socks4(tcp::stream client, std::span<const std::byte> pre_read, socks4_options options)
{
    const auto until = expires(options);
    auto control = co_await with_deadline(until, detail::accepted_stream(std::move(client), pre_read));
    co_return co_await with_deadline(until, parse(std::move(control), options));
}

task<socks4_request> accept_socks4(any_stream client, std::span<const std::byte> pre_read, socks4_options options)
{
    const auto until = expires(options);
    co_return co_await with_deadline(until, parse(stream(std::move(client), pre_read), options));
}

task<void> send_socks4_reply(stream& control, bool grant, address bound)
{
    std::array<std::byte, 8> wire{};
    wire[1] = grant ? std::byte{90} : std::byte{91};
    wire[2] = std::byte(bound.port >> 8);
    wire[3] = std::byte(bound.port & 255);
    if (!bound.host.empty() && parse_ip(bound.host, false).family != AF_INET)
    {
        throw std::invalid_argument("SOCKS4 reply needs an IPv4 address");
    }
    if (!bound.host.empty())
    {
        ::inet_pton(AF_INET, bound.host.c_str(), wire.data() + 4);
    }
    co_await control.write_all(wire);
}
} // namespace pace::proxy
