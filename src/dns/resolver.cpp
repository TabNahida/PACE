#include <pace/dns/resolver.hpp>
#include <pace/net/udp.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>
#include "dns/cache.hpp"
#include "dns/configuration.hpp"
#include "dns/custom.hpp"
#include "dns/tcp_pipeline.hpp"
#include "dns/transport.hpp"
#include "net/socket_ops.hpp"
#include "runtime/random_bytes.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <list>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace pace::dns
{
namespace
{
enum status
{
    no_data = 1,
    format_error = 2,
    server_failure = 3,
    not_found = 4,
    not_implemented = 5,
    refused = 6,
    bad_response = 10
};

class category final : public std::error_category
{
public:
    const char* name() const noexcept override
    {
        return "pace.dns";
    }

    std::string message(int value) const override
    {
        switch (value)
        {
            case no_data:
                return "no records of the requested type";
            case format_error:
                return "query format error";
            case server_failure:
                return "server failure";
            case not_found:
                return "name does not exist";
            case not_implemented:
                return "query not implemented";
            case refused:
                return "query refused";
            default:
                return "invalid DNS response";
        }
    }
};

bool port_unavailable(std::error_code error)
{
#ifdef _WIN32
    if (error.category() == std::system_category())
    {
        return error.value() == WSAEADDRINUSE || error.value() == WSAEACCES;
    }
#endif
    return error == std::errc::address_in_use || error == std::errc::permission_denied;
}

std::uint16_t random_udp_port()
{
    std::array<unsigned char, 2> entropy{};
    random_bytes(entropy);
    return static_cast<std::uint16_t>(49152 + ((entropy[0] & 63) << 8) + entropy[1]);
}
} // namespace

udp::socket open_udp_query_socket(io_context& io, address_family family, std::uint16_t first_port)
{
    udp::socket socket(io, family);
#ifdef _WIN32
    // A default wildcard bind can overlap a specific local address under Winsock.
    // Its replies then go to the socket bound to that specific address.
    const int exclusive = 1;
    if (::setsockopt(
            socket.native_handle(),
            SOL_SOCKET,
            SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&exclusive),
            sizeof(exclusive)
        )
        != 0)
    {
        net::throw_socket_error("DNS UDP SO_EXCLUSIVEADDRUSE");
    }
#endif
    auto port = first_port;
    for (unsigned attempt = 0;; ++attempt)
    {
        try
        {
            socket.bind({family == address_family::ipv6 ? "::" : "0.0.0.0", port});
            return socket;
        }
        catch (const std::system_error& e)
        {
            if (attempt >= 15 || !port_unavailable(e.code()))
            {
                throw;
            }
        }
        port = random_udp_port();
    }
}

namespace
{
task<wire::message> udp_query(const tcp::endpoint& server, const wire::question& q, bool strict)
{
    auto socket = open_udp_query_socket(this_context(), server.family, random_udp_port());
    co_await socket.send_to(as_bytes(q.packet), {server.address, server.port, server.family, server.scope_id});
    auto token = co_await this_task::cancellation();
    std::array<char, 1232> buffer{}; // Our advertised EDNS UDP payload size.
    for (;;)
    {
        token.throw_if_cancelled();
        auto packet = co_await socket.receive_from(as_writable_bytes(buffer));
        const std::string_view data(buffer.data(), packet.size);
        if (packet.sender.address != server.address || packet.sender.port != server.port
            || packet.sender.scope_id != server.scope_id || data.size() < 2 || data.compare(0, 2, q.packet, 0, 2) != 0)
        {
            continue;
        }
        if (auto msg = wire::decode_reply(data, q, strict, packet.truncated))
        {
            co_return std::move(*msg);
        }
    }
}

// A resolver can synchronously cancel its public tasks even while their I/O is unwinding on the reactor.
// Every worker owns its inputs until completion and never writes into a caller's coroutine frame.
struct pending
{
    cancellation_source source;
    std::coroutine_handle<> waiter{};
    bool cancelled = false;

    void wake()
    {
        if (auto handle = std::exchange(waiter, {}))
        {
            handle.resume();
        }
    }

    void cancel()
    {
        cancelled = true;
        source.request_cancellation();
        wake();
    }
};

template <class T>
struct completion : pending
{
    std::optional<T> value;
    std::exception_ptr failure;

    struct wait
    {
        completion& owner;

