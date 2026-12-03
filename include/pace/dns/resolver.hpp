#pragma once
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/task.hpp>
#include <pace/runtime/this_context.hpp>
#ifdef PACE_HAS_DNS
#include <pace/dns/records.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/runtime.hpp>

#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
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
    std::string text;
};

/// The result of a successful lookup: at least one address, deduplicated, in answer order.
struct result
{
    /// Canonical name after CNAMEs.
    std::string canonical_name;
    /// Resolved addresses.
    std::vector<address> addresses;
};

/// Immutable upstream configuration supplied by the encrypted DNS module.
struct transport;

/// A cache shared by the workers of a runtime through immutable snapshots.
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

/// Resolver configuration; invalid values throw std::invalid_argument from the resolver constructor.
struct options
{
    /// Whole lookup, including retries; (0, 24 h].
    std::chrono::milliseconds timeout{5000};
    /// Attempts per server, 1..10. The default (2) can inherit the system setting.
    unsigned tries = 2;
    /// Empty uses the system configuration (see set_system_servers). Numeric servers, e.g. "127.0.0.1:5353"
    /// or "[::1]:5353", separated by commas; never hostnames.
    std::string servers;
    bool randomize_case = false;        ///< Randomize question case and require the peer to echo it.
    std::chrono::seconds max_ttl{3600}; ///< Limits positive and negative cache lifetime. Zero bypasses the cache.
    /// Defaults to the cache owned by the worker runtime or standalone context.
    std::shared_ptr<cache> shared_cache{};
    std::shared_ptr<const transport> upstream{}; ///< Empty selects UDP with TCP fallback.
    /// Inherit system attempts when using system servers and tries is 2. Disable to explicitly use 2.
    bool use_system_attempts = true;
    /// Cap idle time for DNS over TCP or TLS, in (0, 24 h].
    std::chrono::milliseconds tcp_idle_timeout{10000};
    /// Use TCP directly for plaintext DNS, including opportunistic fallback.
    bool tcp_only = false;
};

/// Sets the servers that resolvers without options::servers or options::upstream use in place of the platform's,
/// in the options::servers format; an empty string returns to the platform's servers. The search list and
/// options still come from the platform. Lookups that start afterwards use the new servers. Android exposes no DNS
/// servers to native code, so Android applications pass the active network's LinkProperties.getDnsServers() here,
/// and again when the network changes. Thread-safe. Throws std::invalid_argument for an invalid list.
void set_system_servers(std::string_view servers);

/// DNS failures retain their historical numeric codes in this error category. Cancellation
/// and whole-lookup expiry use generic operation_canceled and timed_out instead.
const std::error_category& error_category() noexcept;

/// A context-affine stub resolver supporting concurrent independent lookups.
/// Starting a lookup reads system resolver/hosts configuration synchronously. Network
/// DNS and retries use io_context readiness/timers, without a resolver thread.
/// resolve() owns its hostname and shared operation state, including across
/// resolver destruction. cancel()/destruction must execute on the owning context
/// (or while it is not running); the context must outlive all submitted tasks.
class resolver
{
public:
    /// Binds the resolver to `io`. Throws std::invalid_argument for invalid options.
    explicit resolver(io_context& io, options configuration = {});
    /// Cancels all active lookups.
    ~resolver();
    resolver(const resolver&) = delete;
    resolver& operator=(const resolver&) = delete;
    /// Resolves `hostname` using the configured search policy on the owning context.
    /// Throws std::system_error in error_category() for DNS failures, operation_canceled or timed_out, and
    /// std::logic_error for a call on another context.
    task<result> resolve(std::string hostname, family requested = family::any);
    /// Queries IN records, following aliases. A terminal dot selects an absolute name.
    task<answer> query(std::string name, record_type type);
    /// Cancels all active lookups, which then throw operation_canceled. Run on the owning context.
    void cancel() noexcept;
    /// The owning context.
    io_context& context() const noexcept;

private:
    friend struct resolver_access;
    struct implementation;
    std::shared_ptr<implementation> impl_;
    static task<answer> query_impl(std::shared_ptr<implementation> state, std::string name, record_type type);
    static task<result> resolve_impl(std::shared_ptr<implementation> state, std::string hostname, family requested);
};

/// One-shot resolver: hostname, configuration and resolver are owned by the task.
inline task<result> resolve(
    io_context& io,
    std::string hostname,
    family requested = family::any,
    options configuration = {}
)
{
    resolver lookup(io, std::move(configuration));
    co_return co_await lookup.resolve(std::move(hostname), requested);
}

/// As above, on the context that runs the task (read when the task starts).
inline task<result> resolve(std::string hostname, family requested = family::any, options configuration = {})
{
    co_return co_await resolve(this_context(), std::move(hostname), requested, std::move(configuration));
}
} // namespace pace::dns
#endif
