#include "dns/configuration.hpp"

#include <pace/runtime/ascii.hpp>
#include "dns/transport.hpp"
#include "dns/wire.hpp"
#include "net/socket_address.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <filesystem>

#include <iphlpapi.h>
#include <windows.h>

#include <netioapi.h>
#else
#include <net/if.h>
#endif
#ifdef __APPLE__
#include <TargetConditionals.h>
#include <resolv.h>
#if TARGET_OS_OSX
// iOS has no public SystemConfiguration DNS state.
#define PACE_DNS_SYSTEM_CONFIGURATION 1
#include <SystemConfiguration/SystemConfiguration.h>
#endif
#endif

namespace pace::dns
{
namespace
{
unsigned number(std::string_view text)
{
    if (text.empty())
    {
        throw std::invalid_argument("empty DNS number");
    }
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
    if (server.find('\0') != std::string_view::npos)
    {
        throw std::invalid_argument("invalid DNS server address");
    }
    auto host = server;
    std::string_view suffix;
    if (server.starts_with('['))
    {
        auto end = server.find(']');
        if (end == std::string_view::npos)
        {
            throw std::invalid_argument("missing DNS server closing bracket");
        }
        host = server.substr(1, end - 1);
        suffix = server.substr(end + 1);
    }
    else if (auto colon = server.find(':'); colon != std::string_view::npos && colon == server.rfind(':'))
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
    if (auto percent = host.find('%'); percent != std::string_view::npos)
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

std::vector<tcp::endpoint> server_list(const std::vector<std::string>& list, std::uint16_t port)
{
    std::vector<tcp::endpoint> servers;
    servers.reserve(list.size());
    for (const auto& server : list)
    {
        if (server.empty())
        {
            throw std::invalid_argument("empty DNS server address");
        }
        servers.push_back(server_address(server, port));
    }
    return servers;
}

// Servers set by the application in place of the platform's.
struct application_servers
{
    std::mutex lock;
    std::vector<tcp::endpoint> servers;
    std::vector<std::string> text;
};

application_servers& system_servers_override()
{
    static application_servers value;
    return value;
}

void add_search(system_config& config, std::string domain)
{
    try
    {
        domain = wire::normalize_name(domain);
    }
    catch (const std::invalid_argument&)
    {
        return;
    }
    if (domain.size() > 1 && domain.ends_with('.'))
    {
        domain.pop_back();
    }
    if (!domain.empty()
        && std::none_of(
            config.search.begin(),
            config.search.end(),
            [&](const auto& existing) { return ascii::iequals(domain, existing); }
        ))
    {
        config.search.push_back(std::move(domain));
    }
}

#ifdef PACE_DNS_SYSTEM_CONFIGURATION
void mac_configuration(system_config& config)
{
    const auto* store = SCDynamicStoreCreate(nullptr, CFSTR("PACE DNS"), nullptr, nullptr);
    if (!store)
    {
        return;
    }
    const std::unique_ptr<const void, decltype(&CFRelease)> value(
        SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/DNS")),
        CFRelease
    );
    CFRelease(store);
    if (!value)
    {
        return;
    }

    if (CFGetTypeID(value.get()) != CFDictionaryGetTypeID())
    {
        return;
    }
    const auto* dict = static_cast<CFDictionaryRef>(value.get());
    for (const auto* key : {kSCPropNetDNSServerAddresses, kSCPropNetDNSSearchDomains})
    {
        const auto* array = static_cast<CFArrayRef>(CFDictionaryGetValue(dict, key));
        if (!array || CFGetTypeID(array) != CFArrayGetTypeID())
        {
            continue;
        }
        system_config found;
        for (CFIndex i = 0; i < CFArrayGetCount(array); ++i)
        {
            const auto* item = static_cast<CFStringRef>(CFArrayGetValueAtIndex(array, i));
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
                    continue;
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
std::wstring registry_search_list(const wchar_t* key)
{
    DWORD bytes = 0;
    auto read = [&](void* buffer)
    { return RegGetValueW(HKEY_LOCAL_MACHINE, key, L"SearchList", RRF_RT_REG_SZ, nullptr, buffer, &bytes); };
    if (read(nullptr) != ERROR_SUCCESS)
    {
        return {};
    }
    std::wstring list;
    LSTATUS status;
    do
    {
        list.resize(bytes / sizeof(wchar_t) + 1);
        status = read(list.data());
    } while (status == ERROR_MORE_DATA);
    if (status != ERROR_SUCCESS)
    {
        return {};
    }
    list.resize(std::char_traits<wchar_t>::length(list.c_str()));
    return list;
}

void add_wide_search(system_config& config, const wchar_t* names)
{
    if (!names || !*names)
    {
        return;
    }
    const auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, names, -1, nullptr, 0, nullptr, nullptr);
    if (size > 0)
    {
        std::string text(size, '\0');
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, names, -1, text.data(), size, nullptr, nullptr))
        {
            text.pop_back();
            add_windows_search(config, text);
        }
    }
}

void windows_configuration(system_config& config)
{
    auto list = registry_search_list(L"SOFTWARE\\Policies\\Microsoft\\Windows NT\\DNSClient");
    if (list.empty())
    {
        list = registry_search_list(L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters");
    }
    add_wide_search(config, list.c_str());
    wchar_t primary[256]{};
    DWORD length = 256;
    if (GetComputerNameExW(ComputerNameDnsDomain, primary, &length))
    {
        add_wide_search(config, primary);
    }

    ULONG size = 15000;
    std::vector<unsigned char> storage;
    auto adapters = [&] { return reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); };
    ULONG status;
    do
    {
        storage.resize(size);
        status = GetAdaptersAddresses(
            AF_UNSPEC,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
            nullptr,
            adapters(),
            &size
        );
    } while (status == ERROR_BUFFER_OVERFLOW && size > storage.size());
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
        add_wide_search(config, adapter->DnsSuffix);
        for (auto* dns = adapter->FirstDnsServerAddress; dns; dns = dns->Next)
        {
            auto& addr = dns->Address;
            try
            {
                add_windows_server(config, net::socket_endpoint<tcp::endpoint>(addr.lpSockaddr, addr.iSockaddrLength));
            }
            catch (const std::invalid_argument&)
            {
                continue;
            }
        }
    }
}
#endif
} // namespace

#ifdef __APPLE__
void read_libresolv(system_config& config)
{
    struct __res_state state{};
    if (res_ninit(&state) != 0)
    {
        return;
    }
    std::vector<res_sockaddr_union> servers(MAXNS);
    const int count = res_getservers(&state, servers.data(), static_cast<int>(servers.size()));
    system_config found;
    for (std::size_t i = 0; std::cmp_less(i, count) && i < servers.size(); ++i)
    {
        const auto* native = reinterpret_cast<const sockaddr*>(&servers[i]);
        const int family = native->sa_family;
        if (family != AF_INET && family != AF_INET6)
        {
            continue;
        }
        try
        {
            found.servers.push_back(
                net::socket_endpoint<tcp::endpoint>(
                    native,
                    family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6)
                )
            );
        }
        catch (const std::invalid_argument&)
        {
            continue;
        }
    }
    for (const char* const* domain = state.dnsrch; *domain && domain < state.dnsrch + MAXDNSRCH; ++domain)
    {
        add_search(found, *domain);
    }
    const unsigned ndots = state.ndots;
    res_ndestroy(&state);
    if (!found.servers.empty())
    {
        config.servers = std::move(found.servers);
        config.ndots = ndots;
    }
    if (!found.search.empty())
    {
        config.search = std::move(found.search);
    }
}
#endif