        bool await_ready() const noexcept
        {
            return owner.cancelled || owner.value || owner.failure;
        }

        void await_suspend(std::coroutine_handle<> h) const noexcept
        {
            owner.waiter = h;
        }

        void await_resume() const noexcept
        {
        }
    };
};

template <class T, class Factory>
task<void> run_lookup(std::shared_ptr<completion<T>> op, Factory factory, operation_options budget)
{
    try
    {
        op->value.emplace(co_await with_options(std::move(budget), std::move(factory)));
    }
    catch (...)
    {
        op->failure = std::current_exception();
    }
    op->wake();
}

std::optional<std::uint32_t> negative_ttl(const wire::message& msg, const std::string& name)
{
    for (const auto& soa : msg.negative)
    {
        auto zone = ascii::to_lower(soa.zone);
        if (zone == "." || name == zone || name.ends_with("." + zone))
        {
            return soa.ttl;
        }
    }
    return {};
}
} // namespace

const std::error_category& error_category() noexcept
{
    static category instance;
    return instance;
}

std::error_code make_error_code(errc value) noexcept
{
    return {static_cast<int>(value), error_category()};
}

bool missing(std::error_code ec)
{
    return ec.category() == error_category() && (ec.value() == no_data || ec.value() == not_found);
}

namespace
{
std::optional<cache_entry> special_answer(const std::string& name, record_type type)
{
    auto domain = wire::classify_name(name);
    if (domain == wire::special_domain::ordinary)
    {
        return {};
    }
    cache_entry entry;
    entry.expires = std::chrono::steady_clock::now();
    if (domain == wire::special_domain::onion)
    {
        entry.error = not_found;
    }
    else if (type == record_type::a || type == record_type::aaaa)
    {
        entry.value.canonical_name = name;
        entry.value.records.push_back(
            {name, type, std::chrono::seconds{0}, std::string(type == record_type::a ? "127.0.0.1" : "::1")}
        );
    }
    else
    {
        entry.error = no_data;
    }
    return entry;
}

} // namespace

std::optional<resolution> local_addresses(const std::string& name, family requested, decltype(hosts_lookup)& hosts)
{
    wire::validate_name(name);
    if (auto ip = numeric_address(name))
    {
        if (requested != family::any && requested != ip->type)
        {
            throw std::system_error(no_data, error_category());
        }
        return resolution{name, {std::move(*ip)}};
    }
    switch (wire::classify_name(name))
    {
        case wire::special_domain::onion:
            throw std::system_error(not_found, error_category());
        case wire::special_domain::localhost:
        {
            resolution local{name, {}};
            if (requested != family::ipv4)
            {
                local.addresses.push_back({family::ipv6, "::1"});
            }
            if (requested != family::ipv6)
            {
                local.addresses.push_back({family::ipv4, "127.0.0.1"});
            }
            return local;
        }
        case wire::special_domain::ordinary:
            return hosts(name, requested);
    }
    throw std::logic_error("invalid special domain");
}

std::optional<resolution> candidate_hosts(const std::string& name, std::string_view original, family requested)
{
    // The original hosts entry was checked before expanding the search list.
    if (original.size() > 1 && original.ends_with('.'))
    {
        original.remove_suffix(1);
    }
    if (name == original || wire::classify_name(name) != wire::special_domain::ordinary)
    {
        return {};
    }
    return hosts_lookup(name, requested);
}

resolution address_records(answer response, family requested)
{
    resolution resolved{std::move(response.canonical_name), {}};
    for (auto& rr : response.records)
    {
        auto& text = std::get<std::string>(rr.data);
        if (std::none_of(
                resolved.addresses.begin(),
                resolved.addresses.end(),
                [&](const auto& a) { return a.text == text; }
            ))
        {
            resolved.addresses.push_back({requested, std::move(text)});
        }
    }
    return resolved;
}

struct resolver::implementation : std::enable_shared_from_this<implementation>
{
    io_context& io;
    resolver_options settings;
    std::shared_ptr<cache> store;
    std::optional<system_config> explicit_config;
    std::list<std::shared_ptr<pending>> active;
    tcp_pipeline tcp_pool;
    custom_streams custom_tcp;
    transport::driver encrypted;
    bool closed = false;

    implementation(io_context& context, resolver_options value)
        : io(context)
        , settings(std::move(value))
    {
        if (settings.shared_cache)
        {
            store = std::make_shared<cache>(*settings.shared_cache);
        }
    }

