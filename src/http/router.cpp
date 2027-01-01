#include <pace/http/router.hpp>
#include "http/host_pattern.hpp"
#include "http/url.hpp"
#include "runtime/active_context.hpp"

#include <atomic>
#include <mutex>

namespace pace::http
{
parsed_authority parse_authority(std::string_view value)
{
    return http_url::parse_host_port(value, true);
}

host_pattern host_pattern::parse(std::string_view pattern)
{
    const bool wildcard = pattern.starts_with("*.");
    auto parsed = parse_authority(pattern.substr(wildcard ? 2 : 0));
    if (wildcard && parsed.numeric)
    {
        throw std::invalid_argument("a wildcard virtual host requires a DNS suffix");
    }
    return {std::move(parsed.name), parsed.port, wildcard};
}

router& router::set_error_handler(handler handle, bool denied)
{
    if (dynamic_)
    {
        update([&](router& next) { next.set_error_handler(std::move(handle), denied); });
        return *this;
    }
    auto handlers = errors_ ? *errors_ : error_handlers{};
    (denied ? handlers.denied : handlers.missing) = std::move(handle);
    errors_ = handlers.missing || handlers.denied ? std::make_shared<error_handlers>(std::move(handlers)) : nullptr;
    return *this;
}

std::string router::allowed_methods(std::span<const route_entry> methods) const
{
    const bool has_head =
        std::any_of(methods.begin(), methods.end(), [](const route_entry& entry) { return entry.method == "HEAD"; });
    std::string allow;
    for (const auto& entry : methods)
    {
        if (!allow.empty())
        {
            allow += ", ";
        }
        if (!has_head && entry.method == "GET")
        {
            allow += "GET, HEAD";
        }
        else
        {
            allow += entry.method;
        }
    }
    if (automatic_options_ && !methods.empty()
        && std::none_of(
            methods.begin(),
            methods.end(),
            [](const route_entry& entry) { return entry.method == "OPTIONS"; }
        ))
    {
        allow += ", OPTIONS";
    }
    return allow;
}

response router::default_response(unsigned status, std::span<const route_entry> methods) const
{
    if (status == 404)
    {
        return {.status = 404, .body = "Not Found\n"};
    }
    if (status == 204)
    {
        return {.status = 204, .body = {}, .headers = {{"Allow", allowed_methods(methods)}}};
    }
    return {.status = 405, .body = "Method Not Allowed\n", .headers = {{"Allow", allowed_methods(methods)}}};
}

static task<response> error_page(task<response> work, std::string allow)
{
    auto reply = co_await std::move(work);
    const bool denied = !allow.empty();
    reply.status = denied ? 405 : 404;
    if (denied)
    {
        reply.headers.set("Allow", std::move(allow));
    }
    co_return reply;
}

task<response> router::unmatched(std::span<const route_entry> methods, request& incoming, bool borrowed) const
{
    const auto status = fallback_status(methods, incoming.method);
    if (const auto* selected = error_handler(status))
    {
        // A standalone task may outlive this table. Capture the method list and
        // let the same invocation machinery as a matched route own the request.
        auto allow = allowed_methods(methods);
        return error_page(detail::handler_access::run(*selected, incoming, borrowed), std::move(allow));
    }
    return detail::immediate_response(default_response(status, methods));
}

bool router::remove(std::string_view method, std::string_view path)
{
    check_method(method);
    return remove_entry(method, path);
}

bool router::remove_entry(std::string_view method, std::string_view path)
{
    if (dynamic_)
    {
        return edit_removal([&](router& r) { return r.remove_entry(method, path); });
    }
    if (path.empty() || path.front() != '/')
    {
        throw std::invalid_argument("route needs an absolute path");
    }
    if (reserved_pattern(path))
    {
        return remove_pattern(method, {path});
    }
    detail::check_path_literal(path);
    if (!routes_ || !routes_->contains(path))
    {
        return false;
    }
    if (routes_.use_count() != 1)
    {
        routes_ = std::make_shared<route_table>(*routes_);
    }
    const auto entry = routes_->find(path);
    const auto removed = std::erase_if(entry->second, [&](const route_entry& r) { return r.method == method; });
    if (entry->second.empty())
    {
        routes_->erase(entry);
    }
    return removed != 0;
}

bool router::unmount(std::string_view prefix)
{
    if (dynamic_)
    {
        return edit_removal([&](router& r) { return r.unmount(prefix); });
    }
    while (prefix.size() > 1 && prefix.back() == '/')
    {
        prefix.remove_suffix(1);
    }
    if (!mounts_)
    {
        return false;
    }
    if (mounts_.use_count() != 1)
    {
        mounts_ = std::make_shared<std::vector<mount_entry>>(*mounts_);
    }
    return std::erase_if(*mounts_, [&](const mount_entry& entry) { return entry.path == prefix; }) != 0;
}

bool router::remove_host(std::string_view pattern)
{
    if (dynamic_)
    {
        return edit_removal([&](router& r) { return r.remove_host(pattern); });
    }
    const auto parsed = host_pattern::parse(pattern);
    if (!hosts_)
    {
        return false;
    }
    if (hosts_.use_count() != 1)
    {
        hosts_ = std::make_shared<std::vector<virtual_host>>(*hosts_);
    }
    const auto removed = std::erase_if(
        *hosts_,
        [&](const virtual_host& entry)
        { return entry.name == parsed.name && entry.port == parsed.port && entry.wildcard == parsed.wildcard; }
    );
    if (hosts_->empty())
    {
        hosts_.reset();
    }
    return removed != 0;
}

router& router::host(std::string_view pattern, router routes)
{
    if (dynamic_)
    {
        update([&](router& r) { r.host(pattern, std::move(routes)); });
        return *this;
    }
    if (routes.dynamic_)
    {
        router child;
        child.mount("/", std::move(routes));
        routes = std::move(child);
    }
    if (routes.hosts_)
    {
        throw std::invalid_argument("a virtual host needs a path router");
    }
    auto parsed = host_pattern::parse(pattern);
    if (middleware_)
    {
        routes.inherit_middleware(*middleware_, 0);
    }
    if (!hosts_)
    {
        hosts_ = std::make_shared<std::vector<virtual_host>>();
    }
    else
    {
        if (std::any_of(
                hosts_->begin(),
                hosts_->end(),
                [&](const virtual_host& entry)
                { return entry.name == parsed.name && entry.port == parsed.port && entry.wildcard == parsed.wildcard; }
            ))
        {
            throw std::invalid_argument("duplicate virtual host");
        }
        if (hosts_.use_count() != 1)
        {
            hosts_ = std::make_shared<std::vector<virtual_host>>(*hosts_);
        }
    }
    hosts_->push_back(
        {std::move(parsed.name), parsed.port, parsed.wildcard, std::make_shared<router>(std::move(routes))}
    );
    return *this;
}

const router::virtual_host* router::find_host(std::string_view name, std::uint16_t port) const noexcept
{
    return best_host(*hosts_, name, port, std::identity{});
}

unsigned router::select_host(const request& incoming, const router*& selected) const
{
    const auto* connection = incoming.connection.get();
    const bool secure = (connection && connection->secure) || incoming.version == "HTTP/3";
    try
    {
        const auto default_port = connection && connection->authority_default_port
                                      ? connection->authority_default_port
                                      : static_cast<std::uint16_t>(secure ? 443 : 80);
        const bool classic_connect = incoming.method == "CONNECT" && incoming.connect_protocol.empty();
        const bool has_sni = connection && !connection->server_name.empty();
        const virtual_host* match = nullptr;
        if (classic_connect)
        {
            if (has_sni)
            {
                match = find_host(parse_authority(connection->server_name).name, default_port);
            }
        }
        else
        {
            const auto authority = parse_authority(incoming.header(header_names::host));
            const auto port = authority.port.value_or(default_port);
            match = find_host(authority.name, port);
            if (has_sni && find_host(parse_authority(connection->server_name).name, port) != match)
            {
                return 421;
            }
        }
        if (match)
        {
            selected = match->routes.get();
        }
        else if ((routes_ && !routes_->empty()) || patterns_ || (mounts_ && !mounts_->empty()))
        {
            selected = this;
        }
        else
        {
            return secure ? 421 : 404;
        }
        return 0;
    }
    catch (const std::invalid_argument&)
    {
        return 400;
    }
}

task<response> router::route_virtual_host(request& incoming, bool borrowed) const
{
    const router* selected = nullptr;
    if (const auto status = select_host(incoming, selected))
    {
        return detail::immediate_response({.status = status, .body = {}});
    }
    return selected->route_request(incoming, borrowed);
}

namespace detail
{
// Each worker owns its own snapshot. Its requests pin that local wrapper, never a
// reference count shared by other workers. Only nested live mounts need a chain.
struct route_snapshot
{
    std::shared_ptr<const void> owner;
    router table;
    std::shared_ptr<const route_snapshot> outer{};
};

namespace
{
struct route_worker
{
    std::uint64_t generation = 0;
    std::shared_ptr<const route_snapshot> current;
    std::shared_ptr<const route_snapshot> spare;
};
} // namespace

void dynamic_selection::recycle() noexcept
{
    // A completed task can run on a different context or outlive the worker.
    // Only return the pin to the exact local snapshot that lent it.
    if (active_service_key == pin->owner.get())
    {
        auto& local = *static_cast<route_worker*>(active_service_value);
        if (local.current.get() == pin.get() && !local.spare)
        {
            local.spare = std::move(pin);
        }
    }
}
} // namespace detail

struct router::dynamic_state final : detail::handler_base
{
    using view = std::shared_ptr<const detail::route_snapshot>;
    using worker = detail::route_worker;

