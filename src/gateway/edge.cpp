#include <pace/gateway/edge.hpp>
#include <pace/net/stream_io.hpp>
#include "gateway/drained.hpp"
#include "gateway/listener.hpp"
#include "gateway/worker_balance.hpp"
#include "http/serve_group.hpp"
#include "http1/socket_deadline.hpp"
#include "net/edge_protocol.hpp"
#include "net/proxy_protocol.hpp"
#include "net/read_storage.hpp"
#include "net/socket_address.hpp"
#include "runtime/socket_io.hpp"

#ifdef PACE_HAS_HTTP2
#include "http2/serve.hpp"
#endif
#ifdef PACE_HAS_PROXY
#include "proxy/server.hpp"
#endif
#ifdef PACE_HAS_TLS
#include <pace/tls/ech_split.hpp>
#include "http/host_pattern.hpp"
#include "tls/configuration.hpp"
#endif

namespace pace::gateway
{
using http::handler;
#ifdef PACE_HAS_TLS
using http::host_pattern;
using http::parse_authority;
#endif
using http::response_head_handler;
using http::serve_group;

namespace
{
#ifdef PACE_HAS_TLS
struct ech_routes
{
    struct entry
    {
        host_pattern pattern;
        const ech_backend_route* backend;
    };

    std::vector<entry> routes;
    const ech_backend_route* fallback = nullptr;

    explicit ech_routes(const ech_frontend_options& options)
    {
        if (options.keys.empty() || options.backends.empty())
        {
            throw std::invalid_argument("ECH frontend requires keys and at least one backend");
        }
        for (const auto& backend : options.backends)
        {
            const auto& endpoint = backend.endpoint;
            (void)net::parse_socket_address(endpoint.address, endpoint.port, endpoint.family, endpoint.scope_id);
            if (!backend.endpoint.port)
            {
                throw std::invalid_argument("ECH backend requires a port");
            }
            if (backend.host.empty())
            {
                if (std::exchange(fallback, &backend))
                {
                    throw std::invalid_argument("duplicate default ECH backend");
                }
                continue;
            }
            auto pattern = host_pattern::parse(backend.host);
            if (std::ranges::find(routes, pattern, &entry::pattern) != routes.end())
            {
                throw std::invalid_argument("duplicate ECH backend host pattern");
            }
            routes.push_back({std::move(pattern), &backend});
        }
    }

    const ech_backend_route& select(std::string_view server_name) const
    {
        if (!server_name.empty())
        {
            const auto name = parse_authority(server_name);
            if (const auto* matched = best_host(routes, name.name, 443, &entry::pattern))
            {
                return *matched->backend;
            }
        }
        if (!fallback)
        {
            throw std::invalid_argument("no ECH backend for the TLS server name");
        }
        return *fallback;
    }
};

struct ech_connection
{
    const ech_routes& routes;
    tcp::endpoint peer, local;
    std::shared_ptr<const proxy_protocol::header> proxy_header;

    task<tcp::stream> operator()(const tls::ech_route& route) const
    {
        const auto& backend = routes.select(route.server_name);
        tcp::stream upstream(this_context());
        co_await upstream.connect(backend.endpoint);
        if (const auto version = backend.proxy_protocol)
        {
            auto header = proxy_protocol::forward(*version, peer, local, proxy_header.get());
            const auto encoded = proxy_protocol::encode(header);
            co_await upstream.write_all(encoded);
        }
        co_return upstream;
    }
};
#endif

struct gateway_dispatch
{
    handler handle;
    gateway_options options;
#ifdef PACE_HAS_TLS
    std::optional<ech_routes> routes;
#endif
    http::drain_signal* drain = nullptr;
    http1::gateway_worker placement;

