#pragma once

#include <pace/http/body.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

namespace pace::http
{
class router;

// Implementation support for make_handler, router and the HTTP servers. Not part of the API.
namespace detail
{
/// Invokes a handler callable with or without the request.
struct handler_access
{
    /// Calls `function` with the request when it accepts one, else with no arguments.
    template <class Function>
    static auto call(Function& function, request&& incoming)
    {
        if constexpr (std::is_invocable_v<Function&, request>)
        {
            return std::invoke(function, std::move(incoming));
        }
        else
        {
            return std::invoke(function);
        }
    }
};

// Coroutines in public headers stay namespace-scope functions: GCC 16 cannot read a class-scope coroutine back
// from a named-module interface ("failed to read compiled module cluster"), so these are not members of the
// handler_access struct above.

/// A stateful callable, kept alive by `function` until the task completes.
template <class Function>
task<response> invoke_shared_handler(std::shared_ptr<Function> function, request incoming)
{
    using result = decltype(handler_access::call(*function, std::move(incoming)));
    if constexpr (std::is_same_v<result, response>)
    {
        co_return handler_access::call(*function, std::move(incoming));
    }
    else
    {
        co_return co_await handler_access::call(*function, std::move(incoming));
    }
}

/// A function pointer or stateless callable, copied into the task.
// Stateless trivial callables and function pointers need no shared owner.
// The coroutine frame owns its copy, including across a nested coroutine call.
// Keep invocation lazy and exceptions inside the returned task.
template <class Function>
task<response> invoke_copied_handler(Function function, request incoming)
{
    using result = decltype(handler_access::call(function, std::move(incoming)));
    if constexpr (std::is_same_v<result, response>)
    {
        co_return handler_access::call(function, std::move(incoming));
    }
    else
    {
        co_return co_await handler_access::call(function, std::move(incoming));
    }
}

/// A task that returns `outgoing`.
inline task<response> immediate_response(response outgoing)
{
    co_return outgoing;
}

/// Adapter used by servers to select a streaming handler after decoding the request head.
struct streaming_route
{
    streaming_handler stream;
    handler buffered{};
    bool (*accepts)(const request&) = nullptr;

