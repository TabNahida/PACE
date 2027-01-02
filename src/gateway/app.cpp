#include <pace/gateway/services.hpp>
#include <pace/http/app.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/quic/listener_group.hpp>
#endif
#include <pace/runtime/operation.hpp>
#include <pace/runtime/runtime.hpp>
#include <pace/runtime/signal.hpp>
#include <pace/runtime/task_group.hpp>
#include "gateway/drained.hpp"
#include "gateway/observe.hpp"
#include "gateway/worker_balance.hpp"
#include "http/body_writer.hpp"
#include "http/host_pattern.hpp"
#include "http/request_cache.hpp"
#include "http/stream_exchange.hpp"
#include "http/url.hpp"
#include "net/socket_address.hpp"
#ifdef PACE_HAS_HTTP3
#include "http3/serve.hpp"
#endif
#ifdef PACE_HAS_TLS
#include "tls/configuration.hpp"
#endif

#if !defined(_WIN32)
#include <sys/socket.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace pace::http
{
namespace
{
// A DNS name with a final dot and :65535 fits in 260 bytes. An
// unusually long port with leading zeroes must not pin its input.
void retain_authority(std::string& raw, std::string_view value)
{
    if (value.size() <= 260)
    {
        raw.assign(value);
    }
    else
    {
        raw.clear();
    }
}

// Keep only a parsed name. The same worker can serve different apps, sites
// and certificates, so each request still selects and checks its own site.
struct authority_name
{
    std::string raw;
    std::string normalized;

    std::string_view get(std::string_view value)
    {
        if (value.empty() || value != raw)
        {
            auto parsed = parse_authority(value);
            retain_authority(raw, value);
            normalized = std::move(parsed.name);
        }
        return normalized;
    }
};

// The sites of a running app, shared by its listeners. Index 0 is the default site.
struct site_table
{
    struct host
    {
        host_pattern pattern;
        std::size_t site;
    };

    std::vector<handler> handlers;
    std::shared_ptr<gateway::observer> reports;
    std::vector<bool> has_certificate;
    std::map<std::string, std::size_t, std::less<>> exact;
    std::vector<host> wildcards;
    std::uint64_t stream_lengths = 0;

    // The site for a normalized host name; the default site when none claims it.
    [[nodiscard]] std::size_t select(std::string_view name) const
    {
        if (const auto it = exact.find(name); it != exact.end())
        {
            return it->second;
        }
        const auto* match = best_host(wildcards, name, 0, &host::pattern);
        return match ? match->site : 0;
    }

    // The site whose certificate a site's TLS connections use: its own, else the default site's.
    [[nodiscard]] std::size_t certificate_owner(std::size_t site) const
    {
        return has_certificate[site] ? site : 0;
    }
};

#ifdef PACE_HAS_TLS
bool usable_by_quic(const crypto::credentials& identity)
{
    using crypto::signature_scheme;
    return std::ranges::any_of(
        std::array{
            signature_scheme::ecdsa_p256_sha256,
            signature_scheme::ecdsa_p384_sha384,
            signature_scheme::rsa_pss_rsae_sha256,
            signature_scheme::rsa_pss_rsae_sha384,
            signature_scheme::ed25519,
            signature_scheme::rsa_pss_pss_sha256,
            signature_scheme::rsa_pss_pss_sha384
        },
        [&](signature_scheme scheme) { return identity.supports(scheme); }
    );
}

// The certificates of a running app, per site, replaced as a whole by a reload. Thread-safe.
class identity_store
{
public:
    struct source
    {
        std::filesystem::path chain, key;
        std::shared_ptr<const crypto::credentials> fixed;
    };

    identity_store(std::shared_ptr<const site_table> table, std::vector<std::optional<source>> sources, bool quic)
        : table_(std::move(table))
        , sources_(std::move(sources))
        , quic_(quic)
    {
    }

    // Loads every certificate; on failure nothing changes and the error propagates.
    void load()
    {
        auto loaded = std::make_shared<std::vector<std::shared_ptr<const crypto::credentials>>>(sources_.size());
        for (std::size_t index = 0; index < sources_.size(); ++index)
        {
            const auto& entry = sources_[index];
            if (!entry)
            {
                continue;
            }
            auto identity = entry->fixed ? entry->fixed : crypto::credentials::from_pem_files(entry->chain, entry->key);
            if (quic_ && !usable_by_quic(*identity))
            {
                throw std::invalid_argument("http::app certificate cannot sign TLS 1.3 handshakes, which HTTP/3 needs");
            }
            (*loaded)[index] = std::move(identity);
        }
        const std::scoped_lock lock(mutex_);
        current_ = std::move(loaded);
    }

    [[nodiscard]] std::shared_ptr<const crypto::credentials> identity(std::size_t site) const
    {
        const std::scoped_lock lock(mutex_);
        return current_ && site < current_->size() ? (*current_)[site] : nullptr;
    }

    // The certificate for a ClientHello's SNI: the site's, else the default site's; null rejects the handshake.
    [[nodiscard]] std::shared_ptr<const crypto::credentials> select(std::string_view server_name) const
    {
        return identity(table_->certificate_owner(site_for(*table_, server_name)));
    }

    static std::size_t site_for(const site_table& table, std::string_view server_name)
    {
        if (server_name.empty() || table.handlers.size() == 1)
        {
            return 0;
        }
        try
        {
            // SNI and Host can differ. Neither lookup invalidates the other.
            static thread_local authority_name last_sni;
            return table.select(last_sni.get(server_name));
        }
        catch (const std::invalid_argument&)
        {
            return 0;
        }
    }

private:
    std::shared_ptr<const site_table> table_;
    std::vector<std::optional<source>> sources_;
    bool quic_;
    mutable std::mutex mutex_;
    std::shared_ptr<const std::vector<std::shared_ptr<const crypto::credentials>>> current_;
};
#endif

// Adds Alt-Svc to a streamed response head, keeping a buffered sender buffered.
struct alt_svc_start
{
    const body_writer* inner;
    const buffered_response_start* buffered;
    const std::string* value;

    task<void> operator()(response&& head, std::optional<std::size_t> length, bool buffered_body) const
    {
        if (!head.headers.contains("alt-svc"))
        {
            head.headers.push_back({"Alt-Svc", *value});
        }
        if (buffered && buffered_body)
        {
            return buffered->send(std::move(head));
        }
        return inner->start(std::move(head), length);
    }
};

// Routes a request to a site by Host (or :authority), answers 421 when the TLS connection's certificate does not
// cover that site, and adds Alt-Svc on a TLS listener that also serves HTTP/3.
class site_dispatch final : public detail::handler_base
{
public:
    site_dispatch(
        std::shared_ptr<const site_table> table,
        bool secure,
#ifdef PACE_HAS_TLS
        std::shared_ptr<const identity_store> store,
#endif
        std::optional<std::string> alt_svc
    )
        : handler_base(table->stream_lengths != 0)
        , table_(std::move(table))
        , secure_(secure)
#ifdef PACE_HAS_TLS
        , store_(std::move(store))
#endif
        , alt_svc_(std::move(alt_svc))
    {
        if (table_->reports)
        {
            observe_request = [](const handler_base& root,
                                 const request& incoming,
                                 const handler*& resolved) -> std::unique_ptr<gateway::request_observer>
            {
                const auto& dispatch = static_cast<const site_dispatch&>(root);
                std::size_t site = 0;
                if (dispatch.route(incoming, site))
                {
                    return {};
                }
                // The listener owns the immutable table for the entire call. A wrapper which
                // still needs to decorate the response must remain in the dispatch chain.
                if (!dispatch.alt_svc_)
                {
                    resolved = &dispatch.table_->handlers[site];
                }
                return dispatch.table_->reports->start(site, incoming);
            };
        }
        decorated_ = [this](request incoming, body_reader& reader, body_writer& writer)
        {
            std::size_t site = 0;
            (void)route(incoming, site);
            const auto* inner = detail::select_stream(table_->handlers[site], incoming);
            return stream_with_alt_svc(self(), inner, std::move(incoming), reader, writer);
        };
    }

    const handler_base* resolve_buffered(
        request& incoming,
        std::optional<response>& immediate,
        route_hint* hint
    ) const override
    {
        std::size_t site = 0;
        if (!alt_svc_ && !route(incoming, site))
        {
            // Check authority and certificate coverage before consulting the selected router's key.
            auto* keyed = hint && hint->exact ? hint : nullptr;
            return detail::handler_access::resolve(table_->handlers[site], incoming, immediate, keyed, true);
        }
        return this;
    }

    task<response> call(request& incoming, bool borrowed) const override
    {
        std::size_t site = 0;
        if (const auto status = route(incoming, site))
        {
            return detail::immediate_response(rejection(status));
        }
        // table_ is fixed for this dispatch's lifetime, so a borrowed dispatch can lend its site handlers too.
        auto work = detail::handler_access::run(table_->handlers[site], incoming, borrowed);
        if (!alt_svc_)
        {
            return work;
        }
        return with_alt_svc(self(), std::move(work));
    }

    [[nodiscard]] const detail::streaming_function* stream_for(const request& incoming) const override
    {
        if (!detail::routing_handler::may_stream(table_->stream_lengths, incoming))
        {
            return nullptr;
        }
        std::size_t site = 0;
        if (route(incoming, site))
        {
            return nullptr;
        }
        const auto* inner = detail::select_stream(table_->handlers[site], incoming);
        return inner && alt_svc_ ? &decorated_ : inner;
    }

    [[nodiscard]] const handler* http1_origin_site() const noexcept override
    {
        return table_->handlers.size() == 1 && !table_->reports && !alt_svc_ ? &table_->handlers.front() : nullptr;
    }

    [[nodiscard]] unsigned authority_status(const request& incoming) const override
    {
        const handler* unused = nullptr;
        return resolve_authority(incoming, unused);
    }

    [[nodiscard]] unsigned resolve_authority(const request& incoming, const handler*& selected) const override
    {
        std::size_t site = 0;
        if (const auto status = route(incoming, site))
        {
            return status;
        }
        const auto& inner = table_->handlers[site];
        const auto status = detail::route_authority_status(inner, incoming);
        // On a multi-site TLS listener a certificate may be reloaded while
        // reading the body. Keep the outer handler for the second coverage
        // check, response decoration or delivery reports.
        if (!status && !alt_svc_ && !table_->reports && (!secure_ || table_->handlers.size() == 1))
        {
            selected = &inner;
        }
        return status;
    }

private:
    [[nodiscard]] std::shared_ptr<const site_dispatch> self() const
    {
        return std::static_pointer_cast<const site_dispatch>(shared_from_this());
    }

    static response rejection(unsigned status)
    {
        return {.status = status, .body = status == 421 ? "Misdirected Request\n" : "Bad Request\n"};
    }

    // Selects the site of `incoming`, or returns the status that rejects it.
    unsigned route(const request& incoming, std::size_t& site) const
    {
        const auto* connection = incoming.connection.get();
        const std::string_view server_name = connection ? std::string_view(connection->server_name) : "";
        try
        {
            if (incoming.method == "CONNECT" && incoming.connect_protocol.empty())
            {
                // A classic CONNECT names the proxied authority, not this server: the SNI picks the site.
                site = identity_site(server_name);
                return 0;
            }
            const auto host = incoming.header(header_names::host);
            std::string_view name = host;
            if (table_->handlers.size() == 1)
            {
                // A single site needs a valid authority on every protocol,
                // but never needs a canonical name for lookup.
                if (!host.empty())
                {
                    if constexpr (detail::cache_request_fields)
                    {
                        static thread_local std::string last_single_host;
                        if (host != last_single_host)
                        {
                            (void)http_url::split_host_port(host);
                            retain_authority(last_single_host, host);
                        }
                    }
                    else
                    {
                        (void)http_url::split_host_port(host);
                    }
                }
                site = 0;
                return 0;
            }
            std::string normalized;
            if (!host.empty())
            {
                // An exact match with a validated DNS or IPv4 name is already canonical.
                // IPv6 keys have lost their brackets, so never match a raw colon this way.
                const auto it =
                    host.find(':') == std::string_view::npos ? table_->exact.find(host) : table_->exact.end();
                if (it != table_->exact.end())
                {
                    site = it->second;
                }
                else
                {
                    if constexpr (detail::cache_request_fields)
                    {
                        static thread_local authority_name last_host;
                        name = last_host.get(host);
                    }
                    else
                    {
                        normalized = parse_authority(host).name;
                        name = normalized;
                    }
                    site = table_->select(name);
                }
            }
            if (secure_ && connection && connection->secure && !covered(site, server_name, name))
            {
                return 421;
            }
            return 0;
        }
        catch (const std::invalid_argument&)
        {
            return 400;
        }
    }

    [[nodiscard]] std::size_t identity_site(std::string_view server_name) const
    {
#ifdef PACE_HAS_TLS
        return identity_store::site_for(*table_, server_name);
#else
        (void)server_name;
        return 0;
#endif
    }

    // Whether the certificate this connection negotiated (by SNI) serves `site`: it is that site's own certificate,
    // or it is valid for the requested host name (HTTP/2 connection reuse).
    [[nodiscard]] bool covered(std::size_t site, std::string_view server_name, std::string_view name) const
    {
#ifdef PACE_HAS_TLS
        const auto negotiated = table_->certificate_owner(identity_site(server_name));
        if (table_->certificate_owner(site) == negotiated)
        {
            return true;
        }
        if (name.empty())
        {
            return false;
        }
        const auto identity = store_->identity(negotiated);
        return identity && !identity->chain().empty() && crypto::matches_identity(identity->chain().front(), name);
#else
        (void)site;
        (void)server_name;
        (void)name;
        return true;
#endif
    }

    static task<response> with_alt_svc(std::shared_ptr<const site_dispatch> self, task<response> work)
    {
        auto reply = co_await std::move(work);
        if (self->alt_svc_ && !reply.headers.contains("alt-svc"))
        {
            reply.headers.push_back({"Alt-Svc", *self->alt_svc_});
        }
        co_return reply;
    }

    static task<void> stream_with_alt_svc(
        std::shared_ptr<const site_dispatch> self,
        const detail::streaming_function* inner,
        request incoming,
        body_reader& reader,
        body_writer& writer
    )
    {
        if (!inner || !self->alt_svc_)
        {
            throw std::logic_error("http::app streaming route vanished");
        }
        alt_svc_start start{&writer, stream_exchange::buffered_sender(writer), &*self->alt_svc_};
        if (start.buffered)
        {
            auto decorated = detail::body_access::with_start(writer, buffered_response_start{start});
            co_await (*inner)(std::move(incoming), reader, decorated);
        }
        else
        {
            auto decorated = detail::body_access::with_start(
                writer,
                [&start](response head, std::optional<std::size_t> length)
                { return start(std::move(head), length, false); }
            );
            co_await (*inner)(std::move(incoming), reader, decorated);
        }
    }

    std::shared_ptr<const site_table> table_;
    bool secure_;
#ifdef PACE_HAS_TLS
    std::shared_ptr<const identity_store> store_;
#endif
    std::optional<std::string> alt_svc_;
    detail::streaming_function decorated_;
};

handler redirect_handler(std::uint16_t port)
{
    return make_handler(
        [port](const request& incoming) -> response
        {
            const auto host = incoming.header(header_names::host);
            parsed_authority authority;
            try
            {
                if (host.empty())
                {
                    throw std::invalid_argument("missing Host");
                }
                authority = parse_authority(host);
            }
            catch (const std::invalid_argument&)
            {
                return {.status = 400, .body = "Bad Request\n"};
            }
            std::string location = "https://";
            if (authority.name.find(':') != std::string::npos)
            {
                location.append("[").append(authority.name).append("]");
            }
            else
            {
                location.append(authority.name);
            }
            if (port != 443)
            {
                location.append(":").append(std::to_string(port));
            }
            location.append(incoming.target.starts_with('/') ? incoming.target : std::string("/"));
            return {
                .status = 308,
                .body = "Permanent Redirect\n",
                .headers = {{"Location", std::move(location)}},
            };
        }
    );
}

void check_timeout(std::optional<std::chrono::milliseconds> timeout, const char* what)
{
    if (timeout && timeout->count() <= 0)
    {
        throw std::invalid_argument(what);
    }
}

void check_servers(
    std::chrono::milliseconds accept_timeout,
    const http1::server_options& http1
#ifdef PACE_HAS_HTTP2
    ,
    const http2::server_options& http2
#endif
)
{
    if (accept_timeout.count() <= 0)
    {
        throw std::invalid_argument("http::app accept timeout must be positive");
    }
    for (const auto timeout : {http1.header_timeout, http1.request_timeout, http1.send_timeout})
    {
        check_timeout(timeout, "http::app HTTP/1 timeouts must be positive");
    }
#ifdef PACE_HAS_HTTP2
    for (const auto timeout : {http2.idle_timeout, http2.request_timeout, http2.send_timeout})
    {
        check_timeout(timeout, "http::app HTTP/2 timeouts must be positive");
    }
#endif
}

// One configured listener, shared by the workers that bind it.
struct listener_plan
{
    tcp::endpoint endpoint;
    listen_family family = listen_family::automatic;
    pace::tcp::listen_options socket;
    gateway::gateway_options gateway;
    // listen_options::max_connections; a limit of 0 is none.
    gateway::connection_cap cap;
    std::optional<https_redirect_options> redirect;
    bool rebalance_http1 = false;
    bool secure = false;
    handler handle;
#ifdef PACE_HAS_TLS
    std::unique_ptr<tls::config> tls;
#endif
#ifdef PACE_HAS_HTTP3
    std::optional<http3_listen_options> http3;
    std::unique_ptr<tls::config> quic_tls;
    handler http3_handle;
#endif
};

// What one context serves.
struct worker
{
    io_context* io = nullptr;
    drain_signal drain;
    cancellation_source abort;
    io_context::timer_handle drain_timer;
    std::vector<tcp::listener> listeners;
#ifdef PACE_HAS_HTTP3
    // The HTTP/3 listener of each plan: this worker's own, or its share of the plan's listener group.
    std::vector<quic::listener*> quic_listeners;
    std::vector<std::unique_ptr<quic::listener>> owned_quic_listeners;
#endif
};

// A run or serve in progress.
struct app_instance : std::enable_shared_from_this<app_instance>
{
    std::shared_ptr<gateway::observer> observer;
    std::shared_ptr<const site_table> table;
#ifdef PACE_HAS_TLS
    std::shared_ptr<identity_store> store;
    bool tls = false;
#endif
    std::vector<std::unique_ptr<listener_plan>> plans;
    // Both sockets of a wildcard share their handler, certificates and connection cap.
    std::vector<listener_plan*> bound_plans;
    std::vector<std::unique_ptr<gateway::worker_balance>> balances;
    std::vector<std::unique_ptr<worker>> workers;
    std::function<void(std::size_t)> on_worker_start;
#ifdef PACE_HAS_HTTP3
    // Per plan, the listener group that serves HTTP/3 on every worker, if any.
    std::vector<std::unique_ptr<quic::listener_group>> quic_groups;
#endif
    std::vector<tcp::endpoint> endpoints;
    std::optional<std::chrono::milliseconds> drain_timeout;
    std::atomic<bool> stopping{false};
    std::atomic<std::size_t> remaining{0};
    runtime* pool = nullptr;
    std::mutex failure_mutex;
    std::exception_ptr failure;

    // Starts the graceful stop on every worker. Thread-safe.
    void request_stop()
    {
        if (stopping.exchange(true))
        {
            return;
        }
        for (std::size_t index = 0; index < workers.size(); ++index)
        {
            post(index, [](app_instance& self, worker& target) { self.begin_drain(target); });
        }
    }

    // Closes every connection now. Thread-safe.
    void abort()
    {
        stopping = true;
        for (std::size_t index = 0; index < workers.size(); ++index)
        {
            post(index, [](app_instance&, worker& target) { (void)target.abort.request_cancellation(); });
        }
    }

    void fail(std::exception_ptr error)
    {
        {
            const std::scoped_lock lock(failure_mutex);
            if (!failure)
            {
                failure = std::move(error);
            }
        }
        request_stop();
    }

    void reload()
    {
#ifdef PACE_HAS_TLS
        if (tls)
        {
            store->load();
        }
#endif
    }

private:
    void post(std::size_t index, void (*work)(app_instance&, worker&))
    {
        try
        {
            workers[index]->io->post(
                [self = shared_from_this(), index, work]
                {
                    if (index < self->workers.size())
                    {
                        work(*self, *self->workers[index]);
                    }
                }
            );
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): a stopped context has nothing left to stop
        {
        }
    }

    void begin_drain(worker& target)
    {
        target.drain.request();
        if (drain_timeout)
        {
            target.drain_timer =
                target.io->call_after(*drain_timeout, [&target] { (void)target.abort.request_cancellation(); });
        }
    }
};

struct app_control
{
    std::mutex mutex;
    std::vector<std::shared_ptr<app_instance>> running;
    bool stop_pending = false;
};

} // namespace

namespace detail
{
struct app_state
{
    router_options routing;
    handler_error_callback on_error;
    bool report_writes = false;
    std::shared_ptr<gateway::observer> observer;
    std::vector<std::unique_ptr<http::site>> sites;

    struct listener
    {
        tcp::endpoint endpoint{};
        std::optional<listen_options> cleartext{};
#ifdef PACE_HAS_TLS
        std::optional<tls_listen_options> secure{};
#endif
    };

    std::vector<listener> listeners;
    std::shared_ptr<app_control> control = std::make_shared<app_control>();

    // Validates the configuration and loads the certificates; binds nothing.
    [[nodiscard]] std::shared_ptr<app_instance> start(
        const http::site& default_site,
        std::optional<std::chrono::milliseconds> drain_timeout
    ) const;
};
} // namespace detail

namespace
{
// Registers a run or serve with its app for stop() and reload_certificates().
class registration
{
public:
    registration(std::shared_ptr<app_control> control, std::shared_ptr<app_instance> instance)
        : control_(std::move(control))
        , instance_(std::move(instance))
    {
        const std::scoped_lock lock(control_->mutex);
        control_->running.push_back(instance_);
        if (std::exchange(control_->stop_pending, false))
        {
            instance_->request_stop();
        }
    }

    registration(const registration&) = delete;
    registration& operator=(const registration&) = delete;

    ~registration()
    {
        const std::scoped_lock lock(control_->mutex);
        std::erase(control_->running, instance_);
    }

private:
    std::shared_ptr<app_control> control_;
    std::shared_ptr<app_instance> instance_;
};

// Destroys the listeners while their contexts still exist.
class listener_release
{
public:
    explicit listener_release(app_instance& owner) noexcept
        : instance_(owner)
    {
    }

    listener_release(const listener_release&) = delete;
    listener_release& operator=(const listener_release&) = delete;

    ~listener_release()
    {
        instance_.balances.clear();
        instance_.workers.clear();
#ifdef PACE_HAS_HTTP3
        instance_.quic_groups.clear();
#endif
    }

private:
    app_instance& instance_;
};

#ifdef PACE_HAS_HTTP3
std::string alt_svc_value(std::uint16_t port, std::chrono::seconds max_age)
{
    return "h3=\":" + std::to_string(port) + "\"; ma=" + std::to_string(max_age.count());
}
#endif

void configure_handlers(app_instance& self, listener_plan& plan, [[maybe_unused]] std::uint16_t port)
{
    // Handlers come last: Alt-Svc names the bound port.
    std::optional<std::string> alt_svc;
#ifdef PACE_HAS_HTTP3
    if (plan.http3 && plan.http3->alt_svc_max_age)
    {
        alt_svc = alt_svc_value(port, *plan.http3->alt_svc_max_age);
    }
#endif
    if (plan.redirect)
    {
        plan.handle = redirect_handler(plan.redirect->port);
    }
    else
    {
        plan.handle = detail::handler_access::make(
            std::make_shared<site_dispatch>(
                self.table,
                plan.secure,
#ifdef PACE_HAS_TLS
                self.store,
#endif
                std::move(alt_svc)
            )
        );
    }
#ifdef PACE_HAS_HTTP3
    if (plan.http3)
    {
        plan.http3_handle =
            detail::handler_access::make(std::make_shared<site_dispatch>(self.table, true, self.store, std::nullopt));
    }
#endif
}

// Binds every listener: plan by plan on the first worker (resolving port 0 and the HTTP/3 port), then the others.
// With a runtime of several workers, HTTP/3 listeners are listener groups across them.
void bind_listeners(
    app_instance& self,
    const std::function<io_context&(std::size_t)>& context,
    std::size_t count,
    [[maybe_unused]] runtime* pool = nullptr
)
{
    const auto acceptors = gateway::tcp_acceptor_count(count);
    self.workers.clear();
    self.bound_plans.clear();
    self.endpoints.clear();
#ifdef PACE_HAS_HTTP3
    self.quic_groups.clear();
#endif
    for (std::size_t index = 0; index < count; ++index)
    {
        auto entry = std::make_unique<worker>();
        entry->io = &context(index);
        entry->drain.counts = self.plans.front()->cap.counts;
        if (index < acceptors)
        {
            entry->listeners.reserve(self.plans.size() * 2);
        }
        self.workers.push_back(std::move(entry));
    }

    auto rollback = [&](std::size_t size)
    {
        for (auto& entry : self.workers)
        {
            while (entry->listeners.size() > size)
            {
                entry->listeners.pop_back();
            }
#ifdef PACE_HAS_HTTP3
            entry->quic_listeners.resize(size);
            entry->owned_quic_listeners.resize(size);
#endif
        }
#ifdef PACE_HAS_HTTP3
        self.quic_groups.resize(size);
#endif
        self.bound_plans.resize(size);
        self.endpoints.resize(size);
    };
    auto bind_one =
        [&](listener_plan& plan, tcp::endpoint endpoint, tcp::listen_options socket, [[maybe_unused]] int attempt)
    {
        socket.reuse_port = socket.reuse_port || acceptors > 1;
        auto& first = *self.workers.front();
#ifdef PACE_HAS_HTTP3
        // Consecutive ephemeral TCP ports can all be reserved for UDP (for example by WinNAT).
        // Alternate which protocol asks the OS for a port after a collision.
        if (plan.http3 && !endpoint.port && attempt % 2)
        {
            udp::socket probe(*first.io, udp::endpoint{endpoint.address, 0, endpoint.family, endpoint.scope_id});
            endpoint.port = probe.local_endpoint().port;
        }
#endif
        first.listeners.emplace_back(*first.io, endpoint, socket);
        const auto bound = first.listeners.back().local_endpoint();
        endpoint.port = bound.port;
        for (std::size_t index = 1; index < acceptors; ++index)
        {
            auto& next = *self.workers[index];
            next.listeners.emplace_back(*next.io, endpoint, socket);
        }
#ifdef PACE_HAS_HTTP3
        self.quic_groups.emplace_back();
        for (auto& entry : self.workers)
        {
            entry->quic_listeners.push_back(nullptr);
            entry->owned_quic_listeners.emplace_back();
        }
        if (plan.http3)
        {
            // Where each worker binds a socket of its own, spreading pays even when one socket receives every
            // datagram (macOS). With one socket for all (no SO_REUSEPORT), its worker sends everything and the group
            // loses to one worker on larger responses.
#if defined(SO_REUSEPORT) || defined(SO_REUSEPORT_LB)
            constexpr auto automatic = http3_workers::every;
#else
            constexpr auto automatic = http3_workers::first;
#endif
            const auto chosen = plan.http3->workers == http3_workers::automatic ? automatic : plan.http3->workers;
            const bool spread = pool && count > 1 && chosen == http3_workers::every;
            const udp::endpoint address{bound.address, bound.port, bound.family, bound.scope_id};
            if (spread)
            {
                self.quic_groups.back() = std::make_unique<quic::listener_group>(
                    *pool,
                    address,
                    *plan.quic_tls,
                    plan.http3->transport,
                    quic::listener_group_options{.balance_initial = plan.http3->balance_initial}
                );
            }
            else
            {
                first.owned_quic_listeners.back() =
                    std::make_unique<quic::listener>(*first.io, address, *plan.quic_tls, plan.http3->transport);
            }

            if (auto& group = self.quic_groups.back())
            {
                for (std::size_t index = 0; index < count; ++index)
                {
                    self.workers[index]->quic_listeners.back() = &(*group)[index];
                }
            }
            else
            {
                first.quic_listeners.back() = first.owned_quic_listeners.back().get();
            }
        }
#endif
        self.bound_plans.push_back(&plan);
        self.endpoints.push_back(bound);
    };

    for (auto& configured : self.plans)
    {
        auto& plan = *configured;
        const auto& endpoint = plan.endpoint;
        const auto parsed =
            net::parse_socket_address(endpoint.address, endpoint.port, endpoint.family, endpoint.scope_id);
        const auto numeric = net::socket_endpoint<tcp::endpoint>(parsed.data(), parsed.length);
        const bool wildcard = !endpoint.scope_id && (numeric.address == "::" || numeric.address == "0.0.0.0");
        if (plan.family != listen_family::automatic && plan.family != listen_family::ipv4
            && plan.family != listen_family::ipv6)
        {
            throw std::invalid_argument("invalid app listener family");
        }
        const auto start = self.endpoints.size();
        for (int attempt = 0;; ++attempt)
        {
            try
            {
                if (!wildcard)
                {
                    bind_one(plan, plan.endpoint, plan.socket, attempt);
                }
                else
                {
                    auto socket = plan.socket;
                    socket.ipv6_only = true;
                    auto port = plan.endpoint.port;
                    for (const auto family : {listen_family::ipv4, listen_family::ipv6})
                    {
                        if (plan.family != listen_family::automatic && plan.family != family)
                        {
                            continue;
                        }
                        const auto before = self.endpoints.size();
                        try
                        {
                            bind_one(plan, {family == listen_family::ipv4 ? "0.0.0.0" : "::", port}, socket, attempt);
                            port = self.endpoints.back().port;
                        }
                        catch (const std::system_error& error)
                        {
                            rollback(before);
                            const auto code = error.code();
                            if (plan.family != listen_family::automatic
                                || (code != std::errc::address_family_not_supported
                                    && code != std::errc::protocol_not_supported
                                    && code != std::errc::address_not_available)
                                || (family == listen_family::ipv6 && before == start))
                            {
                                throw;
                            }
                        }
                    }
                }
                break;
            }
            catch (const std::system_error& error)
            {
                rollback(start);
                // A port chosen for TCP can be in use on UDP or on the other family.
                bool taken = error.code() == std::errc::address_in_use || error.code() == std::errc::permission_denied;
#ifdef _WIN32
                taken = taken || (error.code().category() == std::system_category() && error.code().value() == 10013);
#endif
                if (plan.endpoint.port || attempt == 7 || !taken)
                {
                    throw;
                }
            }
        }
        configure_handlers(self, plan, self.endpoints.back().port);
    }
    if (count > 1)
    {
        for (std::size_t i = 0; i < self.bound_plans.size(); ++i)
        {
            auto& balance = self.balances.emplace_back(
                std::make_unique<gateway::worker_balance>(count, self.bound_plans[i]->rebalance_http1)
            );
            for (const auto& entry : self.workers)
            {
                balance->add(*entry->io);
            }
        }
    }
}

#ifdef PACE_HAS_HTTP3
task<void> serve_quic(quic::listener& listener, const listener_plan& plan, drain_signal& drain)
{
    if (plan.http3)
    {
        co_await http3::serve_drained(listener, plan.http3_handle, plan.http3->server, drain);
    }
    listener.close();
}
#endif

task<void> serve_listeners(app_instance& self, worker& target, std::size_t worker_index)
{
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            for (std::size_t index = 0; index < self.bound_plans.size(); ++index)
            {
                auto& plan = *self.bound_plans[index];
                (void)group.spawn(
                    gateway::serve_gateway_drained(
                        target.listeners.empty() ? nullptr : &target.listeners[index],
                        plan.handle,
                        plan.gateway,
                        target.drain,
                        plan.cap.limit || plan.cap.counts ? &plan.cap : nullptr,
                        self.balances.empty() ? nullptr : self.balances[index].get(),
                        worker_index
                    )
                );
#ifdef PACE_HAS_HTTP3
                if (target.quic_listeners[index])
                {
                    (void)group.spawn(serve_quic(*target.quic_listeners[index], plan, target.drain));
                }
#endif
            }
            co_return;
        }
    );
}

