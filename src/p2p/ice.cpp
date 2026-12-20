#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "net/socket_address.hpp"
#include "p2p/checks.hpp"
#include "p2p/stun.hpp"
#include "p2p/turn.hpp"

#include <array>
#include <exception>
#include <system_error>
#include <utility>

namespace pace::p2p
{
namespace
{
using namespace std::chrono_literals;
using udp::endpoint;
using milliseconds = std::chrono::milliseconds;
constexpr std::size_t max_candidates = 64;
constexpr std::uint32_t host_priority = 2130706431, reflexive_priority = 1694498815, peer_priority = 1862270975;

endpoint concrete(const endpoint& value)
{
    const auto address = net::parse_socket_address(value.address, value.port, value.family, value.scope_id);
    auto result = net::socket_endpoint<endpoint>(address.data(), address.length);
    if (!result.port || result.scope_id || result.address == "0.0.0.0" || result.address == "::")
    {
        throw std::invalid_argument("ICE needs a concrete numeric address and port");
    }
    return result;
}

bool matches(const endpoint& a, const endpoint& b)
{
    return a.port == b.port && a.address == b.address && a.scope_id == b.scope_id;
}

bool matches(const candidate& item, const endpoint& address)
{
    return item.address == address.address && item.port == address.port && !address.scope_id;
}

candidate host(const endpoint& address)
{
    return {"1", address.address, "host", {}, host_priority, address.port};
}

struct retry_schedule
{
    deadline next = deadline::after(0ms);
    milliseconds delay = 500ms;
    unsigned attempts = 0;

    void sent()
    {
        ++attempts;
        next = deadline::after(delay);
        delay = std::min(delay * 2, 4000ms);
    }
};

struct transaction : retry_schedule
{
    std::string id, packet;
};

bool unreachable(const std::system_error& error)
{
    const auto code = error.code();
    return code == std::errc::network_unreachable || code == std::errc::host_unreachable
           || code == std::errc::connection_refused;
}

// A timeout on the next pacing/retry tick is local. Never swallow cancellation or an earlier parent deadline.
task<std::optional<udp::datagram>> receive(
    udp::socket& socket,
    std::span<std::byte> buffer,
    deadline wake,
    cancellation_token changed = {}
)
{
    const auto parent = co_await this_task::cancellation();
    try
    {
        const auto data =
            co_await with_options({.cancellation = changed, .deadline = wake}, socket.receive_from(buffer));
        if (!data.truncated && data.size >= 20)
        {
            co_return data;
        }
    }
    catch (const std::system_error& error)
    {
        parent.throw_if_cancelled();
        if (changed.cancelled() && error.code() == std::errc::operation_canceled)
        {
            co_return std::nullopt;
        }
        if (!(error.code() == std::errc::timed_out && wake.expired()) && !unreachable(error))
        {
            throw;
        }
    }
    co_return std::nullopt;
}
} // namespace

binding_transaction::binding_transaction(const udp::endpoint& server, milliseconds timeout)
    : server_(concrete(server))
    , expires_(detail::limit(timeout))
    , request_(detail::discovery(detail::random_id(12)))
{
}

bool binding_transaction::consume(const udp::endpoint& sender, std::string_view packet)
{
    if (!pending() || packet.size() > 2048 || request_.size() < 20 || !matches(sender, server_)
        || (sender.family != address_family::unspecified && sender.family != server_.family))
    {
        return false;
    }
    auto result = detail::mapping(packet, std::string_view(request_).substr(8, 12));
    if (!result || result->family != server_.family)
    {
        return false;
    }
    mapped_ = std::move(result);
    done_ = true;
    return true;
}

task<description> gather(
    udp::socket& socket,
    std::vector<endpoint> servers,
    milliseconds timeout,
    std::optional<credentials> generation
)
{
    const auto expires = detail::limit(timeout);
    const auto base = concrete(socket.local_endpoint());
    description local{generation ? std::move(*generation) : make_credentials(), {host(base)}};
    detail::validate(local.ice);
    if (servers.size() > 8)
    {
        throw std::invalid_argument("too many STUN servers");
    }

    struct query
    {
        binding_transaction binding;
        retry_schedule retry;
    };

    std::vector<query> queries;
    for (const auto& server : servers)
    {
        const auto address = concrete(server);
        if (address.family != base.family
            || std::ranges::any_of(queries, [&](const auto& q) { return matches(q.binding.server(), address); }))
        {
            continue;
        }
        queries.push_back({binding_transaction(address, timeout), {}});
    }
    std::array<std::byte, 2048> buffer{};
    while (!queries.empty() && !expires.expired())
    {
        auto wake = expires;
        for (auto& [binding, tx] : queries)
        {
            if (tx.next.expired())
            {
                try
                {
                    co_await with_deadline(expires, socket.send_to(as_bytes(binding.request()), binding.server()));
                }
                catch (const std::system_error& error)
                {
                    if (!unreachable(error))
                    {
                        throw;
                    }
                }
                tx.sent();
            }
            wake = earlier(wake, tx.next);
        }
        auto data = co_await receive(socket, buffer, wake);
        if (!data)
        {
            continue;
        }
        const auto packet = as_string_view(std::span(buffer).first(data->size));
        auto q = std::ranges::find_if(
            queries,
            [&](const auto& entry) { return matches(entry.binding.server(), data->sender); }
        );
        if (q == queries.end() || !q->binding.consume(data->sender, packet))
        {
            continue;
        }
        const auto& mapped = q->binding.mapped();
        if (mapped && !std::ranges::any_of(local.candidates, [&](const auto& c) { return matches(c, *mapped); }))
        {
            local.candidates.push_back(
                {std::to_string(local.candidates.size() + 1),
                 mapped->address,
                 "srflx",
                 {},
                 reflexive_priority,
                 mapped->port}
            );
        }
        queries.erase(q);
    }
    co_return local;
}

namespace
{
std::optional<endpoint> normalize(candidate& c, const credentials& ice)
{
    if (c.address.ends_with(".local"))
    {
        return {};
    }
    if ((c.type != "host" && c.type != "srflx" && c.type != "prflx" && c.type != "relay") || !c.priority
        || c.priority > 0x7fffffff || (!c.ufrag.empty() && c.ufrag != ice.ufrag))
    {
        throw std::invalid_argument("invalid remote ICE candidate");
    }
    auto dest = concrete({c.address, c.port});
    c.address = dest.address;
    return dest;
}

struct pair_check
{
    candidate remote;
    endpoint target;
    transaction tx{};
    std::optional<candidate> mapped;
    bool inbound = false, nominated = false, nominating = false;
    deadline::clock::time_point confirmed{};
    std::string superseded{};