    /// Adapt an already buffered request, including direct calls to a router.
    task<response> operator()(request incoming) const;
};

struct buffered_stream_state
{
    std::string data;
    response result{};
    std::optional<std::size_t> remaining{};
    bool head_request;
    bool started = false;
    bool suppress = false;
};

inline task<std::string> read_buffered_chunk(buffered_stream_state& state)
{
    co_return std::exchange(state.data, {});
}

inline task<void> start_buffered_response(
    buffered_stream_state& state,
    response head,
    std::optional<std::size_t> length
)
{
    if (state.started || !head.body.empty() || !head.trailers.empty())
    {
        throw std::logic_error("invalid streamed response head");
    }
    state.started = true;
    state.suppress = state.head_request || head.status == 204 || head.status == 205 || head.status == 304;
    state.remaining = length;
    state.result = std::move(head);
    co_return;
}

inline task<void> write_buffered_chunk(buffered_stream_state& state, std::string_view bytes)
{
    if (!state.started || (state.remaining && bytes.size() > *state.remaining))
    {
        throw std::logic_error("invalid streamed response length");
    }
    if (!state.suppress)
    {
        state.result.body.append(bytes);
    }
    if (state.remaining)
    {
        *state.remaining -= bytes.size();
    }
    co_return;
}

inline task<response> invoke_buffered_stream(streaming_handler handle, request incoming)
{
    buffered_stream_state state{.data = std::exchange(incoming.body, {}), .head_request = incoming.method == "HEAD"};
    auto trailers = std::exchange(incoming.trailers, {});
    body_reader reader{[&state] { return read_buffered_chunk(state); }, trailers};
    body_writer writer{
        [&state](response head, std::optional<std::size_t> length)
        { return start_buffered_response(state, std::move(head), length); },
        [&state](std::string_view bytes) { return write_buffered_chunk(state, bytes); }
    };
    co_await handle(std::move(incoming), reader, writer);
    if (!state.started || (!state.suppress && state.remaining.value_or(0)))
    {
        throw std::logic_error("incomplete streamed response");
    }
    co_return std::move(state.result);
}

inline task<response> streaming_route::operator()(request incoming) const
{
    return buffered ? buffered(std::move(incoming)) : invoke_buffered_stream(stream, std::move(incoming));
}

template <class Function>
task<void> invoke_shared_stream(
    std::shared_ptr<Function> function,
    request incoming,
    body_reader& reader,
    body_writer& writer
)
{
    co_await std::invoke(*function, std::move(incoming), reader, writer);
}

/// A service that adapts itself to a handler, such as gateway::reverse_proxy with its upgrade paths.
template <class Service>
concept handler_service = requires(const Service& service) {
    { service.as_handler() } -> std::same_as<handler>;
};

unsigned route_authority_status(const handler& handle, const request& incoming);
const streaming_handler* select_stream(const handler& handle, const request& incoming);
} // namespace detail

/// Adapts a streaming callable `task<void>(request, body_reader&, body_writer&)` to `handler`; servers run it
/// after decoding the request head, and a direct call buffers the request and the response.
template <class Function>
requires std::is_invocable_r_v<task<void>, Function&, request, body_reader&, body_writer&>
handler make_handler(Function&& function)
{
    auto owned = std::make_shared<std::decay_t<Function>>(std::forward<Function>(function));
    return detail::streaming_route{
        [owned = std::move(owned)](request incoming, body_reader& reader, body_writer& writer)
        { return detail::invoke_shared_stream(owned, std::move(incoming), reader, writer); }
    };
}

template <class Function>
requires std::is_same_v<std::decay_t<Function>, router>
handler make_handler(Function&& function)
{
    return handler(std::forward<Function>(function));
}

template <class Function>
requires std::is_same_v<std::decay_t<Function>, handler>
handler make_handler(Function&& function)
{
    if (function.template target<router>() || function.template target<detail::streaming_route>())
    {
        return std::forward<Function>(function);
    }
    auto owned = std::make_shared<handler>(std::forward<Function>(function));
    return [owned = std::move(owned)](request&& incoming)
    { return detail::invoke_shared_handler(owned, std::move(incoming)); };
}

/// Adapts a callable taking `request` (or nothing) and returning `response` or `task<response>` to `handler`.
/// The callable, move-only captures included, stays alive through every started invocation, even if the
/// adapter is destroyed meanwhile. It runs when the task is first resumed; its exceptions are stored in the task.
/// A service with a const `as_handler()` member returning `handler` (such as `gateway::reverse_proxy`) is adapted
/// by calling it, which keeps its streaming and upgrade paths.
template <class Function>
handler make_handler(Function&& function)
{
    using owned_type = std::decay_t<Function>;
    if constexpr (detail::handler_service<owned_type>)
    {
        return std::as_const(function).as_handler();
    }
    else
    {
        using result = decltype(detail::handler_access::call(std::declval<owned_type&>(), std::declval<request>()));
        static_assert(
            std::is_same_v<result, response> || std::is_same_v<result, task<response>>,
            "an HTTP handler must return response or task<response>"
        );
        if constexpr (
            std::is_pointer_v<owned_type>
            || (std::is_empty_v<owned_type> && std::is_trivially_copy_constructible_v<owned_type>
                && std::is_trivially_destructible_v<owned_type>)
        )
        {
            return [owned = owned_type(std::forward<Function>(function))](request&& incoming)
            { return detail::invoke_copied_handler(owned, std::move(incoming)); };
        }
        else
        {
            auto owned = std::make_shared<owned_type>(std::forward<Function>(function));
            return [owned = std::move(owned)](request&& incoming)
            { return detail::invoke_shared_handler(owned, std::move(incoming)); };
        }
    }
}

/// Exact, case-sensitive method and path routing for HTTP/1, HTTP/2 and HTTP/3; usable as a `handler`.
/// The query is ignored for matching and percent escapes are not decoded. Register every route before serving.
/// Copies share one table until a registration on a copy detaches it; the callables stay shared, so state they
/// share across worker threads must be synchronized.
class router
{
    struct route
    {
        std::string method, path;
        handler handle;
        bool prefix = false;
    };

    // HTTP servers copy their handler per connection. Share the read-only table
    // there instead of allocating/copying every route string on each accept.
    std::shared_ptr<std::vector<route>> routes_ = std::make_shared<std::vector<route>>();
    std::shared_ptr<std::vector<route>> mounts_;

    bool streaming_ = false;

    struct virtual_host
    {
        std::string name;
        std::optional<std::uint16_t> port;
        bool wildcard;
        std::shared_ptr<const router> routes;
    };

    std::shared_ptr<std::vector<virtual_host>> hosts_;
    const virtual_host* find_host(std::string_view name, std::uint16_t port) const noexcept;
    unsigned select_host(const request& incoming, const router*& selected) const;
    task<response> route_virtual_host(request&& incoming) const;
    friend unsigned detail::route_authority_status(const handler& handle, const request& incoming);
    friend const streaming_handler* detail::select_stream(const handler& handle, const request& incoming);