    gateway_dispatch(
        handler route,
        gateway_options configuration,
        http::drain_signal* stop = nullptr,
        worker_balance* balance = nullptr,
        std::size_t index = 0
    )
        : handle(std::move(route))
        , options(std::move(configuration))
        , drain(stop)
        , placement{balance && balance->activity.enabled() && !options.http1.admit ? balance : nullptr, index}
    {
        if (options.accept_timeout.count() <= 0)
        {
            throw std::invalid_argument("gateway accept timeout must be positive");
        }
#ifdef PACE_HAS_TLS
        if (options.tls && options.ech)
        {
            throw std::invalid_argument("gateway TLS termination and ECH forwarding are mutually exclusive");
        }
        if (options.ech)
        {
            routes.emplace(*options.ech);
        }
        if (options.tls)
        {
            // At startup: a connection's handshake would only fail, one connection at a time.
            tls::validate_server(*options.tls);
        }
#endif
    }

#ifdef PACE_HAS_TLS
    task<relay_result> start_split(
        tcp::stream&& stream,
        std::string_view prefix,
        const ech_frontend_options& ech,
        const ech_routes& route_table,
        deadline expires
    ) const
    {
        auto route =
            ech_connection{route_table, stream.remote_endpoint(), stream.local_endpoint(), stream.proxy_header()};
        return tls::ech_split_access::serve(
            std::move(stream),
            ech.keys,
            std::move(route),
            ech.relay,
            std::vector<std::byte>(pace::as_bytes(prefix).begin(), pace::as_bytes(prefix).end()),
            expires
        );
    }

#endif

#ifdef PACE_HAS_TLS
    static task<void> handshake(tls::stream& stream, deadline expires)
    {
        return with_deadline(expires, stream.handshake());
    }

    task<void> serve_secure_http(tls::stream&& stream, deadline expires) const
    {
#ifdef PACE_HAS_HTTP2
        if (stream.selected_protocol() == "h2")
        {
            return http2::serve_gateway_http2(std::move(stream), handle, options.http2, expires, drain);
        }
#endif
        return serve_gateway_http1(std::move(stream), handle, options.http1, expires, drain);
    }
#endif

#ifdef PACE_HAS_HTTP2
    task<void> start_http2(tcp::stream&& stream, std::string&& prefix, deadline expires) const
    {
        return http2::serve_prefixed_http2(std::move(stream), handle, options.http2, std::move(prefix), expires, drain);
    }
#endif

    task<void> serve_tls(tcp::stream&& stream, std::string& prefix, deadline expires) const
    {
#ifdef PACE_HAS_TLS
        if (options.ech && routes)
        {
            (void)co_await start_split(std::move(stream), prefix, *options.ech, *routes, expires);
            co_return;
        }
        if (options.tls)
        {
            tls::stream secure(std::move(stream), *options.tls, pace::as_bytes(prefix));
            std::string().swap(prefix);
            try
            {
                co_await handshake(secure, expires);
            }
            catch (...)
            {
                if (drain && drain->counts && !drain->requested())
                {
                    drain->counts->tls_failures.fetch_add(1, std::memory_order_relaxed);
                }
                throw;
            }
            co_await serve_secure_http(std::move(secure), expires);
        }
#else
        (void)stream;
        (void)prefix;
        (void)expires;
#endif
        co_return;
    }

    static constexpr std::size_t probe_size = 240;
    static_assert(probe_size >= http2::wire::client_preface.size());

    // A readiness socket needs neither a buffer nor a child task while
    // waiting for its first bytes. Borrow storage only for the syscall.
    static std::optional<std::size_t> try_probe(tcp::stream& stream, std::string& prefix)
    {
        static thread_local std::unique_ptr<std::byte[]> spare;
        std::unique_ptr<std::byte[]> bytes;
        tcp::read_hint::storage storage{probe_size - prefix.size(), spare, bytes, probe_size};
        const auto count = tcp::read_hint::try_read(stream, storage);
        if (count)
        {
            prefix.append(as_string_view({bytes.get(), *count}));
            storage.release();
        }
        return count;
    }

