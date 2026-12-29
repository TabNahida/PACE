#include "proxy/server.hpp"

#include <pace/proxy/server.hpp>
#include <pace/runtime/channel.hpp>
#include "dns/happy_eyeballs.hpp"
#include "net/edge_protocol.hpp"
#include "net/proxy_protocol.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/server_udp.hpp"

#include <array>
#include <map>
#include <set>

namespace pace::proxy
{
using namespace socks5::wire;

namespace
{
// Serving starts only when an empty authorize is safe (see detail::serve), so it allows.
task<access_decision> authorize(const server_options& options, access_request& req)
{
    auto choice = options.authorize ? co_await options.authorize(req) : access_decision{.allow = true};
    if (!choice.allow)
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    if (choice.target)
    {
        req.target = std::move(*choice.target);
        req.target.host = normalize_host(std::move(req.target.host));
    }
    co_return choice;
}

task<bool> permits_endpoint(const server_options& options, const access_request& req, const address& endpoint)
{
    co_return co_await permits_endpoint(options, access_request{req.source, req.user, req.cmd, endpoint, req.phase});
}

task<void> respond(stream& control, std::size_t maximum, reply status, const address& bound = {})
{
    auto wire = encode_reply(status, bound);
    if (wire.size() > maximum)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size));
    }
    return pace::write(control, std::move(wire));
}

task<stream> connect_target(
    const server_options& options,
    const access_request& req,
    const socket_options& socket,
    dns::resolver& lookup
)
{
    auto filter = [&](std::string& host) -> task<bool>
    {
        host = normalize_host(std::move(host));
        co_return co_await permits_endpoint(options, req, {host, req.target.port});
    };
    auto connect = [&](std::string host)
    { return detail::dial({std::move(host), req.target.port}, {.socket = socket}); };
    if (numeric(req.target.host))
    {
        auto host = req.target.host;
        if (!co_await filter(host))
        {
            throw std::system_error(make_error_code(reply::denied));
        }
        co_return co_await connect(std::move(host));
    }
    co_return co_await dns::detail::connect_hostname<stream>(lookup, req.target.host, connect, filter);
}

struct rate_limiter
{
    struct queue
    {
        channel<int> ready{this_context(), 1};
        std::size_t pending = 0;
    };

    const server_options& options;
    std::map<std::string, queue> users{};

    bool enabled() const
    {
        return options.bytes_per_second || options.before_write;
    }

    task<void> wait(const access_request& req, std::size_t bytes);

    task<void> before_write(const access_request& req, relay_direction direction, std::size_t size)
    {
        if (options.bytes_per_second)
        {
            co_await wait(req, size);
        }
        if (options.before_write)
        {
            co_await options.before_write(req, direction, size);
        }
    }
};

struct observer
{
    rate_limiter& limiter;
    const access_request& req;

    task<void> before_write(relay_direction direction, std::size_t size)
    {
        return limiter.before_write(req, direction, size);
    }
};

bool wildcard(const std::string& host)
{
    return host == "0.0.0.0" || host == "::";
}

task<std::optional<tcp::stream>> wait_for_peer(stream& control, tcp::listener& listener)
{
    std::optional<tcp::stream> peer;
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    // A BIND client must wait for the second reply before sending tunnel data.
                    std::array<std::byte, 1> byte{};
                    if (co_await control.read_some(byte))
                    {
                        throw std::system_error(std::make_error_code(std::errc::protocol_error));
                    }
                    group.cancel();
                }
            );
            // A peer that connects and resets at once can fail the accept itself, or the setup of the accepted
            // socket, on some systems. That peer is gone; the wait for the expected one goes on.
            while (!peer)
            {
                try
                {
                    peer.emplace(co_await listener.accept());
                }
                catch (const std::system_error& error)
                {
                    if (error.code() != std::errc::invalid_argument && error.code() != std::errc::connection_reset
                        && error.code() != std::errc::connection_aborted && error.code() != std::errc::not_connected)
                    {
                        throw;
                    }
                }
                if (!peer)
                {
                    co_await listener.context().yield();
                }
            }
            group.cancel();
        }
    );
    co_return peer;
}

