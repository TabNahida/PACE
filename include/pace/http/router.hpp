#pragma once

#include <pace/http/body.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace pace::gateway
{
class request_observer;
} // namespace pace::gateway

namespace pace::http
{
class router;
class handler;

// Implementation support for handler, make_handler, router and the HTTP servers. Not part of the API.
namespace detail
{
/// The type-erased implementation behind handler.
class handler_base : public std::enable_shared_from_this<handler_base>
{
public:
    /// `streams`: whether stream_for can return a function. A flag rather than a virtual call: GCC's speculative
    /// devirtualization of a virtual query on a freshly made handler warned -Warray-bounds in user code.
    explicit handler_base(bool streams = false) noexcept
        : streams_(streams)
    {
    }

    handler_base(const handler_base&) = delete;
    handler_base& operator=(const handler_base&) = delete;
    virtual ~handler_base() = default;

    /// Runs the handler on a complete request, leaving `incoming` moved from or referred to by the task. Without
    /// `borrowed`, the task owns what it needs before this returns. With `borrowed`, the caller keeps this
    /// implementation and `incoming` alive until the returned task completes, so the task may refer to both.
    virtual task<response> call(request& incoming, bool borrowed) const = 0;

    // Only HTTP/1 replaying an identical validated head can omit the key.
    // Otherwise compare the freshly parsed method and path to the table.
    struct route_key
    {
        std::string_view method, path;

        [[nodiscard]] bool matches(const request& incoming) const noexcept
        {
            // A literal route never contains '?'. Check its boundary before
            // comparing the prefix, without scanning the target for a query.
            const std::string_view target = incoming.target;
            return !incoming.matched_path && method == incoming.method
                   && (target.size() == path.size() || (target.size() > path.size() && target[path.size()] == '?'))
                   && target.starts_with(path);
        }
    };

    struct route_hint
    {
        const handler_base* router{};
        const handler_base* direct{};
        route_key* exact{};
    };

    // A server can follow static wrappers once while it owns the root handler.
    // Adapters with response work, snapshot pins or captures keep their call().
    // A miss can produce an immediate response instead of a handler.
    // Leave this slot empty on a hit, including through a site wrapper.
    [[nodiscard]] virtual const handler_base* resolve_buffered(request&, std::optional<response>&, route_hint*) const
    {
        return this;
    }

    // A server keeps the matched route alive across suspension. Adapters
    // that forward or store the request take ownership before dispatch.
    virtual task<response> call_matched(request& incoming, const path_match& match) const
    {
        incoming.matched_path = match;
        return call(incoming, true);
    }

    // Used inside a running server handler task that has already checked cancellation. It can start the
    // application task directly because dispatch owns both the implementation and the request across suspension.
    // Parameter routes borrow their immutable binding from this handler.
    // The awaiting server frame keeps the guard until the callback has finished.
    using async_binding = std::optional<path_match::scope>;
    task<response> (*start_async)(const handler_base&, request&, async_binding&) = nullptr;
    response (*call_sync)(const handler_base&, request&) = nullptr;

    // Only an app that requests write completion reports installs this on the root handler.
    std::unique_ptr<gateway::request_observer> (*observe_request)(
        const handler_base&,
        const request&,
        const handler*&
    ) = nullptr;

    /// The streaming function to run after the head of `incoming`, or null to buffer the request.
    [[nodiscard]] virtual const streaming_function* stream_for(const request&) const
    {
        return nullptr;
    }

    /// The status that rejects an unmatched virtual host before reading the body, or 0.
    [[nodiscard]] virtual unsigned authority_status(const request&) const
    {
        return 0;
    }

    // A dispatcher may lend the already authorized site for this request
    // while the server owns the root handler. Never cache it across requests.
    [[nodiscard]] virtual unsigned resolve_authority(const request& incoming, const handler*&) const
    {
        return authority_status(incoming);
    }

    // A single-site dispatcher may expose the handler for an HTTP/1
    // origin-form request whose authority passed site-name validation.
    [[nodiscard]] virtual const handler* http1_origin_site() const noexcept
    {
        return nullptr;
    }

    /// Whether stream_for can return a function.
    [[nodiscard]] bool streams() const noexcept
    {
        return streams_;
    }

    // Only a direct synchronous handler invoked with const request& can
    // leave the parsed head in place for a subsequent identical request.
    bool reads_request_sync = false;

private:
    bool streams_;
};

/// Invokes a handler callable with or without the request, and reaches a handler's implementation.
struct handler_access
{
    // A by-value handler also accepts a const lvalue, but would copy the entire
    // body. Prefer a real const-reference overload, including generic references.
    template <class Function, class... Args>
    static consteval bool reads_request()
    {
        if constexpr (!std::is_invocable_v<Function&, const request&, Args&...>)
        {
            return false;
        }
        else
        {
            using result = std::invoke_result_t<Function&, const request&, Args&...>;
            using callable = std::remove_cvref_t<std::unwrap_reference_t<Function>>;
            if constexpr (std::is_class_v<callable>)
            {
                // An auto-by-value lambda also has an explicit specialization taking
                // const request&. Check for the value signature before borrowing.
                using value = result (callable::*)(request, Args&...);
                using immutable = result (callable::*)(request, Args&...) const;
                using lvalue = result (callable::*)(request, Args&...) &;
                using const_lvalue = result (callable::*)(request, Args&...) const&;
                return !(
                    requires { static_cast<value>(&callable::operator()); }
                    || requires { static_cast<immutable>(&callable::operator()); }
                    || requires { static_cast<lvalue>(&callable::operator()); }
                    || requires { static_cast<const_lvalue>(&callable::operator()); }
                );
            }
            else
            {
                return std::is_convertible_v<callable, result (*)(const request&, Args&...)>;
            }
        }
    }