// Serves one worker's listeners until they have drained or the worker is aborted.
task<void> serve_worker(std::shared_ptr<app_instance> self, std::size_t index)
{
    auto& target = *self->workers[index];
    bool serving = false;
    try
    {
        if (self->on_worker_start)
        {
            self->on_worker_start(index);
        }
        serving = true;
        co_await with_cancellation(target.abort.token(), [&] { return serve_listeners(*self, target, index); });
    }
    catch (const std::system_error& error)
    {
        if (!serving || error.code() != std::errc::operation_canceled)
        {
            self->fail(std::current_exception());
        }
    }
    catch (...)
    {
        self->fail(std::current_exception());
    }
    target.drain_timer.cancel();
    if (self->remaining.fetch_sub(1) == 1 && self->pool)
    {
        self->pool->stop();
    }
}

task<void> watch_signals(
    signal_set& signals,
    std::shared_ptr<app_instance> self
#ifdef PACE_HAS_TLS
    ,
    std::function<void(std::exception_ptr)> on_reload
#endif
)
{
    try
    {
        for (;;)
        {
            const auto value = co_await signals.wait();
            if (value == process_signal::hangup)
            {
#ifdef PACE_HAS_TLS
                std::exception_ptr error;
                try
                {
                    self->reload();
                }
                catch (...)
                {
                    error = std::current_exception();
                }
                if (on_reload)
                {
                    try
                    {
                        on_reload(error);
                    }
                    catch (...) // NOLINT(bugprone-empty-catch): a failing callback must not stop the server
                    {
                    }
                }
#endif
            }
            else if (self->stopping)
            {
                self->abort();
            }
            else
            {
                self->request_stop();
            }
        }
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the runtime stopped
    {
    }
}

task<void> serve_instance(
    std::shared_ptr<app_instance> self,
    std::shared_ptr<app_control> control,
    std::function<void(std::span<const tcp::endpoint>)> on_listening
)
{
    auto& io = this_context();
    const listener_release release(*self);
    bind_listeners(*self, [&io](std::size_t) -> io_context& { return io; }, 1);
    const registration registered(std::move(control), self);
    if (on_listening)
    {
        on_listening(self->endpoints);
    }
    self->remaining = 1;
    co_await serve_worker(self, 0);
    if (self->failure)
    {
        std::rethrow_exception(self->failure);
    }
    const auto token = co_await this_task::cancellation();
    if (token.error() == std::errc::timed_out)
    {
        token.throw_if_cancelled();
    }
}

// Normalizes `names` in place.
void normalize_names(std::vector<std::string>& names)
{
    if (names.empty())
    {
        throw std::invalid_argument("http::app site needs a host name");
    }
    for (auto current = names.begin(); current != names.end(); ++current)
    {
        auto pattern = host_pattern::parse(*current);
        if (pattern.port)
        {
            throw std::invalid_argument("http::app site host names have no port");
        }
        *current = pattern.wildcard ? "*." + pattern.name : pattern.name;
        if (std::find(names.begin(), current, *current) != current)
        {
            throw std::invalid_argument("duplicate http::app site host name");
        }
    }
}
} // namespace