task<std::optional<stream>> bind_target(
    stream& control,
    const server_options& options,
    const access_request& req,
    const socket_options& socket,
    deadline request_deadline
)
{
    const auto& target = req.target;
    auto sources = co_await with_deadline(request_deadline, resolve_addresses(target.host));
    auto local = control.local_endpoint();
    local.port = 0;
    auto listener = tcp::listen(control.context(), local, {.socket = socket});
    const auto maximum = options.handshake.max_request_bytes;
    co_await with_deadline(
        request_deadline,
        respond(control, maximum, reply::success, from_endpoint(listener.local_endpoint()))
    );
    const auto expires = deadline::after(options.bind_timeout);
    // The port is open to anyone who can reach it. A connection from another peer is closed, and the wait for the
    // expected one goes on until bind_timeout.
    for (;;)
    {
        auto peer = co_await with_deadline(expires, wait_for_peer(control, listener));
        if (!peer)
        {
            co_return std::nullopt;
        }
        address source;
        try
        {
            source = from_endpoint(peer->remote_endpoint());
        }
        catch (const std::system_error&)
        {
            // A peer that connected and reset at once has no address left to check.
            continue;
        }
        source.host = normalize_host(std::move(source.host));
        if ((!wildcard(target.host)
             && std::none_of(
                 sources.begin(),
                 sources.end(),
                 [&](const auto& candidate) { return normalize_host(candidate) == source.host; }
             ))
            || (target.port && source.port != target.port)
            || !co_await with_deadline(expires, permits_endpoint(options, req, source)))
        {
            continue;
        }
        co_await with_deadline(expires, respond(control, maximum, reply::success, source));
        co_return stream(std::move(*peer));
    }
}

struct udp_session
{
    server_udp_association& association;
    const server_options& options;
    rate_limiter& limiter;
    const access_request& req;
    std::array<std::optional<udp::socket>, 2> outgoing{};
    std::array<std::set<std::pair<std::string, std::uint16_t>>, 2> contacted{};
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    relay_result stats{};
    unsigned interface_index = 0;

    task<void> reverse(unsigned family, udp::socket& socket, task_group& group)
    {
        for (;;)
        {
            auto packet = co_await socket.receive();
            if (packet.truncated || !association.client_endpoint()
                || !contacted[family].contains({packet.sender.address, packet.sender.port}))
            {
                continue;
            }
            if (limiter.enabled())
            {
                try
                {
                    co_await limiter.before_write(req, relay_direction::b_to_a, packet.data.size());
                }
                catch (const std::system_error& error)
                {
                    if (error.code() != std::errc::no_buffer_space)
                    {
                        throw;
                    }
                    continue;
                }
            }
            const auto source = from_endpoint(packet.sender);
            auto sent = co_await as_result(association.send_to(packet.data, source));
            if (!sent && !association.is_open())
            {
                // The control connection closed while this datagram was on its way.
                group.cancel();
                co_return;
            }
            (void)sent.value();
            stats.b_to_a += packet.data.size();
            last = std::chrono::steady_clock::now();
        }
    }

    udp::socket& outbound(unsigned family, task_group& group)
    {
        auto& slot = outgoing[family];
        if (slot)
        {
            return *slot;
        }
        auto& socket =
            slot.emplace(association.context(), udp::endpoint{family ? "::" : "0.0.0.0", 0}, udp::bind_options{});
        (void)group.spawn(reverse(family, socket, group));
        return socket;
    }