    enum class probe_mode
    {
        readiness,
        stream,
        posted
    };

    static bool needs_stream_read(const tcp::stream& stream) noexcept
    {
        return pace::detail::proxy_policy::pending(stream) || tcp::read_hint::completion(stream);
    }

    // A readiness socket without a pending PROXY header never needs a posted
    // operation or child read. Keep both out of its frame while it waits.
    template <probe_mode mode>
    static task<net::edge_protocol> probe_protocol(
        tcp::stream& stream,
        std::string& prefix,
        deadline expires,
        http1::socket_cancellations* shared
    )
    {
        const auto parent = co_await this_task::cancellation();
        http1::socket_deadline probe(stream.context(), parent, shared);
        for (;;)
        {
            // A stream probe may switch to readiness after consuming its PROXY header.
            if (mode == probe_mode::posted || (mode == probe_mode::stream && needs_stream_read(stream)))
            {
                const auto offset = prefix.size();
                prefix.resize(probe_size);
                const auto space = as_writable_bytes(std::span(prefix).subspan(offset));
                std::size_t count = 0;
                if constexpr (mode == probe_mode::posted)
                {
                    socket_io_result result;
                    {
                        auto read = tcp::read_hint::post(stream, space);
                        result = co_await http1::socket_deadline::posted(probe, stream, read, expires);
                    }
                    if (result.supported)
                    {
                        if (result.error)
                        {
                            throw std::system_error(result.error.code(), "TCP read_some");
                        }
                        count = static_cast<std::size_t>(result.value);
                    }
                    else
                    {
                        // Drop the exclusive read guard before retrying.
                        count = co_await probe.run(stream, tcp::read_hint::retry(stream, space), expires);
                    }
                }
                else
                {
                    // read_some consumes a trusted PROXY header when configured.
                    count = co_await probe.run(stream, stream.read_some(space), expires);
                }
                if (!count)
                {
                    co_return net::edge_protocol::incomplete;
                }
                prefix.resize(offset + count);
            }
            else
            {
                // Fast nonblocking reads and any number of partial prefaces
                // share the same absolute budget as ordinary reads.
                if (expires.expired())
                {
                    co_return net::edge_protocol::incomplete;
                }
                auto guard = tcp::read_hint::reserve_read(stream);
                bool wait = tcp::read_hint::needs_readiness(stream);
                for (;;)
                {
                    if (wait)
                    {
                        socket_completion_access::watched_read ready(stream.context(), stream.native_handle());
                        if (const auto error = co_await http1::socket_deadline::posted(probe, stream, ready, expires))
                        {
                            throw std::system_error(error.code(), "TCP read_some");
                        }
                    }
                    if (const auto count = try_probe(stream, prefix))
                    {
                        parent.throw_if_cancelled();
                        if (!*count || expires.expired())
                        {
                            co_return net::edge_protocol::incomplete;
                        }
                        break;
                    }
                    wait = true;
                }
            }
            const auto protocol = net::classify_edge_protocol(prefix);
            if (protocol != net::edge_protocol::incomplete)
            {
                co_return protocol;
            }
#ifndef PACE_HAS_HTTP2
            co_return net::edge_protocol::http1;
#endif
        }
    }

    static task<net::edge_protocol> read_protocol(
        tcp::stream& stream,
        std::string& prefix,
        deadline expires,
        http1::socket_cancellations* shared
    )
    {
#if defined(__linux__)
        if (tcp::read_hint::completion(stream))
        {
            return probe_protocol<probe_mode::posted>(stream, prefix, expires, shared);
        }
#endif
        if (needs_stream_read(stream))
        {
            return probe_protocol<probe_mode::stream>(stream, prefix, expires, shared);
        }
        return probe_protocol<probe_mode::readiness>(stream, prefix, expires, shared);
    }

