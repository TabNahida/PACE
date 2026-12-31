#pragma once

#include <pace/net/tcp.hpp>

namespace pace::http1
{
// One connection coroutine drives one TCP operation at a time. Its cancellation
// registration follows the socket currently in use (downstream or leased upstream).
// Only socket I/O is bound here. Handlers, dialing and interim-head callbacks
// retain their own cancellation scopes.
class socket_deadline
{
public:
    // The enclosing session owns this token and outlives its socket watch.
    socket_deadline(io_context&, const cancellation_token&&) = delete;

    socket_deadline(io_context& io, const cancellation_token& parent)
        : io_(io)
        , parent_(parent)
    {
        if (parent_.can_be_cancelled())
        {
            registration_ = io_.on_cancel(
                parent_,
                [this](std::error_code)
                {
                    if (active_)
                    {
                        active_->close();
                    }
                }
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
        posted(socket_deadline& scope, tcp::stream& socket, Native& work)
            : scope_(scope)
            , work_(work)
        {
            scope_.watch(socket, {});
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
        end_ = earlier(parent_.expires(), expires);
        check();
        if (end_.time() < armed_at_)
        {
            arm();
        }
        active_ = &socket;
    }

private:
    void check() const
    {
        parent_.throw_if_cancelled();
        if (end_.expired())
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out), "HTTP socket deadline expired");
        }
    }

    void arm()
    {
        armed_at_ = end_.time();
        timer_ = io_.call_at(
            armed_at_,
            [this]
            {
                armed_at_ = deadline::clock::time_point::max();
                if (active_ && end_.time() < armed_at_)
                {
                    if (end_.expired())
                    {
                        active_->close();
                    }
                    else
                    {
                        arm();
                    }
                }
            }
        );
    }

    io_context& io_;
    const cancellation_token& parent_;
    tcp::stream* active_ = nullptr;
    deadline end_;
    deadline::clock::time_point armed_at_ = deadline::clock::time_point::max();
    io_context::timer_handle timer_;
    io_context::cancellation_handle registration_;
};
} // namespace pace::http1