    const system_config& configuration(std::optional<system_config>& system) const
    {
        if (system)
        {
            return *system;
        }
        if (explicit_config)
        {
            return *explicit_config;
        }
        return system.emplace(configuration_for(settings));
    }

    bool needs_bootstrap() const
    {
        return settings.servers.empty() && settings.upstream && settings.upstream->bootstrap;
    }

    task<void> bootstrap_configuration(std::optional<system_config>& system)
    {
        auto config = configuration(system);
        config.servers = co_await settings.upstream->bootstrap();
        for (const auto& server : config.servers)
        {
            config.server_key += endpoint_key(server) + ",";
        }
        system.emplace(std::move(config));
    }

    address_search prepare(const std::string& hostname, family requested, std::optional<system_config>& system) const
    {
        return prepare_search(hostname, requested, [&] { return candidates(hostname, configuration(system)); });
    }

    template <class T, class Factory>
    task<T> submit(Factory factory)
    {
        if (io_context::current() != &io)
        {
            throw std::logic_error("DNS lookup must run on its owning io_context");
        }
        if (closed || io.stopped())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        auto op = std::make_shared<completion<T>>();
        auto parent = co_await this_task::cancellation();
        op->source.link(parent);
        operation_options budget{op->source.token(), earlier(parent.expires(), deadline::after(settings.timeout))};
        auto pos = active.insert(active.end(), op);
        try
        {
            io.spawn(run_lookup(op, std::move(factory), std::move(budget)));
        }
        catch (...)
        {
            active.erase(pos);
            throw;
        }
        co_await typename completion<T>::wait{*op};
        if (op->cancelled)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        active.erase(pos);
        if (op->failure)
        {
            std::rethrow_exception(op->failure);
        }
        if (!op->value)
        {
            throw std::logic_error("DNS operation completed without a result");
        }
        co_return std::move(*op->value);
    }

    const custom_transport* via() const noexcept
    {
        return settings.upstream ? settings.upstream->via.get() : nullptr;
    }

    task<wire::message> exchange(const tcp::endpoint& server, const wire::question& q)
    {
        // An application's message is sent with its own name case.
        const bool strict = settings.randomize_case && !q.raw;
        std::optional<tcp::endpoint> fallback;
        if (encrypted)
        {
            const auto token = co_await this_task::cancellation();
            const auto remaining = token.expires().time() - deadline::clock::now();
            const auto connect_deadline =
                settings.upstream->fallback_port ? deadline::after(remaining / 2) : deadline{};
            if (auto reply = co_await encrypted(server, q, strict, settings.tcp_idle_timeout, connect_deadline))
            {
                co_return std::move(*reply);
            }
            const auto& port = settings.upstream->fallback_port;
            if (!port)
            {
                throw std::logic_error("DNS transport requested unconfigured plaintext fallback");
            }
            fallback.emplace(server).port = port.value();
        }
        const auto& peer = fallback ? fallback.value() : server;
        auto msg = co_await plaintext(peer, q, strict);
        if (!q.raw && msg.rcode == 1 && !msg.extension)
        {
            auto legacy = wire::encode(q.name, q.type, settings.randomize_case, false);
            legacy.original_labels = q.original_labels;
            co_return co_await plaintext(peer, legacy, strict);
        }
        co_return msg;
    }

    task<wire::message> plaintext(const tcp::endpoint& server, const wire::question& q, bool strict)
    {
        if (const auto* custom = via())
        {
            if (settings.plaintext != plaintext_transport::tcp && custom->open_datagram)
            {
                auto msg = co_await custom_udp_query(*custom, server, q, strict);
                if (!(msg.flags & 0x0200))
                {
                    co_return msg;
                }
                if (!custom->open_stream)
                {
                    // Without a stream, exchange() returns the truncated reply; a lookup cannot use it.
                    if (q.raw)
                    {
                        co_return msg;
                    }
                    wire::malformed();
                }
            }
            co_return co_await custom_tcp.exchange(*custom, server, q, strict, settings.tcp_idle_timeout);
        }
        if (settings.plaintext != plaintext_transport::tcp)
        {
            auto msg = co_await udp_query(server, q, strict);
            if (!(msg.flags & 0x0200))
            {
                co_return msg;
            }
        }
        co_return co_await tcp_pool.exchange(server, q, strict, settings.tcp_idle_timeout);
    }

