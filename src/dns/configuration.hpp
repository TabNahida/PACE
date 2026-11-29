#pragma once
#include <pace/dns/resolver.hpp>
#include <pace/net/tcp.hpp>

#include <chrono>
#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::dns
{
struct system_config
{
    std::vector<tcp::endpoint> servers;
    std::vector<std::string> search;
    unsigned ndots = 1, attempts = 2;
    std::chrono::milliseconds attempt_timeout{1000};
    bool rotate = false;
    std::string server_key;
};

void read_resolv_conf(std::istream& input, system_config& config);
std::optional<result> read_hosts(std::istream& input, std::string_view name, family requested);
system_config configuration_for(const options& settings);
std::optional<result> hosts_lookup(std::string_view name, family requested);
std::optional<address> numeric_address(const std::string& text);
std::vector<std::string> candidates(std::string name, const system_config& config);
} // namespace pace::dns
