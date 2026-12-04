#pragma once
#include <pace/http/types.hpp>
#include <pace/runtime/channel.hpp>
#include "http/stream_exchange.hpp"

#include <list>

namespace pace::http
{
// An error scoped to a single peer stream. Other requests can keep using the connection.
class stream_failure : public protocol_error
{
public:
    using protocol_error::protocol_error;
};

struct pool_request
{
    request outgoing;
    std::string authority;
    channel<response> reply;
    std::optional<channel<response>> informational;
    std::exception_ptr failure;
    std::shared_ptr<stream_exchange> flow;
    std::optional<cancellation_source> upload;
    bool upload_stopped = false;
    bool response_started = false;
    bool submitted = false, done = false, abandoned = false, reschedule = false, http1_fallback = false;

    pool_request(io_context& io, request message, std::string name)
        : outgoing(std::move(message))
        , authority(std::move(name))
        , reply(io, 1)
    {
    }

    // Local validation fails this call before a stream is registered. Transport and
    // session errors propagate to the connection owner, which fails its outstanding jobs.
    template <class Submit>
    bool submit(Submit function)
    {
        try
        {
            if (!function())
            {
                return false;
            }
            submitted = true;
        }
        catch (const std::logic_error&)
        {
            fail(std::current_exception());
        }
        return true;
    }

    void refuse(std::exception_ptr error)
    {
        reschedule = !abandoned && !flow;
        fail(std::move(error));
    }

    bool report_informational(const response& metadata)
    {
        return !informational || informational->try_send(metadata) == send_status::sent;
    }

    task<void> deliver_informational(const response_head_handler& receive)
    {
        if (informational)
        {
            while (auto metadata = co_await informational->receive())
            {
                co_await receive(*metadata);
            }
        }
    }

    void finish_informational()
    {
        if (informational)
        {
            informational->close();
        }
    }

    void complete(response message)
    {
        done = true;
        finish_informational();
        // `reply` has one slot and a request completes once, so this never finds it full.
        (void)reply.try_send(std::move(message));
    }

    void fail(std::exception_ptr error)
    {
        failure = std::move(error);
        done = true;
        finish_informational();
        if (flow)
        {
            if (flow->tunneled && !flow->failure)
            {
                flow->failure = failure;
            }
            flow->close();
        }
        reply.close();
    }
};

// Shared by the caller and the connection's sole driver. Jobs are registered before DNS/handshake,
// so calls arriving during connection establishment can share the first connection.
struct pool_connection
{
    io_context& io;
    std::list<std::shared_ptr<pool_request>> jobs;
    cancellation_source stop;
    std::function<void()> wake;
    std::function<void(pool_connection&)> on_idle;
    std::function<void()> on_settings, on_capacity;
    std::optional<std::chrono::steady_clock::time_point> idle_since;
    io_context::timer_handle idle_timer;
    std::size_t issued = 0;
    std::size_t capacity = 1, request_limit = 1;
    std::size_t peer_capacity = 0;
    bool settings_ready = false, extended_connect = false;
    std::chrono::milliseconds close_timeout{100};
    bool serial_http1 = false, negotiating = false;
    bool drain_requested = false;
    bool retired = false;
    bool closing = false;

    explicit pool_connection(io_context& context)
        : io(context)
    {
    }

    void observe_settings(std::size_t limit, bool connect)
    {
        const auto previous_capacity = std::exchange(peer_capacity, std::min(capacity, limit));
        if (peer_capacity != previous_capacity && on_capacity)
        {
            on_capacity();
        }
        extended_connect = connect;
        if (!std::exchange(settings_ready, true) && on_settings)
        {
            on_settings();
        }
    }

    void prune()
    {
        jobs.remove_if([](const auto& job) { return job->done || (job->abandoned && !job->submitted); });
    }

    void refresh()
    {
        prune();
        if (jobs.empty() && on_idle)
        {
            on_idle(*this);
        }
    }

    void retire()
    {
        if (!std::exchange(retired, true) && on_capacity)
        {
            on_capacity();
        }
        for (const auto& job : jobs)
        {
            if (!job->submitted && !job->done && !job->abandoned)
            {
                job->reschedule = true;
                job->fail({});
            }
        }
    }

    void cancel()
    {
        retired = true;
        stop.request_cancellation();
    }

    void close()
    {
        retired = true;
        idle_timer.cancel();
        closing = true;
        if (std::any_of(jobs.begin(), jobs.end(), [](const auto& job) { return !job->done; }))
        {
            cancel();
        }
        else
        {
            notify();
        }
    }

    void notify()
    {
        if (wake)
        {
            wake();
        }
    }
};

struct reset_pool_wake
{
    pool_connection& pool;

    explicit reset_pool_wake(pool_connection& value)
        : pool(value)
    {
    }

    reset_pool_wake(const reset_pool_wake&) = delete;
    reset_pool_wake& operator=(const reset_pool_wake&) = delete;

    ~reset_pool_wake()
    {
        pool.wake = {};
    }
};
} // namespace pace::http
