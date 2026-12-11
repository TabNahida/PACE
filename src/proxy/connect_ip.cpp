#include "proxy/connect_ip.hpp"

#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/stream_exchange.hpp"
#include "proxy/connect_udp.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/ip_wire.hpp"

#include <atomic>
#include <charconv>
#include <deque>

#ifdef PACE_HAS_HTTP3
#include <pace/http3/protocol.hpp>
#endif

namespace pace::proxy
{
namespace
{
using clock = std::chrono::steady_clock;

constexpr std::string_view target_variable = "{target}";
constexpr std::string_view protocol_variable = "{ipproto}";
// Characters an expanded {target} or {ipproto} may contain.
constexpr std::string_view value_characters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_~%*";

std::array<std::uint8_t, 16> to_array(const ip_literal& literal)
{
    std::array<std::uint8_t, 16> result{};
    std::copy_n(literal.bytes.begin(), literal.family == AF_INET ? 4 : 16, result.begin());
    return result;
}

bool dns_name(std::string_view name)
{
    if (name.ends_with('.'))
    {
        name.remove_suffix(1);
    }
    if (name.empty() || name.size() > 253 || name.find_first_not_of("0123456789.") == std::string_view::npos)
    {
        return false;
    }
    while (!name.empty())
    {
        const auto dot = name.find('.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-'
            || label.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")
                   != std::string_view::npos)
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            return true;
        }
        name.remove_prefix(dot + 1);
    }
    return false;
}

// A valid {target}: "*", a DNS name, or an IP prefix with zero host bits (RFC 9484 section 4.6).
bool valid_target(std::string_view target)
{
    return target == "*" || ip_prefix::parse(target).has_value() || dns_name(target);
}

std::string encode_target(std::string_view target)
{
    std::string encoded;
    for (const char c : target)
    {
        if (c == ':')
        {
            encoded.append("%3A");
        }
        else if (c == '/')
        {
            encoded.append("%2F");
        }
        else
        {
            encoded.push_back(c);
        }
    }
    return encoded;
}

std::optional<std::string> decode_target(std::string_view encoded)
{
    if (encoded.empty() || encoded.size() > std::size_t{3} * 253
        || encoded.find_first_not_of(value_characters) != std::string_view::npos)
    {
        return std::nullopt;
    }
    std::string target;
    while (!encoded.empty())
    {
        if (encoded.front() == '%')
        {
            if (encoded.size() < 3)
            {
                return std::nullopt;
            }
            const auto code = ascii::to_lower(std::string(encoded.substr(1, 2)));
            if (code == "3a")
            {
                target.push_back(':');
            }
            else if (code == "2f")
            {
                target.push_back('/');
            }
            else
            {
                // Only ':' and '/' need encoding; IPv6 zone identifiers are not supported (section 4.6).
                return std::nullopt;
            }
            encoded.remove_prefix(3);
        }
        else
        {
            target.push_back(encoded.front());
            encoded.remove_prefix(1);
        }
    }
    if (!valid_target(target))
    {
        return std::nullopt;
    }
    return target;
}

std::optional<std::optional<std::uint8_t>> decode_protocol(std::string_view text)
{
    if (text == "*")
    {
        return std::optional<std::uint8_t>{};
    }
    unsigned value = 256;
    const auto* first = text.data();
    const auto* end = first + text.size();
    const auto parsed = std::from_chars(first, end, value);
    if (text.empty() || text.size() > 3 || parsed.ec != std::errc{} || parsed.ptr != end || value > 255)
    {
        return std::nullopt;
    }
    return std::optional<std::uint8_t>(static_cast<std::uint8_t>(value));
}

bool is_connect_ip(const http::request& req)
{
    return req.connect_protocol == "connect-ip" || ascii::iequals(req.header("Upgrade"), "connect-ip");
}

bool valid_request(const http::request& req)
{
    const auto& headers = req.headers;
    if (headers.find("Content-Length") != headers.end() || headers.find("Content-Type") != headers.end()
        || headers.find("Transfer-Encoding") != headers.end() || req.chunked || !req.body.empty())
    {
        return false;
    }
    if (req.version == "HTTP/1.1")
    {
        return req.method == "GET" && has_upgrade_token(headers, "connect-ip") && !req.header("host").empty();
    }
    return (req.version == "HTTP/2" || req.version == "HTTP/3") && req.method == "CONNECT"
           && req.connect_protocol == "connect-ip";
}

bool icmp(std::uint8_t version, std::uint8_t protocol) noexcept
{
    return protocol == (version == 4 ? ip_wire::icmp : ip_wire::icmpv6);
}

bool assigned(
    const std::vector<ip_assignment>& entries,
    std::uint8_t version,
    const std::array<std::uint8_t, 16>& address
)
{
    return std::ranges::any_of(
        entries,
        [&](const ip_assignment& entry)
        {
            return entry.prefix.version == version
                   && entry.prefix.contains(std::span(address).first(ip_wire::address_size(version)));
        }
    );
}

bool routed(
    const std::vector<ip_route>& routes,
    std::uint8_t version,
    const std::array<std::uint8_t, 16>& address,
    std::uint8_t protocol
)
{
    return std::ranges::any_of(
        routes,
        [&](const ip_route& route)
        {
            return route.version == version && ip_wire::compare(route.start, address) <= 0
                   && ip_wire::compare(address, route.end) <= 0
                   && (!route.protocol || route.protocol == protocol || icmp(version, protocol));
        }
    );
}

enum class verdict
{
    accepted,
    bad_source,
    no_route,
    prohibited
};

struct session_slot
{
    std::atomic<std::size_t>& active;
    bool acquired = false;

