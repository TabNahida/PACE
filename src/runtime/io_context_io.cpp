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
    state.socket_operations.insert(*this);
    result.supported = false;
    bool submitted;
    try
    {
        submitted = state.poller.submit(*this);
    }
    catch (...)
    {
        state.socket_operations.erase(*this);
        throw;
    }
    if (!submitted)
    {
        state.socket_operations.erase(*this);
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
    state.socket_operations.erase(*this);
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
    auto& batch = state.completions;
    if (batch.tail)
    {
        batch.tail->next = this;
    }
    else
    {
        batch.head = this;
        batch.pending = true;
    }
    batch.tail = this;
}

void io_context::implementation::completion_batch::dispatch()
{
    for (std::size_t i = 0; i < dispatch_limit && head; ++i)
    {
        auto* operation = head;
        head = std::exchange(operation->next, nullptr);
        if (!head)
        {
            tail = nullptr;
        }
        operation->continuation.resume();
    }
    if (count)
    {
        // Seal the batch before resuming. A writer cannot postpone itself
        // again from this loop. Ordinary yields still run in the next turn.
        const auto size = std::exchange(count, writers.size());
        for (std::size_t i = 0; i < size; ++i)
        {
            writers[i].resume();
        }
        count = 0;
    }
    pending = head != nullptr;
}

bool socket_completion_access::can_defer(const io_context& io) noexcept
{
    const auto& state = *io.impl_;
    const auto& batch = state.completions;
    return batch.count < batch.writers.size() && (!state.ready.empty() || batch.head);
}

bool socket_completion_access::defer(io_context& io, std::coroutine_handle<> continuation) noexcept
{
    if (!can_defer(io))
    {
        return false;
    }
    auto& batch = io.impl_->completions;
    batch.writers[batch.count++] = continuation;
    batch.pending = true;
    return true;
}

void socket_completion_access::close(io_context& io, native_socket_type fd) noexcept
{
    io.release_socket(fd);
    if (!io.impl_->completion_io)
    {
        close_native_socket(fd);
        return;
    }
    if (!io.impl_->socket_operations.contains(fd))
    {
        close_native_socket(fd);
        return;
    }
    io.impl_->socket_operations.for_each(fd, [](socket_io& operation) { operation.closing = true; });
}

bool io_context::arm(io_awaiter& operation, std::coroutine_handle<> handle)
{
    return arm(static_cast<readiness_operation&>(operation), handle);
}

bool io_context::arm(readiness_operation& operation, std::coroutine_handle<> handle)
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
    auto* const known = p.tokens.find(operation.fd);
    const bool inserted = !known;
    std::uint64_t token;
    if (inserted)
    {
        token = p.add_descriptor(operation.fd);
        try
        {
            p.tokens.slot(operation.fd) = token;
        }
        catch (...)
        {
            p.erase_descriptor(token);
            throw;
        }
    }
    else
    {
        token = *known;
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
        state.deferred_read = false;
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

void socket_completion_access::interrupt_reader(io_context& io, native_socket_type fd) noexcept
{
    auto& p = *io.impl_;
    if (p.persistent_interests && p.poller.backend() == io_backend::epoll)
    {
        if (const auto* token = p.tokens.find(fd))
        {
            auto& state = *p.find_descriptor(*token);
            if (!state.unverified && !state.writer && state.interests == 1 && (!state.reader || state.reader->owned))
            {
                // This wake only makes the pump revisit its output. Keep the
                // level-triggered read watch and its generation for the next wait.
                // A readiness event may already have queued the same continuation.
                p.finish(state, state.reader, cancelled());
                return;
            }
        }
    }
    io.cancel(fd);
}

void io_context::cancel(native_socket_type fd) noexcept
{
    auto& p = *impl_;
    if (p.completion_io)
    {
        p.socket_operations.for_each(fd, [](socket_io& operation) { operation.cancel(cancelled()); });
    }
    auto* const known = p.tokens.find(fd);
    if (!known)
    {
        return;
    }
    const auto token = *known;
    auto& state = *p.find_descriptor(token);
    p.poller.remove(fd, state.interests ? poll_registration::present : poll_registration::absent);
    p.finish(state, state.reader, cancelled());
    p.finish(state, state.writer, cancelled());
    p.erase_descriptor(token);
    p.tokens.erase(fd);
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
        throw std::system_error(error.code());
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