    // A single protocol task is all the dispatcher should retain. Inlining
    // construction of TLS and HTTP/2 arguments enlarges every idle probe.
#if defined(__GNUC__) || defined(__clang__)
    [[gnu::noinline]]
#elif defined(_MSC_VER)
    __declspec(noinline)
#endif
    task<void> serve_protocol(
        net::edge_protocol protocol,
        tcp::stream& stream,
        std::string& prefix,
        deadline expires,
        http1::socket_cancellations* shared
    ) const
    {
#ifdef PACE_HAS_HTTP2
        if (protocol == net::edge_protocol::http2)
        {
            return start_http2(std::move(stream), std::move(prefix), expires);
        }
#endif
        if (protocol == net::edge_protocol::tls)
        {
            return serve_tls(std::move(stream), prefix, expires);
        }
        return serve_prefixed_http1(stream, handle, options.http1, std::move(prefix), expires, drain, nullptr, shared);
    }

    // The reservation follows the connection, including time queued for another worker.
    task<void> serve_one(
        tcp::stream stream,
        std::string prefix,
        deadline expires,
        http1::gateway_connections* group = nullptr,
        connection_slot slot = {},
        keep_alive_position position = {},
        group_access::isolated_root lifetime = {}
    ) const
    {
        try
        {
            lifetime.check();
            auto* shared = group ? &group->sockets : nullptr;
            // A later request cannot start another protocol handshake.
            auto protocol = position.served ? net::edge_protocol::http1 : net::classify_edge_protocol(prefix);
            if (protocol == net::edge_protocol::incomplete)
            {
                protocol = co_await read_protocol(stream, prefix, expires, shared);
            }
            if (protocol == net::edge_protocol::incomplete || protocol == net::edge_protocol::socks5)
            {
                co_return;
            }
            // Once HTTP/1 is selected the protocol probe no longer needs a
            // frame. Move the existing reservation, including the group
            // child, into the session. Shared-port and stateful admission
            // continue to await their borrowed or copied connection.
            if (group && protocol == net::edge_protocol::http1 && !options.http1.admit)
            {
                http1::start_prefixed_http1(
                    std::move(stream),
                    std::move(prefix),
                    expires,
                    *group,
                    std::move(slot),
                    std::move(lifetime),
                    placement,
                    position
                );
                co_return;
            }
            co_await serve_protocol(protocol, stream, prefix, expires, shared);
        }
        catch (...) // NOLINT(bugprone-empty-catch): isolate failures on an accepted connection
        {
            co_return;
        }
    }

    // serve_one already catches every connection failure. Bind it to
    // the group directly instead of suspending a second root and allocating
    // a join result which the acceptor never reads.
    void launch(
        task_group& group,
        http1::gateway_connections& shared,
        tcp::stream&& socket,
        deadline expires,
        connection_slot slot = {},
        keep_alive_position position = {}
    ) const
    {
        auto work = serve_one(
            std::move(socket),
            {},
            expires,
            &shared,
            std::move(slot),
            position,
            group_access::isolated_root(group)
        );
        this_context().spawn(task_access::bind(std::move(work), group.token()));
    }

    void spawn(task_group& group, http1::gateway_connections& shared, tcp::stream&& socket) const
    {
        const auto expires = pace::detail::proxy_policy::accept_deadline(socket, options.accept_timeout);
        launch(group, shared, std::move(socket), expires);
    }

    task<void> receive(channel<worker_balance::delivery>& inbox) const
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                auto& shared = http1::gateway_connections::attach(group, handle, options.http1, drain);
                while (auto item = co_await inbox.receive())
                {
                    launch(
                        group,
                        shared,
                        std::move(item->socket).take(this_context()),
                        item->expires,
                        std::move(item->slot),
                        item->position
                    );
                }
            }
        );
    }

    void spawn(
        task_group& group,
        http1::gateway_connections& shared,
        tcp::stream&& socket,
        connection_cap* cap,
        worker_balance* balance,
        std::size_t worker
    ) const
    {
        if (!cap && !balance)
        {
            spawn(group, shared, std::move(socket));
            return;
        }
        connection_slot slot;
        if (cap)
        {
            slot = connection_slot(*cap);
            if (!slot)
            {
                return;
            }
        }
        const auto expires = pace::detail::proxy_policy::accept_deadline(socket, options.accept_timeout);
        if (balance && balance->handoff(worker, socket, expires, slot))
        {
            return;
        }
        launch(group, shared, std::move(socket), expires, std::move(slot));
    }
};

