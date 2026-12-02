#include <pace/gateway/edge.hpp>
#include <pace/net/stream_io.hpp>
#include "gateway/listener.hpp"
#include "http/serve_group.hpp"
#include "net/edge_protocol.hpp"
#include "net/proxy_protocol.hpp"
#include "net/socket_address.hpp"

#ifdef PACE_HAS_HTTP2
#include "http2/serve.hpp"
#endif
#ifdef PACE_HAS_PROXY
#include "proxy/server.hpp"
#endif
#ifdef PACE_HAS_NATIVE_TLS
#include <pace/tls/ech_split.hpp>
#include "http/host_pattern.hpp"
#endif

namespace pace::http
{
namespace
{
#ifdef PACE_HAS_NATIVE_TLS
struct ech_routes
{
    struct entry
    {
        host_pattern pattern;
        const ech_backend* backend;
    };

    std::vector<entry> routes;
    const ech_backend* fallback = nullptr;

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

    const ech_backend& select(std::string_view server_name) const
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
            co_await upstream.write_all(pace::as_bytes(encoded));
        }
        co_return upstream;
    }
};
#endif

struct gateway_dispatch
{
    handler handle;
    gateway_options options;
#ifdef PACE_HAS_NATIVE_TLS
    std::optional<ech_routes> routes;
#endif

    gateway_dispatch(handler route, gateway_options configuration)
        : handle(std::move(route))
        , options(std::move(configuration))
    {
        if (options.accept_timeout.count() <= 0)
        {
            throw std::invalid_argument("gateway accept timeout must be positive");
        }
#ifdef PACE_HAS_NATIVE_TLS
        auto tls_modes =
            static_cast<unsigned>(options.native_tls != nullptr) + static_cast<unsigned>(options.ech.has_value());
#ifdef PACE_HAS_TLS
        tls_modes += static_cast<unsigned>(options.tls != nullptr);
#endif
        if (tls_modes > 1)
        {
            throw std::invalid_argument("gateway TLS modes are mutually exclusive");
        }
        if (options.ech)
        {
            routes.emplace(*options.ech);
        }
#endif
    }

#ifdef PACE_HAS_NATIVE_TLS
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
            crypto::buffer(prefix.begin(), prefix.end()),
            expires
        );
    }

    task<void> start_native(tcp::stream&& stream, std::string_view prefix, deadline expires) const
    {
        auto secure = tls::native_stream<tcp::stream>::server(
            std::move(stream),
            *options.native_tls,
            crypto::buffer(prefix.begin(), prefix.end())
        );
        return serve_native_http1(std::move(secure), handle, options.http1, expires);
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
            return http2::serve_gateway_http2(std::move(stream), handle, options.http2, expires);
        }
#endif
        return serve_gateway_http1(std::move(stream), handle, options.http1, expires);
    }
#endif

    task<void> start_http1(tcp::stream&& stream, std::string&& prefix, deadline expires) const
    {
        return serve_prefixed_http1(std::move(stream), handle, options.http1, std::move(prefix), expires);
    }

#ifdef PACE_HAS_HTTP2
    task<void> start_http2(tcp::stream&& stream, std::string&& prefix, deadline expires) const
    {
        return http2::serve_prefixed_http2(std::move(stream), handle, options.http2, std::move(prefix), expires);
    }
#endif

    task<void> serve_tls(tcp::stream&& stream, const std::string& prefix, deadline expires) const
    {
#ifdef PACE_HAS_NATIVE_TLS
        if (options.ech && routes)
        {
            (void)co_await start_split(std::move(stream), prefix, *options.ech, *routes, expires);
            co_return;
        }
        if (options.native_tls)
        {
            co_await start_native(std::move(stream), prefix, expires);
            co_return;
        }
#endif
#ifdef PACE_HAS_TLS
        if (options.tls)
        {
            tls::stream secure(std::move(stream), *options.tls, prefix);
            co_await handshake(secure, expires);
            co_await serve_secure_http(std::move(secure), expires);
        }
#else
        (void)stream;
        (void)prefix;
        (void)expires;
#endif
        co_return;
    }

    task<void> serve_one(tcp::stream stream, std::string prefix, deadline expires) const
    {
        try
        {
            // The first read finishes the trusted PROXY header before returning application bytes.
            if (prefix.empty())
            {
                prefix = co_await with_deadline(expires, stream.read_exact(1));
            }
            auto protocol = net::classify_edge_protocol(prefix);
#ifdef PACE_HAS_HTTP2
            while (protocol == net::edge_protocol::incomplete)
            {
                auto next = co_await with_deadline(expires, stream.read_exact(1));
                prefix += next;
                protocol = net::classify_edge_protocol(prefix);
            }
            if (protocol == net::edge_protocol::http2)
            {
                co_await start_http2(std::move(stream), std::move(prefix), expires);
                co_return;
            }
#endif
            if (protocol == net::edge_protocol::tls)
            {
                co_await serve_tls(std::move(stream), prefix, expires);
            }
            else if (protocol != net::edge_protocol::socks5)
            {
                co_await start_http1(std::move(stream), std::move(prefix), expires);
            }
        }
        catch (...) // NOLINT(bugprone-empty-catch): isolate failures on an accepted connection
        {
            co_return;
        }
    }

    void spawn(task_group& group, tcp::stream&& socket) const
    {
        const auto expires = net::proxy_policy::accept_deadline(socket, options.accept_timeout);
        (void)group.spawn(serve_one(std::move(socket), {}, expires));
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
            try
            {
                for (;;)
                {
                    auto socket = co_await listener.accept();
                    dispatch.spawn(group, std::move(socket));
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

#ifdef PACE_HAS_PROXY
task<void> serve_gateway(
    tcp::listener& listener,
    handler handle,
    gateway_options options,
    proxy::server_options socks,
    proxy::authenticator auth,
    bool requires_authentication
)
{
    const gateway_dispatch dispatch(std::move(handle), std::move(options));
    if (!auth || socks.handoff)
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
        auto serve = proxy::serve_shared_listener(
            listener,
            std::move(socks),
            std::move(auth),
            requires_authentication,
            std::move(port)
        );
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
} // namespace pace::http