    bool accepts(const detail::binding& response) const
    {
        if (tx.attempts && response.transaction == tx.id)
        {
            return true;
        }
        // A late success can still validate this path, but cannot answer a nomination.
        return !superseded.empty() && response.transaction == superseded && !response.mapped.empty();
    }
};

// Both readers run on the same context. Share pacing, role and the single
// nomination decision, without sharing per-socket checks or STUN transactions.
struct route_checks
{
    ice_role role;
    deadline prefer_direct, expires;
    std::string tie = detail::random_id(8);
    deadline pace = deadline::after(0ms);
    bool claimed = false;
    std::size_t sent = 0, retries = 0;
};

struct checklist
{
    const description& local;
    const description& remote;
    ice_role role;
    std::string tie = detail::random_id(8);
    std::vector<pair_check> pairs;
    std::size_t sent = 0, retries = 0;
    unsigned switches = 0;
    bool nominating = false;
    route_checks* routes;
    bool relayed;
    const endpoint_policy* policy;
    bool rejected = false;

    bool allowed(const endpoint& peer)
    {
        if (policy && *policy && !(*policy)(peer))
        {
            rejected = true;
            return false;
        }
        return true;
    }

    bool deferred(const pair_check& pair) const
    {
        return routes && !routes->prefer_direct.expired() && (relayed || pair.remote.type == "relay")
               && !pair.nominated;
    }

    checklist(
        const description& a,
        const description& b,
        ice_role r,
        const endpoint& base,
        bool relay,
        route_checks* shared,
        const endpoint_policy* filter = nullptr
    )
        : local(a)
        , remote(b)
        , role(shared ? shared->role : r)
        , routes(shared)
        , relayed(relay)
        , policy(filter)
    {
        if (routes)
        {
            tie = routes->tie;
        }
        detail::validate(local.ice);
        detail::validate(remote.ice);
        if ((role != ice_role::controlling && role != ice_role::controlled) || local.candidates.empty()
            || local.candidates.size() > max_candidates || remote.candidates.size() > max_candidates
            || local.candidates.front().type != (relay ? "relay" : "host") || !matches(local.candidates.front(), base))
        {
            throw std::invalid_argument("invalid ICE generation or socket");
        }
    }