    // Group paths in sorted order, retaining registration order within a path
    // for Allow. Registration is cold; requests perform one binary search.
    static auto first_path(const std::vector<route>& routes, std::string_view path)
    {
        return std::lower_bound(
            routes.begin(),
            routes.end(),
            path,
            [](const route& entry, std::string_view key)
            {
                // Paths of different lengths can be ordered without reading their characters.
                const auto size = entry.path.size();
                return size < key.size()
                       || (size == key.size()
                           && std::char_traits<char>::compare(entry.path.data(), key.data(), key.size()) < 0);
            }
        );
    }

public:
    /// Registers a route table for an exact authority or a wildcard such as "*.example.com".
    /// An optional port restricts the match. The routes registered directly on this router
    /// serve as the default host. Register all virtual hosts before serving.
    router& host(std::string_view pattern, router routes);

    /// Registers `function` (adapted with make_handler) for an exact method and path. Throws
    /// std::invalid_argument for a method that is not a token, a path that does not start with '/' or contains
    /// spaces, controls, '?' or '#', or a duplicate method and path.
    template <class Function>
    router& add(std::string method, std::string path, Function&& function)
    {
        const auto token = [](unsigned char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                   || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
        };
        if (method.empty() || path.empty() || path.front() != '/')
        {
            throw std::invalid_argument("route needs a method and an absolute path");
        }
        for (unsigned char c : method)
        {
            if (!token(c))
            {
                throw std::invalid_argument("invalid route method");
            }
        }
        for (unsigned char c : path)
        {
            if (c <= 32 || c == 127 || c == '?' || c == '#')
            {
                throw std::invalid_argument("invalid route path");
            }
        }
        std::size_t position = 0;
        if (routes_)
        {
            auto it = first_path(*routes_, path);
            for (; it != routes_->end() && it->path == path; ++it)
            {
                if (it->method == method)
                {
                    throw std::invalid_argument("duplicate route");
                }
            }
            position = static_cast<std::size_t>(it - routes_->begin());
        }
        if (!routes_)
        {
            routes_ = std::make_shared<std::vector<route>>();
        }
        else if (routes_.use_count() != 1)
        {
            routes_ = std::make_shared<std::vector<route>>(*routes_);
        }
        auto adapted = make_handler(std::forward<Function>(function));
        streaming_ =
            streaming_ || adapted.template target<detail::streaming_route>() || adapted.template target<router>();
        routes_->insert(
            routes_->begin() + static_cast<std::ptrdiff_t>(position),
            {std::move(method), std::move(path), std::move(adapted)}
        );
        return *this;
    }

    /// add("GET", path, function).
    template <class Function>
    router& get(std::string path, Function&& function)
    {
        return add("GET", std::move(path), std::forward<Function>(function));
    }

    /// add("POST", path, function).
    template <class Function>
    router& post(std::string path, Function&& function)
    {
        return add("POST", std::move(path), std::forward<Function>(function));
    }

    /// Registers `function` for every method on paths under `prefix`, matched by whole segments. Exact paths win;
    /// otherwise the longest prefix wins. The handler receives the full target. Trailing slashes are dropped.
    /// Throws std::invalid_argument for an invalid or duplicate prefix.
    template <class Function>
    router& mount(std::string prefix, Function&& function)
    {
        if (prefix.empty() || prefix.front() != '/' || prefix.find_first_of("?#\\") != std::string::npos)
        {
            throw std::invalid_argument("invalid mount prefix");
        }
        for (unsigned char c : prefix)
        {
            if (c <= 32 || c == 127)
            {
                throw std::invalid_argument("invalid mount prefix");
            }
        }
        while (prefix.size() > 1 && prefix.back() == '/')
        {
            prefix.pop_back();
        }
        if (!routes_)
        {
            routes_ = std::make_shared<std::vector<route>>();
        }
        if (!mounts_)
        {
            mounts_ = std::make_shared<std::vector<route>>();
        }
        for (const auto& entry : *mounts_)
        {
            if (entry.prefix && entry.path == prefix)
            {
                throw std::invalid_argument("duplicate mount");
            }
        }
        if (mounts_.use_count() != 1)
        {
            mounts_ = std::make_shared<std::vector<route>>(*mounts_);
        }
        auto adapted = make_handler(std::forward<Function>(function));
        streaming_ =
            streaming_ || adapted.template target<detail::streaming_route>() || adapted.template target<router>();
        mounts_->push_back({{}, std::move(prefix), std::move(adapted), true});
        return *this;
    }

private:
    const streaming_handler* stream_in_host(const request& incoming) const
    {
        if (streaming_)
        {
            const auto target = incoming.method == "CONNECT" && incoming.connect_protocol.empty()
                                    ? std::string_view{"/"}
                                    : std::string_view(incoming.target);
            if (const auto* selected = select(incoming, target))
            {
                if (const auto* nested = selected->target<router>())
                {
                    return nested->stream_for(incoming);
                }
                if (const auto* adapter = selected->target<detail::streaming_route>())
                {
                    return !adapter->accepts || adapter->accepts(incoming) ? &adapter->stream : nullptr;
                }
            }
        }
        return nullptr;
    }

