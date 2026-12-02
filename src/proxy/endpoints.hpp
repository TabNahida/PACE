#pragma once
#include <pace/dns.hpp>
#include <pace/proxy/protocol.hpp>
#include "net/socket_address.hpp"

namespace pace::proxy
{
inline bool numeric(const std::string& host)
{
    in6_addr raw{};
    return host.find('\0') == std::string_view::npos
           && (::inet_pton(AF_INET, host.c_str(), &raw) == 1 || ::inet_pton(AF_INET6, host.c_str(), &raw) == 1);
}

inline task<std::vector<std::string>> resolve_addresses(std::string host)
{
    if (numeric(host))
    {
        co_return std::vector<std::string>{std::move(host)};
    }
    auto resolved = co_await dns::resolve(std::move(host));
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
