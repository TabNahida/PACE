#pragma once

#include <pace/gateway/observer.hpp>
#include <pace/gateway/services.hpp>
#include <pace/http1/protocol.hpp>
#include <pace/net/tcp.hpp>
#ifdef PACE_HAS_HTTP2
#include <pace/http2/protocol.hpp>
#endif
#ifdef PACE_HAS_HTTP3
#include <pace/http3/protocol.hpp>
#endif
#ifdef PACE_HAS_TLS
#include <pace/crypto/certificates.hpp>
#include <pace/tls/handshake.hpp>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pace::http
{
class app;

/// Parses a numeric IPv4:port or [IPv6]:port listener. Throws std::invalid_argument
/// for a missing port, a host name, or an invalid address. Never performs DNS.
[[nodiscard]] tcp::endpoint parse_listen_endpoint(std::string_view value);

namespace detail
{
/// An app's listeners, sites and running servers. Not part of the API.
struct app_state;
} // namespace detail

/// Where a cleartext listener sends its requests instead of serving them: a 308 Permanent Redirect to the same host
/// and target over https.
struct https_redirect_options
{
    /// The port in the Location URL; 443 is left out of it. Must be nonzero.
    std::uint16_t port = 443;
};

/// Address families for an app-owned wildcard listener. Concrete addresses keep their own family.
enum class listen_family
{
    automatic, ///< Bind both families where available.
    ipv4,      ///< Only IPv4.
    ipv6       ///< Only IPv6.
};

/// A cleartext TCP listener of an app: HTTP/1.1, and HTTP/2 with prior knowledge (h2c) in builds with HTTP/2 (always
/// on; there is no switch in 1.0).
struct listen_options
{
    /// Socket settings. The app enables reuse_port for multiple workers on POSIX only.
    pace::tcp::listen_options tcp{};
    /// Time from accepting a connection through classification and its first request head; must be positive.
    std::chrono::milliseconds accept_timeout{5000};
    /// HTTP/1 limits and timeouts.
    pace::http1::server_options http1{};
#ifdef PACE_HAS_HTTP2
    /// HTTP/2 limits and timeouts. Absent from builds without HTTP/2.
    pace::http2::server_options http2{};
#endif
    /// Answer every request with a redirect to https instead of serving the sites. Empty: serve the sites.
    std::optional<https_redirect_options> https_redirect{};
    /// The most TCP connections of this listener open at once, counted across the workers; a connection accepted
    /// beyond it is closed at once. Empty: no limit. A set value must be nonzero.
    std::optional<std::size_t> max_connections{};
    /// Applies to 0.0.0.0 and ::. Takes precedence over tcp.ipv6_only for wildcard addresses.
    listen_family family = listen_family::automatic;
    /// Let another app worker handle the next request on an idle plain HTTP/1 connection.
    /// Off by default. POSIX only, for buffered handlers with no admission callback.
    /// Requires handlers to tolerate a change of worker between requests.
    bool rebalance_http1 = false;
};

#ifdef PACE_HAS_HTTP3
/// Which workers of app::run serve a listener's HTTP/3 port. Absent from builds without HTTP/3.
enum class http3_workers
{
    /// `every` where each worker can bind its own socket to the port (SO_REUSEPORT: Linux, macOS, the BSDs), else
    /// `first`.
    automatic,
    /// The first worker only, from one UDP socket, as in PACE 1.0.
    first,
    /// Every worker, through a quic::listener_group.
    every
};

/// HTTP/3 on the UDP port with the number of a TLS listener's TCP port. Absent from builds without HTTP/3.
struct http3_listen_options
{
    /// HTTP/3 limits and timeouts.
    pace::http3::server_options server{};
    /// QUIC settings of the listener.
    pace::quic::transport_options transport{};
    /// The `ma` (max age) of the `Alt-Svc: h3=":<port>"` field the TCP listener adds to its HTTP/1 and HTTP/2
    /// responses, unless a handler set Alt-Svc itself. Empty: no Alt-Svc field. Must not be negative.
    std::optional<std::chrono::seconds> alt_svc_max_age = std::chrono::hours(24);
    /// Which workers of app::run serve HTTP/3. With `every`, a quic::listener_group brings each datagram to the worker
    /// that owns its connection.
    http3_workers workers = http3_workers::automatic;
    /// With Linux kernel routing, distribute new handshakes by assigned connection count.
    /// Also try classic BPF if eBPF is unavailable. Applies only when multiple workers serve HTTP/3.
    /// The first flight may cross workers. Established connections stay on their workers.
    bool balance_initial = false;
};
#endif

#ifdef PACE_HAS_TLS
/// A TLS TCP listener of an app: HTTP/1.1, and HTTP/2 in builds with HTTP/2, chosen by ALPN; optionally HTTP/3 on
/// the same port number. Absent from builds without TLS.
struct tls_listen_options
{
    /// Socket settings. The app enables reuse_port for multiple workers on POSIX only.
    pace::tcp::listen_options tcp{};
    /// Time from accepting a connection through the TLS handshake and its first request head; must be positive.
    std::chrono::milliseconds accept_timeout{5000};
    /// HTTP/1 limits and timeouts.
    pace::http1::server_options http1{};
#ifdef PACE_HAS_HTTP2
    /// HTTP/2 limits and timeouts. Absent from builds without HTTP/2.
    pace::http2::server_options http2{};
#endif
    /// TLS settings shared by every site (versions, groups, ciphers, tickets, client authentication, ECH, …). The
    /// app chooses certificates and ALPN: `identity`, `select_identity`, `server_names` and `alpn` must stay empty,
    /// and `missing_sni` and `unknown_sni` must stay `use_default`. Copied.
    pace::tls::config tls{};
#ifdef PACE_HAS_HTTP3
    /// Also serve HTTP/3 over QUIC on the UDP port with the same number. Empty: TCP only. Absent from builds without
    /// HTTP/3.
    std::optional<http3_listen_options> http3{};
#endif
    /// The most TCP connections of this listener (HTTP/3 connections are not counted) open at once, counted across
    /// the workers; a connection accepted beyond it is closed at once. Empty: no limit. A set value must be nonzero.
    std::optional<std::size_t> max_connections{};
    /// Applies to 0.0.0.0 and ::. Takes precedence over tcp.ipv6_only for wildcard addresses.
    listen_family family = listen_family::automatic;
};
#endif

/// How app::run serves.
struct run_options
{
    /// Worker threads, each with its own io_context. On Windows the first worker accepts TCP connections
    /// for all workers and assigns them before the first I/O. On POSIX each worker listens on the port.
    /// http3_listen_options::workers chooses which of them serve HTTP/3. Must be nonzero.
    std::size_t workers = 1;
    /// After a stop request, how long in-flight requests may take before the remaining connections are closed.
    /// Empty: wait for them. A set value must be positive.
    std::optional<std::chrono::milliseconds> drain_timeout = std::chrono::seconds(30);
    /// Called once with the bound endpoints, in listen order, before serving starts. A dual wildcard reports
    /// IPv4 then IPv6 on the same resolved port.
    std::function<void(std::span<const tcp::endpoint>)> on_listening{};
#ifdef PACE_HAS_TLS
    /// Called on the first worker after each certificate reload that SIGHUP started: with a null pointer on success,
    /// else with the error, after which the previous certificates stay in use. Absent from builds without TLS.
    std::function<void(std::exception_ptr)> on_reload{};
#endif
    /// Called once per worker on its own context, after on_listening and before that worker serves.
    /// Indices start at zero. Calls may overlap. Throwing stops the app and makes run() rethrow.
    std::function<void(std::size_t)> on_worker_start{};
};

/// How app::serve serves.
struct serve_options
{
    /// After a stop request, how long in-flight requests may take before the remaining connections are closed.
    /// Empty: wait for them. A set value must be positive.
    std::optional<std::chrono::milliseconds> drain_timeout = std::chrono::seconds(30);
    /// Called once with the bound endpoints, in listen order, before serving starts. A dual wildcard reports
    /// IPv4 then IPv6 on the same resolved port.
    std::function<void(std::span<const tcp::endpoint>)> on_listening{};
};

/// A virtual host of an app: host names, routes, static mounts and reverse proxies, and for TLS a certificate.
/// Created by app::site and owned by the app. Configure it before the app serves. For live changes, edit a
/// dynamic router returned by routes(). Passing options to mount or proxy needs the gateway
/// options from <pace/gateway.hpp>, which this header includes.
class site
{
public:
    site(const site&) = delete;
    site& operator=(const site&) = delete;
    ~site();

    /// Registers a literal or parameterized route (router::add). Throws std::invalid_argument for an invalid or
    /// duplicate route.
    template <class Function>
    site& route(std::string method, std::string path, Function&& function)
    {
        routes_.add(std::move(method), std::move(path), std::forward<Function>(function));
        return *this;
    }

#ifdef PACE_HAS_HTTP_REGEX
    /// Register a method and a full-path RE2 pattern.
    template <class Function>
    site& route_regex(std::string method, std::string_view pattern, Function&& function)
    {
        routes_.add_regex(std::move(method), pattern, std::forward<Function>(function));
        return *this;
    }

    template <class Function>
    site& get_regex(std::string_view pattern, Function&& function)
    {
        return route_regex("GET", pattern, std::forward<Function>(function));
    }

    /// Match the literal ends first. Only the remaining bytes are input to RE2.
    template <class Function>
    site& route_regex(
        std::string method,
        std::string_view prefix,
        std::string_view pattern,
        std::string_view suffix,
        Function&& function
    )
    {
        routes_.add_regex(std::move(method), prefix, pattern, suffix, std::forward<Function>(function));
        return *this;
    }

    template <class Function>
    site& get_regex(std::string_view prefix, std::string_view pattern, std::string_view suffix, Function&& function)
    {
        return route_regex("GET", prefix, pattern, suffix, std::forward<Function>(function));
    }
#endif

    /// route("GET", path, function).
    template <class Function>
    site& get(std::string path, Function&& function)
    {
        return route("GET", std::move(path), std::forward<Function>(function));
    }

    /// route("POST", path, function).
    template <class Function>
    site& post(std::string path, Function&& function)
    {
        return route("POST", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    site& put(std::string path, Function&& function)
    {
        return route("PUT", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    site& patch(std::string path, Function&& function)
    {
        return route("PATCH", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    site& del(std::string path, Function&& function)
    {
        return route("DELETE", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    site& head(std::string path, Function&& function)
    {
        return route("HEAD", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    site& options(std::string path, Function&& function)
    {
        return route("OPTIONS", std::move(path), std::forward<Function>(function));
    }

    /// Handle methods left unmatched by explicit routes and HEAD fallback on this path.
    template <class Function>
    site& any(std::string path, Function&& function)
    {
        routes_.any(std::move(path), std::forward<Function>(function));
        return *this;
    }

    /// Mount a router before serving. The table matches the full path including the prefix.
    site& mount_routes(std::string prefix, router routes)
    {
        routes_.mount(std::move(prefix), std::move(routes));
        return *this;
    }

    /// Serves files under `directory` for paths under `prefix` with a static_files service. Throws
    /// std::invalid_argument for invalid options or prefix and std::system_error when the directory cannot be opened.
    site& mount(std::string prefix, std::filesystem::path directory);
    /// mount with static_files options.
    site& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);

    /// Forwards requests under `prefix` to the upstream base URLs with a reverse_proxy service. Throws
    /// std::invalid_argument for invalid options, prefix or upstream URLs.
    site& proxy(std::string prefix, std::vector<std::string> upstreams);
    /// proxy with reverse_proxy options.
    site& proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options);
    /// proxy with a list of upstream base URLs.
    site& proxy(std::string prefix, std::initializer_list<std::string> upstreams);
    /// proxy with a list of upstream base URLs and reverse_proxy options.
    site& proxy(
        std::string prefix,
        std::initializer_list<std::string> upstreams,
        gateway::reverse_proxy_options options
    );
    /// proxy with one upstream base URL.
    site& proxy(std::string prefix, std::string upstream);
    /// proxy with one upstream base URL and reverse_proxy options.
    site& proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options);

#ifdef PACE_HAS_TLS
    /// The certificate of this site's TLS connections: a PEM chain (leaf first) and its unencrypted PEM private key.
    /// They are read when the app starts serving and again by every certificate reload. Replaces an earlier
    /// certificate. Absent from builds without TLS.
    site& certificate(std::filesystem::path chain, std::filesystem::path key);
    /// The certificate of this site's TLS connections, already loaded; a reload keeps it. Replaces an earlier
    /// certificate. Throws std::invalid_argument for a null identity. Absent from builds without TLS.
    site& certificate(std::shared_ptr<const crypto::credentials> identity);
#endif

    /// The host names in normalized form: lower case, without a trailing dot, a wildcard as "*.example.com". Empty
    /// for an app's default site.
    [[nodiscard]] const std::vector<std::string>& names() const noexcept
    {
        return names_;
    }

    /// A copy of the routes. For a dynamic site the copy shares its publication handle.
    [[nodiscard]] router routes() const
    {
        return routes_;
    }

private:
    friend class app;
    friend struct detail::app_state;
    site(std::vector<std::string> names, router_options options);

    std::vector<std::string> names_;
    router routes_;
#ifdef PACE_HAS_TLS
    std::filesystem::path chain_, key_;
    std::shared_ptr<const crypto::credentials> identity_;
#endif
};

/// An nginx-style HTTP server: TCP listeners serving HTTP/1.1 and HTTP/2 (h2c on cleartext listeners, ALPN on TLS
/// listeners) and optionally HTTP/3 on a TLS listener's port number, in front of virtual hosts (sites) selected by
/// the Host field or :authority, with TLS certificates selected by SNI. The routes registered on the app itself form
/// the default site, which serves requests no site claims. Configuration is C++ only; configure the app, then call
/// run (blocking, with signal handling and worker threads) or serve (a task on the current context). Configuration
/// is not synchronized. Dynamic route copies continue to receive updates while serving. stop() and
/// reload_certificates() are thread-safe. A moved-from app may only be destroyed or assigned to; stop() and
/// reload_certificates() then do nothing.
///
/// See http1::app for the simpler HTTP/1-only application, which this class does not replace.
class app
{
public:
    app();

    // Keep app({}) unambiguous: an empty list prefers the non-template move constructor.
    /// Each site starts with its own router using these options unless overridden at registration.
    template <class = void>
    explicit app(router_options options)
        : app(std::in_place, options)
    {
    }

    ~app();
    app(app&&) noexcept;
    app& operator=(app&&) noexcept;
    app(const app&) = delete;
    app& operator=(const app&) = delete;

    /// Registers a literal or parameterized route on the default site (router::add). Throws std::invalid_argument for
    /// an invalid or duplicate route.
    template <class Function>
    app& route(std::string method, std::string path, Function&& function)
    {
        default_site_->route(std::move(method), std::move(path), std::forward<Function>(function));
        return *this;
    }

#ifdef PACE_HAS_HTTP_REGEX
    /// Register a method and a full-path RE2 pattern.
    template <class Function>
    app& route_regex(std::string method, std::string_view pattern, Function&& function)
    {
        default_site_->route_regex(std::move(method), pattern, std::forward<Function>(function));
        return *this;
    }

    template <class Function>
    app& get_regex(std::string_view pattern, Function&& function)
    {
        return route_regex("GET", pattern, std::forward<Function>(function));
    }

    /// Match the literal ends first. Only the remaining bytes are input to RE2.
    template <class Function>
    app& route_regex(
        std::string method,
        std::string_view prefix,
        std::string_view pattern,
        std::string_view suffix,
        Function&& function
    )
    {
        default_site_->route_regex(std::move(method), prefix, pattern, suffix, std::forward<Function>(function));
        return *this;
    }

    template <class Function>
    app& get_regex(std::string_view prefix, std::string_view pattern, std::string_view suffix, Function&& function)
    {
        return route_regex("GET", prefix, pattern, suffix, std::forward<Function>(function));
    }
#endif

    /// route("GET", path, function) on the default site.
    template <class Function>
    app& get(std::string path, Function&& function)
    {
        return route("GET", std::move(path), std::forward<Function>(function));
    }

    /// route("POST", path, function) on the default site.
    template <class Function>
    app& post(std::string path, Function&& function)
    {
        return route("POST", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& put(std::string path, Function&& function)
    {
        return route("PUT", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& patch(std::string path, Function&& function)
    {
        return route("PATCH", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& del(std::string path, Function&& function)
    {
        return route("DELETE", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& head(std::string path, Function&& function)
    {
        return route("HEAD", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    app& options(std::string path, Function&& function)
    {
        return route("OPTIONS", std::move(path), std::forward<Function>(function));
    }

    /// Handle methods left unmatched by explicit routes and HEAD fallback on this path.
    template <class Function>
    app& any(std::string path, Function&& function)
    {
        default_site_->any(std::move(path), std::forward<Function>(function));
        return *this;
    }

    /// site::mount_routes on the default site.
    app& mount_routes(std::string prefix, router routes)
    {
        default_site_->mount_routes(std::move(prefix), std::move(routes));
        return *this;
    }

    /// site::mount on the default site.
    app& mount(std::string prefix, std::filesystem::path directory);
    /// site::mount with static_files options on the default site.
    app& mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options);
    /// site::proxy on the default site.
    app& proxy(std::string prefix, std::vector<std::string> upstreams);
    /// site::proxy with reverse_proxy options on the default site.
    app& proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options);
    /// site::proxy with a list of upstream base URLs on the default site.
    app& proxy(std::string prefix, std::initializer_list<std::string> upstreams);
    /// site::proxy with a list of upstream base URLs and reverse_proxy options on the default site.
    app& proxy(
        std::string prefix,
        std::initializer_list<std::string> upstreams,
        gateway::reverse_proxy_options options
    );
    /// site::proxy with one upstream base URL on the default site.
    app& proxy(std::string prefix, std::string upstream);
    /// site::proxy with one upstream base URL and reverse_proxy options on the default site.
    app& proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options);

#ifdef PACE_HAS_TLS
    /// The default site's certificate from PEM files, reloadable; see site::certificate. It also answers TLS
    /// connections whose SNI names no site with a certificate, and those without SNI. Absent from builds without TLS.
    app& certificate(std::filesystem::path chain, std::filesystem::path key);
    /// The default site's certificate, already loaded. Absent from builds without TLS.
    app& certificate(std::shared_ptr<const crypto::credentials> identity);
#endif

    /// The default site.
    [[nodiscard]] http::site& default_site() noexcept
    {
        return *default_site_;
    }

    /// Adds a site for `names`: exact host names ("example.com") and wildcards ("*.example.com", one or more labels
    /// in front of the suffix), matched case-insensitively and without the port, and IP addresses. Returns the site,
    /// which stays valid as long as the app. Throws std::invalid_argument for no names, an invalid name, a name with
    /// a port, or a name another site already has.
    http::site& site(std::vector<std::string> names);
    /// Override the default router options for this site only.
    http::site& site(std::vector<std::string> names, router_options options);

    /// Install an observer for subsequent runs, or pass null to disable observation.
    /// Configure before serving. Each run retains the observer through worker shutdown.
    app& observe(std::shared_ptr<gateway::observer> sink);
    /// Like observe, with one request_report at the final write or abandonment, in place of handler-exit callbacks.
    app& observe_writes(std::shared_ptr<gateway::observer> sink);
    /// Install a handler error callback for subsequent runs. Listener-specific callbacks take precedence.
    app& on_error(handler_error_callback callback);

    /// Adds a cleartext TCP listener on `endpoint` (port 0 picks a free port when serving starts).
    app& listen(tcp::endpoint endpoint, listen_options options = {});
#ifdef PACE_HAS_TLS
    /// Adds a TLS TCP listener on `endpoint`, and with options.http3 a QUIC listener on the UDP port with the same
    /// number (port 0 picks one free TCP port when serving starts and uses its number for UDP). Absent from builds
    /// without TLS.
    app& listen_tls(tcp::endpoint endpoint, tls_listen_options options = {});
#endif

    /// Binds the listeners and serves on `options.workers` new contexts (the calling thread runs the
    /// first), stops gracefully on SIGINT or SIGTERM (Windows: Ctrl+C, Ctrl+Break, console close, logoff and
    /// shutdown) or stop(), and reloads the certificates on SIGHUP (Windows: deliver_signal(process_signal::hangup)).
    /// A graceful stop closes the listeners, sends GOAWAY on HTTP/2 and HTTP/3 connections, closes idle HTTP/1
    /// connections and answers HTTP/1 requests in flight with Connection: close, waits up to drain_timeout for the
    /// requests in flight, then closes what is left and returns. A second SIGINT or SIGTERM skips the wait. Throws,
    /// before binding anything, std::invalid_argument for an invalid configuration (see the reference), the errors
    /// of loading the certificate files, and std::logic_error inside a running PACE context; std::system_error when
    /// a listener cannot be bound; and the first error that ended a listener.
    void run(run_options options = {}) const;

    /// A task that binds every listener on the current context when it starts and serves until stop() completes a
    /// graceful stop (as in run) or the task is cancelled, which closes every connection at once. It installs no
    /// signal handlers. Validates the configuration and loads the certificates before it returns, throwing as run
    /// does; the task does not borrow *this.
    [[nodiscard]] task<void> serve(serve_options options = {}) const;

    /// Starts a graceful stop of every run and serve of this app in progress, and returns at once. A stop requested
    /// while none is in progress is remembered: the next run or serve stops as soon as it has bound its listeners
    /// (several such stops count as one). Thread-safe.
    void stop();

#ifdef PACE_HAS_TLS
    /// Reads every certificate given as files again, for every run and serve of this app in progress; new TLS and
    /// QUIC handshakes on every worker and listener then use them. Does nothing when none is in progress. If any file
    /// cannot be loaded (std::system_error with the operating system's code, std::invalid_argument for invalid PEM, a
    /// key that does not match, or a certificate QUIC cannot use), the previous certificates stay in use and the
    /// first error is thrown. Thread-safe. Absent from builds without TLS.
    void reload_certificates();
#endif

private:
    app(std::in_place_t, router_options options);
    std::unique_ptr<http::site> default_site_;
    std::unique_ptr<detail::app_state> state_;
};
} // namespace pace::http