    task<wire::message> ask(const system_config& config, const std::string& name, record_type type, std::size_t start)
    {
        auto parent = co_await this_task::cancellation();
        std::exception_ptr failure;
        for (unsigned attempt = 0; attempt < config.attempts; ++attempt)
        {
            for (std::size_t i = 0; i < config.servers.size(); ++i)
            {
                parent.throw_if_cancelled();
                auto question = wire::encode(name, type, settings.randomize_case);
                try
                {
                    auto msg = co_await with_deadline(
                        deadline::after(config.attempt_timeout),
                        exchange(config.servers[(start + i) % config.servers.size()], question)
                    );
                    if (msg.rcode == 0 || msg.rcode == 3)
                    {
                        co_return msg;
                    }
                    int code = msg.rcode <= 5 ? static_cast<int>(msg.rcode + 1) : bad_response;
                    throw std::system_error(code, error_category());
                }
                catch (const std::system_error& e)
                {
                    if (io.stopped() || e.code() == std::errc::operation_canceled)
                    {
                        throw;
                    }
                    failure = std::current_exception();
                }
            }
        }
        std::rethrow_exception(failure);
    }

    task<cache_entry> follow(const system_config& config, std::string name, record_type type, std::size_t first)
    {
        std::set<std::string> visited;
        cache_entry out;
        for (;;)
        {
            auto msg = co_await ask(config, name, type, first);
            const auto received = std::chrono::steady_clock::now();
            auto limit_ttl = [&](std::chrono::seconds ttl) { out.expires = std::min(out.expires, received + ttl); };
            if (!settings.randomize_case)
            {
                name = msg.name;
            }
            if (visited.empty())
            {
                visited.insert(ascii::to_lower(name));
            }
            bool followed = false;
            for (;;)
            {
                const record* alias = nullptr;
                for (const auto& rr : msg.records)
                {
                    if (!ascii::iequals(rr.owner, name))
                    {
                        continue;
                    }
                    if (rr.type == type && (!msg.rcode || type == record_type::cname))
                    {
                        limit_ttl(rr.ttl);
                        out.value.records.push_back(rr);
                        if (settings.randomize_case)
                        {
                            out.value.records.back().owner = name;
                        }
                    }
                    else if (rr.type == record_type::cname)
                    {
                        alias = &rr;
                    }
                }
                if (!out.value.records.empty())
                {
                    out.value.canonical_name = out.value.records.front().owner;
                    co_return out;
                }
                if (!alias || type == record_type::cname)
                {
                    break;
                }
                name = std::get<std::string>(alias->data);
                if (auto local = special_answer(name, type))
                {
                    co_return std::move(*local);
                }
                if (visited.size() >= 32 || !visited.insert(ascii::to_lower(name)).second)
                {
                    wire::malformed();
                }
                limit_ttl(alias->ttl);
                out.alias_ttl = std::min(out.alias_ttl, alias->ttl);
                followed = true;
            }
            auto negative = negative_ttl(msg, ascii::to_lower(name));
            if (!followed || msg.rcode || negative)
            {
                limit_ttl(std::chrono::seconds(negative.value_or(0)));
                out.error = msg.rcode ? not_found : no_data;
                if (msg.rcode == 3)
                {
                    out.absent_name = ascii::to_lower(name);
                }
                co_return out;
            }
        }
    }

    // The server a lookup asks first: the first one, or the next in turn with the `rotate` option.
    std::size_t first_server(const system_config& config) const
    {
        static const auto rotation = std::make_shared<int>(0);
        if (!config.rotate)
        {
            return 0;
        }
        return (*std::static_pointer_cast<std::size_t>(
            io.local_state(rotation, [] { return std::make_shared<std::size_t>(0); })
        ))++;
    }

    static task<void> fetch(
        std::shared_ptr<implementation> owner,
        std::shared_ptr<cache> store,
        std::shared_ptr<flight> work,
        system_config config,
        std::string name,
        record_type type
    )
    {
        try
        {
            const auto start = owner->first_server(config);
            work->result =
                co_await with_cancellation(work->stop.token(), owner->follow(config, std::move(name), type, start));
        }
        catch (...)
        {
            work->error = std::current_exception();
        }
        store->impl_->finish(*work);
    }