    session_slot(std::atomic<std::size_t>& count, std::size_t limit)
        : active(count)
    {
        auto previous = active.load(std::memory_order_relaxed);
        while (previous < limit)
        {
            if (active.compare_exchange_weak(previous, previous + 1, std::memory_order_relaxed))
            {
                acquired = true;
                break;
            }
        }
    }

    session_slot(const session_slot&) = delete;
    session_slot& operator=(const session_slot&) = delete;

    ~session_slot()
    {
        if (acquired)
        {
            active.fetch_sub(1, std::memory_order_relaxed);
        }
    }
};

[[noreturn]] void tunnel_ended()
{
    throw std::system_error(std::make_error_code(std::errc::connection_aborted), "CONNECT-IP tunnel ended");
}
} // namespace

std::optional<ip_prefix> ip_prefix::parse(std::string_view text)
{
    const auto slash = text.find('/');
    const auto literal = parse_ip(std::string(text.substr(0, slash)), false);
    if (literal.family == AF_UNSPEC)
    {
        return std::nullopt;
    }
    ip_prefix result{.version = static_cast<std::uint8_t>(literal.family == AF_INET ? 4 : 6)};
    result.address = to_array(literal);
    result.length = static_cast<std::uint8_t>(ip_wire::address_size(result.version) * 8);
    if (slash != std::string_view::npos)
    {
        const auto digits = text.substr(slash + 1);
        unsigned length = 256;
        const auto* first = digits.data();
        const auto* end = first + digits.size();
        const auto parsed = std::from_chars(first, end, length);
        if (digits.empty() || digits.size() > 3 || parsed.ec != std::errc{} || parsed.ptr != end || length > 128)
        {
            return std::nullopt;
        }
        result.length = static_cast<std::uint8_t>(length);
    }
    if (!ip_wire::valid_prefix(result))
    {
        return std::nullopt;
    }
    return result;
}

std::string ip_prefix::to_string() const
{
    std::array<char, INET6_ADDRSTRLEN> text{};
    if (!ip_wire::valid_version(version)
        || !::inet_ntop(version == 4 ? AF_INET : AF_INET6, address.data(), text.data(), text.size()))
    {
        return {};
    }
    return std::string(text.data()) + "/" + std::to_string(length);
}

bool ip_prefix::contains(std::span<const std::uint8_t> candidate) const noexcept
{
    if (candidate.size() != ip_wire::address_size(version) || length > candidate.size() * 8)
    {
        return false;
    }
    const std::size_t whole = length / 8U;
    if (!std::equal(address.begin(), address.begin() + static_cast<std::ptrdiff_t>(whole), candidate.begin()))
    {
        return false;
    }
    const unsigned rest = length % 8U;
    if (!rest)
    {
        return true;
    }
    const auto mask = static_cast<std::uint8_t>(0xffU << (8 - rest));
    return (address[whole] & mask) == (candidate[whole] & mask);
}

ip_route ip_route::from_prefix(const ip_prefix& prefix, std::uint8_t protocol) noexcept
{
    ip_route route{.version = prefix.version, .start = prefix.address, .end = prefix.address, .protocol = protocol};
    const auto bits = ip_wire::address_size(prefix.version) * 8;
    for (std::size_t bit = prefix.length; bit < bits; ++bit)
    {
        route.end[bit / 8] |= static_cast<std::uint8_t>(0x80U >> (bit % 8));
    }
    return route;
}

