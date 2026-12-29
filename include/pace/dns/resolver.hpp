#pragma once
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/task.hpp>
#include <pace/runtime/this_context.hpp>
#ifdef PACE_HAS_DNS
#include <pace/dns/records.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/datagram_transport.hpp>
#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include <pace/runtime/blocking.hpp>
#include <pace/runtime/runtime.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace pace::dns
{
/// Address family requested from, or reported by, a lookup.
enum class family
{
    any,  ///< A and AAAA records (request only).
    ipv4, ///< A records.
    ipv6  ///< AAAA records.
};

/// One resolved address.
struct address
{
    /// ipv4 or ipv6, never any.
    family type = family::ipv4;
    /// Numeric address text, usable in tcp::endpoint and udp::endpoint.
    std::string text{};
};

/// A successful address lookup: at least one address, deduplicated, in answer order.
struct resolution
{
    /// Canonical name after CNAMEs.
    std::string canonical_name{};
    /// Resolved addresses.
    std::vector<address> addresses{};
    /// The smallest TTL of the address records and of the CNAMEs leading to them, over both families for
    /// family::any; on a cache hit, the remaining lifetime bounded by resolver_options::max_ttl. Zero for numeric
    /// addresses, localhost and hosts-file entries.
    std::chrono::seconds ttl{};
};

/// Immutable upstream configuration: dns_over_tls, dns_over_https, dns_over_quic, custom_dns_transport,
/// proxy::udp_dns_transport.
struct transport;

/// How each query reaches a server, supplied by the application: an outbound such as a proxy protocol client, a
/// tunnel or a socket bound to an interface, in place of PACE's own sockets. Both functions are called on the
/// resolver's context with the numeric server endpoint, inside the lookup's cancellation and deadline, which they must
/// honour themselves. What they return need not observe task cancellation: PACE closes it when it no longer needs it,
/// and at once when a query waiting on it is cancelled or expires. The transport and its captures live as long as a
/// copy of the options or a resolver using them; cached answers do not keep them alive.
struct custom_transport
{
    /// Opens a datagram path to `server` for one UDP query (plaintext DNS) or one QUIC connection (DNS over QUIC).
    /// Only datagrams whose sender equals `server` (address text, port and scope) are accepted, so the path should
    /// report the sender in the same numeric form and, like PACE's own queries, use a fresh random local port.
    std::function<task<any_datagram_transport<udp::endpoint>>(const udp::endpoint& server)> open_datagram{};
    /// Opens a connected byte stream to `server` for DNS over TCP, or for the TLS of DNS over TLS or HTTPS, which
    /// PACE layers on top. An idle stream may be reused for later queries until the idle timeout.
    std::function<task<any_stream>(const tcp::endpoint& server)> open_stream{};
};

/// Plaintext DNS whose UDP datagrams and TCP streams come from `via` instead of PACE's sockets: UDP through
/// open_datagram, retried over TCP through open_stream when the reply is truncated, or TCP only with
/// plaintext_transport::tcp or without open_datagram. Without open_stream a truncated reply fails a lookup with
/// bad_response, and resolver::exchange() returns it with the TC bit set. Supply numeric resolver_options::servers;
/// an omitted port selects 53. Throws std::invalid_argument when both functions are empty. For DNS over TLS, HTTPS
/// or QUIC through an outbound, set dot_options::via, doh_options::via or doq_options::via instead.
[[nodiscard]] std::shared_ptr<const transport> custom_dns_transport(custom_transport via);

/// A cache shared by the workers of a runtime through immutable snapshots. Copies share one cache.
class cache
{
public:
    explicit cache(runtime& workers);
    explicit cache(io_context& context);

private:
    friend class resolver;
    struct implementation;
    std::shared_ptr<implementation> impl_;
};

/// How plaintext DNS reaches a server.
enum class plaintext_transport
{
    udp_with_tcp_fallback, ///< UDP, retried over TCP when a reply is truncated.
    tcp                    ///< TCP only, including opportunistic fallback from an encrypted upstream.
};

/// Resolver configuration; invalid values throw std::invalid_argument from the resolver constructor.
struct resolver_options
{
    /// Numeric server endpoints, one "host[:port]" per element, e.g. "127.0.0.1:5353" or "[::1]:5353"; never
    /// hostnames. An omitted port selects 53, or the encrypted upstream's port. Empty uses the default servers (the
    /// platform's, or those given to set_default_servers()). Explicit servers replace the whole system
    /// configuration: the platform's search list, ndots and attempt options are not read, so names are looked up
    /// exactly as given.
    std::vector<std::string> servers{};
    /// Upstream transport (dns_over_tls, dns_over_https, dns_over_quic, custom_dns_transport,
    /// proxy::udp_dns_transport). Empty selects plaintext DNS over PACE's sockets.
    std::shared_ptr<const transport> upstream{};
    /// Plaintext DNS transport.
    plaintext_transport plaintext = plaintext_transport::udp_with_tcp_fallback;
    /// Whole lookup, including retries; (0, 24 h].
    std::chrono::milliseconds timeout{5000};
    /// Attempts per server, 1..10. Empty: the platform's attempts with the default servers, otherwise 2.
    std::optional<unsigned> tries{};
    /// Idle lifetime of persistent DNS over TCP, TLS or QUIC connections; (0, 24 h].
    std::chrono::milliseconds tcp_idle_timeout{10000};
    /// Randomize question case and require the peer to echo it.
    bool randomize_case = false;
    /// Caps positive and negative cache lifetimes; zero bypasses the cache. Must not be negative.
    std::chrono::seconds max_ttl{3600};
    /// Empty uses the cache owned by the worker runtime or standalone context.
    std::optional<cache> shared_cache{};
};

/// Sets the servers that resolvers without resolver_options::servers or upstream use in place of the platform's,
/// one numeric "host[:port]" per element; an empty list returns to the platform's servers. This is the one
/// process-wide DNS setting: it applies to every runtime and to the resolvers PACE creates internally (proxy
/// servers, proxy host names, URL helpers). The search list and options still come from the platform. Lookups that
/// start afterwards use the new servers. Android exposes no DNS servers to native code, so Android applications
/// pass the active network's LinkProperties.getDnsServers() here, and again when the network changes. Thread-safe.
/// Throws std::invalid_argument for an invalid entry.
void set_default_servers(std::vector<std::string> servers);
/// The servers last given to set_default_servers(); empty when the platform's servers are used. Thread-safe.
[[nodiscard]] std::vector<std::string> default_servers();

/// DNS failures, as codes of error_category(). Cancellation and whole-lookup expiry use the generic
/// std::errc::operation_canceled and std::errc::timed_out instead.
enum class errc
{
    no_data = 1,         ///< The name exists but has no records of the requested type (NODATA).
    format_error = 2,    ///< The server reported FORMERR.
    server_failure = 3,  ///< The server reported SERVFAIL.
    not_found = 4,       ///< The name does not exist (NXDOMAIN).
    not_implemented = 5, ///< The server reported NOTIMP.
    refused = 6,         ///< The server reported REFUSED.
    bad_response = 10    ///< The response was malformed or did not match the query.
};

/// The category of DNS failures, named "pace.dns".
[[nodiscard]] const std::error_category& error_category() noexcept;
/// `value` in error_category(), so that `error.code() == dns::errc::not_found` works.
[[nodiscard]] std::error_code make_error_code(errc value) noexcept;

/// A context-affine stub resolver supporting concurrent independent lookups.
/// Starting a lookup reads system resolver/hosts configuration synchronously. Network
/// DNS and retries use io_context readiness/timers, without a resolver thread.
/// resolve() owns its hostname and shared operation state, including across
/// resolver destruction. The context must outlive all submitted tasks.
class resolver
{
public:
    /// Binds the resolver to `io`. Throws std::invalid_argument for invalid options.
    explicit resolver(io_context& io, resolver_options options = {});
    /// Cancels all active lookups. Runs on the owning context, or while it is not running.
    ~resolver();
    /// A moved-from resolver may only be destroyed, assigned to, or asked context() and cancel(). Assignment first
    /// cancels the lookups of the assigned-to resolver.
    resolver(resolver&& other) noexcept;
    resolver& operator=(resolver&& other) noexcept;
    resolver(const resolver&) = delete;
    resolver& operator=(const resolver&) = delete;
    /// Resolves `hostname` using the configured search policy on the owning context.
    /// Throws std::system_error in error_category() for DNS failures, operation_canceled or timed_out, and
    /// std::logic_error for a call on another context.
    task<resolution> resolve(std::string hostname, family requested = family::any);
    /// Queries one IN data type, following aliases. A terminal dot selects an absolute name.
    /// Unnamed data types return record::as_raw(). Reserved codes 0 and 65535, OPT, TKEY, TSIG,
    /// IXFR, AXFR, MAILB, MAILA and ANY throw std::invalid_argument.
    task<answer> query(std::string name, record_type type);
    /// Forwards `message`, a complete DNS query (opcode QUERY, one IN question of any type but AXFR and IXFR, any
    /// flags and EDNS options), through the configured servers (in turn with the `rotate` option), upstream,
    /// transport, tries and plaintext fallback, and returns the matching reply as it arrived, except that it carries
    /// the query's ID. The message is copied before the call returns and is sent with a new ID (zero over DNS over
    /// HTTPS and QUIC), which invalidates a SIG(0) signature (TSIG keeps its original ID). An OPT record that ends the
    /// message without a padding option also receives EDNS padding over DNS over TLS, HTTPS and QUIC, and a
    /// 65535-byte UDP payload size over HTTPS and QUIC; nothing else changes. A truncated UDP reply is retried over
    /// TCP when TCP is available, so a reply can exceed the UDP payload size the client advertised: a hijack that
    /// answers over UDP must truncate it. A FORMERR or NOTIMP reply without a question matches by ID. NOERROR and
    /// NXDOMAIN replies are returned at once; a reply with another RCODE moves on to the remaining servers and tries,
    /// and the last such reply is returned when no server answers better. Nothing is cached or shared between calls,
    /// and search lists, hosts files, special-use names and randomize_case do not apply. Throws
    /// std::invalid_argument for a message that is not such a query, otherwise the last attempt's failure:
    /// std::system_error in error_category() (bad_response, also for a reply over a stream that does not match the
    /// query), timed_out (a UDP reply that does not match is ignored) or operation_canceled; and std::logic_error for
    /// a call on another context.
    task<std::vector<std::byte>> exchange(std::span<const std::byte> message);
    /// Cancels all active lookups, which then throw operation_canceled. Like close() on a socket it does not check
    /// its thread: calling it anywhere but on the owning context (or while that context is not running) is
    /// undefined behaviour.
    void cancel() noexcept;

    /// The owning context.
    [[nodiscard]] io_context& context() const noexcept
    {
        return *io_;
    }

private:
    friend struct resolver_access;
    struct implementation;
    io_context* io_;
    std::shared_ptr<implementation> impl_;
    static task<answer> query_impl(std::shared_ptr<implementation> state, std::string name, record_type type);
    static task<resolution> resolve_impl(std::shared_ptr<implementation> state, std::string hostname, family requested);
    static task<std::vector<std::byte>> exchange_impl(std::shared_ptr<implementation> state, std::string message);
};

/// One-shot lookup: hostname, configuration and resolver are owned by the task.
inline task<resolution> async_resolve(
    io_context& io,
    std::string hostname,
    family requested = family::any,
    resolver_options options = {}
)
{
    resolver lookup(io, std::move(options));
    co_return co_await lookup.resolve(std::move(hostname), requested);
}

/// As above, on the context that runs the task (read when the task starts).
inline task<resolution> async_resolve(
    std::string hostname,
    family requested = family::any,
    resolver_options options = {}
)
{
    co_return co_await async_resolve(this_context(), std::move(hostname), requested, std::move(options));
}

/// The blocking form, on a fresh context within the `wait` budget (30 seconds by default). Throws std::logic_error
/// on a thread that is running a PACE context.
[[nodiscard]] resolution resolve(
    std::string hostname,
    family requested = family::any,
    blocking_options wait = {},
    resolver_options options = {}
);
} // namespace pace::dns

template <>
struct std::is_error_code_enum<pace::dns::errc> : std::true_type
{
};
#endif