std::shared_ptr<app_instance> detail::app_state::start(
    const http::site& default_site,
    std::optional<std::chrono::milliseconds> drain_timeout
) const
{
    if (listeners.empty())
    {
        throw std::invalid_argument("http::app has no listener");
    }
    check_timeout(drain_timeout, "http::app drain timeout must be positive");
    auto self = std::make_shared<app_instance>();
    self->drain_timeout = drain_timeout;
    self->observer = observer;

    auto table = std::make_shared<site_table>();
    if (report_writes)
    {
        table->reports = observer;
    }
    std::vector<const http::site*> all{&default_site};
    for (const auto& entry : sites)
    {
        all.push_back(entry.get());
    }
    for (std::size_t index = 0; index < all.size(); ++index)
    {
        const auto& current = *all[index];
        table->handlers.emplace_back(current.routes_);
        if (observer && !report_writes)
        {
            auto& handle = table->handlers.back();
            handle = observe_handler(observer, index, std::move(handle));
        }
        table->stream_lengths |= detail::routing_handler::stream_lengths(current.routes_);
#ifdef PACE_HAS_TLS
        table->has_certificate.push_back(current.identity_ || !current.chain_.empty());
#else
        table->has_certificate.push_back(false);
#endif
        for (const auto& name : current.names_)
        {
            // normalize_names already validated the pattern and removed IPv6 brackets.
            // A canonical address such as ::1 is no longer an HTTP authority.
            if (name.starts_with("*."))
            {
                table->wildcards.push_back({{name.substr(2), std::nullopt, true}, index});
            }
            else
            {
                table->exact.emplace(name, index);
            }
        }
    }
    self->table = table;

#ifdef PACE_HAS_TLS
    bool quic = false;
    for (const auto& entry : listeners)
    {
        if (entry.secure)
        {
            self->tls = true;
#ifdef PACE_HAS_HTTP3
            quic = quic || entry.secure->http3.has_value();
#endif
        }
    }
    std::vector<std::optional<identity_store::source>> sources;
    for (const auto* current : all)
    {
        if (current->identity_)
        {
            sources.emplace_back().emplace(identity_store::source{.chain = {}, .key = {}, .fixed = current->identity_});
        }
        else if (!current->chain_.empty())
        {
            sources.emplace_back().emplace(
                identity_store::source{.chain = current->chain_, .key = current->key_, .fixed = {}}
            );
        }
        else
        {
            sources.emplace_back();
        }
    }
    if (self->tls && std::ranges::none_of(sources, [](const auto& source) { return source.has_value(); }))
    {
        throw std::invalid_argument("http::app TLS listener needs a certificate on a site");
    }
    self->store = std::make_shared<identity_store>(table, std::move(sources), quic);
#endif

    for (const auto& entry : listeners)
    {
        auto plan = std::make_unique<listener_plan>();
        plan->cap.counts = observer ? &observer->connections : nullptr;
        plan->endpoint = entry.endpoint;
        if (entry.cleartext)
        {
            const auto& options = *entry.cleartext;
#ifdef PACE_HAS_HTTP2
            check_servers(options.accept_timeout, options.http1, options.http2);
#else
            check_servers(options.accept_timeout, options.http1);
#endif
            if (options.https_redirect && options.https_redirect->port == 0)
            {
                throw std::invalid_argument("http::app HTTPS redirect port must be nonzero");
            }
            plan->family = options.family;
            plan->socket = options.tcp;
            plan->redirect = options.https_redirect;
#ifndef _WIN32
            // Completion port associations cannot move between workers.
            plan->rebalance_http1 = options.rebalance_http1 && !options.http1.admit;
#endif
            if (options.max_connections == 0)
            {
                throw std::invalid_argument("http::app max_connections must be nonzero");
            }
            plan->cap.limit = options.max_connections.value_or(0);
            plan->gateway.accept_timeout = options.accept_timeout;
            plan->gateway.http1 = options.http1;
#ifdef PACE_HAS_HTTP2
            plan->gateway.http2 = options.http2;
#endif
        }
#ifdef PACE_HAS_TLS
        else if (entry.secure)
        {
            const auto& options = *entry.secure;
#ifdef PACE_HAS_HTTP2
            check_servers(options.accept_timeout, options.http1, options.http2);
#else
            check_servers(options.accept_timeout, options.http1);
#endif
            const auto& base = options.tls;
            if (base.identity || base.select_identity || !base.server_names.empty() || !base.alpn.empty())
            {
                throw std::invalid_argument(
                    "http::app chooses TLS identities and ALPN: leave identity, select_identity, server_names and "
                    "alpn empty"
                );
            }
            if (base.missing_sni != tls::sni_policy::use_default || base.unknown_sni != tls::sni_policy::use_default)
            {
                throw std::invalid_argument("http::app TLS listener SNI policies must stay use_default");
            }
            plan->secure = true;
            plan->family = options.family;
            plan->socket = options.tcp;
            if (options.max_connections == 0)
            {
                throw std::invalid_argument("http::app max_connections must be nonzero");
            }
            plan->cap.limit = options.max_connections.value_or(0);
            plan->gateway.accept_timeout = options.accept_timeout;
            plan->gateway.http1 = options.http1;
#ifdef PACE_HAS_HTTP2
            plan->gateway.http2 = options.http2;
#endif
            const auto select = [store = std::weak_ptr<const identity_store>(self->store)](
                                    std::string_view server_name,
                                    std::span<const std::byte>
                                ) -> std::shared_ptr<const crypto::credentials>
            {
                const auto owner = store.lock();
                return owner ? owner->select(server_name) : nullptr;
            };
            plan->tls = std::make_unique<tls::config>(base);
            plan->tls->select_identity = select;
#ifdef PACE_HAS_HTTP2
            plan->tls->alpn = {"h2", "http/1.1"};
#else
            plan->tls->alpn = {"http/1.1"};
#endif
            tls::validate_server(*plan->tls);
            plan->gateway.tls = plan->tls.get();
#ifdef PACE_HAS_HTTP3
            if (options.http3)
            {
                const auto& http3 = *options.http3;
                for (const auto timeout : {http3.server.idle_timeout, http3.server.request_timeout})
                {
                    check_timeout(timeout, "http::app HTTP/3 timeouts must be positive");
                }
                if (http3.alt_svc_max_age.value_or(std::chrono::seconds(0)).count() < 0)
                {
                    throw std::invalid_argument("http::app Alt-Svc max age must not be negative");
                }
                plan->http3 = options.http3;
                plan->quic_tls = std::make_unique<tls::config>(base);
                plan->quic_tls->select_identity = select;
                plan->quic_tls->alpn = {"h3"};
            }
#endif
        }
#endif
        if (on_error)
        {
            if (!plan->gateway.http1.on_error)
            {
                plan->gateway.http1.on_error = on_error;
            }
#ifdef PACE_HAS_HTTP2
            if (!plan->gateway.http2.on_error)
            {
                plan->gateway.http2.on_error = on_error;
            }
#endif
#ifdef PACE_HAS_HTTP3
            if (plan->http3 && !plan->http3->server.on_error)
            {
                plan->http3->server.on_error = on_error;
            }
#endif
        }
        self->plans.push_back(std::move(plan));
    }
#ifdef PACE_HAS_TLS
    if (self->tls)
    {
        self->store->load();
    }
#endif
    return self;
}

