#include <pace/proxy/server.hpp>
#include <pace/runtime/channel.hpp>
#include "proxy/endpoints.hpp"
#include "proxy/fragment_queue.hpp"

#include <array>
#include <map>
#include <set>

namespace pace::proxy
{
namespace
{
access_decision authorize(const server_options& options, access_request& req)
{
    auto choice = options.authorize ? options.authorize(req) : access_decision{};
    if (!choice.allow)
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    if (choice.target)
    {
        req.target = *choice.target;
    }
    return choice;
}

task<void> respond(stream& control, reply status, const address& bound = {})
{
    return pace::write(control, encode_reply(status, bound));
}

struct observer
{
    const server_options& options;
    const std::string& user;

    task<void> before_write(relay_direction direction, std::size_t size)
    {
        if (options.before_write)
        {
            co_await options.before_write(user, direction, size);
        }
    }
};

bool wildcard(const std::string& host)
{
    return host == "0.0.0.0" || host == "::";
}

task<tcp::stream> accept_peer(stream& control, const address& target, socket_options socket)
{
    auto local = control.local_endpoint();
    local.port = 0;
    auto sources = co_await resolve_addresses(target.host);
    auto listener = tcp::listen(control.context(), local, {.socket = socket});
    co_await respond(control, reply::success, from_endpoint(listener.local_endpoint()));
    auto peer = co_await listener.accept();
    auto source = peer.remote_endpoint();
    if ((!wildcard(target.host) && std::find(sources.begin(), sources.end(), source.address) == sources.end())
        || (target.port && source.port != target.port))
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    co_return peer;
}

struct udp_session
{
    stream& control;
    const server_options& options;
    const access_request& req;
    udp::socket incoming;
    std::array<std::optional<udp::socket>, 2> outgoing;
    std::array<std::set<std::pair<std::string, std::uint16_t>>, 2> contacted;
    std::vector<std::string> sources;
    std::optional<udp::endpoint> client;
    fragment_queue assembly;
    channel<int> writable;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    relay_result stats{};
    unsigned interface_index;

    udp_session(stream& conn, const server_options& config, const access_request& request, unsigned interface_index)
        : control(conn)
        , options(config)
        , req(request)
        , incoming(conn.context(), {conn.local_endpoint().address, 0})
        , writable(conn.context(), 1)
        , interface_index(interface_index)
    {
        writable.try_send(1);
    }

    task<void> reverse(unsigned family, udp::socket& socket, const udp::endpoint peer)
    {
        for (;;)
        {
            auto packet = co_await socket.receive();
            if (packet.truncated || !contacted[family].contains({packet.sender.address, packet.sender.port}))
            {
                continue;
            }
            if (options.before_write)
            {
                co_await options.before_write(req.user, relay_direction::b_to_a, packet.data.size());
            }
            co_await writable.receive();
            for (const auto& part :
                 encode_udp(from_endpoint(packet.sender), packet.data, control.packet_capacity(65507)))
            {
                co_await incoming.send(control.protect_packet(part), peer);
            }
            writable.try_send(1);
            stats.b_to_a += packet.data.size();
            last = std::chrono::steady_clock::now();
        }
    }

    udp::socket& outbound(unsigned family, task_group& group, const udp::endpoint& peer)
    {
        auto& slot = outgoing[family];
        if (slot)
        {
            return *slot;
        }
        auto& socket =
            slot.emplace(control.context(), udp::endpoint{family ? "::" : "0.0.0.0", 0}, udp::bind_options{});
        (void)group.spawn(reverse(family, socket, peer));
        return socket;
    }

    task<void> send_packet(datagram data, task_group& group, const udp::endpoint& peer)
    {
        access_request route = req;
        route.target = std::move(data.target);
        const auto choice = authorize(options, route);
        auto hosts = co_await resolve_addresses(route.target.host);
        auto& host = hosts.front();
        const unsigned family = host.find(':') != std::string::npos ? 1 : 0;
        auto& socket = outbound(family, group, peer);
        auto key = std::make_pair(host, route.target.port);
        if (contacted[family].size() >= 1024 && !contacted[family].contains(key))
        {
            co_return;
        }
        if (options.before_write)
        {
            co_await options.before_write(req.user, relay_direction::a_to_b, data.data.size());
        }
        contacted[family].insert(key);
        co_await socket.send_to(
            as_bytes(data.data),
            {host, route.target.port},
            {.interface_index = choice.socket.interface_index.value_or(interface_index)}
        );
        stats.a_to_b += data.data.size();
        last = std::chrono::steady_clock::now();
    }