    template <class Function, class... Args>
    static auto call(Function& function, request& incoming, Args&... args)
    {
        if constexpr (reads_request<Function, Args...>())
        {
            return std::invoke(function, std::as_const(incoming), args...);
        }
        else if constexpr (std::is_invocable_v<Function&, request, Args&...>)
        {
            return std::invoke(function, std::move(incoming), args...);
        }
        else
        {
            return std::invoke(function);
        }
    }

    static const handler_base* get(const handler& handle) noexcept;

    static const handler_base* resolve(
        const handler& handle,
        request& incoming,
        std::optional<response>& immediate,
        handler_base::route_hint* hint = nullptr,
        bool pin_held = false
    )
    {
        const auto* impl = get(handle);
        if (!impl)
        {
            throw std::logic_error("empty HTTP handler");
        }
        if (incoming.route_snapshot)
        {
            // Never install a request-local selection in the connection's
            // immutable route hint. Only a caller holding the pin may follow it.
            return pin_held ? impl->resolve_buffered(incoming, immediate, nullptr) : impl;
        }
        if (hint && hint->router == impl && (!hint->exact || hint->exact->matches(incoming)))
        {
            return hint->direct;
        }
        return impl->resolve_buffered(incoming, immediate, hint);
    }

    // Preserve callers that supply an existing response. Successful
    // selection leaves their object untouched.
    static const handler_base* resolve(
        const handler& handle,
        request& incoming,
        response& immediate,
        handler_base::route_hint* hint = nullptr
    )
    {
        std::optional<response> fallback;
        const auto* selected = resolve(handle, incoming, fallback, hint);
        if (fallback)
        {
            immediate = std::move(*fallback);
        }
        return selected;
    }

    /// Runs `handle` on `incoming`. With `borrowed`, the caller keeps `handle` and `incoming` alive until the task
    /// completes.
    static task<response> run(const handler& handle, request& incoming, bool borrowed);
    /// A handler around `implementation` (http::app's site dispatch).
    static handler make(std::shared_ptr<const handler_base> implementation) noexcept;
};

// Coroutines in public headers stay namespace-scope functions: GCC 16 cannot read a class-scope coroutine back
// from a named-module interface ("failed to read compiled module cluster"), so these are not members of the
// classes here.

/// Runs a buffered callable returning `response`; `owner` keeps the callable alive until the task completes.
// The frame holds only type-erased state: a frame with a field whose type is the user's callable (a lambda, or a type
// in an anonymous namespace) makes GCC warn -Wsubobject-linkage in every user translation unit. The call stays lazy,
// and its exceptions stay inside the returned task.
inline task<response> invoke_buffered(
    std::shared_ptr<const handler_base> owner,
    response (*call)(const handler_base&, request&),
    request incoming
)
{
    co_return call(*owner, incoming);
}

/// Runs a buffered callable returning `task<response>`; `owner` keeps the callable alive until the task completes.
inline task<response> invoke_buffered(
    std::shared_ptr<const handler_base> owner,
    task<response> (*call)(const handler_base&, request&),
    request incoming
)
{
    co_return co_await call(*owner, incoming);
}

// Static dispatch keeps the original, smaller frame. For a dynamic table, the
// coroutine parameter owns the selection even before the first resume.
struct static_selection
{
};

struct dynamic_selection
{
    std::shared_ptr<const route_snapshot> pin;

    explicit dynamic_selection(request& incoming) noexcept
        : pin(std::move(incoming.route_snapshot))
    {
    }

    dynamic_selection(dynamic_selection&&) noexcept = default;
    dynamic_selection(const dynamic_selection&) = delete;
    dynamic_selection& operator=(const dynamic_selection&) = delete;
    dynamic_selection& operator=(dynamic_selection&&) = delete;

