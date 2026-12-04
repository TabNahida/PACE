#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/net/tcp.hpp>

#include <chrono>
#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pace::dns
{
struct system_config
{
    std::vector<tcp::endpoint> servers{};
    std::vector<std::string> search{};
    unsigned ndots = 1, attempts = 2;
    std::chrono::milliseconds attempt_timeout{1000};
    bool rotate = false;
    std::string server_key{};
};

void add_windows_server(system_config& config, tcp::endpoint server);
void add_windows_search(system_config& config, std::string_view suffixes);
void read_resolv_conf(std::istream& input, system_config& config);
#ifdef __APPLE__
// The servers, search list and ndots that libresolv reports, which on iOS reflect the active network.
void read_libresolv(system_config& config);
#endif
std::optional<resolution> read_hosts(std::istream& input, std::string_view name, family requested);
system_config configuration_for(const resolver_options& settings);
std::optional<resolution> hosts_lookup(std::string_view name, family requested);
std::optional<address> numeric_address(const std::string& text);
std::vector<std::string> candidates(std::string name, const system_config& config);

bool missing(std::error_code ec);
resolution address_records(answer response, family requested);

struct address_search
{
    std::optional<resolution> local;
    std::vector<std::string> names;
    deadline expires;
};

std::optional<resolution> candidate_hosts(const std::string& name, std::string_view original, family requested);
std::optional<resolution> local_addresses(const std::string& name, family requested, decltype(hosts_lookup)& hosts);

// Load the system search configuration only when the name needs DNS.
template <class Expand>
address_search prepare_search(
    const std::string& name,
    family requested,
    Expand expand,
    decltype(hosts_lookup)& hosts = hosts_lookup
)
{
    if (auto local = local_addresses(name, requested, hosts))
    {
        return {std::move(local), {name}, {}};
    }
    return {{}, expand(), {}};
}

struct resolver_access
{
    static address_search connection_search(resolver& lookup, const std::string& hostname);
};
} // namespace pace::dns