    std::size_t processed = 0;

    void update(const endpoint& base, bool complete)
    {
        const bool changed = processed != remote.candidates.size();
        while (processed < remote.candidates.size())
        {
            auto c = remote.candidates[processed++];
            const auto address = normalize(c, remote.ice);
            if (!address || address->family != base.family || matches(*address, base) || !allowed(*address))
            {
                continue;
            }
            const auto& dest = *address;
            auto* prior = find(dest);
            if (!prior)
            {
                if (pairs.size() == max_candidates)
                {
                    throw std::length_error("ICE checklist full");
                }
                pairs.push_back({std::move(c), dest, {}, {}});
            }
            else if (prior->remote.priority < c.priority)
            {
                prior->remote = std::move(c);
            }
        }
        if (complete && pairs.empty())
        {
            if (rejected)
            {
                throw std::system_error(std::make_error_code(std::errc::permission_denied), "ICE endpoint policy");
            }
            throw std::invalid_argument("no usable ICE pair");
        }
        if (!changed)
        {
            return;
        }
        // All local reflexive addresses share one base socket. After pruning redundant
        // pairs the local priority is constant, so remote priority orders the checklist.
        std::ranges::stable_sort(pairs, std::greater<>{}, [](const auto& p) { return p.remote.priority; });
    }

    pair_check* find(const endpoint& peer)
    {
        for (auto& pair : pairs)
        {
            if (matches(pair.target, peer))
            {
                return &pair;
            }
        }
        return nullptr;
    }

    void switch_role()
    {
        if (++switches > 4)
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "ICE role conflict");
        }
        role = role == ice_role::controlling ? ice_role::controlled : ice_role::controlling;
        nominating = false;
        if (routes && routes->role != role)
        {
            routes->role = role;
            routes->claimed = false;
        }
        for (auto& pair : pairs)
        {
            pair.tx = transaction{};
            pair.superseded.clear();
            pair.nominated = pair.nominating = false;
            pair.mapped.reset();
        }
    }

    void synchronize()
    {
        if (routes && routes->role != role)
        {
            switch_role();
        }
    }

    // Resolve simultaneous offers before allowing a peer to nominate (RFC 8445 §7.3.1.1).
    bool conflict(const detail::binding& message)
    {
        if (role != message.role)
        {
            return false;
        }
        if (role == ice_role::controlling ? tie >= message.tie : tie < message.tie)
        {
            return true;
        }
        switch_role();
        return false;
    }

    void incoming(const endpoint& peer, const detail::binding& message, bool learn)
    {
        auto* pair = find(peer);
        if (!pair)
        {
            if (!learn || pairs.size() >= max_candidates)
            {
                return;
            }
            pairs.push_back(
                {{"p" + std::to_string(pairs.size()), peer.address, "prflx", {}, message.priority, peer.port},
                 peer,
                 {},
                 {}}
            );
            pair = &pairs.back();
        }
        if (!pair->inbound && !pair->mapped && pair->tx.attempts)
        {
            // RFC 8445 §7.3.1.4. The first request may have preceded the peer's NAT mapping.
            // Trigger a fresh, paced check now. Duplicates must not keep resetting its backoff.
            pair->superseded = std::move(pair->tx.id);
            pair->tx = transaction{};
        }
        pair->inbound = true;
        pair->nominated |= message.nominate;
    }

    void succeeded(pair_check& pair, const endpoint& observed)
    {
        auto it = std::ranges::find_if(local.candidates, [&](const auto& c) { return matches(c, observed); });
        pair.mapped = it == local.candidates.end()
                          ? candidate{"pr", observed.address, "prflx", {}, peer_priority, observed.port}
                          : *it;
        if (pair.nominating)
        {
            pair.nominated = true;
        }
        pair.confirmed = deadline::clock::now();
        pair.superseded.clear();
        pair.tx.id.clear();
        pair.tx.next = deadline{};
    }