    task<void> forward(task_group& group)
    {
        for (;;)
        {
            auto packet = co_await incoming.receive();
            if (packet.truncated || (req.target.port && req.target.port != packet.sender.port)
                || (client && (client->address != packet.sender.address || client->port != packet.sender.port))
                || std::find(sources.begin(), sources.end(), packet.sender.address) == sources.end())
            {
                continue;
            }
            try
            {
                auto plain = control.unprotect_packet(packet.data);
                auto fragment = decode_udp(plain);
                client = packet.sender;
                if (auto data = assembly.push(control.context(), fragment))
                {
                    co_await send_packet(std::move(*data), group, packet.sender);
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
            co_await control.context().sleep_for(until - std::chrono::steady_clock::now());
            if (std::chrono::steady_clock::now() >= last + options.udp_idle_timeout)
            {
                group.cancel();
                co_return;
            }
        }
    }

    task<void> monitor(task_group& group)
    {
        std::array<std::byte, 1> byte{};
        (void)co_await control.read_some(byte);
        group.cancel();
    }

    task<void> run()
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(forward(group));
                (void)group.spawn(idle(group));
                co_await monitor(group);
            }
        );
    }
};

task<void> serve_connection(tcp::stream socket, const server_options& options, const authenticator& auth)
{
    const auto expires = deadline::after(options.handshake_timeout);
    std::string prefix;
    if (options.handoff)
    {
        prefix = co_await with_deadline(expires, socket.read_exact(1));
        if (prefix.front() != 5)
        {
            co_await options.handoff(std::move(socket), std::move(prefix));
            co_return;
        }
    }
    stream control(std::move(socket), std::move(prefix));
    access_request req{control.peer_endpoint(), {}, command::connect, {}};
    relay_result totals{};
    std::error_code error;
    bool replied = false;
    bool authenticated = false;
    auto login = [&]() -> task<void>
    {
        req.user = co_await auth(control, side::server, options.limits);
        authenticated = true;
        auto wire = co_await with_deadline(
            deadline::after(options.limits.request),
            read_frame(control, phase::request, options.limits.request_bytes)
        );
        auto request = decode_request(wire);
        req.cmd = request.cmd;
        req.target = std::move(request.target);
    };
    try
    {
        co_await with_deadline(expires, login());
        auto choice = authorize(options, req);
        if (req.cmd == command::udp_associate)
        {
            udp_session session(control, options, req, choice.socket.interface_index.value_or(0));
            session.sources =
                co_await resolve_addresses(wildcard(req.target.host) ? req.source.address : req.target.host);
            co_await respond(control, reply::success, from_endpoint(session.incoming.local_endpoint()));
            replied = true;
            co_await session.run();
            totals = session.stats;
        }
        else
        {
            std::optional<stream> remote;
            address bound;
            if (req.cmd == command::bind)
            {
                auto peer = co_await with_deadline(
                    deadline::after(options.bind_timeout),
                    accept_peer(control, req.target, choice.socket)
                );
                bound = from_endpoint(peer.remote_endpoint());
                remote.emplace(std::move(peer));
            }
            else
            {
                remote.emplace(
                    co_await with_deadline(
                        deadline::after(options.limits.request),
                        dial(req.target, {.socket = choice.socket})
                    )
                );
                bound = from_endpoint(remote->local_endpoint());
            }
            co_await respond(control, reply::success, bound);
            replied = true;
            totals = co_await relay(control, *remote, options.relay, observer{options, req.user});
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
    if (error && authenticated && !replied && error != std::errc::operation_canceled)
    {
        co_await with_deadline(deadline::after(options.limits.request), respond(control, to_reply(error)));
    }
    if (options.report)
    {
        options.report(req, totals, error);
    }
}

} // namespace

task<void> serve_listener(tcp::listener& listener, server_options options, authenticator auth)
{
    if (!options.max_connections || options.udp_idle_timeout.count() <= 0)
    {
        throw std::invalid_argument("invalid SOCKS5 server limits");
    }
    std::map<std::string, std::chrono::steady_clock::time_point, std::less<>> budgets;
    if (options.bytes_per_second)
    {
        options.before_write = [&budgets, rate = options.bytes_per_second, hook = std::move(options.before_write)](
                                   std::string_view user,
                                   relay_direction direction,
                                   std::size_t bytes
                               ) -> task<void>
        {
            using clock = std::chrono::steady_clock;
            const auto now = clock::now();
            // Expired reservations may belong to connections that were cancelled mid-transfer.
            std::erase_if(budgets, [now](const auto& entry) { return entry.second <= now; });
            auto& next = budgets[std::string(user)];
            next = std::max(now, next)
                   + std::chrono::ceil<clock::duration>(
                       std::chrono::duration<double>(static_cast<double>(bytes) / static_cast<double>(rate))
                   );
            co_await this_context().sleep_for(next - now);
            if (hook)
            {
                co_await hook(user, direction, bytes);
            }
        };
    }
    std::size_t active = 0;
    auto session = [&](tcp::stream socket) -> task<void>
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
            co_await serve_connection(std::move(socket), options, auth);
        }
        catch (const std::system_error&)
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
                    (void)group.spawn(session(std::move(socket)));
                }
            }
        }
    );
}
} // namespace pace::proxy
