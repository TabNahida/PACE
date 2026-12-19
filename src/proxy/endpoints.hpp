#pragma once
#include <pace/dns.hpp>
#include <pace/proxy/server.hpp>
#include "net/socket_address.hpp"

#include <algorithm>
#include <array>

namespace pace::proxy
{
inline bool valid_domain(std::string_view host)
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

struct ip_literal
{
    std::array<unsigned char, 16> bytes{};
    int family = AF_UNSPEC;

    bool operator==(const ip_literal&) const = default;
};

inline ip_literal parse_ip(const std::string& host, bool normalize_mapped = true)
{
    ip_literal result;
    if (host.find('\0') != std::string_view::npos)
    {
        return result;
    }
    if (::inet_pton(AF_INET, host.c_str(), result.bytes.data()) == 1)
    {
        result.family = AF_INET;
    }
    else if (::inet_pton(AF_INET6, host.c_str(), result.bytes.data()) == 1)
    {
        constexpr std::array<unsigned char, 12> mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 255, 255};
        result.family = AF_INET6;
        if (normalize_mapped && std::equal(mapped.begin(), mapped.end(), result.bytes.begin()))
        {
            std::copy_n(result.bytes.begin() + mapped.size(), 4, result.bytes.begin());
            std::fill(result.bytes.begin() + 4, result.bytes.end(), 0);
            result.family = AF_INET;
        }
    }
    return result;
}

inline bool numeric(const std::string& host)
{
    return parse_ip(host).family != AF_UNSPEC;
}

inline std::string normalize_host(std::string host)
{
    const auto ip = parse_ip(host);
    std::array<char, INET6_ADDRSTRLEN> canonical{};
    if (ip.family != AF_UNSPEC && ::inet_ntop(ip.family, ip.bytes.data(), canonical.data(), canonical.size()))
    {
        host = canonical.data();
    }
    return host;
}

// The endpoint check of a server, or the allow result of its authorize callback. An empty authorize allows here:
// the request itself already passed it.
template <class Options>
task<bool> permits_endpoint(const Options& options, const access_request& request)
{
    if (options.authorize_endpoint)
    {
        co_return co_await options.authorize_endpoint(request);
    }
    if (!options.authorize)
    {
        co_return true;
    }
    const auto decision = co_await options.authorize(request);
    co_return decision.allow;
}

inline task<std::vector<std::string>> resolve_addresses(std::string host)
{
    if (numeric(host))
    {
        co_return std::vector<std::string>{std::move(host)};
    }
    auto resolved = co_await dns::async_resolve(std::move(host));
    std::vector<std::string> addresses;
    addresses.reserve(resolved.addresses.size());
    for (auto& item : resolved.addresses)
    {
        addresses.emplace_back(std::move(item.text));
    }
    if (addresses.empty())
    {
        throw std::system_error(make_error_code(reply::host_unreachable));
    }
    co_return addresses;
}

template <class Endpoint>
address from_endpoint(const Endpoint& ep)
{
    return {ep.address, ep.port};
}
} // namespace pace::proxy