connect_ip_template::connect_ip_template(std::string_view pattern)
{
    if (!pattern.starts_with('/') || pattern.find_first_of("#\\") != std::string_view::npos || pattern.size() > 4096
        || std::ranges::any_of(pattern, [](unsigned char c) { return c <= 0x20 || c >= 0x7f; }))
    {
        throw std::invalid_argument("invalid CONNECT-IP URI template");
    }
    const auto target = pattern.find(target_variable);
    const auto protocol = pattern.find(protocol_variable);
    has_target_ = target != std::string_view::npos;
    has_protocol_ = protocol != std::string_view::npos;
    target_first_ = !has_protocol_ || (has_target_ && target < protocol);
    if (has_target_ && has_protocol_)
    {
        const auto first = target_first_ ? target : protocol;
        const auto first_size = target_first_ ? target_variable.size() : protocol_variable.size();
        const auto second = target_first_ ? protocol : target;
        const auto second_size = target_first_ ? protocol_variable.size() : target_variable.size();
        prefix_ = pattern.substr(0, first);
        delimiter_ = pattern.substr(first + first_size, second - first - first_size);
        suffix_ = pattern.substr(second + second_size);
        // Only a character no expanded value contains splits every path in one place.
        if (delimiter_.empty() || delimiter_.find_first_not_of(value_characters) == std::string::npos)
        {
            throw std::invalid_argument("CONNECT-IP template needs a separator such as '/' between the variables");
        }
    }
    else if (has_target_ || has_protocol_)
    {
        const auto at = has_target_ ? target : protocol;
        prefix_ = pattern.substr(0, at);
        suffix_ = pattern.substr(at + (has_target_ ? target_variable.size() : protocol_variable.size()));
    }
    else
    {
        prefix_ = pattern;
    }
    for (const auto* literal : {&prefix_, &delimiter_, &suffix_})
    {
        if (literal->find_first_of("{}") != std::string::npos)
        {
            throw std::invalid_argument("CONNECT-IP template takes only {target} and {ipproto}, each once");
        }
    }
}

std::string connect_ip_template::expand(const ip_scope& scope) const
{
    if (!valid_target(scope.target))
    {
        throw std::invalid_argument("invalid CONNECT-IP target");
    }
    if ((!has_target_ && scope.target != "*") || (!has_protocol_ && scope.protocol))
    {
        throw std::invalid_argument("the CONNECT-IP template cannot express this scope");
    }
    const auto target = encode_target(scope.target);
    const auto protocol = scope.protocol ? std::to_string(*scope.protocol) : std::string("*");
    if (has_target_ && has_protocol_)
    {
        return prefix_ + (target_first_ ? target : protocol) + delimiter_ + (target_first_ ? protocol : target)
               + suffix_;
    }
    if (has_target_ || has_protocol_)
    {
        return prefix_ + (has_target_ ? target : protocol) + suffix_;
    }
    return prefix_;
}

std::optional<ip_scope> connect_ip_template::parse(std::string_view path) const
{
    if (!path.starts_with(prefix_) || !path.ends_with(suffix_) || path.size() < prefix_.size() + suffix_.size())
    {
        return std::nullopt;
    }
    if (!has_target_ && !has_protocol_)
    {
        return path == prefix_ ? std::optional(ip_scope{}) : std::nullopt;
    }
    path.remove_prefix(prefix_.size());
    path.remove_suffix(suffix_.size());
    std::string_view target = "*";
    std::string_view protocol = "*";
    if (has_target_ && has_protocol_)
    {
        const auto split = path.find(delimiter_);
        if (split == std::string_view::npos || path.find(delimiter_, split + 1) != std::string_view::npos)
        {
            return std::nullopt;
        }
        const auto first = path.substr(0, split);
        const auto second = path.substr(split + delimiter_.size());
        target = target_first_ ? first : second;
        protocol = target_first_ ? second : first;
    }
    else
    {
        (has_target_ ? target : protocol) = path;
    }
    auto decoded_target = decode_target(target);
    auto decoded_protocol = decode_protocol(protocol);
    if (!decoded_target || !decoded_protocol)
    {
        return std::nullopt;
    }
    return ip_scope{std::move(*decoded_target), *decoded_protocol};
}

