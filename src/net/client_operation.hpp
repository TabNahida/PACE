#pragma once

#include <pace/net/client_options.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/runtime/blocking.hpp>

namespace pace::net
{
// Async client calls run on the running context and inherit its operation boundary.
template <class T>
task<T> client_operation(const client_options& options, task<T> work)
{
    if (options.context && options.context != &this_context())
    {
        throw std::logic_error("client operation must run on its selected io_context");
    }
    return work;
}

// Blocking client calls own a fresh context; blocking_call's options bound them.
inline void require_fresh_context(const client_options& options)
{
    if (options.context)
    {
        throw std::invalid_argument("blocking clients use a fresh io_context");
    }
}

template <class Stream>
task<std::vector<std::byte>> exchange_bytes(
    task<Stream> connection,
    std::vector<std::byte> request,
    std::size_t reply_size,
    std::size_t maximum
)
{
    if (reply_size > maximum)
    {
        throw std::length_error("stream reply exceeds maximum");
    }
    auto stream = co_await std::move(connection);
    co_await pace::write(stream, std::move(request));
    auto reply = co_await pace::read_exact(stream, reply_size, maximum);
    co_await stream.close_gracefully();
    co_return reply;
}
} // namespace pace::net