    // Forwards one datagram; false when policy or the destination limit dropped it.
    task<bool> send_packet(datagram data, task_group& group)
    {
        access_request route = req;
        route.phase = access_phase::datagram;
        route.target = std::move(data.target);
        route.target.host = normalize_host(std::move(route.target.host));
        const auto choice = co_await authorize(options, route);
        auto resolved = co_await resolve_addresses(route.target.host);
        std::vector<std::string> hosts;
        for (auto& host : resolved)
        {
            host = normalize_host(std::move(host));
            if (co_await permits_endpoint(options, route, {host, route.target.port}))
            {
                hosts.push_back(std::move(host));
            }
        }
        if (hosts.empty())
        {
            co_return false;
        }
        const auto& host = hosts.front();
        const unsigned family = host.find(':') != std::string::npos ? 1 : 0;
        auto key = std::make_pair(host, route.target.port);
        if (contacted[family].size() >= 1024 && !contacted[family].contains(key))
        {
            co_return false;
        }
        if (limiter.enabled())
        {
            co_await limiter.before_write(req, relay_direction::a_to_b, data.data.size());
        }
        auto& socket = outbound(family, group);
        co_await socket.send_to(
            data.data,
            {host, route.target.port},
            {.interface_index = choice.socket.interface_index.value_or(interface_index)}
        );
        contacted[family].insert(std::move(key));
        stats.a_to_b += data.data.size();
        last = std::chrono::steady_clock::now();
        co_return true;
    }

    task<void> forward(task_group& group)
    {
        for (;;)
        {
            auto received = co_await as_result(association.receive());
            if (!received && received.error() == std::errc::operation_canceled && !association.is_open())
            {
                // The control connection closed.
                group.cancel();
                co_return;
            }
            auto packet = std::move(received).value();
            try
            {
                // Only a forwarded datagram fixes the client's endpoint: an orphan fragment or a denied datagram
                // from another port of the client's address must not.
                datagram forwarded{std::move(packet.target), std::move(packet.data)};
                if (co_await send_packet(std::move(forwarded), group))
                {
                    (void)association.accept_client(packet.source);
                }
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::operation_canceled)
                {
                    throw;
                }
            }
        }
    }

    task<void> idle(task_group& group)
    {
        for (;;)
        {
            auto until = last + options.udp_idle_timeout;
            co_await association.context().sleep_for(until - std::chrono::steady_clock::now());
            if (std::chrono::steady_clock::now() >= last + options.udp_idle_timeout)
            {
                group.cancel();
                co_return;
            }
        }
    }

    // Ends the session when the association ends, even while a datagram waits in the rate limiter.
    task<void> monitor(task_group& group)
    {
        co_await detail::server_udp_access::ended(association);
        group.cancel();
    }

    task<void> run()
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(idle(group));
                (void)group.spawn(monitor(group));
                co_await forward(group);
            }
        );
    }
};