struct ip_tunnel::state : std::enable_shared_from_this<ip_tunnel::state>
{
    state(io_context& context, bool is_server)
        : io(context)
        , server(is_server)
        , configuration(context, 1)
    {
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    ~state()
    {
        if (inbox && !inbox->ended)
        {
            inbox->on_capsule = {};
            inbox->on_finish = {};
        }
    }

    io_context& io;
    bool server;
    std::optional<http::datagram_tunnel> tunnel;

    // The request stream and the tunnel's datagrams.
    http::datagram_tunnel& connect_stream()
    {
        if (!tunnel)
        {
            throw std::logic_error("CONNECT-IP tunnel without its request stream");
        }
        return *tunnel;
    }

    http::detail::datagram_inbox* inbox = nullptr;
    // A client keeps its connection.
    std::shared_ptr<void> session;
#ifdef PACE_HAS_HTTP3
    std::shared_ptr<http3::connection> http3_session;
#endif
    ip_scope scope;
    // The addresses a proxy resolved or parsed from the scope's target; empty for "*".
    std::vector<ip_prefix> remote;
    std::string user;
    std::vector<ip_assignment> local, peer;
    // What the peer's ADDRESS_ASSIGN and ROUTE_ADVERTISEMENT allow in the packet checks. A client trusts its proxy;
    // a proxy uses what its client assigned or advertised only when the application approves it.
    std::vector<ip_assignment> trusted_local;
    std::vector<ip_route> trusted_routes;
    std::function<bool(const std::vector<ip_assignment>&)> approve_addresses;
    std::function<bool(const std::vector<ip_route>&)> approve_routes;
    std::vector<ip_route> routes, advertised;
    std::vector<ip_address_request> requests;
    std::set<std::uint64_t> peer_request_ids, own_request_ids;
    std::deque<std::vector<std::byte>> held;
    channel<bool> configuration;
    // The malformed capsule that ended the tunnel: receive() and wait_for_configuration() report it at every call
    // after the end, whichever transport parsed the capsule and whenever it did.
    std::exception_ptr failure;
    std::uint64_t dropped = 0, rejected = 0, version = 0;
    clock::time_point last_activity = clock::now();
    clock::time_point icmp_window{};
    unsigned icmp_sent = 0;
    bool ended = false;

    // Capsules arrive through the HTTP/3 inbox, or inside tunnel->receive() on HTTP/2 and HTTP/1.1.
    void install(http::detail::datagram_inbox& incoming)
    {
        inbox = &incoming;
        const std::weak_ptr<state> self = shared_from_this();
        // The inbox calls this from its own finish(), after recording the capsule error that ended it, if any.
        incoming.on_finish = [self, &incoming]
        {
            if (const auto current = self.lock())
            {
                current->finish(incoming.failure);
            }
        };
        // observe() replays the capsules the connection held until now, and calls on_finish if the tunnel already
        // ended. A malformed held capsule fails the tunnel as one the connection reads later does.
        try
        {
            http::datagram_access::observe(incoming, ip_wire::capsule, observer());
        }
        catch (const http::capsule_error&)
        {
            if (!incoming.ended)
            {
                incoming.finish(std::current_exception());
                return;
            }
            // The connection ended the tunnel before this end observed it (a FIN, a reset, an oversized DATAGRAM
            // capsule), and observe() threw before it could call on_finish, which finish() no longer would. Record
            // the capsule error on the inbox too, so that the HTTP/3 connection resets the stream with
            // H3_MESSAGE_ERROR.
            if (!incoming.failure)
            {
                incoming.failure = std::current_exception();
            }
            incoming.on_finish = {};
            finish(std::current_exception());
        }
    }

    void install_stream()
    {
        http::datagram_access::observe(connect_stream(), ip_wire::capsule, observer());
    }

    std::function<void(std::uint64_t, std::string)> observer()
    {
        const std::weak_ptr<state> self = shared_from_this();
        return [self](std::uint64_t type, const std::string& value)
        {
            if (const auto current = self.lock())
            {
                current->capsule(type, value);
            }
        };
    }

    // The first end is the one reported: a malformed capsule after close() does not replace it.
    void finish(std::exception_ptr error = {}) noexcept
    {
        if (!ended)
        {
            failure = std::move(error);
        }
        ended = true;
        configuration.close();
    }

    // At the end of the tunnel, the malformed capsule that ended it.
    void check_failure() const
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

    // The next datagram, or an observed capsule on the Capsule Protocol path. A malformed capsule found here ends the
    // tunnel as one the HTTP/3 connection finds does; other failures of the stream propagate as they are.
    task<http::datagram_access::received> next_event()
    {
        try
        {
            co_return co_await http::datagram_access::receive_any(connect_stream());
        }
        catch (const http::capsule_error&)
        {
            finish(std::current_exception());
            throw;
        }
    }

    // A malformed capsule fails the tunnel (RFC 9484 section 4.7; RFC 9297 section 3.3).
    void capsule(std::uint64_t type, std::string_view value)
    {
        switch (type)
        {
            case ip_wire::address_assign:
            {
                auto entries = ip_wire::parse_assign(value);
                if (!entries)
                {
                    throw http::capsule_error("malformed ADDRESS_ASSIGN capsule");
                }
                // RFC 9484 section 4.7.1: a nonzero Request ID answers one of this end's requests. Entries that answer
                // no request are not this end's addresses; rejections are not either.
                std::erase_if(
                    *entries,
                    [this](const ip_assignment& entry)
                    {
                        return ip_wire::rejection(entry.prefix)
                               || (entry.request_id && !own_request_ids.contains(entry.request_id));
                    }
                );
                local = std::move(*entries);
                if (!server || (approve_addresses && approve_addresses(local)))
                {
                    trusted_local = local;
                }
                else
                {
                    trusted_local.clear();
                }
                break;
            }
            case ip_wire::address_request:
            {
                auto entries = ip_wire::parse_request(value);
                if (!entries || requests.size() + entries->size() > ip_wire::max_entries)
                {
                    throw http::capsule_error("malformed ADDRESS_REQUEST capsule");
                }
                for (const auto& entry : *entries)
                {
                    if (!peer_request_ids.insert(entry.request_id).second
                        || peer_request_ids.size() > 16 * ip_wire::max_entries)
                    {
                        throw http::capsule_error("reused or excessive ADDRESS_REQUEST ID");
                    }
                }
                requests.insert(requests.end(), entries->begin(), entries->end());
                break;
            }
            case ip_wire::route_advertisement:
            {
                auto entries = ip_wire::parse_routes(value);
                if (!entries)
                {
                    throw http::capsule_error("malformed ROUTE_ADVERTISEMENT capsule");
                }
                routes = std::move(*entries);
                if (!server || (approve_routes && approve_routes(routes)))
                {
                    trusted_routes = routes;
                }
                else
                {
                    trusted_routes.clear();
                }
                break;
            }
            default:
                return;
        }
        ++version;
        (void)configuration.try_send(true);
    }

    // Whether the remote end of a packet (the destination of one this end receives on a proxy, the source of one it
    // sends) is inside the request's scope.
    bool in_scope(const ip_wire::packet_info& info, const std::array<std::uint8_t, 16>& remote_address) const
    {
        if (scope.protocol && *scope.protocol != info.protocol && !icmp(info.version, info.protocol))
        {
            return false;
        }
        return remote.empty()
               || std::ranges::any_of(
                   remote,
                   [&](const ip_prefix& prefix)
                   {
                       return prefix.version == info.version
                              && prefix.contains(std::span(remote_address).first(ip_wire::address_size(info.version)));
                   }
               );
    }

    // A proxy checks a client's packets only against what the proxy itself assigned and advertised, unless the
    // application approved the client's own assignments or routes.
    verdict check_incoming(const ip_wire::packet_info& info) const
    {
        if (!assigned(peer, info.version, info.source)
            && !routed(trusted_routes, info.version, info.source, info.protocol))
        {
            return verdict::bad_source;
        }
        if (!assigned(trusted_local, info.version, info.destination)
            && !routed(advertised, info.version, info.destination, info.protocol))
        {
            return verdict::no_route;
        }
        return in_scope(info, server ? info.destination : info.source) ? verdict::accepted : verdict::prohibited;
    }

    bool check_outgoing(const ip_wire::packet_info& info) const
    {
        return (assigned(trusted_local, info.version, info.source)
                || routed(advertised, info.version, info.source, info.protocol))
               && (assigned(peer, info.version, info.destination)
                   || routed(trusted_routes, info.version, info.destination, info.protocol))
               && in_scope(info, server ? info.source : info.destination);
    }

    // An address of this end to send an ICMP error from: the invoking packet's destination when this end may send
    // from it, else one of its assigned addresses or advertised routes.
    std::optional<std::array<std::uint8_t, 16>> icmp_source(const ip_wire::packet_info& info) const
    {
        if (assigned(trusted_local, info.version, info.destination)
            || routed(advertised, info.version, info.destination, info.protocol))
        {
            return info.destination;
        }
        for (const auto& entry : trusted_local)
        {
            if (entry.prefix.version == info.version)
            {
                return entry.prefix.address;
            }
        }
        for (const auto& route : advertised)
        {
            if (route.version == info.version)
            {
                return route.start;
            }
        }
        return std::nullopt;
    }

    // At most ten ICMP errors a second (RFC 4443 section 2.4 asks for a rate limit).
    bool icmp_allowed()
    {
        const auto now = clock::now();
        if (now - icmp_window >= std::chrono::seconds(1))
        {
            icmp_window = now;
            icmp_sent = 0;
        }
        if (icmp_sent >= 10)
        {
            return false;
        }
        ++icmp_sent;
        return true;
    }

    task<void> answer(const ip_wire::packet_info& info, std::span<const std::byte> packet, verdict reason)
    {
        if (info.icmp_error || info.later_fragment || !ip_wire::unicast(info.version, info.source) || !icmp_allowed())
        {
            co_return;
        }
        const auto source = icmp_source(info);
        if (!source)
        {
            co_return;
        }
        const bool v4 = info.version == 4;
        // Section 7.2.1: invalid source address (code 5 for ICMPv6), no route, or administratively prohibited.
        const std::uint8_t code = reason == verdict::no_route            ? 0
                                  : reason == verdict::bad_source && !v4 ? 5
                                  : v4                                   ? 13
                                                                         : 1;
        auto error = ip_wire::icmp_error(info, packet, *source, code);
        if (error.size() <= max_packet())
        {
            (void)co_await send_datagram(error);
        }
    }

    std::size_t max_packet() const
    {
        if (ended || !tunnel)
        {
            return 0;
        }
        const auto limit = tunnel->max_payload_size();
        return limit ? limit - 1 : 0;
    }

    task<bool> send_datagram(std::span<const std::byte> packet)
    {
        std::vector<std::byte> datagram(packet.size() + 1);
        std::copy(packet.begin(), packet.end(), datagram.begin() + 1);
        try
        {
            co_return co_await connect_stream().send(datagram);
        }
        catch (const std::system_error& error)
        {
            if (error.code() == std::errc::message_size)
            {
                co_return false;
            }
            throw;
        }
    }

    // A received HTTP Datagram: the packet when it is a valid one for this tunnel.
    task<std::optional<std::vector<std::byte>>> accept(std::vector<std::byte> datagram)
    {
        auto view = std::string_view(reinterpret_cast<const char*>(datagram.data()), datagram.size());
        const auto context = http::take_varint(view);
        if (!context)
        {
            ++rejected;
            co_return std::nullopt;
        }
        if (*context != 0)
        {
            // No other context is registered (section 5).
            co_return std::nullopt;
        }
        const auto packet = std::as_bytes(std::span(view.data(), view.size()));
        const auto info = ip_wire::parse_packet(packet);
        if (!info)
        {
            ++rejected;
            co_return std::nullopt;
        }
        const auto reason = check_incoming(*info);
        if (reason != verdict::accepted)
        {
            ++rejected;
            co_await answer(*info, packet, reason);
            co_return std::nullopt;
        }
        last_activity = clock::now();
        co_return std::vector<std::byte>(packet.begin(), packet.end());
    }

    // The tunnel must carry the IPv6 minimum MTU over QUIC DATAGRAM frames (section 7.2).
    [[nodiscard]] bool mtu_ok() const
    {
        return !tunnel || !tunnel->uses_quic_datagrams() || !inbox || !inbox->quic_send_ceiling
               || inbox->quic_send_ceiling() >= ip_wire::minimum_mtu + 1;
    }

    task<void> send_capsule(std::uint64_t type, std::string value)
    {
        if (ended || !tunnel)
        {
            tunnel_ended();
        }
        co_await http::datagram_access::send_capsule(*tunnel, type, value);
    }

    void close() noexcept
    {
        if (tunnel)
        {
            tunnel->close();
        }
        finish();
#ifdef PACE_HAS_HTTP3
        if (http3_session)
        {
            http3_session->close();
        }
#endif
    }
};

ip_tunnel::ip_tunnel(std::shared_ptr<state> value) noexcept
    : state_(std::move(value))
{
}

ip_tunnel::ip_tunnel(ip_tunnel&&) noexcept = default;

ip_tunnel& ip_tunnel::operator=(ip_tunnel&& other) noexcept
{
    if (this != &other)
    {
        close();
        state_ = std::move(other.state_);
    }
    return *this;
}

ip_tunnel::~ip_tunnel()
{
    close();
}

task<ip_send_result> ip_tunnel::send(std::span<const std::byte> packet)
{
    const auto current = state_;
    if (!current || current->ended)
    {
        tunnel_ended();
    }
    const auto info = ip_wire::parse_packet(packet);
    if (!info || !current->check_outgoing(*info))
    {
        co_return ip_send_result::rejected;
    }
    if (packet.size() > current->max_packet())
    {
        co_return ip_send_result::too_big;
    }
    if (!co_await current->send_datagram(packet))
    {
        co_return ip_send_result::dropped;
    }
    current->last_activity = clock::now();
    co_return ip_send_result::sent;
}

task<std::optional<std::vector<std::byte>>> ip_tunnel::receive()
{
    const auto current = state_;
    for (;;)
    {
        // A malformed capsule drops the packets still waiting, as the HTTP/3 inbox drops its queued datagrams.
        current->check_failure();
        if (!current->held.empty())
        {
            auto packet = std::move(current->held.front());
            current->held.pop_front();
            co_return packet;
        }
        if (current->ended)
        {
            current->check_failure();
            co_return std::nullopt;
        }
        auto next = co_await current->next_event();
        if (next.ended)
        {
            current->finish();
            current->check_failure();
            co_return std::nullopt;
        }
        if (!next.datagram)
        {
            continue;
        }
        if (auto packet = co_await current->accept(std::move(*next.datagram)))
        {
            co_return packet;
        }
    }
}

task<void> ip_tunnel::wait_for_configuration()
{
    const auto current = state_;
    const auto start = current->version;
    while (current->version == start)
    {
        if (current->ended)
        {
            current->check_failure();
            tunnel_ended();
        }
        if (current->inbox)
        {
            (void)co_await current->configuration.receive();
            continue;
        }
        auto next = co_await current->next_event();
        if (next.ended)
        {
            current->finish();
            current->check_failure();
            tunnel_ended();
        }
        if (!next.datagram)
        {
            continue;
        }
        if (auto packet = co_await current->accept(std::move(*next.datagram)))
        {
            if (current->held.size() < 16)
            {
                current->held.push_back(std::move(*packet));
            }
            else
            {
                ++current->dropped;
            }
        }
    }
}

task<void> ip_tunnel::assign(std::vector<ip_assignment> addresses)
{
    const auto current = state_;
    if (addresses.size() > ip_wire::max_entries
        || !std::ranges::all_of(
            addresses,
            [](const auto& entry)
            { return entry.request_id <= http::max_varint && ip_wire::valid_prefix(entry.prefix); }
        ))
    {
        throw std::invalid_argument("invalid CONNECT-IP address assignment");
    }
    auto value = ip_wire::encode_assign(addresses);
    std::erase_if(addresses, [](const ip_assignment& entry) { return ip_wire::rejection(entry.prefix); });
    current->peer = std::move(addresses);
    co_await current->send_capsule(ip_wire::address_assign, std::move(value));
}

task<void> ip_tunnel::request_addresses(std::vector<ip_address_request> requests)
{
    const auto current = state_;
    std::set<std::uint64_t> ids;
    if (requests.empty() || requests.size() > ip_wire::max_entries
        || !std::ranges::all_of(
            requests,
            [&](const auto& entry)
            {
                return entry.request_id && entry.request_id <= http::max_varint && ids.insert(entry.request_id).second
                       && !current->own_request_ids.contains(entry.request_id) && ip_wire::valid_prefix(entry.prefix);
            }
        ))
    {
        throw std::invalid_argument("invalid CONNECT-IP address request");
    }
    // The whole batch is checked and encoded before any ID counts as used.
    auto value = ip_wire::encode_request(requests);
    current->own_request_ids.insert(ids.begin(), ids.end());
    co_await current->send_capsule(ip_wire::address_request, std::move(value));
}

task<void> ip_tunnel::advertise(std::vector<ip_route> routes)
{
    const auto current = state_;
    ip_wire::sort_routes(routes);
    if (routes.size() > ip_wire::max_entries || !std::ranges::all_of(routes, ip_wire::valid_route)
        || !ip_wire::ordered_routes(routes))
    {
        throw std::invalid_argument("invalid or overlapping CONNECT-IP routes");
    }
    current->advertised = routes;
    co_await current->send_capsule(ip_wire::route_advertisement, ip_wire::encode_routes(routes));
}

const std::vector<ip_assignment>& ip_tunnel::local_addresses() const noexcept
{
    return state_->local;
}

const std::vector<ip_assignment>& ip_tunnel::peer_addresses() const noexcept
{
    return state_->peer;
}

const std::vector<ip_route>& ip_tunnel::routes() const noexcept
{
    return state_->routes;
}

const std::vector<ip_route>& ip_tunnel::advertised_routes() const noexcept
{
    return state_->advertised;
}

std::vector<ip_address_request> ip_tunnel::take_address_requests()
{
    return std::exchange(state_->requests, {});
}

const ip_scope& ip_tunnel::scope() const noexcept
{
    return state_->scope;
}

const std::string& ip_tunnel::user() const noexcept
{
    return state_->user;
}

std::size_t ip_tunnel::max_packet_size() const
{
    return state_ ? state_->max_packet() : 0;
}

std::uint64_t ip_tunnel::dropped_incoming() const noexcept
{
    return state_ ? state_->dropped + (state_->tunnel ? state_->tunnel->dropped_incoming() : 0) : 0;
}

std::uint64_t ip_tunnel::rejected_incoming() const noexcept
{
    return state_ ? state_->rejected : 0;
}

bool ip_tunnel::is_open() const noexcept
{
    return state_ && !state_->ended;
}

io_context& ip_tunnel::context() const noexcept
{
    return state_->io;
}

void ip_tunnel::close() noexcept
{
    // Also after the end, which leaves the request stream and a client's connection to close() or destruction.
    if (state_)
    {
        state_->close();
    }
}

task<ip_tunnel> ip_tunnel_access::client(opened_datagrams opened, ip_scope scope, deadline expires)
{
    auto current = std::make_shared<ip_tunnel::state>(opened.tunnel.context(), false);
    current->session = std::move(opened.session);
#ifdef PACE_HAS_HTTP3
    current->http3_session = std::move(opened.http3_session);
#endif
    current->scope = std::move(scope);
    if (const auto prefix = ip_prefix::parse(current->scope.target))
    {
        current->remote.push_back(*prefix);
    }
    current->tunnel.emplace(std::move(opened.tunnel));
    ip_tunnel result(current);
    if (auto* incoming = http::datagram_access::inbox(*current->tunnel))
    {
        current->install(*incoming);
    }
    else
    {
        current->install_stream();
    }
    // Over QUIC DATAGRAM frames, wait until path MTU discovery lets 1280-byte packets through (section 7.2). A tunnel
    // that ended before or meanwhile (a malformed capsule, a reset, the end of the response) is returned as it is,
    // as over HTTP/2: its calls report how it ended.
    if (!current->ended
        && (!current->mtu_ok()
            || !co_await with_deadline(
                expires,
                http::datagram_access::wait_payload_size(current->connect_stream(), ip_wire::minimum_mtu + 1)
            ))
        && !current->ended)
    {
        throw std::system_error(
            std::make_error_code(std::errc::message_size),
            "CONNECT-IP path cannot carry 1280-byte packets"
        );
    }
    if (current->ended)
    {
        // Resets the request stream if it is still open (H3_MESSAGE_ERROR after a malformed capsule).
        current->connect_stream().close();
    }
    co_return result;
}

namespace
{
struct connect_ip_handler
{
    connect_ip_options options;
    std::atomic<std::size_t> active{0};