    void discard(pair_check& pair)
    {
        if (pair.nominating)
        {
            nominating = false;
            if (routes)
            {
                routes->claimed = false;
            }
        }
        pairs.erase(std::ranges::find_if(pairs, [&](const auto& entry) { return &entry == &pair; }));
    }

    pair_check* ready(bool select)
    {
        for (auto& pair : pairs)
        {
            if (!pair.mapped || !pair.inbound)
            {
                continue;
            }
            if (!allowed(pair.target))
            {
                discard(pair);
                return nullptr;
            }
            if (!select || pair.nominated)
            {
                return &pair;
            }
            if (role == ice_role::controlling && !nominating && (!routes || !routes->claimed) && !deferred(pair))
            {
                // A regular nomination is a fresh authenticated transaction on a valid pair.
                if (routes)
                {
                    routes->claimed = true;
                }
                nominating = pair.nominating = true;
                pair.tx = transaction{};
            }
        }
        return nullptr;
    }

    pair_check* due(deadline& wake, deadline pace)
    {
        pair_check* next = nullptr;
        for (auto& pair : pairs)
        {
            if (deferred(pair))
            {
                wake = earlier(wake, routes->prefer_direct);
                continue;
            }
            if (nominating && !pair.nominating)
            {
                continue;
            }
            if (pair.tx.next.expired())
            {
                if (!next || (pair.inbound && !next->inbound))
                {
                    next = &pair;
                }
            }
            else
            {
                wake = earlier(wake, pair.tx.next);
            }
        }
        if (next && !pace.expired())
        {
            wake = earlier(wake, pace);
            return nullptr;
        }
        return next;
    }
};

// Once checks start a feed belongs to that attempt, including on timeout or cancellation.
struct feed_scope
{
    explicit feed_scope(remote_candidates& source)
        : feed(source)
    {
    }

    feed_scope(const feed_scope&) = delete;
    feed_scope& operator=(const feed_scope&) = delete;

    remote_candidates& feed;

    ~feed_scope()
    {
        feed.finish();
    }
};

struct selection
{
    selected_pair pair;
    std::string tie;
    deadline::clock::time_point confirmed;
};

task<void> send_check(udp::socket& socket, const endpoint& dest, std::string_view packet, detail::turn_path* via)
{
    if (via)
    {
        auto wrapped = via->wrap(dest, packet);
        co_await socket.send_to(as_bytes(wrapped), via->server);
    }
    else
    {
        co_await socket.send_to(as_bytes(packet), dest);
    }
}