    const handler* select(
        const request& incoming,
        std::string_view target,
        std::span<const route>* other_methods = nullptr
    ) const
    {
        if (!routes_)
        {
            return nullptr;
        }
        const auto path = target.substr(0, target.find('?'));
        const handler* get_fallback = nullptr;
        const auto first = routes_->size() == 1 ? routes_->begin() : first_path(*routes_, path);
        auto last = first;
        for (; last != routes_->end() && last->path == path; ++last)
        {
            const auto& entry = *last;
            if (entry.method == incoming.method)
            {
                return &entry.handle;
            }
            if (entry.method == "GET")
            {
                get_fallback = &entry.handle;
            }
        }
        if (incoming.method == "HEAD" && get_fallback)
        {
            return get_fallback;
        }
        if (other_methods)
        {
            *other_methods = std::span<const route>(first, last);
        }
        if (first == last && mounts_)
        {
            const route* match = nullptr;
            for (const auto& entry : *mounts_)
            {
                if (path.starts_with(entry.path)
                    && (entry.path == "/" || path.size() == entry.path.size() || path[entry.path.size()] == '/')
                    && (!match || entry.path.size() > match->path.size()))
                {
                    match = &entry;
                }
            }
            if (match)
            {
                return &match->handle;
            }
        }
        return nullptr;
    }

    // The streaming route, if any, selected before reading a request body.
    const streaming_handler* stream_for(const request& incoming) const
    {
        if (hosts_)
        {
            const router* selected = nullptr;
            return select_host(incoming, selected) == 0 ? selected->stream_in_host(incoming) : nullptr;
        }
        return stream_in_host(incoming);
    }

public:
    /// Routes `incoming`: the matching handler's response, or 404, or 405 with Allow.
    task<response> operator()(request incoming) const
    {
        if (hosts_) [[unlikely]]
        {
            return route_virtual_host(std::move(incoming));
        }
        return route_request(std::move(incoming));
    }

private:
    task<response> route_request(request&& incoming) const
    {
        std::span<const route> methods;
        if (const auto* selected = select(incoming, incoming.target, &methods))
        {
            return (*selected)(std::move(incoming));
        }
        if (methods.empty())
        {
            return detail::immediate_response({.status = 404, .body = "Not Found\n"});
        }
        const bool has_head =
            std::any_of(methods.begin(), methods.end(), [](const route& entry) { return entry.method == "HEAD"; });
        std::string allow;
        for (const auto& entry : methods)
        {
            if (!allow.empty())
            {
                allow += ", ";
            }
            allow += entry.method;
            if (entry.method == "GET" && !has_head)
            {
                allow += ", HEAD";
            }
        }
        return detail::immediate_response(
            {.status = 405, .body = "Method Not Allowed\n", .headers = {{"Allow", std::move(allow)}}}
        );
    }
};

namespace detail
{
/// The status that rejects an unmatched virtual host before reading its body, or 0.
inline unsigned route_authority_status(const handler& handle, const request& incoming)
{
    if (const auto* routes = handle.target<router>(); routes && routes->hosts_)
    {
        const router* selected = nullptr;
        return routes->select_host(incoming, selected);
    }
    return 0;
}

/// The streaming handler of a directly adapted handler or of one registered on a router, or null.
inline const streaming_handler* select_stream(const handler& handle, const request& incoming)
{
    if (const auto* routes = handle.target<router>())
    {
        return routes->stream_for(incoming);
    }
    if (const auto* adapter = handle.target<streaming_route>())
    {
        return !adapter->accepts || adapter->accepts(incoming) ? &adapter->stream : nullptr;
    }
    return nullptr;
}
} // namespace detail
} // namespace pace::http