void add_windows_server(system_config& config, tcp::endpoint server)
{
    // socket_endpoint produces canonical numeric addresses. Ignore placeholder resolvers on every interface.
    if (server.address == "fec0:0:0:ffff::1" || server.address == "fec0:0:0:ffff::2"
        || server.address == "fec0:0:0:ffff::3")
    {
        return;
    }
    if (std::any_of(
            config.servers.begin(),
            config.servers.end(),
            [&](const auto& existing)
            { return existing.address == server.address && existing.scope_id == server.scope_id; }
        ))
    {
        return;
    }
    server.port = 53;
    config.servers.push_back(std::move(server));
}

void add_windows_search(system_config& config, std::string_view suffixes)
{
    constexpr std::string_view separators = ", \t";
    for (auto start = suffixes.find_first_not_of(separators); start != std::string_view::npos;
         start = suffixes.find_first_not_of(separators))
    {
        suffixes.remove_prefix(start);
        const auto end = suffixes.find_first_of(separators);
        add_search(config, std::string(suffixes.substr(0, end)));
        suffixes.remove_prefix(std::min(end, suffixes.size()));
    }
}

void read_resolv_conf(std::istream& input, system_config& config)
{
    for (std::string line; std::getline(input, line);)
    {
        std::istringstream fields(line.substr(0, line.find_first_of("#;")));
        std::string key;
        std::string value;
        fields >> key;
        if (key == "nameserver" && fields >> value)
        {
            try
            {
                config.servers.push_back(server_address(value));
            }
            catch (const std::invalid_argument&)
            {
                continue;
            }
        }
        else if ((key == "domain" || key == "search") && fields >> value)
        {
            system_config found;
            do
            {
                add_search(found, value);
            } while (key == "search" && fields >> value);
            config.search = std::move(found.search);
        }
        else if (key == "options")
        {
            while (fields >> value)
            {
                if (value == "rotate")
                {
                    config.rotate = true;
                }
                else if (value == "no-rotate")
                {
                    config.rotate = false;
                }
                auto colon = value.find(':');
                if (colon == std::string::npos)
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
                    continue;
                }
            }
        }
    }
}