    // `ttl` receives the smallest TTL of the answer's records and of the aliases leading to them.
    task<answer> query_name(
        const system_config& config,
        const std::string& name,
        record_type type,
        const bool* grace_elapsed = nullptr,
        std::chrono::seconds* ttl = nullptr
    )
    {
        if (auto local = special_answer(name, type))
        {
            if (local->error)
            {
                throw std::system_error(local->error, error_category(), name);
            }
            if (ttl)
            {
                *ttl = std::chrono::seconds{0};
            }
            co_return std::move(local->value);
        }
        static const auto key = std::make_shared<int>(0);
        if (!store)
        {
            store = std::static_pointer_cast<cache>(io.local_state(
                key,
                [&]
                {
                    if (auto* workers = io.worker_runtime())
                    {
                        return workers->shared_state(key, [&] { return std::make_shared<cache>(*workers); });
                    }
                    return std::shared_ptr<void>(std::make_shared<cache>(io));
                }
            ));
        }
        cache_key id{
            config.server_key,
            ascii::to_lower(name),
            type,
            settings.upstream,
            settings.randomize_case,
            settings.plaintext == plaintext_transport::tcp
        };
        auto& shared = *store->impl_;
        auto entry = cache::implementation::get(shared.entries.get(), id, settings.max_ttl);
        if (!entry)
        {
            channel<bool> waiter(io, 1);
            bool leader = false;
            auto work = shared.join(
                {std::move(id), config.rotate, config.attempts, config.attempt_timeout},
                settings.max_ttl,
                waiter,
                leader,
                entry
            );
            if (work)
            {
                if (leader)
                {
                    try
                    {
                        io.spawn(fetch(shared_from_this(), store, work, config, name, type));
                    }
                    catch (...)
                    {
                        work->error = std::current_exception();
                        shared.finish(*work);
                    }
                }
                const auto subscriber = co_await this_task::cancellation();
                try
                {
                    (void)co_await waiter.receive();
                }
                catch (...)
                {
                    shared.leave(*work, waiter, grace_elapsed && *grace_elapsed, subscriber.error());
                    throw;
                }
                if (work->error)
                {
                    std::rethrow_exception(work->error);
                }
                entry = work->result;
            }
        }
        if (!entry)
        {
            throw std::logic_error("shared DNS lookup completed without a result");
        }
        if (entry->error)
        {
            throw std::system_error(entry->error, error_category(), name);
        }
        if (ttl)
        {
            // On a cache hit the records are already bounded by the remaining lifetime, aliases included.
            *ttl = entry->alias_ttl;
            for (const auto& rr : entry->value.records)
            {
                *ttl = std::min(*ttl, rr.ttl);
            }
        }
        // Coalesced callers and cache hits can supply different spellings of the same name.
        if (settings.randomize_case && ascii::iequals(entry->value.canonical_name, name))
        {
            entry->value.canonical_name = name;
            for (auto& rr : entry->value.records)
            {
                rr.owner = name;
            }
        }
        co_return std::move(entry->value);
    }

    task<answer> search(std::string name, record_type type)
    {
        // Only a single data type can populate a cache entry. OPT, TKEY, TSIG and the five
        // query-only types (IXFR through ANY) have separate message semantics (RFC 6895).
        const auto code = static_cast<std::uint16_t>(type);
        if (code == 0 || code == 41 || (code >= 249 && code <= 255) || code == 65535)
        {
            throw std::invalid_argument("DNS query requires one resource record data type");
        }
        std::optional<system_config> system;
        if (needs_bootstrap())
        {
            co_await bootstrap_configuration(system);
        }
        const auto& config = configuration(system);
        std::error_code error(no_data, error_category());
        for (const auto& candidate : candidates(std::move(name), config))
        {
            try
            {
                co_return co_await query_name(config, candidate, type);
            }
            catch (const std::system_error& e)
            {
                if (!missing(e.code()))
                {
                    throw;
                }
                error = e.code();
            }
        }
        throw std::system_error(error);
    }