task<void> serve_connection(
    tcp::stream socket,
    const server_options& options,
    const detail::server_authenticator& auth,
    rate_limiter& limiter,
    dns::resolver& lookup,
    const shared_port* port,
    deadline accepted
)
{
    std::string prefix;
    if (port)
    {
        prefix = std::string(as_string_view(co_await with_deadline(accepted, socket.read_exact(1))));
        if (net::classify_edge_protocol(prefix) != net::edge_protocol::socks5)
        {
            co_await port->dispatch(std::move(socket), std::move(prefix), accepted);
            co_return;
        }
    }
    if (pace::detail::proxy_policy::pending(socket))
    {
        co_await socket.prepare_proxy_header();
    }
    const auto expires = deadline::after(options.handshake_timeout);
    auto limits = options.handshake;
    if (!port && options.handoff)
    {
        const auto negotiation = deadline::after(limits.negotiation_timeout);
        prefix =
            std::string(as_string_view(co_await with_deadline(earlier(expires, negotiation), socket.read_exact(1))));
        if (net::classify_edge_protocol(prefix) != net::edge_protocol::socks5)
        {
            const auto consumed = as_bytes(prefix);
            co_await options.handoff(std::move(socket), std::vector<std::byte>(consumed.begin(), consumed.end()));
            co_return;
        }
        limits.negotiation_timeout =
            std::chrono::floor<std::chrono::milliseconds>(negotiation.time() - deadline::clock::now());
    }
    std::optional<tcp::endpoint> downstream;
    std::shared_ptr<const proxy_protocol::header> proxy_header;
    if (options.upstream_proxy_protocol)
    {
        downstream = socket.local_endpoint();
        proxy_header = socket.proxy_header();
    }
    stream control(std::move(socket), as_bytes(prefix));
    access_request req{control.remote_endpoint(), {}, command::connect, {}, access_phase::request};
    req.source.address = normalize_host(std::move(req.source.address));
    if (parse_ip(req.source.address).family == AF_INET)
    {
        req.source.family = address_family::ipv4;
    }
    relay_result totals{};
    std::error_code error;
    bool replied = false;
    // Set once the request is read: read_request answers its own failures, and those after it are answered here.
    std::optional<server_request> request;
    try
    {
        req.user = co_await with_deadline(expires, auth.negotiate(control, limits));
        const auto request_deadline = earlier(expires, deadline::after(limits.request_timeout));
        auto reading = detail::read_request(std::move(control), req.user, limits, request_deadline);
        auto accepted = co_await std::move(reading);
        request.emplace(std::move(accepted));
        req.cmd = request->cmd;
        req.target = {normalize_host(request->target.host), request->target.port};
        if (std::ranges::find(options.allowed_commands, req.cmd) == options.allowed_commands.end())
        {
            throw std::system_error(make_error_code(reply::command_unsupported));
        }
        const auto declared_source = req.target;
        auto choice = co_await authorize(options, req);
        auto& client = request->control;
        if (req.cmd == command::udp_associate)
        {
            // Authorization may deny setup, but cannot change which client endpoint was declared.
            req.target = declared_source;
            // The association answers its own setup failures.
            replied = true;
            const udp_relay_options relay_options{.setup_timeout = limits.request_timeout};
            auto opening =
                detail::server_udp_access::open(*request, relay_options, request_deadline, limits.max_request_bytes);
            auto association = co_await std::move(opening);
            udp_session session{
                .association = association,
                .options = options,
                .limiter = limiter,
                .req = req,
                .interface_index = choice.socket.interface_index.value_or(0)
            };
            try
            {
                co_await session.run();
            }
            catch (...)
            {
                totals = session.stats;
                throw;
            }
            totals = session.stats;
        }
        else
        {
            std::optional<stream> remote;
            if (req.cmd == command::bind)
            {
                remote = co_await bind_target(client, options, req, choice.socket, request_deadline);
            }
            else
            {
                remote.emplace(
                    co_await with_deadline(request_deadline, connect_target(options, req, choice.socket, lookup))
                );
                if (const auto version = options.upstream_proxy_protocol)
                {
                    const auto info =
                        proxy_protocol::forward(*version, client.remote_endpoint(), *downstream, proxy_header.get());
                    co_await with_deadline(request_deadline, pace::write(*remote, proxy_protocol::encode(info)));
                }
                co_await with_deadline(
                    request_deadline,
                    respond(client, limits.max_request_bytes, reply::success, from_endpoint(remote->local_endpoint()))
                );
            }
            replied = true;
            if (remote)
            {
                if (limiter.enabled())
                {
                    totals = co_await relay(client, *remote, options.relay, observer{limiter, req});
                }
                else
                {
                    totals = co_await relay(client, *remote, options.relay);
                }
            }
        }
    }
    catch (const std::system_error& e)
    {
        error = e.code();
    }
    catch (const std::exception&)
    {
        error = make_error_code(reply::failure);
    }
    if (error && request && !replied && error != std::errc::operation_canceled)
    {
        co_await with_deadline(
            deadline::after(options.handshake.request_timeout),
            respond(request->control, limits.max_request_bytes, to_reply(error))
        );
    }
    if (options.report)
    {
        options.report(req, totals, error);
    }
}