task<selection> run_checks(
    udp::socket& socket,
    const description& local,
    const description& remote,
    ice_role role,
    milliseconds timeout,
    bool select,
    const endpoint_policy* policy = nullptr,
    const remote_candidates* feed = nullptr,
    cancellation_source* changed = nullptr,
    detail::turn_path* via = nullptr,
    route_checks* routes = nullptr
)
{
    const auto expires = routes ? routes->expires : detail::limit(timeout);
    const auto base = via ? via->relay : concrete(socket.local_endpoint());
    checklist checks(local, remote, role, base, via != nullptr, routes, policy);
    if (via)
    {
        checks.update(base, true);
        for (const auto& pair : checks.pairs)
        {
            if (!std::ranges::any_of(via->peers, [&](const auto& p) { return p.address == pair.target.address; }))
            {
                via->peers.push_back(pair.target);
            }
        }
        co_await via->permit(socket, expires);
    }
    auto own_pace = deadline::after(0ms);
    auto& pace = routes ? routes->pace : own_pace;
    std::array<std::byte, 2048> buffer{};
    while (!expires.expired())
    {
        if (changed && changed->token().cancelled())
        {
            *changed = cancellation_source{};
        }
        checks.synchronize();
        checks.update(base, !feed || feed->complete());
        const auto count = checks.pairs.size();
        if (auto* pair = checks.ready(select); pair && pair->mapped)
        {
            co_return selection{
                {*pair->mapped, pair->remote, checks.role, checks.sent, checks.retries},
                std::move(checks.tie),
                pair->confirmed
            };
        }
        if (checks.pairs.size() != count)
        {
            continue; // A denied pair was removed. Reconsider other confirmed pairs immediately.
        }
        auto wake = expires;
        if (via)
        {
            wake = earlier(wake, co_await with_deadline(expires, via->maintain(socket)));
        }
        checks.synchronize();
        if (auto* pair = checks.due(wake, pace))
        {
            if (!checks.allowed(pair->target))
            {
                checks.discard(*pair);
                continue;
            }
            auto& tx = pair->tx;
            if (tx.id.empty())
            {
                tx.id = detail::random_id(12);
                tx.packet = detail::probe(tx.id, local.ice, remote.ice, checks.role, checks.tie, pair->nominating);
            }
            pace = deadline::after(50ms);
            try
            {
                co_await with_deadline(expires, send_check(socket, pair->target, tx.packet, via));
            }
            catch (const std::system_error& error)
            {
                if (!unreachable(error))
                {
                    throw;
                }
            }
            ++checks.sent;
            checks.retries += tx.attempts != 0;
            if (routes)
            {
                ++routes->sent;
                routes->retries += tx.attempts != 0;
            }
            tx.sent();
            continue;
        }
        auto data = co_await receive(socket, buffer, wake, changed ? changed->token() : cancellation_token{});
        if (!data || data->sender.family != base.family || data->sender.scope_id)
        {
            continue;
        }
        auto packet = as_string_view(std::span(buffer).first(data->size));
        if (via && !via->unwrap(data->sender, packet))
        {
            continue;
        }
        checks.synchronize();
        const bool request = packet.starts_with(std::string_view("\0\1", 2));
        auto* pair = checks.find(data->sender);
        if (!pair && (!request || !select || checks.pairs.size() >= max_candidates))
        {
            continue;
        }
        const auto message = detail::authenticate(packet, request ? local.ice.password : remote.ice.password);
        if (!message)
        {
            continue;
        }
        if (request)
        {
            // TURN permissions cover an IP, not a port. Check the inner peer before
            // role changes, replies (even conflicts), or learning a triggered pair.
            if (message->username != local.ice.ufrag + ":" + remote.ice.ufrag || !checks.allowed(data->sender))
            {
                continue;
            }
            const bool conflict = checks.conflict(*message);
            const auto reply = detail::reply(data->sender, message->transaction, local.ice.password, conflict);
            co_await with_deadline(expires, send_check(socket, data->sender, reply, via));
            if (!conflict)
            {
                checks.incoming(data->sender, *message, select);
            }
        }
        else if (pair && pair->accepts(*message))
        {
            if (message->forbidden)
            {
                throw std::system_error(std::make_error_code(std::errc::permission_denied), "ICE check forbidden");
            }
            if (message->conflict)
            {
                checks.switch_role();
                continue;
            }
            const auto observed = detail::peer_mapping(message->mapped, message->transaction);
            if (observed && observed->family == base.family)
            {
                checks.succeeded(*pair, *observed);
            }
        }
    }
    throw std::system_error(std::make_error_code(std::errc::timed_out), "ICE connectivity checks");
}
} // namespace

task<selected_pair> connect(
    udp::socket& socket,
    description local,
    description remote,
    ice_role role,
    milliseconds timeout
)
{
    return connect(socket, std::move(local), std::move(remote), role, timeout, {});
}

task<selected_pair> connect(
    udp::socket& socket,
    description local,
    description remote,
    ice_role role,
    milliseconds timeout,
    endpoint_policy allow_peer
)
{
    auto result = co_await run_checks(socket, local, remote, role, timeout, true, &allow_peer);
    co_return std::move(result.pair);
}

remote_candidates::remote_candidates(credentials ice)
    : remote_{std::move(ice), {}}
{
    detail::validate(remote_.ice);
}

bool remote_candidates::add(candidate value)
{
    if (complete_ || !normalize(value, remote_.ice))
    {
        return false;
    }
    auto& entries = remote_.candidates;
    if (std::ranges::any_of(
            entries,
            [&](const auto& c) { return c.address == value.address && c.port == value.port && c.type == value.type; }
        ))
    {
        return false;
    }
    if (entries.size() == max_candidates)
    {
        throw std::length_error("too many remote ICE candidates");
    }
    entries.push_back(std::move(value));
    changed_.request_cancellation();
    return true;
}

void remote_candidates::finish() noexcept
{
    complete_ = true;
    changed_.request_cancellation();
}