    mutable std::mutex publication;
    std::recursive_mutex writers;
    bool editing = false;

    struct writer_guard
    {
        std::unique_lock<std::recursive_mutex> lock;
        bool& active;

        explicit writer_guard(dynamic_state& state)
            : lock(state.writers)
            , active(state.editing)
        {
            if (std::exchange(active, true))
            {
                throw std::logic_error("recursive dynamic router publication");
            }
        }

        ~writer_guard()
        {
            active = false;
        }
    };

    router current;
    std::atomic<std::uint64_t> generation{1};
    const std::shared_ptr<int> key = std::make_shared<int>();

    dynamic_state()
        : handler_base(true)
    {
    }

    router snapshot() const
    {
        std::scoped_lock lock(publication);
        return current;
    }

    void replace(router& next)
    {
        std::scoped_lock lock(publication);
        next.automatic_options_ = current.automatic_options_;
        std::swap(current, next);
        generation.fetch_add(1, std::memory_order_release);
    }

    view refresh(io_context* io, worker* local) const
    {
        if (!io)
        {
            return std::make_shared<detail::route_snapshot>(detail::route_snapshot{key, snapshot()});
        }
        if (!local)
        {
            local = static_cast<worker*>(io->local_state(key, [] { return std::make_shared<worker>(); }).get());
        }
        router copy;
        std::uint64_t version;
        {
            std::scoped_lock lock(publication);
            copy = current;
            version = generation.load(std::memory_order_relaxed);
        }
        auto selected = std::make_shared<detail::route_snapshot>(detail::route_snapshot{key, std::move(copy)});
        local->spare.reset();
        local->generation = version;
        local->current = selected;
        return selected;
    }