bool listener_stopped(const std::system_error& error)
{
    return error.code() == std::errc::operation_canceled || error.code() == std::errc::bad_file_descriptor;
}
} // namespace

task<void> serve_gateway(tcp::listener& listener, handler handle, gateway_options options)
{
    const gateway_dispatch dispatch(std::move(handle), std::move(options));
    co_await serve_group(
        [&](task_group& group) -> task<void>
        {
            auto& shared =
                http1::gateway_connections::attach(group, dispatch.handle, dispatch.options.http1, dispatch.drain);
            try
            {
                for (;;)
                {
                    auto socket = co_await listener.accept();
                    dispatch.spawn(group, shared, std::move(socket));
                }
            }
            catch (const std::system_error& error)
            {
                if (!listener_stopped(error))
                {
                    throw;
                }
            }
        }
    );
}

task<void> serve_gateway_drained(
    tcp::listener* listener,
    handler handle,
    gateway_options options,
    http::drain_signal& drain,
    connection_cap* cap,
    worker_balance* balance,
    std::size_t worker
)
{
    const gateway_dispatch dispatch(std::move(handle), std::move(options), &drain, balance, worker);
    if (!listener)
    {
        auto& inbox = balance->inbox[worker];
        // Closing the inbox stops new deliveries but lets queued connections drain.
        auto stop_receiving = drain.subscribe([&inbox] { inbox.close(); });
        if (drain.requested())
        {
            inbox.close();
        }
        co_await dispatch.receive(inbox);
        co_return;
    }
    // Closing the listener refuses new connections and ends the accept loop; the connections then drain without
    // being cancelled.
    auto stop_accepting = drain.subscribe([listener] { listener->close(); });
    if (drain.requested())
    {
        listener->close();
    }
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            auto& shared =
                http1::gateway_connections::attach(group, dispatch.handle, dispatch.options.http1, dispatch.drain);
            if (balance)
            {
                (void)group.spawn(dispatch.receive(balance->inbox[worker]));
            }
            try
            {
                for (;;)
                {
                    auto socket = co_await listener->accept();
                    dispatch.spawn(group, shared, std::move(socket), cap, balance, worker);
                }
            }
            catch (const std::system_error& error)
            {
                if (!listener_stopped(error))
                {
                    throw;
                }
            }
            if (balance)
            {
                balance->inbox[worker].close();
            }
        }
    );
}

#ifdef PACE_HAS_PROXY
task<void> detail::serve_gateway(
    tcp::listener& listener,
    handler handle,
    gateway_options options,
    proxy::server_options socks,
    proxy::detail::server_authenticator auth
)
{
    const gateway_dispatch dispatch(std::move(handle), std::move(options));
    if (!auth.negotiate || socks.handoff)
    {
        throw std::invalid_argument("gateway SOCKS5 requires authentication policy and owns protocol handoff");
    }
    proxy::shared_port port{
        dispatch.options.accept_timeout,
        [&](tcp::stream stream, std::string prefix, deadline expires)
        { return dispatch.serve_one(std::move(stream), std::move(prefix), expires); }
    };
    try
    {
        auto serve = proxy::serve_shared_listener(listener, std::move(socks), std::move(auth), std::move(port));
        co_await std::move(serve);
    }
    catch (const std::system_error& error)
    {
        if (!listener_stopped(error))
        {
            throw;
        }
    }
}
#endif
} // namespace pace::gateway