site::site(std::vector<std::string> names, router_options options)
    : names_(std::move(names))
    , routes_(options)
{
}

site::~site() = default;

site& site::mount(std::string prefix, std::filesystem::path directory)
{
    return mount(std::move(prefix), std::move(directory), gateway::static_files_options{});
}

site& site::mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options)
{
    auto service = gateway::static_files(prefix, std::move(directory), std::move(options));
    routes_.mount(std::move(prefix), std::move(service));
    return *this;
}

site& site::proxy(std::string prefix, std::vector<std::string> upstreams)
{
    return proxy(std::move(prefix), std::move(upstreams), gateway::reverse_proxy_options{});
}

site& site::proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options)
{
    auto service = gateway::reverse_proxy(prefix, std::move(upstreams), std::move(options));
    routes_.mount(std::move(prefix), std::move(service));
    return *this;
}

site& site::proxy(std::string prefix, std::initializer_list<std::string> upstreams)
{
    return proxy(std::move(prefix), std::vector<std::string>(upstreams), gateway::reverse_proxy_options{});
}

site& site::proxy(
    std::string prefix,
    std::initializer_list<std::string> upstreams,
    gateway::reverse_proxy_options options
)
{
    return proxy(std::move(prefix), std::vector<std::string>(upstreams), std::move(options));
}

