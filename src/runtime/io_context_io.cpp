// Readiness waits on sockets and handles, and their cancellation.
#include "runtime/io_context_state.hpp"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace pace
{
namespace
{
void close_native_socket(native_socket_type fd) noexcept
{
#ifdef _WIN32
    ::closesocket(fd);
#else
    ::close(fd);
#endif
}
} // namespace

socket_io::~socket_io()
{
    if (opcode == socket_opcode::accept && result.supported && !result.error)
    {
        close_native_socket(result.value);
    }
}

bool socket_io::submit(std::coroutine_handle<> waiting)
{
    check_affinity(&context);
    if (context.stopped())
    {
        result = {.error = cancelled()};
        return false;
    }

    auto& state = *context.impl_;
    const auto slot = state.register_operation(*this);
    result.supported = false;
    bool submitted;
    try
    {
        submitted = state.poller.submit(*this);
    }
    catch (...)
    {
        state.retire_operation(slot);
        throw;
    }
    if (!submitted)
    {
        state.retire_operation(slot);
        return false;
    }
    continuation = waiting;
    pending = true;
    return true;
}

void socket_io::cancel(std::error_code error) noexcept
{
    if (pending && !cancelled_with)
    {
        cancelled_with = error;
        context.impl_->poller.cancel(*this);
    }
}

void socket_io::complete(socket_io_result outcome) noexcept
{
    auto& state = *context.impl_;
    const auto [first, last] = state.socket_operations.equal_range(fd);
    auto slot = std::find_if(first, last, [this](const auto& entry) { return entry.second == this; });
    state.retire_operation(slot);
    pending = false;
    registration.cancel();

    if (cancelled_with)
    {
        if (opcode == socket_opcode::accept && !outcome.error && outcome.supported)
        {
            close_native_socket(outcome.value);
        }
        outcome = {.error = cancelled_with};
    }
    if (closing && !state.socket_operations.contains(fd))
    {
        close_native_socket(fd);
    }
    result = outcome;
    if (state.socket_ready_tail)
    {
        state.socket_ready_tail->next_ready = this;
    }
    else
    {
        state.socket_ready_head = this;
    }
    state.socket_ready_tail = this;
}

bool socket_completion_access::enabled(const io_context& io, [[maybe_unused]] bool adopted) noexcept
{
#if defined(_WIN32)
    // The caller can configure an adopted handle to suppress completion packets on immediate success.
    if (adopted)
    {
        return false;
    }
#endif
    return io.impl_->completion_io && active_context == &io;
}

void socket_completion_access::close(io_context& io, native_socket_type fd) noexcept
{
    io.release_socket(fd);
    if (!io.impl_->completion_io)
    {
        close_native_socket(fd);
        return;
    }
    const auto [first, last] = io.impl_->socket_operations.equal_range(fd);
    if (first == last)
    {
        close_native_socket(fd);
        return;
    }
    for (auto it = first; it != last; ++it)
    {
        it->second->closing = true;
    }
}

bool io_context::io_awaiter::await_ready() noexcept
{
    if (context.stopped())
    {
        error = cancelled();
        return true;
    }
    return false;
}

std::error_code io_context::io_awaiter::resume_error() noexcept
{
    if (token.can_be_cancelled())
    {
        registration.cancel();
        if (auto reason = token.error())
        {
            return reason;
        }
    }
    return !error && context.stopped() ? cancelled() : error;
}

void io_context::io_awaiter::await_resume()
{
    if (auto reason = resume_error())
    {
        throw std::system_error(reason);
    }
}

bool io_context::arm(io_awaiter& operation, std::coroutine_handle<> handle)
{
    profiling::scope timing(profiling::stage::io_arm);
    check_affinity(this);
    if (stopped())
    {
        operation.error = cancelled();
        return false;
    }
    if (operation.fd == invalid_socket)
    {
        operation.error = std::make_error_code(std::errc::bad_file_descriptor);
        return false;
    }
    auto& p = *impl_;
    auto token_it = p.tokens.find(operation.fd);
    const bool inserted = token_it == p.tokens.end();
    std::uint64_t token;
    if (inserted)
    {
        token = p.add_descriptor(operation.fd);
        try
        {
            p.tokens.emplace(operation.fd, token);
        }
        catch (...)
        {
            p.erase_descriptor(token);
            throw;
        }
    }
    else
    {
        token = token_it->second;
    }
    auto& state = *p.find_descriptor(token);
    const bool read = !operation.writable || operation.either;
    const bool write = operation.writable || operation.either;
    if ((read && state.reader) || (write && state.writer))
    {
        throw std::logic_error("only one pending operation per descriptor direction is allowed");
    }
    operation.continuation = handle;
    if (read)
    {
        state.reader = &operation;
    }
    if (write)
    {
        state.writer = &operation;
    }
    ++p.waiting;
    // Only a socket PACE closes itself is known to be released before its number can be reused. A wait from the
    // public wait_* functions asks the backend every time, and so does the first owned wait that follows one.
    const bool force = !operation.owned || state.unverified;
    state.unverified = !operation.owned;
    try
    {
        p.update(state, token, force);
    }
    catch (...)
    {
        --p.waiting;
        // Nothing is known about the registration after a failed update: the next wait asks the backend again.
        state.unverified = true;
        if (read)
        {
            state.reader = nullptr;
        }
        if (write)
        {
            state.writer = nullptr;
        }
        if ((state.reader || state.writer) && p.poller.backend() == io_backend::kqueue)
        {
            // kqueue removes both filters on failure. Restore the opposite direction if it already had a waiter.
            try
            {
                p.update(state, token);
            }
            catch (const std::system_error& error)
            {
                p.finish(state, state.reader, error.code());
                p.finish(state, state.writer, error.code());
            }
            catch (const std::bad_alloc&)
            {
                const auto error = std::make_error_code(std::errc::not_enough_memory);
                p.finish(state, state.reader, error);
                p.finish(state, state.writer, error);
            }
        }
        if (inserted)
        {
            p.tokens.erase(operation.fd);
            p.erase_descriptor(token);
        }
        throw;
    }
    return true;
}

void io_context::cancel(native_socket_type fd) noexcept
{
    auto& p = *impl_;
    if (p.completion_io)
    {
        const auto [first, last] = p.socket_operations.equal_range(fd);
        for (auto it = first; it != last; ++it)
        {
            it->second->cancel(cancelled());
        }
    }
    const auto it = p.tokens.find(fd);
    if (it == p.tokens.end())
    {
        return;
    }
    auto& state = *p.find_descriptor(it->second);
    p.poller.remove(fd, state.interests ? poll_registration::present : poll_registration::absent);
    p.finish(state, state.reader, cancelled());
    p.finish(state, state.writer, cancelled());
    p.erase_descriptor(it->second);
    p.tokens.erase(it);
}

void io_context::release_socket(native_socket_type fd) noexcept
{
    cancel(fd);
    impl_->poller.forget(fd);
}

#ifdef _WIN32
// wait_handle: one thread-pool wait per operation. Its callback runs on a pool thread and posts the operation's key
// to the context, which wakes the poller on either backend (IOCP: a completion packet; WSAPoll: the loopback
// datagram). The pool's wait thread is the WSAPoll backend's helper thread, and IOCP needs no special packet key.
bool io_context::handle_awaiter::await_ready() noexcept
{
    if (context.stopped())
    {
        error = cancelled();
        return true;
    }
    return false;
}

void io_context::handle_awaiter::await_resume()
{
    if (token.can_be_cancelled())
    {
        registration.cancel();
        token.throw_if_cancelled();
    }
    if (error)
    {
        throw std::system_error(error);
    }
    if (context.stopped())
    {
        throw std::system_error(cancelled());
    }
}

void CALLBACK
io_context::implementation::handle_signaled(PTP_CALLBACK_INSTANCE, PVOID parameter, PTP_WAIT, TP_WAIT_RESULT) noexcept
{
    // The operation stays alive while its wait exists: completion and cancellation both wait for this callback to
    // return before the reactor resumes the coroutine. Copy what is needed before posting.
    const auto& operation = *static_cast<const handle_awaiter*>(parameter);
    auto& io = operation.context;
    const auto id = operation.id;
    try
    {
        io.post([&io, id] { io.impl_->complete_handle_wait(id); });
    }
    catch (...)
    {
        // Stopped: shutdown cancels the wait. Out of memory: the wait stays pending until it is cancelled.
    }
}

void io_context::implementation::complete_handle_wait(std::uint64_t id)
{
    const auto it = handle_waits.find(id);
    if (it == handle_waits.end())
    {
        return;
    }
    auto& operation = *it->second;
    handle_waits.erase(it);
    auto* wait = static_cast<PTP_WAIT>(std::exchange(operation.wait, nullptr));
    // The callback that posted this may still be returning from post(); let it finish before the frame resumes.
    WaitForThreadpoolWaitCallbacks(wait, FALSE);
    CloseThreadpoolWait(wait);
    ready.push_back(operation.continuation);
}

void io_context::implementation::cancel_handle_wait(handle_awaiter& operation, std::error_code error, bool resume)
{
    const auto it = handle_waits.find(operation.id);
    if (it == handle_waits.end() || it->second != &operation)
    {
        return;
    }
    handle_waits.erase(it);
    auto* wait = static_cast<PTP_WAIT>(std::exchange(operation.wait, nullptr));
    // Stop new callbacks, drop a queued one and wait for a running one. A callback that already posted the key
    // finds it gone and does nothing.
    SetThreadpoolWait(wait, nullptr, nullptr);
    WaitForThreadpoolWaitCallbacks(wait, TRUE);
    CloseThreadpoolWait(wait);
    operation.error = error;
    if (resume)
    {
        ready.push_back(operation.continuation);
    }
}

bool io_context::arm(handle_awaiter& operation, std::coroutine_handle<> handle)
{
    check_affinity(this);
    if (stopped())
    {
        operation.error = cancelled();
        return false;
    }
    if (!operation.object || operation.object == INVALID_HANDLE_VALUE)
    {
        operation.error = std::make_error_code(std::errc::bad_file_descriptor);
        return false;
    }
    auto& p = *impl_;
    if (p.next_handle_wait == UINT64_MAX)
    {
        throw std::overflow_error("handle wait identity exhausted");
    }
    auto* wait = CreateThreadpoolWait(&implementation::handle_signaled, &operation, nullptr);
    if (!wait)
    {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "CreateThreadpoolWait");
    }
    operation.id = ++p.next_handle_wait;
    try
    {
        p.handle_waits.emplace(operation.id, &operation);
    }
    catch (...)
    {
        CloseThreadpoolWait(wait);
        throw;
    }
    operation.wait = wait;
    operation.continuation = handle;
    SetThreadpoolWait(wait, operation.object, nullptr);
    return true;
}

void io_context::cancel_wait(handle_awaiter& operation, std::error_code error)
{
    impl_->cancel_handle_wait(operation, error);
}
#endif
} // namespace pace
