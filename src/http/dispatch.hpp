#pragma once
#include <pace/runtime/operation.hpp>
#include "http/request_transport.hpp"
#include "http/stream_exchange.hpp"
#include "runtime/reactor_allocator.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace pace::http
{
inline void join_cookie_fields(header_map& headers)
{
    auto* first =
        std::find_if(headers.begin(), headers.end(), [](const auto& field) { return field.name == "cookie"; });
    if (first == headers.end())
    {
        return;
    }
    const auto* end = headers.end();
    for (auto* field = first + 1; field != end; ++field)
    {
        if (field->name == "cookie")
        {
            first->value.append("; ").append(field->value);
            first->never_index = first->never_index || field->never_index;
            field->name.clear();
        }
    }
    headers.erase_if([](const auto& field) { return field.name.empty(); });
}

// One reactor owns this queue. Handler tasks never access a protocol session or
// transport; connection exit cancels handlers and drains them before returning.
struct http_dispatch : std::enable_shared_from_this<http_dispatch>
{
    struct result
    {
        std::int64_t id;
        http::response response;
        std::exception_ptr error;
        std::size_t buffered_body = 0;
        bool cancelled = false;
        bool tunnel_transport_failure = false;
        bool malformed_capsule = false;
    };

    static constexpr auto no_slot = std::numeric_limits<std::size_t>::max();

    struct child_slot
    {
        std::int64_t id;
        std::size_t next_free;
        std::optional<cancellation_source> cancellation;
    };

    io_context& io;
    http::handler handle;
    std::size_t active = 0;
    // The protocol owner drains each batch before suspending. Retain the slots for the next batch.
    std::vector<result> completed;
    std::exception_ptr failure;
    std::function<void()> wake;
    bool open = true;
    cancellation_token parent;
    std::vector<child_slot> children;
    std::size_t free_slot = no_slot;
    std::coroutine_handle<> drain_waiter{};
    std::coroutine_handle<> waiter{};
    io_context::cancellation_handle parent_cancel;

    http_dispatch(io_context& context, http::handler handler, cancellation_token token)
        : io(context)
        , handle(std::move(handler))
        , parent(std::move(token))
        , parent_cancel(io.on_cancel(parent, [this](std::error_code reason) { cancel_children(reason); }))
    {
    }

    static void cancel_child(const cancellation_source& child, std::error_code reason) noexcept
    {
        if (reason == std::errc::timed_out)
        {
            child.request_timeout();
        }
        else
        {
            child.request_cancellation();
        }
    }

    void cancel_children(std::error_code reason) noexcept
    {
        for (const auto& child : children)
        {
            if (child.cancellation)
            {
                cancel_child(*child.cancellation, reason);
            }
        }
    }

    void close() noexcept
    {
        open = false;
        wake = {};
        completed.clear();
        parent_cancel.cancel();
        cancel_children(parent.error());
    }

    void child_finished(std::size_t slot)
    {
        auto& child = children[slot];
        child.cancellation.reset();
        child.next_free = std::exchange(free_slot, slot);
        if (--active == 0 && drain_waiter)
        {
            scheduler_access::schedule(io, std::exchange(drain_waiter, {}));
        }
    }

    struct drain_awaiter
    {
        http_dispatch& state;

        bool await_ready() const noexcept
        {
            return state.active == 0;
        }

        void await_suspend(std::coroutine_handle<> h)
        {
            state.drain_waiter = h;
        }

        void await_resume() const noexcept
        {
        }
    };

    static task<void> drain_impl(std::shared_ptr<http_dispatch> state)
    {
        co_await drain_awaiter{*state};
    }

    task<void> drain()
    {
        return task_access::bind(drain_impl(shared_from_this()), {});
    }

    // A transport EOF removes network readability as a useful wake source.
    // Keep one context-affine, RAII-unlinked waiter for handler completion.
    struct completion_awaiter
    {
        // The awaiting serve_impl frame owns dispatch throughout this await.
        http_dispatch* state;
        std::coroutine_handle<> continuation{};

        ~completion_awaiter()
        {
            if (state->waiter == continuation)
            {
                state->waiter = {};
            }
        }

        bool await_ready() const noexcept
        {
            return !state->completed.empty() || state->failure || !state->open || state->io.stopped();
        }

        io_context::cancellation_handle registration{};
        std::error_code error{};

        template <class P>
        void await_suspend(std::coroutine_handle<P> handle)
        {
            if constexpr (requires { handle.promise().cancellation; })
            {
                registration = state->io.on_cancel(
                    handle.promise().cancellation,
                    [this](std::error_code reason)
                    {
                        error = reason;
                        if (auto h = std::exchange(state->waiter, {}))
                        {
                            scheduler_access::schedule(state->io, h);
                        }
                    }
                );
            }
            if (state->waiter)
            {
                throw std::logic_error("another handler-completion waiter is pending");
            }
            continuation = handle;
            state->waiter = handle;
        }

        void await_resume()
        {
            registration.cancel();
            if (error)
            {
                throw std::system_error(error);
            }
            if (state->io.stopped() || !state->open)
            {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
            }
        }
    };

    completion_awaiter wait_completion()
    {
        return {this, {}};
    }

    void notify()
    {
        if (waiter)
        {
            const auto continuation = std::exchange(waiter, {});
            // Queue, never inline-resume, the protocol owner. yield's scheduling
            // path also accepts cancellation continuations after context.stop().
            io.yield().await_suspend(continuation);
        }
        if (wake)
        {
            wake();
        }
    }

    bool stream_activity = false;
    bool connect_tunnels = false;
    unsigned unsupported_extended_connect = 405;
    std::shared_ptr<const connection_info> connection{};

    std::shared_ptr<stream_exchange> select(
        const http::request& request,
        std::optional<std::size_t> limit,
        std::size_t buffered_limit
    )
    {
        const auto* route = detail::select_stream(handle, request);
        if (!route || (request.method == "CONNECT" && !connect_tunnels))
        {
            return {};
        }
        auto stream = std::allocate_shared<stream_exchange>(
            reactor_allocator<stream_exchange>{},
            io,
            *route,
            [this]
            {
                stream_activity = true;
                notify();
            },
            limit,
            parent.expires()
        );
        stream->multiplexed = connect_tunnels;
        stream->buffered_limit = buffered_limit;
        return stream;
    }

    void cancel(std::int64_t id)
    {
        for (const auto& child : children)
        {
            if (child.id == id && child.cancellation)
            {
                child.cancellation->request_cancellation();
                break;
            }
        }
    }

    std::size_t add_child(std::int64_t id, const cancellation_source& child)
    {
        if (free_slot == no_slot)
        {
            children.push_back({id, no_slot, child});
            return children.size() - 1;
        }
        const auto slot = free_slot;
        auto& entry = children[slot];
        free_slot = entry.next_free;
        entry.id = id;
        entry.cancellation.emplace(child);
        return slot;
    }

    void start(
        std::int64_t id,
        http::request&& request,
        std::shared_ptr<stream_exchange> stream,
        std::size_t buffered_body,
        bool start_inline = false
    )
    {
        auto child = stream ? stream->cancellation : cancellation_source(parent.expires());
        if (const auto reason = parent.error())
        {
            cancel_child(child, reason);
        }
        const auto slot = add_child(id, child);
        ++active;
        try
        {
            auto handler = invoke(shared_from_this(), id, std::move(request), std::move(stream), buffered_body, slot);
            auto bound = task_access::bind(std::move(handler), child.token());
            if (start_inline)
            {
                scheduler_access::start_inline(io, std::move(bound));
            }
            else
            {
                io.spawn(std::move(bound));
            }
        }
        catch (...)
        {
            child_finished(slot);
            throw;
        }
    }

    static task<void> invoke(
        std::shared_ptr<http_dispatch> self,
        std::int64_t id,
        http::request request,
        std::shared_ptr<stream_exchange> stream,
        std::size_t buffered_body,
        std::size_t slot
    )
    {
        // A connection may close while this task is still queued to start.
        if (!self->open)
        {
            self->child_finished(slot);
            co_return;
        }
        result finished{id, {.content_type = {}}, {}, buffered_body};
        try
        {
            const auto token = co_await this_task::cancellation();
            token.throw_if_cancelled();
            if (request.method == "CONNECT" && !stream)
            {
                const auto status = detail::route_authority_status(self->handle, request);
                finished.response = {
                    .status = status                             ? status
                              : request.connect_protocol.empty() ? 405
                                                                 : self->unsupported_extended_connect,
                    .body = {}
                };
            }
            else if (stream)
            {
                co_await stream->invoke(std::move(request));
            }
            else if (const auto* impl = detail::handler_access::get(self->handle); impl && impl->start_async)
            {
                finished.response = co_await impl->start_async(*impl, std::move(request));
                // A task explicitly bound by its factory may have a different token.
                token.throw_if_cancelled();
            }
            else
            {
                // `self` keeps the handler alive until the response is back.
                finished.response = co_await detail::handler_access::run(self->handle, request, true);
            }
        }
        catch (const capsule_error&)
        {
            finished.error = std::current_exception();
            finished.malformed_capsule = true;
        }
        catch (const std::system_error& error)
        {
            if (error.code() == std::errc::operation_canceled)
            {
                finished.error = std::current_exception();
                finished.cancelled = true;
            }
            else
            {
                if (stream && stream->tunneled)
                {
                    finished.error = std::current_exception();
                    finished.tunnel_transport_failure = true;
                }
                finished.response = {.status = 500, .body = "Internal Server Error\n"};
            }
        }
        catch (...)
        {
            finished.response = {.status = 500, .body = "Internal Server Error\n"};
        }
        if (stream && !stream->finished)
        {
            finished.response = {.status = 500};
            if (!finished.error)
            {
                finished.error = std::make_exception_ptr(protocol_error("streamed response interrupted"));
            }
        }
        self->child_finished(slot);
        if (!self->open)
        {
            co_return;
        }
        try
        {
            self->completed.push_back(std::move(finished));
        }
        catch (...)
        {
            self->failure = std::current_exception();
        }
        // Completion only schedules the owner; it must not reenter nghttp from
        // inside an application coroutine or one of its I/O callbacks.
        self->notify();
    }
};

struct close_http_dispatch
{
    // This guard is nested inside the protocol owner's shared_ptr lifetime.
    http_dispatch& state;

    explicit close_http_dispatch(http_dispatch& owner) noexcept
        : state(owner)
    {
    }

    close_http_dispatch(const close_http_dispatch&) = delete;
    close_http_dispatch& operator=(const close_http_dispatch&) = delete;

    ~close_http_dispatch()
    {
        state.close();
    }
};
} // namespace pace::http
