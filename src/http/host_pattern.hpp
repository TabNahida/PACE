#pragma once

#include <pace/http/types.hpp>

#include <tuple>

namespace pace::http
{
struct parsed_authority
{
    std::string name{};
    std::optional<std::uint16_t> port{};
    bool numeric = false;
};

parsed_authority parse_authority(std::string_view value);

struct host_pattern
{
    std::string name;
    std::optional<std::uint16_t> port;
    bool wildcard;

    static host_pattern parse(std::string_view pattern);
    bool operator==(const host_pattern&) const = default;
};

template <class Entry, class Pattern>
const Entry* best_host(const std::vector<Entry>& entries, std::string_view name, std::uint16_t port, Pattern pattern)
{
    const Entry* best = nullptr;
    const auto priority = [&](const Entry& entry)
    {
        const auto& host = std::invoke(pattern, entry);
        return std::tuple{!host.wildcard, host.name.size(), host.port.has_value()};
    };
    for (const auto& entry : entries)
    {
        const auto& host = std::invoke(pattern, entry);
        if (host.port && *host.port != port)
        {
            continue;
        }
        const bool match = host.wildcard ? name.size() > host.name.size() + 1 && name.ends_with(host.name)
                                               && name[name.size() - host.name.size() - 1] == '.'
                                         : name == host.name;
        if (match && (!best || priority(entry) > priority(*best)))
        {
            best = &entry;
        }
    }
    return best;
}
} // namespace pace::http