    ~dynamic_selection()
    {
        if (pin)
        {
            recycle();
        }
    }

private:
    void recycle() noexcept;
};

template <class Result, class Pin = static_selection>
task<response> invoke_borrowed(
    const handler_base& self,
    Result (*call)(const handler_base&, request&),
    request& incoming,
    [[maybe_unused]] Pin pin = {}
)
{
    if constexpr (std::is_same_v<Result, response>)
    {
        co_return call(self, incoming);
    }
    else
    {
        co_return co_await call(self, incoming);
    }
}

// Install the borrowed binding only while the application is running. The
// guard also clears it on exception or destruction of a suspended coroutine.
template <class Result, class Pin = static_selection>
task<response> invoke_matched(
    const handler_base& self,
    Result (*call)(const handler_base&, request&),
    request& incoming,
    const path_match& match,
    [[maybe_unused]] Pin pin = {}
)
{
    const path_match::scope binding(incoming.matched_path, match);
    if constexpr (std::is_same_v<Result, response>)
    {
        co_return call(self, incoming);
    }
    else
    {
        co_return co_await call(self, incoming);
    }
}

/// A task that returns `outgoing`.
inline task<response> immediate_response(response outgoing)
{
    co_return outgoing;
}

/// A task that throws because the handler is empty.
inline task<response> empty_handler()
{
    throw std::logic_error("empty HTTP handler");
    co_return response{};
}

/// A streaming callable, with an optional buffered fallback and an optional filter on the requests it streams.
struct streaming_route
{
    streaming_function stream;
    std::function<task<response>(request)> buffered{};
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
    if (state.started || !head.body_view().empty() || !head.trailers.empty())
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

inline task<response> invoke_buffered_stream(streaming_function handle, request incoming)
{
    buffered_stream_state state{.data = std::exchange(incoming.body, {}), .head_request = incoming.method == "HEAD"};
    auto trailers = std::exchange(incoming.trailers, {});
    auto reader = body_access::reader([&state] { return read_buffered_chunk(state); }, trailers);
    auto writer = body_access::writer(
        [&state](response head, std::optional<std::size_t> length)
        { return start_buffered_response(state, std::move(head), length); },
        [&state](std::string_view bytes) { return write_buffered_chunk(state, bytes); }
    );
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
    // The server retains the selection. A saved request only needs its own path captures.
    incoming.route_snapshot.reset();
    co_await handler_access::call(*function, incoming, reader, writer);
}

/// A service that adapts itself to a handler, such as gateway::reverse_proxy with its upgrade paths.
template <class Service>
concept handler_service = requires(const Service& service) {
    { service.as_handler() } -> std::same_as<handler>;
};

/// A callable that streams: task<void>(request, body_reader&, body_writer&).
template <class Function>
concept streaming_callable = std::is_invocable_r_v<task<void>, Function&, const request&, body_reader&, body_writer&>
                             || std::is_invocable_r_v<task<void>, Function&, request, body_reader&, body_writer&>;

/// A callable taking `request` (or nothing) and returning anything; make_handler checks the result type.
template <class Function>
concept buffered_callable = std::is_invocable_v<Function&, const request&> || std::is_invocable_v<Function&, request>
                            || std::is_invocable_v<Function&>;

/// What handler can be built from.
template <class Function>
concept handler_source =
    !std::is_same_v<std::remove_cvref_t<Function>, handler>
    && (std::is_same_v<std::decay_t<Function>, router> || std::is_same_v<std::decay_t<Function>, streaming_route>
        || handler_service<std::decay_t<Function>> || streaming_callable<std::decay_t<Function>>
        || buffered_callable<std::decay_t<Function>>);

template <class>
inline constexpr bool handler_kind_known = false;

// Checks what make_handler adapts with one readable message: the kind of handler, and a buffered callable's result
// type. Returns true, so a caller's static_assert adds no error; callers adapt only an adaptable_handler.
template <class Function>
consteval bool check_handler()
{
    using owned = std::decay_t<Function>;
    if constexpr (
        std::is_same_v<owned, handler> || std::is_same_v<owned, router> || std::is_same_v<owned, streaming_route>
        || streaming_callable<owned>
    )
    {
    }
    else if constexpr (requires(const owned& service) { service.as_handler(); })
    {
        constexpr bool as_handler_returns_handler = handler_service<owned>;
        static_assert(
            as_handler_returns_handler,
            "HTTP handler service: as_handler() must be a const member function returning http::handler"
        );
    }
    else if constexpr (buffered_callable<owned>)
    {
        using result = decltype(handler_access::call(std::declval<owned&>(), std::declval<request&>()));
        constexpr bool returns_response = std::is_same_v<result, response> || std::is_same_v<result, task<response>>;
        static_assert(
            returns_response,
            "HTTP handler: a callable taking http::request (or nothing) must return http::response or "
            "task<http::response>"
        );
    }
    else
    {
        static_assert(
            handler_kind_known<Function>,
            "HTTP handler: expected a callable taking http::request (or nothing) and returning http::response or "
            "task<http::response>; a streaming callable task<void>(http::request, http::body_reader&, "
            "http::body_writer&); an http::router; or a service with a const as_handler() returning http::handler"
        );
    }
    return true;
}

// Whether make_handler adapts `Function`: check_handler reports every type for which this is false.
template <class Function>
consteval bool adaptable_handler()
{
    using owned = std::decay_t<Function>;
    if constexpr (!std::is_same_v<owned, handler> && !handler_source<Function>)
    {
        return false;
    }
    else if constexpr (
        std::is_same_v<owned, handler> || std::is_same_v<owned, router> || std::is_same_v<owned, streaming_route>
        || handler_service<owned> || streaming_callable<owned>
    )
    {
        return true;
    }
    else
    {
        using result = decltype(handler_access::call(std::declval<owned&>(), std::declval<request&>()));
        return std::is_same_v<result, response> || std::is_same_v<result, task<response>>;
    }
}

/// A buffered callable.
template <class Function>
class buffered_handler final : public handler_base
{
public:
    explicit buffered_handler(Function function)
        : function_(std::move(function))
    {
        if constexpr (std::is_same_v<decltype(invoke(*this, std::declval<request&>())), task<response>>)
        {
            start_async = [](const handler_base& self, request& incoming, async_binding&)
            { return invoke(self, incoming); };
        }
        else
        {
            call_sync = &buffered_handler::invoke;
            reads_request_sync = handler_access::reads_request<Function>();
        }
    }