system_config configuration_for(const resolver_options& settings)
{
    initialize_sockets();
    system_config config;
    if (settings.servers.empty() && settings.upstream)
    {
        config.attempts = settings.tries.value_or(2);
        return config; // The encrypted upstream supplies its addresses asynchronously.
    }
    if (settings.servers.empty())
    {
#ifdef _WIN32
        windows_configuration(config);
#else
        std::ifstream input("/etc/resolv.conf");
        read_resolv_conf(input, config);
#ifdef PACE_DNS_SYSTEM_CONFIGURATION
        mac_configuration(config);
        if (config.servers.empty())
        {
            read_libresolv(config);
        }
#elif defined(__APPLE__)
        // libresolv reports the active network's resolvers.
        read_libresolv(config);
#endif
#endif
        {
            auto& application = system_servers_override();
            const std::scoped_lock hold(application.lock);
            if (!application.servers.empty())
            {
                config.servers = application.servers;
            }
        }
#ifdef __ANDROID__
        // Android has no /etc/resolv.conf and, since API level 26, no native API for the network's resolvers.
        if (config.servers.empty())
        {
            throw std::system_error(
                std::make_error_code(std::errc::not_supported),
                "Android does not expose DNS servers to native code; pass the active network's "
                "LinkProperties.getDnsServers() to dns::set_default_servers() or dns::resolver_options::servers"
            );
        }
#endif
        if (config.servers.empty())
        {
            config.servers.push_back(server_address("127.0.0.1"));
        }
    }
    else
    {
        config.servers = server_list(settings.servers, settings.upstream ? settings.upstream->default_port : 53);
        for (const auto& server : config.servers)
        {
            // Upstreams on port 53 (custom_dns_transport, proxy::udp_dns_transport) are plaintext DNS themselves.
            if (settings.upstream && settings.upstream->default_port != 53
                && (server.port == 53 || settings.upstream->fallback_port == server.port))
            {
                throw std::invalid_argument("encrypted DNS needs a separate port from plaintext DNS");
            }
        }
    }
    if (settings.tries)
    {
        config.attempts = *settings.tries;
    }
    else if (!settings.servers.empty())
    {
        config.attempts = 2;
    }
    for (const auto& server : config.servers)
    {
        config.server_key += endpoint_key(server) + ",";
    }
    return config;
}