task<selected_pair> connect(
    udp::socket& socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    milliseconds timeout
)
{
    return connect(socket, std::move(local), remote, role, timeout, {});
}

task<selected_pair> connect(
    udp::socket& socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    milliseconds timeout,
    endpoint_policy allow_peer
)
{
    if (std::exchange(remote.started_, true))
    {
        throw std::logic_error("ICE feed already used");
    }
    const feed_scope seal{remote};
    auto result =
        co_await run_checks(socket, local, remote.remote_, role, timeout, true, &allow_peer, &remote, &remote.changed_);
    co_return std::move(result.pair);
}

task<udp_session> open_udp(
    udp::socket socket,
    description local,
    description remote,
    ice_role role,
    milliseconds timeout
)
{
    return open_udp(std::move(socket), std::move(local), std::move(remote), role, timeout, {});
}

task<udp_session> open_udp(
    udp::socket socket,
    description local,
    description remote,
    ice_role role,
    milliseconds timeout,
    endpoint_policy allow_peer
)
{
    auto result = co_await run_checks(socket, local, remote, role, timeout, true, &allow_peer);
    co_return udp_session(
        std::move(socket),
        std::move(result.pair),
        std::move(local.ice),
        std::move(remote.ice),
        std::move(result.tie),
        result.confirmed
    );
}

task<udp_session> open_udp(
    udp::socket socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    milliseconds timeout
)
{
    return open_udp(std::move(socket), std::move(local), remote, role, timeout, {});
}

task<udp_session> open_udp(
    udp::socket socket,
    description local,
    remote_candidates& remote,
    ice_role role,
    milliseconds timeout,
    endpoint_policy allow_peer
)
{
    if (std::exchange(remote.started_, true))
    {
        throw std::logic_error("ICE feed already used");
    }
    const feed_scope seal{remote};
    auto result =
        co_await run_checks(socket, local, remote.remote_, role, timeout, true, &allow_peer, &remote, &remote.changed_);
    co_return udp_session(
        std::move(socket),
        std::move(result.pair),
        std::move(local.ice),
        remote.ice(),
        std::move(result.tie),
        result.confirmed
    );
}

task<udp_session> open_turn(turn_allocation allocation, description remote, ice_role role, milliseconds timeout)
{
    return open_turn(std::move(allocation), std::move(remote), role, timeout, {});
}

task<udp_session> open_turn(
    turn_allocation allocation,
    description remote,
    ice_role role,
    milliseconds timeout,
    endpoint_policy allow_peer
)
{
    if (!allocation.path_)
    {
        throw std::invalid_argument("missing TURN allocation");
    }
    auto& local = allocation.local_;
    std::exception_ptr error;
    selection result;
    try
    {
        result = co_await run_checks(
            allocation.socket_,
            local,
            remote,
            role,
            timeout,
            true,
            &allow_peer,
            nullptr,
            nullptr,
            allocation.path_.get()
        );
    }
    catch (...)
    {
        error = std::current_exception();
    }
    if (error)
    {
        co_await shield(allocation.release());
        std::rethrow_exception(error);
    }
    // Renew only the selected permission. Discard other peers immediately.
    allocation.path_->peers = {{result.pair.remote.address, result.pair.remote.port, address_family::ipv4}};
    co_return udp_session(
        std::move(allocation.socket_),
        std::move(result.pair),
        std::move(local.ice),
        std::move(remote.ice),
        std::move(result.tie),
        result.confirmed,
        std::move(allocation.path_)
    );
}

description with_relay(description direct, const turn_allocation& allocation)
{
    const auto& relay = allocation.local().candidates;
    if (relay.size() != 1 || direct.candidates.empty() || direct.candidates.size() >= max_candidates
        || direct.candidates.front().type != "host"
        || std::ranges::any_of(direct.candidates, [](const candidate& c) { return c.type == "relay"; }))
    {
        throw std::invalid_argument("invalid combined ICE description");
    }
    direct.candidates.push_back(relay.front());
    return direct;
}

task<udp_session> open_ice(
    udp::socket direct,
    description local,
    turn_allocation allocation,
    description remote,
    ice_role role,
    ice_options options
)
{
    return open_ice(std::move(direct), std::move(local), std::move(allocation), std::move(remote), role, options, {});
}