    task<response> call(request& incoming, bool borrowed) const override
    {
        if (borrowed)
        {
            if (incoming.route_snapshot) [[unlikely]]
            {
                return invoke_borrowed(*this, &buffered_handler::invoke, incoming, dynamic_selection(incoming));
            }
            return invoke_borrowed(*this, &buffered_handler::invoke, incoming);
        }
        // The task keeps this implementation, and so the callable, alive.
        return invoke_buffered(shared_from_this(), &buffered_handler::invoke, std::move(incoming));
    }

    task<response> call_matched(request& incoming, const path_match& match) const override
    {
        if (incoming.route_snapshot) [[unlikely]]
        {
            return invoke_matched(*this, &buffered_handler::invoke, incoming, match, dynamic_selection(incoming));
        }
        return invoke_matched(*this, &buffered_handler::invoke, incoming, match);
    }

private:
    static auto invoke(const handler_base& self, request& incoming)
    {
        return handler_access::call(static_cast<const buffered_handler&>(self).function_, incoming);
    }

    mutable Function function_;
};

/// A streaming route.
class stream_handler final : public handler_base
{
public:
    explicit stream_handler(streaming_route route)
        : handler_base(true)
        , route_(std::move(route))
    {
    }

    task<response> call(request& incoming, bool) const override
    {
        return route_(std::move(incoming));
    }

    [[nodiscard]] const streaming_function* stream_for(const request& incoming) const override
    {
        return !route_.accepts || route_.accepts(incoming) ? &route_.stream : nullptr;
    }

private:
    streaming_route route_;
};

/// A router; defined after router.
class routing_handler;

/// The status that rejects an unmatched virtual host before reading its body, or 0.
unsigned route_authority_status(const handler& handle, const request& incoming);
/// The streaming function selected for `incoming`, or null.
const streaming_function* select_stream(const handler& handle, const request& incoming);
} // namespace detail

/// The server handler of HTTP/1, HTTP/2 and HTTP/3. It is built from a callable taking `request` (or nothing) and
/// returning `response` or `task<response>`; from a streaming callable `task<void>(request, body_reader&,
/// body_writer&)`, which a server runs right after decoding the request head; from a router, whose streaming routes
/// stay streaming; or from a service with a const `as_handler()` (such as gateway::reverse_proxy).
///
/// A server copies the handler into every connection, and copies may run concurrently on different worker threads.
/// Copies share one callable (and its state, which the application synchronizes); a started invocation keeps it
/// alive. Calling a handler with a complete request runs a streaming callable on the buffered body. A callable that
/// wraps another handler (for logging, say) is a buffered handler: its requests and responses are buffered.
class handler
{
public:
    /// An empty handler; calling it fails the returned task with std::logic_error.
    handler() noexcept = default;

    /// Adapts `function`; see make_handler. Throws only what copying or moving `function` throws.
    template <class Function>
    requires detail::handler_source<Function>
    handler(Function&& function); // NOLINT(google-explicit-constructor): handlers convert like std::function

    /// Runs the handler on a complete request. Exceptions are stored in the task.
    task<response> operator()(request incoming) const
    {
        return impl_ ? impl_->call(incoming, false) : detail::empty_handler();
    }

    /// Whether the handler holds a callable.
    [[nodiscard]] explicit operator bool() const noexcept
    {
        return static_cast<bool>(impl_);
    }

private:
    friend struct detail::handler_access;
    std::shared_ptr<const detail::handler_base> impl_;
};

/// Adapts `function` to a handler: a callable taking `request` (or nothing) and returning `response` or
/// `task<response>`, a streaming callable `task<void>(request, body_reader&, body_writer&)`, a router, or a service
/// with a const `as_handler()` member, which is called. The callable, move-only captures included, stays alive
/// through every started invocation, even if the handler is destroyed meanwhile. A buffered callable runs when the
/// task is first resumed; its exceptions are stored in the task.
template <class Function>
requires detail::handler_source<Function> || std::is_same_v<std::remove_cvref_t<Function>, handler>
[[nodiscard]] handler make_handler(Function&& function)
{
    return handler(std::forward<Function>(function));
}

namespace detail
{
// make_handler for the registration templates (router::add, mount, the apps' routes): an unsuitable `Function` gets
// check_handler's message and an empty handler instead of a failed overload resolution.
template <class Function>
handler adapt_handler(Function&& function)
{
    static_assert(check_handler<Function>());
    if constexpr (adaptable_handler<Function>())
    {
        return handler(std::forward<Function>(function));
    }
    else
    {
        return handler{};
    }
}

inline void check_path_literal(std::string_view text)
{
    for (unsigned char c : text)
    {
        if (c <= 32 || c == 127 || c == '?' || c == '#' || c == '\\')
        {
            throw std::invalid_argument("invalid route path");
        }
    }
}

// Only borrowed while registering. Compiled patterns own all needed text.
struct route_spec
{
    std::string_view path;
    bool regex = false;
    std::string_view prefix{}, suffix{};
};
} // namespace detail

struct router_options
{
    /// Publish changes to all copies and existing servers at request boundaries.
    bool dynamic = false;
    /// Reply to otherwise unhandled OPTIONS on a registered path with 204 and Allow.
    bool automatic_options = false;
};

/// A route-local filter. A before step may return an early response. Head steps
/// run in reverse order on the final response, including an accepted tunnel.
struct middleware
{
    std::function<task<std::optional<response>>(request&)> before{};
    std::function<void(unsigned, header_map&)> head{};
};

/// Decorate a handler without converting its streaming and upgrade paths to buffering.
[[nodiscard]] handler wrap(handler inner, middleware steps);

namespace detail
{
struct middleware_chain;
} // namespace detail

/// Case-sensitive method and path routing for HTTP/1, HTTP/2 and HTTP/3.
/// Static copies detach on write. Dynamic copies share a publication handle.
/// Callables stay shared across workers. Synchronize any shared application state.
class router
{
    struct route_entry
    {
        std::string method; // Empty only for any(). "*" remains a valid explicit method.
        handler handle;
    };

