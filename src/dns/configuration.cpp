#include "dns/configuration.hpp"

#include <pace/runtime/ascii.hpp>
#include "dns/transport.hpp"
#include "dns/wire.hpp"
#include "net/socket_address.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>
#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <net/if.h>
#endif
#ifdef __APPLE__
#include <SystemConfiguration/SystemConfiguration.h>
#endif

namespace pace::dns
{
namespace
{
unsigned number(std::string_view text)
{
    unsigned value = 0;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
    {
        throw std::invalid_argument("invalid DNS number");
    }
    return value;
}

tcp::endpoint server_address(std::string_view server, std::uint16_t port = 53)
{
    auto host = server;
    std::string_view suffix;
    if (server.starts_with('['))
    {
        auto end = server.find(']');
        if (end == server.npos)
        {
            throw std::invalid_argument("missing DNS server closing bracket");
        }
        host = server.substr(1, end - 1);
        suffix = server.substr(end + 1);
    }
    else if (auto colon = server.find(':'); colon != server.npos && colon == server.rfind(':'))
    {
        host = server.substr(0, colon);
        suffix = server.substr(colon);
    }
    if (!suffix.empty())
    {
        if (!suffix.starts_with(':'))
        {
            throw std::invalid_argument("invalid DNS server port");
        }
        auto value = number(suffix.substr(1));
        if (!value || value > 65535)
        {
            throw std::invalid_argument("invalid DNS server port");
        }
        port = static_cast<std::uint16_t>(value);
    }
    unsigned scope = 0;
    if (auto percent = host.find('%'); percent != host.npos)
    {
        std::string zone(host.substr(percent + 1));
        host = host.substr(0, percent);
        scope = if_nametoindex(zone.c_str());
        if (!scope)
        {
            scope = number(zone);
        }
    }
    auto native = net::parse_socket_address(std::string(host), port, address_family::unspecified, scope);
    return net::socket_endpoint<tcp::endpoint>(native.data(), native.length);
}

void add_search(system_config& config, std::string domain)
{
    try
    {
        wire::validate_name(domain);
    }
    catch (const std::invalid_argument&)
    {
        return;
    }
    if (domain.ends_with('.'))
    {
        domain.pop_back();
    }
    if (!domain.empty())
    {
        config.search.push_back(std::move(domain));
    }
}

#ifdef __APPLE__
void mac_configuration(system_config& config)
{
    auto store = SCDynamicStoreCreate(nullptr, CFSTR("PACE DNS"), nullptr, nullptr);
    if (!store)
    {
        return;
    }
    auto value = SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/DNS"));
    CFRelease(store);
    if (!value)
    {
        return;
    }

    struct release
    {
        CFTypeRef value;

        ~release()
        {
            CFRelease(value);
        }
    } guard{value};

    if (CFGetTypeID(value) != CFDictionaryGetTypeID())
    {
        return;
    }
    auto dict = static_cast<CFDictionaryRef>(value);
    for (auto key : {kSCPropNetDNSServerAddresses, kSCPropNetDNSSearchDomains})
    {
        auto array = static_cast<CFArrayRef>(CFDictionaryGetValue(dict, key));
        if (!array || CFGetTypeID(array) != CFArrayGetTypeID())
        {
            continue;
        }
        system_config found;
        for (CFIndex i = 0; i < CFArrayGetCount(array); ++i)
        {
            auto item = static_cast<CFStringRef>(CFArrayGetValueAtIndex(array, i));
            char buffer[1024]{};
            if (CFGetTypeID(item) != CFStringGetTypeID()
                || !CFStringGetCString(item, buffer, sizeof(buffer), kCFStringEncodingUTF8))
            {
                continue;
            }
            if (key == kSCPropNetDNSSearchDomains)
            {
                add_search(found, buffer);
            }
            else
            {
                try
                {
                    found.servers.push_back(server_address(buffer));
                }
                catch (const std::invalid_argument&)
                {
                }
            }
        }
        if (!found.servers.empty())
        {
            config.servers = std::move(found.servers);
        }
        if (!found.search.empty())
        {
            config.search = std::move(found.search);
        }
    }
}
#elif defined(_WIN32)
void windows_configuration(system_config& config)
{
    ULONG size = 15000;
    std::vector<unsigned char> storage(size);
    auto adapters = [&] { return reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); };
    ULONG status;
    while ((status = GetAdaptersAddresses(
                AF_UNSPEC,
                GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
                nullptr,
                adapters(),
                &size
            ))
           == ERROR_BUFFER_OVERFLOW)
    {
        storage.resize(size);
    }
    if (status != NO_ERROR)
    {
        return;
    }
    for (auto* adapter = adapters(); adapter; adapter = adapter->Next)
    {
        if (adapter->OperStatus != IfOperStatusUp)
        {
            continue;
        }
        if (adapter->DnsSuffix && *adapter->DnsSuffix)
        {
            char suffix[1024]{};
            if (WideCharToMultiByte(CP_UTF8, 0, adapter->DnsSuffix, -1, suffix, sizeof(suffix), nullptr, nullptr))
            {
                add_search(config, suffix);
            }
        }
        for (auto* dns = adapter->FirstDnsServerAddress; dns; dns = dns->Next)
        {
            auto& addr = dns->Address;
            if (!addr.lpSockaddr || (addr.lpSockaddr->sa_family != AF_INET && addr.lpSockaddr->sa_family != AF_INET6))
            {
                continue;
            }
            auto server = net::socket_endpoint<tcp::endpoint>(addr.lpSockaddr, addr.iSockaddrLength);
            server.port = 53;
            config.servers.push_back(std::move(server));
        }
    }
}
#endif
} // namespace