site& site::proxy(std::string prefix, std::string upstream)
{
    return proxy(std::move(prefix), std::vector<std::string>{std::move(upstream)}, gateway::reverse_proxy_options{});
}

site& site::proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options)
{
    return proxy(std::move(prefix), std::vector<std::string>{std::move(upstream)}, std::move(options));
}

#ifdef PACE_HAS_TLS
site& site::certificate(std::filesystem::path chain, std::filesystem::path key)
{
    if (chain.empty() || key.empty())
    {
        throw std::invalid_argument("http::app certificate needs a chain and a key file");
    }
    chain_ = std::move(chain);
    key_ = std::move(key);
    identity_.reset();
    return *this;
}

site& site::certificate(std::shared_ptr<const crypto::credentials> identity)
{
    if (!identity)
    {
        throw std::invalid_argument("http::app certificate needs an identity");
    }
    identity_ = std::move(identity);
    chain_.clear();
    key_.clear();
    return *this;
}
#endif

tcp::endpoint parse_listen_endpoint(std::string_view value)
{
    auto address = parse_authority(value);
    if (!address.numeric || !address.port)
    {
        throw std::invalid_argument("expected an IP address and port, e.g. 127.0.0.1:8080 or [::1]:8080");
    }
    return {std::move(address.name), *address.port};
}