    view latest() const
    {
        auto* io = active_context;
        auto* local = io ? static_cast<worker*>(io->find_local_state(key.get())) : nullptr;
        if (!local || local->generation != generation.load(std::memory_order_acquire)) [[unlikely]]
        {
            return refresh(io, local);
        }
        // Reuse a single strong reference for sequential buffered requests.
        // Overlapping requests still acquire independent pins.
        if (local->spare)
        {
            return std::move(local->spare);
        }
        return local->current;
    }

    const detail::route_snapshot& pin_nested(const request& incoming) const
    {
        for (const auto* entry = incoming.route_snapshot->outer.get(); entry; entry = entry->outer.get())
        {
            if (entry->owner == key)
            {
                return *entry;
            }
        }
        incoming.route_snapshot = std::make_shared<detail::route_snapshot>(
            detail::route_snapshot{key, latest()->table, incoming.route_snapshot}
        );
        return *incoming.route_snapshot;
    }

    // The protocol may inspect authority, select a streaming entry and invoke the
    // handler at different times. All three must see the same table.
    const detail::route_snapshot& pin(const request& incoming) const
    {
        if (!incoming.route_snapshot)
        {
            incoming.route_snapshot = latest();
        }
        else if (incoming.route_snapshot->owner != key) [[unlikely]]
        {
            return pin_nested(incoming);
        }
        return *incoming.route_snapshot;
    }