    // Explicit methods keep their registration order. Keeping any() last
    // avoids tracking another fallback while scanning for a method.
    static void append_method(std::vector<route_entry>& methods, route_entry entry)
    {
        const auto position = !methods.empty() && methods.back().method.empty() ? methods.end() - 1 : methods.end();
        methods.insert(position, std::move(entry));
    }

    struct mount_entry
    {
        std::string path;
        handler handle;
    };

    struct path_hash
    {
        using is_transparent = void;

        std::size_t operator()(std::string_view path) const noexcept
        {
            return std::hash<std::string_view>{}(path);
        }
    };

    // Look up a borrowed path once. Each group preserves registration order for Allow.
    // Connections share all tables until a registration detaches a copy.
    using route_table = std::unordered_map<std::string, std::vector<route_entry>, path_hash, std::equal_to<>>;
    std::shared_ptr<route_table> routes_;
    std::shared_ptr<std::vector<mount_entry>> mounts_;

    struct pattern_table;
    std::shared_ptr<pattern_table> patterns_;
    router& add_pattern(std::string method, detail::route_spec spec, handler handle);
    bool remove_pattern(std::string_view method, detail::route_spec spec);
    [[nodiscard]] std::span<const route_entry> match_pattern(std::string_view path, request* bind) const;

    // Skip the pre-body lookup when no streaming path can have this length.
    // Collisions and removed routes only cost a lookup. Patterns and mounts
    // may match arbitrary lengths and therefore enable every bit.
    static std::string_view stream_path(const request& incoming)
    {
        return incoming.method == "CONNECT" && incoming.connect_protocol.empty() ? std::string_view{"/"}
                                                                                 : incoming.path();
    }

    static constexpr std::uint64_t stream_bit(std::string_view path) noexcept
    {
        return std::uint64_t{1} << (path.size() % 64);
    }

    static constexpr auto all_lengths = ~std::uint64_t{0};
    std::uint64_t stream_lengths_ = 0;
    bool automatic_options_ = false;

    struct error_handlers
    {
        handler missing;
        handler denied;
    };

    std::shared_ptr<const error_handlers> errors_;
    router& set_error_handler(handler handle, bool denied);

    [[nodiscard]] unsigned fallback_status(std::span<const route_entry> methods, std::string_view method) const noexcept
    {
        if (methods.empty())
        {
            return 404;
        }
        return automatic_options_ && method == "OPTIONS" ? 204 : 405;
    }

    [[nodiscard]] const handler* error_handler(unsigned status) const noexcept
    {
        if (!errors_ || status == 204)
        {
            return nullptr;
        }
        const auto& choice = status == 404 ? errors_->missing : errors_->denied;
        return choice ? &choice : nullptr;
    }

    struct virtual_host
    {
        std::string name;
        std::optional<std::uint16_t> port;
        bool wildcard;
        std::shared_ptr<const router> routes;
    };

    std::shared_ptr<std::vector<virtual_host>> hosts_;
    [[nodiscard]] const virtual_host* find_host(std::string_view name, std::uint16_t port) const noexcept;
    unsigned select_host(const request& incoming, const router*& selected) const;
    task<response> route_virtual_host(request& incoming, bool borrowed) const;
    friend class detail::routing_handler;
    friend class handler;
    struct dynamic_state;
    std::shared_ptr<dynamic_state> dynamic_;
    std::shared_ptr<const detail::middleware_chain> middleware_;
    handler decorate(handler handle, bool replace = false) const;
    void decorate_patterns(bool replace);
    void set_middleware(std::shared_ptr<const detail::middleware_chain> chain);
    void inherit_middleware(const detail::middleware_chain& parent, std::size_t previous);
    [[nodiscard]] std::shared_ptr<const detail::handler_base> dynamic_handler() const;
    task<response> dispatch_dynamic(request& incoming) const;

    task<response> dispatch(request& incoming, bool borrowed) const
    {
        if (hosts_) [[unlikely]]
        {
            return route_virtual_host(incoming, borrowed);
        }
        return route_request(incoming, borrowed);
    }

    bool edit_removal(const std::function<bool(router&)>& edit);

    // '{' or '}' anywhere, or ':' or '*' at the start of a path segment.
    static bool reserved_pattern(std::string_view path) noexcept
    {
        for (std::size_t index = 0; index < path.size(); ++index)
        {
            const char c = path[index];
            if (c == '{' || c == '}' || ((c == ':' || c == '*') && index != 0 && path[index - 1] == '/'))
            {
                return true;
            }
        }
        return false;
    }

public:
    router() = default;
    /// Add an outer-to-inner step to all current and future route and mount matches.
    /// Generated OPTIONS replies and unmatched requests, including custom 404/405 handlers, skip these steps.
    router& use(middleware steps);
    explicit router(router_options options);

    /// Customize the buffered 404 reply. An empty handler restores the default.
    router& not_found(handler handle)
    {
        return set_error_handler(std::move(handle), false);
    }