app& app::on_error(handler_error_callback callback)
{
    state_->on_error = std::move(callback);
    return *this;
}

app& app::observe(std::shared_ptr<gateway::observer> sink)
{
    state_->report_writes = false;
    state_->observer = std::move(sink);
    return *this;
}

app& app::observe_writes(std::shared_ptr<gateway::observer> sink)
{
    state_->report_writes = true;
    state_->observer = std::move(sink);
    return *this;
}

app::app()
    : app(router_options{})
{
}

app::app(std::in_place_t, router_options options)
    : default_site_(new http::site({}, options))
    , state_(std::make_unique<detail::app_state>())
{
    state_->routing = options;
}

app::~app() = default;
app::app(app&&) noexcept = default;
app& app::operator=(app&&) noexcept = default;

app& app::mount(std::string prefix, std::filesystem::path directory)
{
    default_site_->mount(std::move(prefix), std::move(directory));
    return *this;
}

app& app::mount(std::string prefix, std::filesystem::path directory, gateway::static_files_options options)
{
    default_site_->mount(std::move(prefix), std::move(directory), std::move(options));
    return *this;
}

app& app::proxy(std::string prefix, std::vector<std::string> upstreams)
{
    default_site_->proxy(std::move(prefix), std::move(upstreams));
    return *this;
}