void read_resolv_conf(std::istream& input, system_config& config)
{
    for (std::string line; std::getline(input, line);)
    {
        std::istringstream fields(line.substr(0, line.find_first_of("#;")));
        std::string key, value;
        fields >> key;
        if (key == "nameserver" && fields >> value)
        {
            try
            {
                config.servers.push_back(server_address(value));
            }
            catch (const std::invalid_argument&)
            {
            }
        }
        else if (key == "domain" || key == "search")
        {
            config.search.clear();
            while (fields >> value)
            {
                add_search(config, value);
                if (key == "domain")
                {
                    break;
                }
            }
        }
        else if (key == "options")
        {
            while (fields >> value)
            {
                if (value == "rotate")
                {
                    config.rotate = true;
                }
                auto colon = value.find(':');
                if (colon == value.npos)
                {
                    continue;
                }
                try
                {
                    auto n = number(std::string_view(value).substr(colon + 1));
                    if (value.starts_with("ndots:"))
                    {
                        config.ndots = std::min(n, 15u);
                    }
                    if (value.starts_with("attempts:"))
                    {
                        config.attempts = std::clamp(n, 1u, 5u);
                    }
                    if (value.starts_with("timeout:"))
                    {
                        config.attempt_timeout = std::chrono::seconds(std::clamp(n, 1u, 30u));
                    }
                }
                catch (const std::invalid_argument&)
                {
                }
            }
        }
    }
}

system_config configuration_for(const options& settings)
{
    system_config config;
    if (settings.servers.empty())
    {
#ifdef _WIN32
        windows_configuration(config);
#else
        std::ifstream input("/etc/resolv.conf");
        read_resolv_conf(input, config);
#ifdef __APPLE__
        mac_configuration(config);
#endif
#endif
        if (config.servers.empty())
        {
            config.servers.push_back(server_address("127.0.0.1"));
        }
    }
    else
    {
        std::string_view list(settings.servers);
        for (;;)
        {
            auto comma = list.find(',');
            config.servers.push_back(
                server_address(list.substr(0, comma), settings.upstream ? settings.upstream->default_port : 53)
            );
            if (comma == list.npos)
            {
                break;
            }
            list.remove_prefix(comma + 1);
        }
    }
    if (settings.tries)
    {
        config.attempts = *settings.tries;
    }
    return config;
}

std::optional<address> numeric_address(const std::string& text)
{
    char buffer[INET6_ADDRSTRLEN]{};
    in6_addr bytes{};
    for (int af : {AF_INET, AF_INET6})
    {
        if (inet_pton(af, text.c_str(), &bytes) == 1 && inet_ntop(af, &bytes, buffer, sizeof(buffer)))
        {
            return address{af == AF_INET ? family::ipv4 : family::ipv6, buffer};
        }
    }
    return {};
}

std::optional<result> hosts_lookup(std::string_view name, family requested)
{
#ifdef _WIN32
    wchar_t root[MAX_PATH]{};
    if (!GetSystemDirectoryW(root, MAX_PATH))
    {
        return {};
    }
    std::ifstream input(std::filesystem::path(root) / L"drivers/etc/hosts");
#else
    std::ifstream input("/etc/hosts");
#endif
    result found;
    for (std::string line; std::getline(input, line);)
    {
        std::istringstream fields(line.substr(0, line.find('#')));
        std::string ip, canonical, alias;
        if (!(fields >> ip >> canonical))
        {
            continue;
        }
        bool matched = ascii::iequals(name, canonical);
        while (!matched && fields >> alias)
        {
            matched = ascii::iequals(name, alias);
        }
        if (!matched)
        {
            continue;
        }
        auto addr = numeric_address(ip);
        if (addr && (requested == family::any || requested == addr->type)
            && std::none_of(
                found.addresses.begin(),
                found.addresses.end(),
                [&](const auto& a) { return a.text == addr->text; }
            ))
        {
            if (found.canonical_name.empty())
            {
                found.canonical_name = canonical;
            }
            found.addresses.push_back(std::move(*addr));
        }
    }
    if (found.addresses.empty())
    {
        return {};
    }
    return found;
}

std::vector<std::string> candidates(std::string name, const system_config& config)
{
    wire::validate_name(name);
    if (name.ends_with('.'))
    {
        if (name.size() > 1)
        {
            name.pop_back();
        }
        return {std::move(name)};
    }
    std::vector<std::string> names;
    bool absolute_first = std::count(name.begin(), name.end(), '.') >= config.ndots;
    if (absolute_first)
    {
        names.push_back(name);
    }
    for (const auto& suffix : config.search)
    {
        if (name.size() + suffix.size() + 1 <= 253)
        {
            names.push_back(name + "." + suffix);
        }
    }
    if (!absolute_first)
    {
        names.push_back(std::move(name));
    }
    return names;
}
} // namespace pace::dns