    const handler_base* resolve_buffered(
        request& incoming,
        std::optional<response>& immediate,
        route_hint*
    ) const override
    {
        const auto* selected = incoming.route_snapshot.get();
        if (!selected || selected->outer || selected->owner != key || incoming.matched_path)
        {
            return this;
        }
        return detail::routing_handler::resolve_table(this, selected->table, incoming, immediate, nullptr);
    }

    task<response> call(request& incoming, bool borrowed) const override
    {
        if (borrowed)
        {
            // A server retains the request through completion. Its buffered adapter
            // takes the pin before handing the request to application code.
            return pin(incoming).table.dispatch(incoming, true);
        }
        // Standalone calls take ownership at the final handler. Avoid moving the
        // request through an intermediate handler or pinning it twice.
        if (!incoming.route_snapshot)
        {
            return latest()->table.dispatch(incoming, false);
        }
        const auto& selected = pin(incoming);
        if (&selected != incoming.route_snapshot.get())
        {
            return selected.table.dispatch(incoming, false);
        }
        auto owner = std::move(incoming.route_snapshot);
        return owner->table.dispatch(incoming, false);
    }

    const detail::streaming_function* stream_for(const request& incoming) const override
    {
        // Return the original entry, including HTTP/1 direct forwarding when available.
        return pin(incoming).table.stream_for(incoming);
    }

    unsigned authority_status(const request& incoming) const override
    {
        const auto& table = pin(incoming).table;
        const router* selected = nullptr;
        return table.hosts_ ? table.select_host(incoming, selected) : 0;
    }
};

router::router(router_options options)
    : automatic_options_(options.automatic_options)
{
    if (options.dynamic)
    {
        dynamic_ = std::make_shared<dynamic_state>();
        dynamic_->current.automatic_options_ = options.automatic_options;
    }
}

router router::snapshot() const
{
    return dynamic_ ? dynamic_->snapshot() : *this;
}

void router::publish(router replacement)
{
    if (replacement.dynamic_)
    {
        replacement = replacement.snapshot();
    }
    if (!dynamic_)
    {
        replacement.automatic_options_ = automatic_options_;
        *this = std::move(replacement);
        return;
    }
    dynamic_state::writer_guard guard(*dynamic_);
    dynamic_->replace(replacement);
}

void router::update(const std::function<void(router&)>& edit)
{
    if (!dynamic_)
    {
        auto next = *this;
        edit(next);
        publish(std::move(next));
        return;
    }
    auto state = dynamic_;
    router next;
    dynamic_state::writer_guard guard(*state);
    next = state->snapshot();
    edit(next);
    if (next.dynamic_)
    {
        next = next.snapshot();
    }
    state->replace(next);
}

bool router::edit_removal(const std::function<bool(router&)>& edit)
{
    router next;
    dynamic_state::writer_guard guard(*dynamic_);
    next = dynamic_->snapshot();
    if (!edit(next))
    {
        return false;
    }
    dynamic_->replace(next);
    return true;
}

std::shared_ptr<const detail::handler_base> router::dynamic_handler() const
{
    return dynamic_;
}

task<response> router::dispatch_dynamic(request& incoming) const
{
    return dynamic_->call(incoming, false);
}
} // namespace pace::http
