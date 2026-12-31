#pragma once
#include <pace/http/router.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/proxy_protocol.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/quic/connection.hpp>
#endif
#ifdef PACE_HAS_TLS
#include <pace/tls/handshake.hpp>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pace::gateway
{
/// Bounds of a response_cache. Invalid values throw std::invalid_argument from the cache's constructor.
struct cache_options
{
    /// Budget for stored entries (body, key and fields); 0 disables the cache. Not a process memory limit.
    std::size_t max_bytes = 0;
    /// Number of entries; at least 1.
    std::size_t max_entries = 1024;
    /// Largest body stored.
    std::size_t max_object_bytes = std::size_t{1024} * 1024;
    /// Longest lifetime of an entry; not negative.
    std::chrono::seconds ttl{60};
    /// Independently locked shards, 1 to 256; budgets are divided equally among them.
    std::size_t shards = 16;
};

/// Counters of a response_cache, summed shard by shard (not one atomic snapshot).
struct cache_statistics
{
    /// Hits, misses and evictions since construction; clear() keeps them.
    std::uint64_t hits = 0, misses = 0, evictions = 0;
    /// Current entries and accounted bytes.
    std::size_t entries = 0, bytes = 0;
};

/// A response_cache hit: the stored snapshot and the time since it was stored.
struct cache_hit
{
    /// The immutable snapshot; it stays valid after eviction or clear().
    std::shared_ptr<const http::response> response{};
    /// Time since insertion.
    std::chrono::seconds age{};
};

/// A response_cache hit copied out of the cache, with the time since it was stored.
struct cache_copy
{
    /// An owned copy of the stored response.
    http::response response{};
    /// Time since insertion.
    std::chrono::seconds age{};
};

/// Thread-safe, bounded, sharded CLOCK cache of immutable responses by key. Stores whatever it is given; HTTP
/// caching rules belong to its users. Snapshots already returned stay valid after eviction or clear().
class response_cache
{
public:
    /// Creates the cache. Throws std::invalid_argument for zero or more than 256 shards, zero entries or negative ttl.
    explicit response_cache(cache_options options = {});
    /// Destroys the cache; snapshots held elsewhere stay valid.
    ~response_cache();
    response_cache(const response_cache&) = delete;
    response_cache& operator=(const response_cache&) = delete;
    /// The stored snapshot and its age, or empty when missing or expired. Thread-safe.
    [[nodiscard]] std::optional<cache_hit> get(std::string_view key) const;
    /// An owned copy and its age, or empty. On a running context, remembers the last snapshot per cache and context
    /// so repeated hits skip the shard lock; that snapshot may outlive its eviction until the next lookup there or
    /// the context's destruction. Outside a context it copies get(). Thread-safe.
    [[nodiscard]] std::optional<cache_copy> get_copy(std::string_view key) const;
    /// Stores `value` for min(ttl, options.ttl), replacing the same key and evicting as needed. Ignored when the
    /// cache is disabled, ttl is not positive, or the body or entry is too large.
    void put(std::string key, http::response value, std::chrono::seconds ttl);
    /// Removes every entry; statistics are kept. A racing miss may store its result again.
    void clear();
    /// Current counters.
    [[nodiscard]] cache_statistics statistics() const;

private:
    // The proxy's and the static files' cache-hit paths reach the lookup directly.
    friend class reverse_proxy;
    friend class static_files;
    struct implementation;
    std::shared_ptr<implementation> impl_;
};

/// Options of static_files.
struct static_files_options
{
    /// File served for a directory: one file name; empty means directories get 404.
    std::string index = "index.html";
    /// Largest file served; larger files get 500. An uncached request reads and copies the whole file.
    std::size_t max_file_bytes = std::size_t{8} * 1024 * 1024;
    /// Serve path segments that start with '.'.
    bool allow_dotfiles = false;
    /// Cache-Control sent to clients; empty sends none. Independent of the local cache.
    std::string cache_control = "no-cache";
    /// Local cache of file responses; disabled while cache.max_bytes is 0.
    cache_options cache{};
    /// Recheck the file's identity, size and timestamps before reusing cached content.
    /// Intended for local POSIX filesystems with reliable change times. Other platforms
    /// bypass the local cache in this mode. False keeps the explicit TTL policy.
    bool revalidate = false;
    /// Let buffered server replies borrow immutable cached file content. Use response::body_view()
    /// to read either a cache hit or a fresh file. Disabled by default for callers that use body.
    bool share_cached_body = false;
    /// With revalidate, reuse a file for this long after checking its metadata. Zero checks every request.
    /// A positive interval can delay visibility of changes, including deletion. Hits never restart the
    /// interval or extend the entry's TTL. A negative interval throws std::invalid_argument.
    std::chrono::milliseconds revalidate_interval{0};
};

/// Serves regular files under a directory for GET and HEAD, with index files, MIME types, ETag/Last-Modified
/// validators and single byte ranges. Files are read synchronously on the serving context and buffered. Symbolic
/// links and reparse points are never followed. Copies share one service and its cache; usable as a handler.
class static_files
{
public:
    /// Serves `directory` for paths under `prefix`. Throws std::invalid_argument for an invalid prefix, index or
    /// cache_control and std::system_error when the directory cannot be opened.
    static_files(std::string prefix, std::filesystem::path directory, static_files_options options = {});
    /// Answers one request: 405 for other methods, 400 for unsafe paths, 404, 500 for a file above
    /// max_file_bytes, 304, 206, 416 or 200.
    task<http::response> operator()(http::request incoming) const;
    /// Answers immediately with the same file and cache semantics as operator(). Borrows the request
    /// for this call only. A miss still performs synchronous file I/O on the caller's thread.
    [[nodiscard]] http::response serve(const http::request& incoming) const;
    /// Registers a synchronous buffered handler that owns a copy of this service.
    [[nodiscard]] http::handler as_handler() const;
    /// Discards a file by its mounted URL path, including an index file's directory alias. The query
    /// is ignored. Paths outside the mount and invalid paths throw std::invalid_argument. Returns true
    /// if an entry was removed. Also prevents earlier loads from publishing after invalidation.
    /// Copies and worker contexts share the change. In-flight responses remain valid. Thread-safe.
    bool invalidate(std::string_view path) const;
    /// Empties the local cache and prevents earlier loads from repopulating it. Thread-safe.
    void clear_cache() const;
    /// The local cache's counters; thread-safe.
    [[nodiscard]] gateway::cache_statistics cache_statistics() const;

private:
    struct implementation;
    std::shared_ptr<implementation> impl_;
};

/// How reverse_proxy picks an upstream, per worker context.
enum class load_balance
{
    /// The next upstream that is neither cooling down nor saturated.
    round_robin,
    /// The eligible upstream with the fewest active exchanges, rotating among ties.
    least_connections
};

/// Which client-identity fields reverse_proxy adds to the requests it forwards. Inbound fields of a kind it does not
/// add are always removed; reverse_proxy_options::trusted_proxies decides whether inbound fields of the kinds it adds
/// are kept.
enum class forwarded_headers
{
    /// Add none and remove the inbound Forwarded and X-Forwarded-* fields (the 1.0 behaviour).
    none,
    /// RFC 7239 Forwarded with the for, proto and host parameters.
    forwarded,
    /// X-Forwarded-For, X-Forwarded-Proto and X-Forwarded-Host.
    x_forwarded,
    /// Both Forwarded and the X-Forwarded-* fields.
    both
};

/// How the proxy negotiates tunnels and frames ordinary HTTP/1.1 origin requests.
enum class http1_connection_policy
{
    /// Forward supported upgrades. Send Connection: keep-alive on ordinary requests.
    automatic,
    /// Suppress upgrades. Omit Connection and use HTTP/1.1 persistence.
    omit,
    /// Suppress upgrades. Use a fresh connection, send Connection: close and never pool it.
    close,
    /// Forward supported upgrades. Use close for ordinary requests.
    upgrade_or_close
};

/// The protocol needed for this dial. An Upgrade fallback requests HTTP/1 even on an h2 or h3 origin.
enum class upstream_protocol
{
    http1,
    http2,
    http3
};

/// A selected destination. The configured host and port are independent of the forwarded HTTP authority.
struct upstream_target
{
    upstream_protocol protocol;
    bool secure;
    std::string host;
    std::uint16_t port;
    std::string authority;
};

/// Application policy for one request. The proxy retains the policy until the exchange or tunnel ends.
struct upstream_route
{
    /// Return this local response without consulting a pool or contacting any upstream.
    std::optional<http::response> rejection{};
    /// Opaque application key. Omit for a fresh connection. Include all identity, trust and routing boundaries.
    std::optional<std::string> reuse_scope{};
    /// Supply a connected stream on the current context, including TLS when target.secure is true.
    /// Secure HTTP/2 requires h2 ALPN. Upgrades and HTTP/2 need a full-duplex transport.
    std::function<task<any_stream>(const upstream_target&)> connect{};
#ifdef PACE_HAS_HTTP3
    /// Supply a connected HTTP/3 transport on the current context, with h3 ALPN.
    std::function<task<quic::connection_base>(const upstream_target&)> connect_quic{};
#endif
    /// Maximum request body in bytes, in addition to the downstream server's limits.
    std::optional<std::size_t> max_request_bytes{};
    /// May lower the proxy's response body limit for this request.
    std::optional<std::size_t> max_response_bytes{};
    /// Edit the final downstream fields after proxy filtering and before writing the head.
    std::function<void(unsigned, http::header_map&)> response_headers{};
    /// Opt in to shared public GET responses for this request. Missing or empty bypasses reads and writes.
    /// Independent of reuse_scope. Include tenant, selected origin and policy revision, changing it on failover
    /// or revocation. Only group origins that serve interchangeable representations.
    std::optional<std::string> cache_scope{};
    /// Override the proxy's policy for this exchange, including retries.
    std::optional<http1_connection_policy> http1_connection{};
};

/// Options of reverse_proxy. Every bound applies per upstream and per worker context. Invalid values throw
/// std::invalid_argument from its constructor.
struct reverse_proxy_options
{
    /// Upstream selection.
    load_balance balance = load_balance::round_robin;
    /// Remove the mount prefix from the target before forwarding.
    bool strip_prefix = true;

    /// Concurrent requests and upgrade handshakes, plus established tunnels to an HTTP/1 upstream, each of which
    /// keeps its own upstream connection; at least 1. Beyond it the upstream is skipped.
    std::size_t max_connections = 64;
    /// Idle keep-alive connections kept; at most max_connections.
    std::size_t max_idle_connections = 16;
    /// Upgrade handshakes and established tunnels (Upgrade or extended CONNECT) to any upstream protocol; 0 refuses
    /// every upgrade. Beyond it the upstream is skipped for upgrades.
    std::size_t max_tunnels = 32;
    /// Largest upstream response body.
    std::size_t max_response_bytes = std::size_t{8} * 1024 * 1024;

    /// Positive deadline through a buffered response, a streamed response head or an upgrade handshake.
    std::chrono::milliseconds timeout{30000};
    /// Idle connections older than this are discarded instead of reused; not negative.
    std::chrono::milliseconds idle_timeout{30000};
    /// Cooldown of an upstream after a connection, transport or protocol failure, or after three consecutive
    /// HTTP/1.1 requests that timed out; not negative. An oversized response starts none. A cooling upstream is
    /// skipped, unless every upstream is cooling: then they are tried anyway.
    std::chrono::milliseconds fail_timeout{1000};
    /// Inactivity limit after a streamed response head; empty disables it, a set value must be positive.
    std::optional<std::chrono::milliseconds> stream_idle_timeout{std::chrono::seconds(60)};
    /// Lifetime limit after a streamed response head; empty (the default) disables it, a set value must be positive.
    std::optional<std::chrono::milliseconds> stream_timeout{};
    /// Inactivity limit of an established tunnel; empty disables it, a set value must be positive.
    std::optional<std::chrono::milliseconds> tunnel_idle_timeout{std::chrono::minutes(5)};
    /// Lifetime limit of an established tunnel; empty (the default) disables it, a set value must be positive.
    std::optional<std::chrono::milliseconds> tunnel_timeout{};

#ifdef PACE_HAS_TLS
    /// TLS client configuration for https, h2 and h3 upstreams, copied into the service: trust, client
    /// certificate, pins, verification. ALPN is replaced per upstream scheme. Empty verifies against the system
    /// roots.
    std::optional<tls::config> upstream_tls{};
#endif
    /// Send a PROXY header before any HTTP or TLS bytes to the upstream.
    std::optional<proxy_protocol::version> upstream_proxy_protocol{};

    /// Shared cache; only public or s-maxage GET 200 responses without Vary or cookies are stored.
    cache_options cache{};

    /// Send the client's Host or :authority upstream instead of the upstream's authority. A request without one (an
    /// HTTP/1.0 request without Host) gets the upstream's.
    bool preserve_host = false;
    /// The client-identity fields to add: the client's address (the one a trusted PROXY header reported, else the
    /// socket peer), the downstream scheme and the downstream Host or :authority.
    forwarded_headers forwarded = forwarded_headers::none;
    /// Numeric CIDR networks ("10.0.0.0/8", "::1") of the downstream peers whose own fields of the kinds `forwarded`
    /// adds are kept and extended: the proxy appends its hop to their Forwarded and X-Forwarded-For and keeps their
    /// X-Forwarded-Proto and -Host. From any other peer those fields are removed and generated afresh. Ignored when
    /// `forwarded` is none.
    std::vector<std::string> trusted_proxies{};

    /// Authorize every request before cache lookup or pool selection. Missing or failing factories never trigger
    /// direct dialing. With a cache budget, each decision must supply cache_scope to participate.
    /// The callback sees the original request head. Copy any fields needed later into the returned route.
    /// Incompatible with upstream_proxy_protocol and upstream_tls.
    std::function<task<upstream_route>(const http::request&)> route{};

    /// Fixed upstream Host or :authority (host and optional port). Validated at construction, incompatible with
    /// preserve_host. Does not change dialing, TLS peer identity, route input, cache keys or forwarding fields.
    std::optional<std::string> upstream_authority{};

    /// Minimum Content-Length for bounded relay of a 200 response to a bodyless GET on the direct plain TCP
    /// HTTP/1.1 path. Zero keeps buffering. After the response starts, a failure closes the downstream connection.
    std::size_t relay_threshold = 0;

    /// Edit the filtered final origin fields on the direct HTTP/1.1 proxy path before commitment.
    /// Does not wrap the handler or disable bounded relay. Called synchronously on the worker.
    /// Throwing, invalid fields and hop-by-hop or framing fields produce a local 500.
    std::function<void(unsigned, http::header_map&)> http1_response_headers{};

    /// Edit the filtered request fields for every upstream send, including retries. The first parameter
    /// is the original downstream request. Host, framing, early data and upgrade negotiation stay managed.
    /// Cache hits send no request. The callback runs synchronously on the worker.
    std::function<void(const http::request&, http::header_map&)> request_headers{};
    /// Edit each final response, including cache hits and proxy-generated replies, before the route hook.
    /// Cache entries retain the original fields. Incompatible with http1_response_headers. A failed edit
    /// produces an unedited local 500 before commitment.
    std::function<void(unsigned, http::header_map&)> response_headers{};

    /// Maximum scratch bytes per active bounded relay, from 1 to 262144. Defaults to 64 KiB.
    /// Set relay_threshold separately to enable relaying. Each write completes before the next read.
    std::size_t relay_window = std::size_t{64} * 1024;
    /// Suppressing upgrades also refuses extended CONNECT with 501. Ordinary HTTP/2 and HTTP/3 streams
    /// keep their own connection and pooling rules. The request_headers hook cannot override this setting.
    http1_connection_policy http1_connection = http1_connection_policy::automatic;
};

/// Forwards requests under a prefix to fixed HTTP upstreams: keeps method, body and query, replaces authority (unless
/// options.preserve_host), removes hop-by-hop and forwarding fields and adds those options.forwarded selects.
/// Connection pools and balancing state belong to each worker context; the cache is shared. Copies share one
/// service; usable as a handler.
class reverse_proxy
{
public:
    /// Throws std::invalid_argument for an invalid prefix or options, no upstream, or an upstream URL that is
    /// invalid, has a query or fragment, or needs a protocol the build lacks. Use http:// or https:// for
    /// HTTP/1.1, h2:// for HTTP/2 over TLS, h2c:// for cleartext prior knowledge, and h3:// for HTTP/3.
    reverse_proxy(std::string prefix, std::vector<std::string> upstreams, reverse_proxy_options options = {});
    /// Forwards one buffered request. A path with a "." or ".." segment, an encoded slash or backslash, or a
    /// request the upstream protocol cannot express gives 400; no upstream with capacity 503; a transport or
    /// response failure 502; a timeout 504.
    task<http::response> operator()(http::request incoming) const;
    /// Adapts the service for an HTTP server, including its streaming and upgrade paths. http::make_handler and
    /// router::add and mount call it, so mounting the service directly keeps those paths.
    [[nodiscard]] http::handler as_handler() const;
    /// Empties the proxy cache; thread-safe.
    void clear_cache() const;
    /// The proxy cache's counters; thread-safe.
    [[nodiscard]] gateway::cache_statistics cache_statistics() const;

private:
    struct implementation;
    std::shared_ptr<implementation> impl_;
};
} // namespace pace::gateway
