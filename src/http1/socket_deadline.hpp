#pragma once

#include <pace/net/tcp.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/drain.hpp"

#include <memory>
#include <variant>

namespace pace::http1
{
// All children spawned by a listener group inherit one cancellation
// token and run on its reactor. Keep one registration for that group.
// The signal is distinct from graceful drain, which only closes idle peers.
struct socket_cancellations
{
    http::drain_signal sockets;
    cancellation_token parent;
    io_context::cancellation_handle registration;

    static socket_cancellations& attach(task_group& group)
    {
        auto& owner = *group.own(std::make_unique<socket_cancellations>());
        owner.parent = group.token();
        owner.registration =
            this_context().on_cancel(owner.parent, [&owner](std::error_code) { owner.sockets.request(); });
        return owner;
    }
};

// One connection coroutine drives one TCP operation at a time. Its cancellation
// registration follows the socket currently in use (downstream or leased upstream).
// Only socket I/O is bound here. Handlers, dialing and interim-head callbacks
// retain their own cancellation scopes.
class socket_deadline
{
    struct interrupt
    {
        socket_deadline& scope;

        void operator()() const
        {
            if (scope.active_)
            {
                scope.active_->close();
            }
        }
    };

    using group_watch = http::drain_signal::subscription<interrupt>;

public:
    // The enclosing session owns this token and outlives its socket watch.
    socket_deadline(io_context&, const cancellation_token&&, socket_cancellations* = nullptr) = delete;

    socket_deadline(io_context& io, const cancellation_token& parent, socket_cancellations* shared = nullptr)
        : parent_(parent)
    {
        if (shared)
        {
            parent_.throw_if_cancelled();
            registration_.emplace<group_watch>(&shared->sockets, interrupt{*this});
        }
        else if (parent_.can_be_cancelled())
        {
            registration_.emplace<io_context::cancellation_handle>(
                io.on_cancel(parent_, [this](std::error_code) { interrupt{*this}(); })
            );
        }
    }

    socket_deadline(const socket_deadline&) = delete;
    socket_deadline& operator=(const socket_deadline&) = delete;
    ~socket_deadline() = default;

    template <class T>
    class operation : public task<T>::awaiter
    {
        using base = task<T>::awaiter;

    public:
        operation(socket_deadline& scope, task<T>::handle_type handle) noexcept
            : base(handle)
            , scope_(scope)
        {
        }

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;

        ~operation()
        {
            scope_.active_ = nullptr;
        }

        T await_resume()
        {
            try
            {
                if constexpr (std::is_void_v<T>)
                {
                    base::await_resume();
                    scope_.check();
                }
                else
                {
                    auto value = base::await_resume();
                    scope_.check();
                    return value;
                }
            }
            catch (const std::system_error&)
            {
                scope_.check();
                throw;
            }
        }

    private:
        socket_deadline& scope_;
    };

    template <class T>
    operation<T> run(tcp::stream& socket, task<T> work, deadline expires = {})
    {
        watch(socket, expires);
        return operation<T>(*this, task_access::bind(std::move(work), {}).release());
    }

    // A native operation in the connection frame already has this socket's
    // cancellation registration. Pass an untyped continuation so it does not
    // subscribe a second time to the enclosing task's token.
    template <class Native>
    class posted
    {
    public:
        posted(socket_deadline& scope, tcp::stream& socket, Native& work, deadline expires = {})
            : scope_(scope)
            , work_(work)
        {
            scope_.watch(socket, expires);
        }

        posted(const posted&) = delete;
        posted& operator=(const posted&) = delete;

        ~posted()
        {
            scope_.active_ = nullptr;
        }

        bool await_ready() const noexcept
        {
            return work_.await_ready();
        }

        bool await_suspend(std::coroutine_handle<> waiting)
        {
            return work_.await_suspend(waiting);
        }

        auto await_resume()
        {
            const auto result = work_.await_resume();
            scope_.check();
            return result;
        }

    private:
        socket_deadline& scope_;
        Native& work_;
    };

    // A relay alternates sockets inside one operation. Check the preceding phase before replacing its deadline.
    void watch(tcp::stream& socket, deadline expires)
    {
        if (active_)
        {
            check();
        }
        const auto end = earlier(parent_.expires(), expires);
        if (!timer_ && end.time() != deadline::clock::time_point::max())
        {
            timer_ = std::make_unique<socket_timer>();
        }
        parent_.throw_if_cancelled();
        if (timer_)
        {
            timer_->end = end;
            check_timeout();
            if (end.time() < timer_->armed_at)
            {
                arm(socket.context());
            }
        }
        active_ = &socket;
    }

private:
    void check() const
    {
        parent_.throw_if_cancelled();
        if (timer_)
        {
            check_timeout();
        }
    }

    void check_timeout() const
    {
        if (timer_->end.expired())
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP socket deadline expired");
        }
    }

    void arm(io_context& io)
    {
        timer_->armed_at = timer_->end.time();
        timer_->handle = io.call_at(
            timer_->armed_at,
            [this]
            {
                timer_->armed_at = deadline::clock::time_point::max();
                if (active_ && timer_->end.time() < timer_->armed_at)
                {
                    if (timer_->end.expired())
                    {
                        active_->close();
                    }
                    else
                    {
                        arm(active_->context());
                    }
                }
            }
        );
    }

    // Normal server phases already own a deadline. Only operations
    // with a second, finite budget (such as a proxy lease) need this timer.
    struct socket_timer
    {
        deadline end;
        deadline::clock::time_point armed_at = deadline::clock::time_point::max();
        io_context::timer_handle handle;
    };

    const cancellation_token& parent_;
    tcp::stream* active_ = nullptr;
    std::unique_ptr<socket_timer> timer_;
    std::variant<io_context::cancellation_handle, group_watch> registration_;
};
} // namespace pace::http1