    task<std::vector<std::byte>> relay(std::string message)
    {
        const auto query = wire::parse_query(message);
        std::optional<system_config> system;
        if (needs_bootstrap())
        {
            co_await bootstrap_configuration(system);
        }
        const auto& config = configuration(system);
        auto parent = co_await this_task::cancellation();
        std::exception_ptr failure;
        std::optional<std::string> last_reply;
        const auto start = first_server(config);
        for (unsigned attempt = 0; attempt < config.attempts; ++attempt)
        {
            for (std::size_t i = 0; i < config.servers.size(); ++i)
            {
                const auto& server = config.servers[(start + i) % config.servers.size()];
                parent.throw_if_cancelled();
                auto question = query;
                std::array<unsigned char, 2> id{};
                random_bytes(id);
                question.id = static_cast<std::uint16_t>(id[0] * 256 + id[1]);
                question.packet[0] = static_cast<char>(id[0]);
                question.packet[1] = static_cast<char>(id[1]);
                try
                {
                    auto msg =
                        co_await with_deadline(deadline::after(config.attempt_timeout), exchange(server, question));
                    auto reply = std::move(msg.packet);
                    if (reply.size() < 12)
                    {
                        throw std::logic_error("DNS transport dropped the reply of an exchange");
                    }
                    reply[0] = message[0];
                    reply[1] = message[1];
                    if (msg.rcode == 0 || msg.rcode == 3)
                    {
                        const auto bytes = as_bytes(reply);
                        co_return std::vector<std::byte>(bytes.begin(), bytes.end());
                    }
                    // Another server may answer; otherwise the caller receives this reply.
                    last_reply = std::move(reply);
                }
                catch (const std::system_error& e)
                {
                    if (io.stopped() || e.code() == std::errc::operation_canceled)
                    {
                        throw;
                    }
                    failure = std::current_exception();
                }
            }
        }
        if (last_reply)
        {
            const auto bytes = as_bytes(*last_reply);
            co_return std::vector<std::byte>(bytes.begin(), bytes.end());
        }
        if (!failure)
        {
            throw std::system_error(std::make_error_code(std::errc::host_unreachable), "no DNS servers");
        }
        std::rethrow_exception(failure);
    }

    task<resolution> addresses(std::string hostname, family requested)
    {
        if (requested != family::any && requested != family::ipv4 && requested != family::ipv6)
        {
            throw std::invalid_argument("invalid DNS address family");
        }
        std::optional<system_config> system;
        auto search = prepare(hostname, requested, system);
        if (search.local)
        {
            co_return std::move(*search.local);
        }
        if (needs_bootstrap())
        {
            co_await bootstrap_configuration(system);
        }
        const auto& config = configuration(system);
        std::error_code last(no_data, error_category());
        for (const auto& name : search.names)
        {
            if (auto local = candidate_hosts(name, hostname, requested))
            {
                co_return std::move(*local);
            }
            resolution resolved;
            std::optional<std::chrono::seconds> shortest;
            bool grace_elapsed = false;
            auto one = [&](record_type type) -> task<void>
            {
                try
                {
                    std::chrono::seconds ttl{};
                    auto response = address_records(
                        co_await query_name(config, name, type, &grace_elapsed, &ttl),
                        type == record_type::a ? family::ipv4 : family::ipv6
                    );
                    shortest = std::min(shortest.value_or(ttl), ttl);
                    resolved.canonical_name = std::move(response.canonical_name);
                    for (auto& addr : response.addresses)
                    {
                        resolved.addresses.push_back(std::move(addr));
                    }
                }
                catch (const std::system_error& e)
                {
                    if (e.code() == std::errc::operation_canceled)
                    {
                        throw;
                    }
                    if (missing(last) || !missing(e.code()))
                    {
                        last = e.code();
                    }
                }
            };
            if (requested == family::any)
            {
                channel<bool> finished(io, 2);
                auto run_family = [&](record_type type) -> task<void>
                {
                    co_await one(type);
                    (void)finished.try_send(true);
                };
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        (void)group.spawn(run_family(record_type::aaaa));
                        (void)group.spawn(run_family(record_type::a));
                        (void)co_await finished.receive();
                        io_context::timer_handle grace;
                        if (!resolved.addresses.empty())
                        {
                            // Reserve time to return the usable result within a short caller budget.
                            auto now = std::chrono::steady_clock::now();
                            auto remaining = group.token().expires().time() - now;
                            auto delay = std::min<std::chrono::steady_clock::duration>(
                                std::chrono::milliseconds(50),
                                remaining / 2
                            );
                            grace = io.call_at(
                                now + delay,
                                [&]
                                {
                                    grace_elapsed = true;
                                    group.cancel();
                                }
                            );
                        }
                        co_await group.join();
                    }
                );
            }
            else
            {
                co_await one(requested == family::ipv4 ? record_type::a : record_type::aaaa);
            }
            if (!resolved.addresses.empty())
            {
                resolved.ttl = shortest.value_or(std::chrono::seconds{0});
                co_return resolved;
            }
            if (!missing(last))
            {
                break;
            }
        }
        throw std::system_error(last);
    }
};