void set_default_servers(std::vector<std::string> servers)
{
    auto parsed = server_list(servers, 53);
    auto& application = system_servers_override();
    const std::scoped_lock hold(application.lock);
    application.servers = std::move(parsed);
    application.text = std::move(servers);
}

std::vector<std::string> default_servers()
{
    auto& application = system_servers_override();
    const std::scoped_lock hold(application.lock);
    return application.text;
}

std::optional<address> numeric_address(const std::string& text)
{
    if (text.find('\0') != std::string::npos)
    {
        return {};
    }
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

std::optional<resolution> read_hosts(std::istream& input, std::string_view name, family requested)
{
    auto without_dot = [](std::string_view value)
    {
        if (value.size() > 1 && value.ends_with('.'))
        {
            value.remove_suffix(1);
        }
        return value;
    };
    name = without_dot(name);
    resolution found;
    bool first = true;
    for (std::string line; std::getline(input, line);)
    {
        auto text = std::string_view(line).substr(0, line.find('#'));
        if (first && text.starts_with("\xef\xbb\xbf"))
        {
            text.remove_prefix(3);
        }
        first = false;
        std::istringstream fields{std::string(text)};
        std::string ip;
        std::string canonical;
        std::string alias;
        if (!(fields >> ip >> canonical))
        {
            continue;
        }
        auto addr = numeric_address(ip);
        if (!addr || (requested != family::any && requested != addr->type))
        {
            continue;
        }
        try
        {
            wire::validate_name(canonical);
        }
        catch (const std::invalid_argument&)
        {
            continue;
        }
        bool matched = ascii::iequals(name, without_dot(canonical));
        while (!matched && fields >> alias)
        {
            matched = ascii::iequals(name, without_dot(alias));
        }
        if (matched
            && std::none_of(
                found.addresses.begin(),
                found.addresses.end(),
                [&](const auto& a) { return a.text == addr->text; }
            ))
        {
            if (found.canonical_name.empty())
            {
                found.canonical_name = without_dot(canonical);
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

std::optional<resolution> hosts_lookup(std::string_view name, family requested)
{
#ifdef _WIN32
    wchar_t root[MAX_PATH]{};
    const auto length = GetSystemDirectoryW(root, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
    {
        return {};
    }
    std::ifstream input(std::filesystem::path(root) / L"drivers/etc/hosts");
#else
    std::ifstream input("/etc/hosts");
#endif
    return read_hosts(input, name, requested);
}

std::vector<std::string> candidates(std::string name, const system_config& config)
{
    name = wire::normalize_name(name);
    if (wire::classify_name(name) != wire::special_domain::ordinary || name.ends_with('.'))
    {
        if (name.ends_with('.') && name.size() > 1)
        {
            name.pop_back();
        }
        return {std::move(name)};
    }
    std::vector<std::string> names;
    bool bare_added = std::count(name.begin(), name.end(), '.') >= config.ndots;
    if (bare_added)
    {
        names.push_back(name);
    }
    for (const auto& suffix : config.search)
    {
        if (suffix == ".")
        {
            if (!bare_added)
            {
                names.push_back(name);
                bare_added = true;
            }
            continue;
        }
        auto qualified = name;
        qualified += '.';
        qualified += suffix;
        try
        {
            wire::validate_name(qualified);
            names.push_back(std::move(qualified));
        }
        catch (const std::invalid_argument&)
        {
            // The suffix can push a valid input past the wire name limit.
            continue;
        }
    }
    if (!bare_added)
    {
        names.push_back(std::move(name));
    }
    return names;
}
} // namespace pace::dns