    /// Customize the buffered 405 reply. The router supplies the status and Allow.
    router& method_not_allowed(handler handle)
    {
        return set_error_handler(std::move(handle), true);
    }

    /// A static copy of the current table. Later edits detach on write.
    [[nodiscard]] router snapshot() const;
    /// Replace the entire table while preserving this router's options.
    void publish(router replacement);
    /// Edit a private static table synchronously and commit only on success.
    /// Dynamic writers are serialized. Recursive writes throw std::logic_error.
    void update(const std::function<void(router&)>& edit);

    /// Registers a route table for an exact authority or a wildcard such as "*.example.com".
    /// An optional port restricts the match. The routes registered directly on this router
    /// serve as the default host.
    router& host(std::string_view pattern, router routes);
    /// Removes a virtual host by its registered name and port. Returns false if absent.
    bool remove_host(std::string_view pattern);

private:
    static void check_method(std::string_view method)
    {
        const auto token = [](unsigned char c)
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                   || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
        };
        if (method.empty())
        {
            throw std::invalid_argument("route needs a method");
        }
        for (unsigned char c : method)
        {
            if (!token(c))
            {
                throw std::invalid_argument("invalid route method");
            }
        }
    }

public:
    /// Removes one explicit method and path shape. A GET fallback does not register HEAD.
    bool remove(std::string_view method, std::string_view path);

    /// Remove only the any() handler for this path shape. Return false when it is absent.
    bool remove_any(std::string_view path)
    {
        return remove_entry({}, path);
    }

    /// Register a literal path or whole-segment parameters such as /users/:id or /users/{id}.
    /// With RE2 enabled, a named segment can have a constraint such as /users/{id:[0-9]+}.
    /// A final /* captures the rest of the path, including embedded slashes, under the name "*".
    /// Invalid patterns or duplicate methods for the same path shape throw std::invalid_argument.
    template <class Function>
    router& add(std::string method, std::string path, Function&& function)
    {
        check_method(method);
        return add_entry(std::move(method), std::move(path), std::forward<Function>(function));
    }

    /// Synonym for add, shared with site and both application classes.
    template <class Function>
    router& route(std::string method, std::string path, Function&& function)
    {
        return add(std::move(method), std::move(path), std::forward<Function>(function));
    }

    /// Handle all remaining methods on this path after explicit methods and the HEAD-to-GET fallback.
    template <class Function>
    router& any(std::string path, Function&& function)
    {
        return add_entry({}, std::move(path), std::forward<Function>(function));
    }

private:
    bool remove_entry(std::string_view method, std::string_view path);

    template <class Function>
    router& add_entry(std::string method, std::string path, Function&& function)
    {
        if (dynamic_)
        {
            update([&](router& r)
                   { r.add_entry(std::move(method), std::move(path), std::forward<Function>(function)); });
            return *this;
        }
        if (path.empty() || path.front() != '/')
        {
            throw std::invalid_argument("route needs an absolute path");
        }
        if (reserved_pattern(path))
        {
            return add_pattern(std::move(method), {path}, detail::adapt_handler(std::forward<Function>(function)));
        }
        detail::check_path_literal(path);
        if (!routes_)
        {
            routes_ = std::make_shared<route_table>();
        }
        else if (routes_.use_count() != 1)
        {
            routes_ = std::make_shared<route_table>(*routes_);
        }
        auto it = routes_->find(path);
        if (it != routes_->end()
            && std::any_of(
                it->second.begin(),
                it->second.end(),
                [&](const route_entry& entry) { return entry.method == method; }
            ))
        {
            throw std::invalid_argument("duplicate route");
        }
        auto adapted = decorate(detail::adapt_handler(std::forward<Function>(function)));
        const auto streaming = adapted && detail::handler_access::get(adapted)->streams() ? stream_bit(path) : 0;
        route_entry entry{std::move(method), std::move(adapted)};
        if (it == routes_->end())
        {
            std::vector<route_entry> group;
            group.push_back(std::move(entry));
            routes_->emplace(std::move(path), std::move(group));
        }
        else
        {
            append_method(it->second, std::move(entry));
        }
        stream_lengths_ |= streaming;
        return *this;
    }

public:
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