address_search resolver_access::connection_search(resolver& lookup, const std::string& hostname)
{
    std::optional<system_config> system;
    auto expires = deadline::after(lookup.impl_->settings.timeout);
    auto search = lookup.impl_->prepare(hostname, family::any, system);
    search.expires = expires;
    return search;
}

resolver::resolver(io_context& io, resolver_options options)
    : io_(&io)
    , impl_(std::make_shared<implementation>(io, std::move(options)))
{
    const auto& o = impl_->settings;
    if (o.timeout.count() <= 0 || o.timeout > std::chrono::hours(24) || (o.tries && (*o.tries == 0 || *o.tries > 10))
        || o.tcp_idle_timeout.count() <= 0 || o.tcp_idle_timeout > std::chrono::hours(24) || o.max_ttl.count() < 0
        || (o.plaintext != plaintext_transport::udp_with_tcp_fallback && o.plaintext != plaintext_transport::tcp)
        || std::ranges::any_of(o.servers, [](const auto& server) { return server.empty(); })
        || (o.upstream && o.servers.empty() && !o.upstream->bootstrap))
    {
        throw std::invalid_argument("invalid DNS resolver options");
    }
    if (const auto* custom = impl_->via(); custom && o.plaintext == plaintext_transport::tcp && !custom->open_stream
                                           && (!o.upstream->create || o.upstream->fallback_port))
    {
        throw std::invalid_argument("plaintext DNS over TCP through a custom transport needs open_stream");
    }
    initialize_sockets();
    if (o.upstream && o.upstream->create)
    {
        impl_->encrypted = o.upstream->create();
    }
    if (!o.servers.empty() || o.upstream)
    {
        impl_->explicit_config.emplace(configuration_for(o));
    }
}

resolver::resolver(resolver&& other) noexcept
    : io_(other.io_)
    , impl_(std::move(other.impl_))
{
}

resolver& resolver::operator=(resolver&& other) noexcept
{
    if (this != &other)
    {
        if (impl_)
        {
            impl_->closed = true;
            cancel();
        }
        io_ = other.io_;
        impl_ = std::move(other.impl_);
    }
    return *this;
}

resolver::~resolver()
{
    if (impl_)
    {
        impl_->closed = true;
        cancel();
    }
}

void resolver::cancel() noexcept
{
    if (!impl_)
    {
        return;
    }
    std::list<std::shared_ptr<pending>> batch;
    batch.swap(impl_->active);
    for (const auto& op : batch)
    {
        op->cancel();
    }
}

resolution resolve(std::string hostname, family requested, blocking_options wait, resolver_options options)
{
    return blocking_call(
        [&] { return async_resolve(std::move(hostname), requested, std::move(options)); },
        std::move(wait)
    );
}

task<resolution> resolver::resolve(std::string hostname, family requested)
{
    return resolve_impl(impl_, std::move(hostname), requested);
}

task<resolution> resolver::resolve_impl(std::shared_ptr<implementation> state, std::string hostname, family requested)
{
    co_return co_await state->submit<resolution>([state, name = std::move(hostname), requested]() mutable
                                                 { return state->addresses(std::move(name), requested); });
}

task<answer> resolver::query(std::string name, record_type type)
{
    return query_impl(impl_, std::move(name), type);
}

task<answer> resolver::query_impl(std::shared_ptr<implementation> state, std::string name, record_type type)
{
    co_return co_await state->submit<answer>([state, name = std::move(name), type]() mutable
                                             { return state->search(std::move(name), type); });
}

task<std::vector<std::byte>> resolver::exchange(std::span<const std::byte> message)
{
    return exchange_impl(impl_, std::string(as_string_view(message)));
}

task<std::vector<std::byte>> resolver::exchange_impl(std::shared_ptr<implementation> state, std::string message)
{
    co_return co_await state->submit<std::vector<std::byte>>([state, message = std::move(message)]() mutable
                                                             { return state->relay(std::move(message)); });
}
} // namespace pace::dns
