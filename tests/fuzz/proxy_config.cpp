// Fuzz input: one selector byte, then lines of text. Covers the proxy module's text parsers: CONNECT-UDP URI
// templates and the request paths a MASQUE server matches against them, proxy chain URLs, CIDR blocks, the
// CONNECT-UDP Context ID of a received datagram, the Upgrade and Connection fields of a CONNECT-UDP request, and the
// proxy environment variables (http_proxy, no_proxy) behind chain::from_environment.

#include <pace/proxy/chain.hpp>
#include <pace/proxy/connect_udp.hpp>
#include <pace/proxy/protocol.hpp>
#include "proxy/connect_udp.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
std::vector<std::string> lines(std::string_view text, std::size_t maximum)
{
    std::vector<std::string> result;
    while (!text.empty() && result.size() < maximum)
    {
        const auto end = text.find('\n');
        result.emplace_back(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    }
    result.resize(maximum);
    return result;
}

void uri_template(std::string_view text)
{
    const auto parts = lines(text, 2);
    try
    {
        const pace::proxy::connect_udp_template pattern(parts[0]);
        const auto target = pattern.parse(parts[1]);
        if (target)
        {
            // A parsed target expands back to a path that names the same target.
            const auto again = pattern.parse(pattern.expand(*target));
            if (!again || again->host != target->host || again->port != target->port)
            {
                std::abort();
            }
        }
    }
    catch (const std::invalid_argument&)
    {
    }
}

void proxy_chain(std::string_view text)
{
    try
    {
        const pace::proxy::chain route(lines(text, 4));
        (void)route.empty();
    }
    catch (const std::invalid_argument&)
    {
    }
}

void subnet(std::string_view text)
{
    const auto parts = lines(text, 2);
    try
    {
        (void)pace::proxy::in_subnet(parts[0], parts[1]);
    }
    catch (const std::invalid_argument&)
    {
    }
}

void datagram(std::string_view text)
{
    try
    {
        (void)pace::proxy::udp_payload(text);
    }
    catch (const pace::http::protocol_error&)
    {
    }
    pace::http::header_map headers;
    for (const auto& line : lines(text, 6))
    {
        const auto colon = line.find(':');
        if (colon != std::string::npos)
        {
            headers.push_back({.name = line.substr(0, colon), .value = line.substr(colon + 1)});
        }
    }
    (void)pace::proxy::has_connect_udp_upgrade(headers);
}

void set_variable(const char* name, const std::string& value)
{
#if defined(_WIN32)
    (void)_putenv_s(name, value.c_str());
#else
    (void)setenv(name, value.c_str(), 1);
#endif
}

void environment(std::string_view text)
{
    const auto parts = lines(text, 3);
    if (parts[0].find('\0') != std::string::npos || parts[1].find('\0') != std::string::npos)
    {
        return;
    }
    set_variable("no_proxy", parts[0]);
    set_variable("http_proxy", parts[1]);
    try
    {
        (void)pace::proxy::chain::from_environment({.host = parts[2], .port = 80}, "http");
    }
    catch (const std::invalid_argument&)
    {
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0)
    {
        return 0;
    }
    const std::string_view text(reinterpret_cast<const char*>(data) + 1, size - 1);
    switch (data[0] % 5)
    {
        case 0:
            uri_template(text);
            break;
        case 1:
            proxy_chain(text);
            break;
        case 2:
            subnet(text);
            break;
        case 3:
            datagram(text);
            break;
        default:
            environment(text);
            break;
    }
    return 0;
}