    template <class Function>
    router& put(std::string path, Function&& function)
    {
        return route("PUT", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    router& patch(std::string path, Function&& function)
    {
        return route("PATCH", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    router& del(std::string path, Function&& function)
    {
        return route("DELETE", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    router& head(std::string path, Function&& function)
    {
        return route("HEAD", std::move(path), std::forward<Function>(function));
    }

    template <class Function>
    router& options(std::string path, Function&& function)
    {
        return route("OPTIONS", std::move(path), std::forward<Function>(function));
    }

#ifdef PACE_HAS_HTTP_REGEX
    /// Removes a full-path regex, or the corresponding fixed-prefix and suffix registration.
    bool remove_regex(std::string_view method, std::string_view pattern)
    {
        return remove_regex(method, {}, pattern, {});
    }

    bool remove_regex(
        std::string_view method,
        std::string_view prefix,
        std::string_view pattern,
        std::string_view suffix
    )
    {
        check_method(method);
        return remove_pattern(method, {pattern, true, prefix, suffix});
    }

    /// Compile an RE2 expression once and match it against the entire path without the query.
    template <class Function>
    router& add_regex(std::string method, std::string_view pattern, Function&& function)
    {
        return add_regex(std::move(method), {}, pattern, {}, std::forward<Function>(function));
    }

    template <class Function>
    router& get_regex(std::string_view pattern, Function&& function)
    {
        return add_regex("GET", pattern, std::forward<Function>(function));
    }

    /// Match the literal ends first. Only the remaining bytes are input to RE2.
    template <class Function>
    router& add_regex(
        std::string method,
        std::string_view prefix,
        std::string_view pattern,
        std::string_view suffix,
        Function&& function
    )
    {
        check_method(method);
        return add_pattern(
            std::move(method),
            {pattern, true, prefix, suffix},
            detail::adapt_handler(std::forward<Function>(function))
        );
    }

    template <class Function>
    router& get_regex(std::string_view prefix, std::string_view pattern, std::string_view suffix, Function&& function)
    {
        return add_regex("GET", prefix, pattern, suffix, std::forward<Function>(function));
    }
#endif

    /// Removes the mount at the given literal prefix, ignoring trailing slashes.
    bool unmount(std::string_view prefix);

    /// Match the longest literal prefix by whole segments when no registered path matches.
    /// The handler receives the full target for every method. Trailing slashes on the prefix are dropped.
    /// An invalid or duplicate prefix, parameter or wildcard syntax throws std::invalid_argument.
    template <class Function>
    router& mount(std::string prefix, Function&& function)
    {
        if (dynamic_)
        {
            update([&](router& r) { r.mount(std::move(prefix), std::forward<Function>(function)); });
            return *this;
        }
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
        if (reserved_pattern(prefix))
        {
            throw std::invalid_argument(
                "'{' and '}', and ':' or '*' at the start of a segment, are reserved in mount prefixes"
            );
        }
        while (prefix.size() > 1 && prefix.back() == '/')
        {
            prefix.pop_back();
        }
        if (!mounts_)
        {
            mounts_ = std::make_shared<std::vector<mount_entry>>();
        }
        for (const auto& entry : *mounts_)
        {
            if (entry.path == prefix)
            {
                throw std::invalid_argument("duplicate mount");
            }
        }
        if (mounts_.use_count() != 1)
        {
            mounts_ = std::make_shared<std::vector<mount_entry>>(*mounts_);
        }
        auto adapted = decorate(detail::adapt_handler(std::forward<Function>(function)));
        if (adapted && detail::handler_access::get(adapted)->streams())
        {
            stream_lengths_ = all_lengths;
        }
        mounts_->push_back({std::move(prefix), std::move(adapted)});
        return *this;
    }

private:
    [[nodiscard]] const detail::streaming_function* stream_in_host(const request& incoming) const
    {
        if (!stream_lengths_)
        {
            return nullptr;
        }
        const auto path = stream_path(incoming);
        if ((stream_lengths_ & stream_bit(path)) != 0)
        {
            if (const auto* selected = select(incoming, path))
            {
                return detail::select_stream(*selected, incoming);
            }
        }
        return nullptr;
    }

    const handler* select(
        const request& incoming,
        std::string_view path,
        std::span<const route_entry>* other_methods = nullptr,
        request* bind = nullptr,
        detail::handler_base::route_key* exact = nullptr
    ) const
    {
        std::span<const route_entry> methods;
        std::string_view literal;
        if (routes_)
        {
            if (routes_->size() == 1)
            {
                const auto& only = *routes_->begin();
                if (only.first == path)
                {
                    methods = only.second;
                    literal = only.first;
                }
            }
            else if (const auto it = routes_->find(path); it != routes_->end())
            {
                methods = it->second;
                literal = it->first;
            }
        }
        if (methods.empty() && patterns_)
        {
            methods = match_pattern(path, bind);
        }
        const handler* get_fallback = nullptr;
        for (const auto& entry : methods)
        {
            if (entry.method == incoming.method)
            {
                if (exact && !literal.empty())
                {
                    *exact = {entry.method, literal};
                }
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
        if (!methods.empty() && methods.back().method.empty())
        {
            return &methods.back().handle;
        }
        if (other_methods)
        {
            *other_methods = methods;
        }
        if (methods.empty() && mounts_)
        {
            const mount_entry* match = nullptr;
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
    [[nodiscard]] const detail::streaming_function* stream_for(const request& incoming) const
    {
        if (hosts_)
        {
            const router* selected = nullptr;
            return select_host(incoming, selected) == 0 ? selected->stream_in_host(incoming) : nullptr;
        }
        return stream_in_host(incoming);
    }

public:
    /// Return the matching handler's response, automatic OPTIONS, 404, or 405 with Allow.
    task<response> operator()(request incoming) const
    {
        if (dynamic_) [[unlikely]]
        {
            return dispatch_dynamic(incoming);
        }
        return dispatch(incoming, false);
    }

private:
    // `borrowed`: the caller keeps this router alive until the task completes, as routing_handler's callers do.
    task<response> route_request(request& incoming, bool borrowed) const
    {
        std::span<const route_entry> methods;
        if (const auto* selected = select(incoming, incoming.path(), &methods, &incoming))
        {
            return detail::handler_access::run(*selected, incoming, borrowed);
        }
        return unmatched(methods, incoming, borrowed);
    }

    response default_response(unsigned status, std::span<const route_entry> methods) const;
    std::string allowed_methods(std::span<const route_entry> methods) const;
    task<response> unmatched(std::span<const route_entry> methods, request& incoming, bool borrowed) const;
};

namespace detail
{
/// A router.
class routing_handler final : public handler_base
{
public:
    explicit routing_handler(router routes)
        : handler_base(routes.stream_lengths_ != 0 || routes.hosts_)
        , routes_(std::move(routes))
    {
    }

    // Site tables can rule out a streaming match before selecting a host.
    // A dynamic table may gain a streaming path of any length after startup.
    [[nodiscard]] static std::uint64_t stream_lengths(const router& routes) noexcept
    {
        return routes.dynamic_ || routes.hosts_ ? router::all_lengths : routes.stream_lengths_;
    }

    [[nodiscard]] static bool may_stream(std::uint64_t lengths, const request& incoming)
    {
        if (!lengths || lengths == router::all_lengths)
        {
            return lengths != 0;
        }
        return (lengths & router::stream_bit(router::stream_path(incoming))) != 0;
    }

    task<response> call(request& incoming, bool borrowed) const override
    {
        return routes_.dispatch(incoming, borrowed);
    }

    const handler_base* resolve_buffered(
        request& incoming,
        std::optional<response>& immediate,
        route_hint* hint
    ) const override
    {
        // A live mount might have pinned an inner table, not this router.
        return incoming.route_snapshot ? this : resolve_table(this, routes_, incoming, immediate, hint);
    }

    static const handler_base* resolve_table(
        const handler_base* owner,
        const router& routes,
        request& incoming,
        std::optional<response>& immediate,
        route_hint* hint
    )
    {
        if (!routes.dynamic_ && !routes.hosts_)
        {
            std::span<const router::route_entry> methods;
            route_key key;
            auto* exact = hint && hint->exact ? &key : nullptr;
            if (const auto* selected = routes.select(incoming, incoming.path(), &methods, &incoming, exact))
            {
                // Only remember a direct, synchronous callback of this
                // immutable table. Wrappers still run for every request.
                if (hint && !incoming.matched_path && (!hint->exact || !key.method.empty()))
                {
                    if (const auto* leaf = handler_access::get(*selected); leaf && leaf->reads_request_sync)
                    {
                        // Publish the key and callback together. A miss or an
                        // asynchronous route must not re-key the old callback.
                        if (hint->exact)
                        {
                            *hint->exact = key;
                        }
                        hint->router = owner;
                        hint->direct = leaf;
                        return leaf;
                    }
                }
                return handler_access::resolve(*selected, incoming, immediate);
            }
            // A miss (including a regex miss) should not repeat selection or start a child task.
            const auto status = routes.fallback_status(methods, incoming.method);
            if (!routes.error_handler(status))
            {
                immediate = routes.default_response(status, methods);
                return nullptr;
            }
        }
        return owner;
    }

    [[nodiscard]] const streaming_function* stream_for(const request& incoming) const override
    {
        return routes_.stream_for(incoming);
    }

    [[nodiscard]] unsigned authority_status(const request& incoming) const override
    {
        if (!routes_.hosts_)
        {
            return 0;
        }
        const router* selected = nullptr;
        return routes_.select_host(incoming, selected);
    }

private:
    router routes_;
};

inline const handler_base* handler_access::get(const handler& handle) noexcept
{
    return handle.impl_.get();
}

inline task<response> handler_access::run(const handler& handle, request& incoming, bool borrowed)
{
    return handle.impl_ ? handle.impl_->call(incoming, borrowed) : empty_handler();
}

inline handler handler_access::make(std::shared_ptr<const handler_base> implementation) noexcept
{
    handler result;
    result.impl_ = std::move(implementation);
    return result;
}

inline unsigned route_authority_status(const handler& handle, const request& incoming)
{
    const auto* implementation = handler_access::get(handle);
    return implementation ? implementation->authority_status(incoming) : 0;
}

inline const streaming_function* select_stream(const handler& handle, const request& incoming)
{
    const auto* implementation = handler_access::get(handle);
    return implementation ? implementation->stream_for(incoming) : nullptr;
}
} // namespace detail

template <class Function>
requires detail::handler_source<Function>
handler::handler(Function&& function)
{
    using owned_type = std::decay_t<Function>;
    if constexpr (std::is_same_v<owned_type, router>)
    {
        impl_ = function.dynamic_ ? function.dynamic_handler()
                                  : std::make_shared<detail::routing_handler>(std::forward<Function>(function));
    }
    else if constexpr (std::is_same_v<owned_type, detail::streaming_route>)
    {
        impl_ = std::make_shared<detail::stream_handler>(std::forward<Function>(function));
    }
    else if constexpr (detail::handler_service<owned_type>)
    {
        impl_ = std::as_const(function).as_handler().impl_;
    }
    else if constexpr (detail::streaming_callable<owned_type>)
    {
        auto owned = std::make_shared<owned_type>(std::forward<Function>(function));
        impl_ = std::make_shared<detail::stream_handler>(detail::streaming_route{
            [owned = std::move(owned)](request incoming, body_reader& reader, body_writer& writer)
            { return detail::invoke_shared_stream(owned, std::move(incoming), reader, writer); }
        });
    }
    else
    {
        static_assert(detail::check_handler<Function>());
        if constexpr (detail::adaptable_handler<Function>())
        {
            impl_ = std::make_shared<detail::buffered_handler<owned_type>>(std::forward<Function>(function));
        }
    }
}
} // namespace pace::http