    explicit connect_ip_handler(connect_ip_options value)
        : options(std::move(value))
    {
    }

    // The scope's target as addresses: a prefix as it is, a DNS name resolved, "*" none. Empty on DNS failure.
    task<std::optional<std::vector<ip_prefix>>> resolve(const ip_scope& scope) const
    {
        std::vector<ip_prefix> remote;
        if (scope.target == "*")
        {
            co_return remote;
        }
        if (const auto prefix = ip_prefix::parse(scope.target))
        {
            remote.push_back(*prefix);
            co_return remote;
        }
        const auto token = co_await this_task::cancellation();
        try
        {
            auto addresses =
                co_await with_deadline(deadline::after(options.setup_timeout), resolve_addresses(scope.target));
            for (const auto& address : addresses)
            {
                if (const auto prefix = ip_prefix::parse(address))
                {
                    remote.push_back(*prefix);
                }
            }
        }
        catch (const std::system_error&)
        {
            token.throw_if_cancelled();
        }
        if (remote.empty())
        {
            co_return std::nullopt;
        }
        co_return remote;
    }

    static task<void> watch_idle(const ip_tunnel_access::state& tunnel, std::chrono::milliseconds timeout)
    {
        while (clock::now() < tunnel.last_activity + timeout)
        {
            co_await this_context().sleep_for(tunnel.last_activity + timeout - clock::now());
        }
    }

