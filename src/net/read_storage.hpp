#pragma once

#include <pace/net/tcp.hpp>
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "runtime/socket_io.hpp"

#include <algorithm>
#include <climits>
#include <optional>

namespace pace::tcp
{
// Backing for an interruptible nonblocking receive. The caller supplies one worker spare for this exact size.
// Claim it only for the syscall and its result. A task waiting for readiness needs no storage.
struct stream::read_storage
{
    std::size_t size = 0;
    std::unique_ptr<std::byte[]>& spare;
    std::unique_ptr<std::byte[]>& data;

    // A final read may use only a prefix of the fixed-size allocation.
    std::size_t minimum_capacity = 0;

    std::span<std::byte> acquire()
    {
        if (!data)
        {
            data = spare ? std::move(spare)
                         : std::make_unique_for_overwrite<std::byte[]>(std::max(size, minimum_capacity));
        }
        return {data.get(), size};
    }

    void release() noexcept
    {
        if (data)
        {
            spare = std::move(data);
        }
    }
};

// Post into the caller's frame. The caller has checked the socket, consumed
// any PROXY preface and supplied a nonempty buffer. A rejected submission or
// a transient error falls back to the ordinary readiness path.
struct stream::posted_read
{
    stream& source;
    net::pending_operation guard;
    socket_io operation;

    posted_read(stream& socket, std::span<std::byte> buffer)
        : source(socket)
        , guard(socket.reading_, "another TCP read is pending")
        , operation{
              .context = *socket.context_,
              .fd = socket.fd_,
              .opcode = socket_opcode::receive,
              .data = buffer.data(),
              .size = static_cast<unsigned>(std::min<std::size_t>(buffer.size(), INT_MAX)),
              .prefetch = socket.prefetch_reads_,
          }
    {
    }

    bool await_ready() const noexcept
    {
        return operation.await_ready();
    }

    template <class Promise>
    bool await_suspend(std::coroutine_handle<Promise> waiting)
    {
        return operation.await_suspend(waiting);
    }

    socket_io_result await_resume() noexcept
    {
        auto result = operation.await_resume();
        if (result.supported)
        {
            if (!result.error)
            {
                source.read_may_be_ready_ = std::cmp_equal(result.value, operation.size);
            }
            else if (net::would_block(result.error.value()) || net::interrupted(result.error.value()))
            {
                result.supported = false;
            }
        }
        return result;
    }
};

struct read_hint
{
    using storage = stream::read_storage;

    static bool completion(const stream& socket) noexcept
    {
        return !socket.pending_proxy_policy_ && socket_completion_access::enabled(*socket.context_, socket.adopted_);
    }

    // A short receive on a readiness socket leaves the next read waiting.
    // A pending PROXY preface or an enabled completion backend must still
    // pass through the normal read operation.
    static bool needs_readiness(const stream& socket) noexcept
    {
        return !socket.read_may_be_ready_ && !socket.pending_proxy_policy_ && !completion(socket);
    }

    static net::pending_operation reserve_read(stream& socket)
    {
        if (auto error = net::socket_state(*socket.context_, socket.fd_))
        {
            throw std::system_error(error.code(), "TCP read_some");
        }
        return {socket.reading_, "another TCP read is pending"};
    }

    // Caller owns reserve_read and supplies nonempty storage after
    // readiness. A spurious wakeup releases the spare and returns nullopt.
    static std::optional<std::size_t> try_read(stream& socket, storage& scratch);

    static auto post(stream& socket, std::span<std::byte> buffer)
    {
        if (auto error = net::socket_state(*socket.context_, socket.fd_))
        {
            throw std::system_error(error.code(), "TCP read_some");
        }
        return stream::posted_read(socket, buffer);
    }

    static task<std::size_t> retry(stream& socket, std::span<std::byte> buffer)
    {
        return socket.read_interruptible(buffer);
    }

    static task<std::size_t> read(stream& socket, storage& scratch)
    {
        return socket.read_interruptible(scratch);
    }

    static task<std::size_t> receive(stream& socket, storage& scratch)
    {
        after_handoff(socket);
        return socket.read_interruptible(scratch);
    }

    // The consumer has yielded to a different connection since the last short read.
    // Try recv once when it requests more. The normal read path still waits on EAGAIN.
    static void after_handoff(stream& socket) noexcept
    {
        socket.read_may_be_ready_ = true;
    }
};
} // namespace pace::tcp