app& app::proxy(std::string prefix, std::vector<std::string> upstreams, gateway::reverse_proxy_options options)
{
    default_site_->proxy(std::move(prefix), std::move(upstreams), std::move(options));
    return *this;
}

app& app::proxy(std::string prefix, std::initializer_list<std::string> upstreams)
{
    default_site_->proxy(std::move(prefix), upstreams);
    return *this;
}

app& app::proxy(
    std::string prefix,
    std::initializer_list<std::string> upstreams,
    gateway::reverse_proxy_options options
)
{
    default_site_->proxy(std::move(prefix), upstreams, std::move(options));
    return *this;
}

app& app::proxy(std::string prefix, std::string upstream)
{
    default_site_->proxy(std::move(prefix), std::move(upstream));
    return *this;
}

app& app::proxy(std::string prefix, std::string upstream, gateway::reverse_proxy_options options)
{
    default_site_->proxy(std::move(prefix), std::move(upstream), std::move(options));
    return *this;
}

#ifdef PACE_HAS_TLS
app& app::certificate(std::filesystem::path chain, std::filesystem::path key)
{
    default_site_->certificate(std::move(chain), std::move(key));
    return *this;
}

app& app::certificate(std::shared_ptr<const crypto::credentials> identity)
{
    default_site_->certificate(std::move(identity));
    return *this;
}
#endif