task<udp_session> open_ice(
    udp::socket direct,
    description local,
    turn_allocation allocation,
    description remote,
    ice_role role,
    ice_options options,
    endpoint_policy allow_peer
)
{
    std::optional<selection> selected;
    bool use_relay = false;
    std::array<std::exception_ptr, 2> errors;
    std::exception_ptr failure;
    try
    {
        if (!allocation.path_ || &allocation.socket_.context() != &direct.context()
            || &direct.context() != &this_context() || options.relay_delay < 0ms
            || options.relay_delay >= options.timeout
            || concrete(direct.local_endpoint()).family != address_family::ipv4 || local.candidates.size() < 2
            || local.candidates.back() != allocation.local_.candidates.front())
        {
            throw std::invalid_argument("invalid direct and TURN/UDP paths");
        }
        local.candidates.pop_back();
        if (std::ranges::any_of(local.candidates, [](const candidate& c) { return c.type == "relay"; }))
        {
            throw std::invalid_argument("unexpected extra relay");
        }
        allocation.local_.ice = local.ice;
        route_checks routes{role, deadline::after(options.relay_delay), detail::limit(options.timeout)};
        // Validate the direct base and complete remote candidate set before
        // either child sends its first packet. The allocation owns the other base.
        const auto base = concrete(direct.local_endpoint());
        checklist(local, remote, role, base, false, nullptr).update(base, true);
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                for (bool relay : {false, true})
                {
                    (void)group.spawn(
                        [&, relay]() -> task<void>
                        {
                            try
                            {
                                auto result = co_await run_checks(
                                    relay ? allocation.socket_ : direct,
                                    relay ? allocation.local_ : local,
                                    remote,
                                    role,
                                    options.timeout,
                                    true,
                                    &allow_peer,
                                    nullptr,
                                    nullptr,
                                    relay ? allocation.path_.get() : nullptr,
                                    &routes
                                );
                                if (!selected)
                                {
                                    use_relay = relay;
                                    selected.emplace(std::move(result));
                                    group.cancel();
                                }
                            }
                            catch (...)
                            {
                                // One path failing must not cancel a viable sibling.
                                errors[relay] = std::current_exception();
                            }
                        }
                    );
                }
                co_return;
            }
        );
        if (selected)
        {
            selected->pair.checks_sent = routes.sent;
            selected->pair.retransmissions = routes.retries;
        }
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    if (failure || !use_relay)
    {
        co_await shield(allocation.release());
    }
    if (failure)
    {
        std::rethrow_exception(failure);
    }
    if (!selected)
    {
        if (errors[1] || errors[0])
        {
            std::rethrow_exception(errors[1] ? errors[1] : errors[0]);
        }
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (use_relay)
    {
        allocation.path_->peers = {{selected->pair.remote.address, selected->pair.remote.port, address_family::ipv4}};
    }
    co_return udp_session(
        use_relay ? std::move(allocation.socket_) : std::move(direct),
        std::move(selected->pair),
        std::move(local.ice),
        std::move(remote.ice),
        std::move(selected->tie),
        selected->confirmed,
        use_relay ? std::move(allocation.path_) : nullptr
    );
}

std::optional<std::string> reply_to_check(
    const selected_pair& pair,
    const credentials& local,
    const credentials& remote,
    const udp::endpoint& sender,
    std::string_view packet
)
{
    if (!matches(pair.remote, sender) || !packet.starts_with(std::string_view("\0\1", 2)))
    {
        return {};
    }
    detail::validate(local);
    detail::validate(remote);
    const auto message = detail::authenticate(packet, local.password);
    if (!message || message->role == pair.role || message->username != local.ufrag + ":" + remote.ufrag)
    {
        return {};
    }
    return detail::reply(concrete(sender), message->transaction, local.password, false);
}

task<udp::endpoint> check_pair(
    udp::socket& socket,
    endpoint peer,
    credentials local,
    credentials remote,
    ice_role role,
    milliseconds timeout
)
{
    const description a{std::move(local), {host(concrete(socket.local_endpoint()))}};
    const description b{std::move(remote), {host(concrete(peer))}};
    auto result = co_await run_checks(socket, a, b, role, timeout, false);
    co_return concrete({result.pair.local.address, result.pair.local.port});
}
} // namespace pace::p2p