    static task<void> stop_group(task_group& group, task<void> work)
    {
        try
        {
            co_await std::move(work);
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): cancellation or the end of the tunnel
        {
        }
        group.cancel();
    }

    task<unsigned> handle(http::request& req, http::body_writer& writer)
    {
        auto scope = options.uri.parse(req.target);
        if (!scope || !valid_request(req))
        {
            co_return 400;
        }
        std::string user;
        if (options.authenticate)
        {
            auto identity = co_await options.authenticate(req);
            if (!identity)
            {
                co_return 407;
            }
            user = std::move(*identity);
        }
        const ip_access_request access{
            req.connection ? req.connection->peer.value_or(tcp::endpoint{"", 0}) : tcp::endpoint{"", 0},
            user,
            *scope
        };
        // Without a policy, only authenticated callers are allowed.
        const bool allowed =
            options.authorize ? co_await options.authorize(access) : static_cast<bool>(options.authenticate);
        if (!allowed)
        {
            co_return 403;
        }
        const session_slot slot(active, options.max_sessions);
        if (!slot.acquired)
        {
            co_return 503;
        }
        auto remote = co_await resolve(*scope);
        if (!remote)
        {
            co_return 502;
        }
        auto current = std::make_shared<ip_tunnel_access::state>(this_context(), true);
        current->scope = std::move(*scope);
        current->remote = std::move(*remote);
        current->user = std::move(user);
        current->approve_addresses = options.approve_client_addresses;
        current->approve_routes = options.approve_client_routes;
        auto* incoming = http::stream_exchange::datagram_inbox(writer);
        if (incoming)
        {
            // Before the response: capsules the client sent with its request are kept for the tunnel.
            current->install(*incoming);
        }
        http::response head{};
        if (req.version == "HTTP/1.1")
        {
            head.status = 101;
            head.headers.push_back({"Upgrade", "connect-ip"});
        }
        current->tunnel.emplace(co_await writer.accept_datagrams(std::move(head)));
        if (!incoming)
        {
            current->install_stream();
        }
        auto tunnel = ip_tunnel_access::make(current);
        if (!current->mtu_ok())
        {
            tunnel.close();
            co_return 0;
        }
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(stop_group(group, watch_idle(*current, options.idle_timeout)));
                try
                {
                    co_await options.handle(tunnel);
                }
                catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the tunnel ended or idled out
                {
                }
                group.cancel();
            }
        );
        co_return 0;
    }
};
} // namespace

http::handler connect_ip(connect_ip_options options)
{
    if (!options.handle || !options.max_sessions || options.idle_timeout.count() <= 0
        || options.setup_timeout.count() <= 0)
    {
        throw std::invalid_argument("invalid CONNECT-IP options");
    }
    auto state = std::make_shared<connect_ip_handler>(std::move(options));
    return http::detail::streaming_route{
        [state](http::request req, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            const auto result = co_await state->handle(req, writer);
            if (result)
            {
                http::response head{};
                head.status = result;
                if (result == 407)
                {
                    head.headers.push_back({"Proxy-Authenticate", "Basic realm=\"CONNECT-IP\""});
                }
                if (result == 502)
                {
                    head.headers.push_back({"Proxy-Status", "PACE; error=dns_error"});
                }
                co_await writer.start(std::move(head), 0);
            }
        },
        [](const http::request&) { return http::detail::immediate_response(http::text("", 405)); },
        is_connect_ip
    };
}

} // namespace pace::proxy
