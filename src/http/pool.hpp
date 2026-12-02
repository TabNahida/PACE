#pragma once
#include <pace/http/types.hpp>
#include <pace/runtime/channel.hpp>

#include <list>

namespace pace::http
{
struct pool_request
{
    request outgoing;
    channel<response> reply;
    std::exception_ptr failure;
    bool submitted = false, done = false, abandoned = false;

    pool_request(io_context& io, request message)
        : outgoing(std::move(message))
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
            failure = std::current_exception();
            done = true;
            reply.close();
        }
        return true;
    }

    void complete(response message)
    {
        done = true;
        reply.try_send(std::move(message));
    }
};

// Shared by the caller and the connection's sole driver. Jobs are registered before DNS/handshake,
// so calls arriving during connection establishment can share the first connection.
struct pool_connection
{
    io_context& io;
    std::string authority;
    std::list<std::shared_ptr<pool_request>> jobs;
    cancellation_source stop;
    std::function<void()> wake;
    channel<bool> available;
    std::size_t issued = 0;
    bool retired = false;
    bool closing = false;

    pool_connection(io_context& context, std::string name)
        : io(context)
        , authority(std::move(name))
        , available(io, 1)
    {
    }

    void prune()
    {
        jobs.remove_if([](const auto& job) { return job->done || (job->abandoned && !job->submitted); });
        if (!jobs.empty() && std::all_of(jobs.begin(), jobs.end(), [](const auto& job) { return job->abandoned; }))
        {
            cancel();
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
        available.try_send(true);
        if (wake)
        {
            wake();
        }
    }
};
} // namespace pace::http