task<void> rate_limiter::wait(const access_request& req, std::size_t bytes)
{
    const auto entry = users.try_emplace(req.user).first;
    // Each TCP relay holds at most one pending write per direction under max_connections.
    // At capacity, shed UDP traffic while letting TCP backpressure its peers.
    if (req.cmd == command::udp_associate && entry->second.pending >= 64)
    {
        throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
    }
    ++entry->second.pending;

    struct reservation
    {
        rate_limiter& owner;
        decltype(users)::iterator entry;
        bool acquired = false;

        reservation(rate_limiter& owner, decltype(users)::iterator entry)
            : owner(owner)
            , entry(entry)
        {
        }

        reservation(const reservation&) = delete;
        reservation& operator=(const reservation&) = delete;

        ~reservation()
        {
            auto& queue = entry->second;
            if (--queue.pending == 0)
            {
                owner.users.erase(entry);
            }
            else if (acquired)
            {
                (void)queue.ready.try_receive();
            }
        }
    } waiting{*this, entry};

    // Only the head reserves time. If it is cancelled, the next writer can start immediately.
    (void)co_await entry->second.ready.send(1);
    waiting.acquired = true;
    using duration = std::chrono::steady_clock::duration;
    const auto rate = static_cast<double>(options.bytes_per_second.value_or(1));
    co_await this_context().sleep_for(
        std::chrono::ceil<duration>(std::chrono::duration<double>(static_cast<double>(bytes) / rate))
    );
}

} // namespace

namespace
{
template <class Session>
void spawn_proxy_session(task_group& group, Session& session, tcp::stream&& socket, deadline accepted)
{
    (void)group.spawn(session(std::move(socket), accepted));
}
} // namespace

task<void> serve_shared_listener(
    tcp::listener& listener,
    server_options options,
    detail::server_authenticator auth,
    std::optional<shared_port> port
)
{
    const auto positive = [](std::chrono::milliseconds value) { return value.count() > 0; };
    const auto& limits = options.handshake;
    if (!options.max_connections || options.allowed_commands.empty() || !positive(options.udp_idle_timeout)
        || !positive(options.handshake_timeout) || !positive(options.bind_timeout)
        || (options.relay.idle_timeout && !positive(*options.relay.idle_timeout))
        || (options.bytes_per_second && *options.bytes_per_second == 0) || limits.max_greeting_bytes < 3
        || limits.max_auth_bytes < 2 || limits.max_request_bytes < 10 || !positive(limits.negotiation_timeout)
        || !positive(limits.authentication_timeout) || !positive(limits.request_timeout)
        || std::ranges::any_of(
            options.allowed_commands,
            [](command cmd) { return cmd != command::connect && cmd != command::bind && cmd != command::udp_associate; }
        )
        || !auth.negotiate)
    {
        throw std::invalid_argument("invalid SOCKS5 server options");
    }
    if (!auth.requires_authentication && !options.authorize && !options.allow_open_relay)
    {
        const auto local = normalize_host(listener.local_endpoint().address);
        if (local != "::1" && !in_subnet(local, "127.0.0.0/8"))
        {
            throw std::invalid_argument("unauthenticated SOCKS5 listener requires authorize or allow_open_relay");
        }
    }
    rate_limiter limiter{options};
    // Every connection is served on this context, so their CONNECT lookups share one resolver and with it the
    // resolver's DNS-over-TCP connections. It is destroyed after the task group below has joined them.
    dns::resolver lookup(this_context());
    std::size_t active = 0;
    auto session = [&](tcp::stream socket, deadline accepted) -> task<void>
    {
        struct release
        {
            std::size_t& count;
            explicit release(std::size_t& active)
                : count(active)
            {
            }
            release(const release&) = delete;
            release& operator=(const release&) = delete;
            ~release()
            {
                --count;
            }
        } guard{active};
        try
        {
            co_await serve_connection(
                std::move(socket),
                options,
                auth,
                limiter,
                lookup,
                port ? &*port : nullptr,
                accepted
            );
        }
        catch (...) // NOLINT(bugprone-empty-catch): isolate SOCKS authentication and handoff failures
        {
            co_return;
        }
    };
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            for (;;)
            {
                auto socket = co_await listener.accept();
                if (active < options.max_connections)
                {
                    ++active;
                    const auto accepted =
                        port ? pace::detail::proxy_policy::accept_deadline(socket, port->timeout) : deadline{};
                    spawn_proxy_session(group, session, std::move(socket), accepted);
                }
            }
        }
    );
}

task<void> detail::serve(tcp::listener& listener, server_options options, server_authenticator auth)
{
    return serve_shared_listener(listener, std::move(options), std::move(auth), {});
}
} // namespace pace::proxy