http::site& app::site(std::vector<std::string> names)
{
    return site(std::move(names), state_->routing);
}

http::site& app::site(std::vector<std::string> names, router_options options)
{
    normalize_names(names);
    for (const auto& existing : state_->sites)
    {
        for (const auto& name : names)
        {
            if (std::ranges::find(existing->names_, name) != existing->names_.end())
            {
                throw std::invalid_argument("http::app host name already belongs to a site");
            }
        }
    }
    state_->sites.push_back(std::unique_ptr<http::site>(new http::site(std::move(names), options)));
    return *state_->sites.back();
}

app& app::listen(tcp::endpoint endpoint, listen_options options)
{
    state_->listeners.push_back({.endpoint = std::move(endpoint), .cleartext = std::move(options)});
    return *this;
}

#ifdef PACE_HAS_TLS
app& app::listen_tls(tcp::endpoint endpoint, tls_listen_options options)
{
    detail::app_state::listener entry{.endpoint = std::move(endpoint)};
    entry.secure = std::move(options);
    state_->listeners.push_back(std::move(entry));
    return *this;
}
#endif

void app::run(run_options options) const
{
    if (io_context::current())
    {
        throw std::logic_error("http::app::run inside a running PACE context; co_await serve() instead");
    }
    if (options.workers == 0)
    {
        throw std::invalid_argument("http::app needs at least one worker");
    }
    auto self = state_->start(*default_site_, options.drain_timeout);
    self->on_worker_start = std::move(options.on_worker_start);
    runtime pool(options.workers);
    const listener_release release(*self);
    bind_listeners(
        *self,
        [&pool](std::size_t index) -> io_context& { return pool.context(index); },
        options.workers,
        &pool
    );
    self->pool = &pool;
#ifdef PACE_HAS_TLS
    signal_set signals(pool.context(0), {process_signal::interrupt, process_signal::terminate, process_signal::hangup});
#else
    signal_set signals(pool.context(0), {process_signal::interrupt, process_signal::terminate});
#endif
    const registration registered(state_->control, self);
    if (options.on_listening)
    {
        options.on_listening(self->endpoints);
    }
    self->remaining = options.workers;
    for (std::size_t index = 0; index < options.workers; ++index)
    {
        pool.context(index).spawn(serve_worker(self, index));
    }
#ifdef PACE_HAS_TLS
    pool.context(0).spawn(watch_signals(signals, self, std::move(options.on_reload)));
#else
    pool.context(0).spawn(watch_signals(signals, self));
#endif
    pool.run_on_current_thread();
    if (self->failure)
    {
        std::rethrow_exception(self->failure);
    }
}

task<void> app::serve(serve_options options) const
{
    auto self = state_->start(*default_site_, options.drain_timeout);
    return serve_instance(std::move(self), state_->control, std::move(options.on_listening));
}

void app::stop()
{
    if (!state_)
    {
        return;
    }
    auto& control = *state_->control;
    const std::scoped_lock lock(control.mutex);
    if (control.running.empty())
    {
        control.stop_pending = true;
        return;
    }
    for (const auto& instance : control.running)
    {
        instance->request_stop();
    }
}

#ifdef PACE_HAS_TLS
void app::reload_certificates()
{
    if (!state_)
    {
        return;
    }
    std::vector<std::shared_ptr<app_instance>> running;
    {
        const std::scoped_lock lock(state_->control->mutex);
        running = state_->control->running;
    }
    std::exception_ptr first;
    for (const auto& instance : running)
    {
        try
        {
            instance->reload();
        }
        catch (...)
        {
            if (!first)
            {
                first = std::current_exception();
            }
        }
    }
    if (first)
    {
        std::rethrow_exception(first);
    }
}
#endif
} // namespace pace::http
