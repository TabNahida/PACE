// async_mutex and async_event: FIFO waiters in the awaiting frames, resumed through the context's ready queue.
#include <pace/runtime/sync.hpp>
#include "runtime/io_context_state.hpp"

#include <cassert>
#include <stdexcept>

namespace pace
{
namespace
{
using phase = sync_access::phase;

std::error_code canceled() noexcept
{
    return std::make_error_code(std::errc::operation_canceled);
}

// The token's reason, or operation_canceled once the context stopped: a waiter handed the mutex or the signal
// before it was cancelled still fails when it resumes, as every runtime wait does.
std::error_code resume_error(const sync_access::waiter& entry, const io_context& owner) noexcept
{
    if (auto reason = entry.token.error())
    {
        return reason;
    }
    return owner.stopped() ? canceled() : std::error_code();
}
} // namespace

// The primitives are context-affine; the noexcept members check it in debug builds. A context that no thread runs
// passes: the object may be set up before run() and torn down after it, on any thread.
bool sync_access::on_owner(const io_context& owner) noexcept
{
    return io_context::current() == &owner || !owner.impl_->running.load(std::memory_order_acquire);
}

void sync_access::check(io_context& owner, const char* what)
{
    if (io_context::current() != &owner)
    {
        throw std::logic_error(what);
    }
    if (owner.stopped())
    {
        throw std::system_error(canceled());
    }
}

bool sync_access::arm(io_context& owner, waiter& entry, unique_function<void(std::error_code)> cancel)
{
    if (!entry.token.can_be_cancelled())
    {
        return true;
    }
    if (auto reason = entry.token.error())
    {
        entry.error = reason;
        entry.state = phase::finished;
        return false;
    }
    entry.registration = owner.on_cancel(entry.token, std::move(cancel));
    return true;
}

void sync_access::wake(io_context& owner, std::coroutine_handle<> handle) noexcept
{
    if (io_context::current() == &owner)
    {
        scheduler_access::schedule(owner, handle);
    }
}

async_mutex::~async_mutex()
{
    assert(sync_access::on_owner(*owner_));
    if (handed_)
    {
        handed_->state = phase::finished;
        handed_->error = canceled();
        handed_ = nullptr;
    }
    while (first_)
    {
        cancel(*first_, canceled());
    }
}

bool async_mutex::try_lock() noexcept
{
    assert(sync_access::on_owner(*owner_));
    if (locked_)
    {
        return false;
    }
    locked_ = true;
    return true;
}

void async_mutex::unlock() noexcept
{
    assert(sync_access::on_owner(*owner_));
    assert(locked_ && !handed_);
    if (!first_)
    {
        locked_ = false;
        return;
    }
    // Ownership passes now, so no later lock() can overtake the waiter before it runs.
    auto& next = *first_;
    unlink(next);
    next.registration.cancel();
    next.state = phase::granted;
    handed_ = &next;
    sync_access::wake(*owner_, next.continuation);
}

bool async_mutex::acquire()
{
    sync_access::check(*owner_, "async_mutex is used on its owning io_context only");
    return try_lock();
}

bool async_mutex::suspend(sync_access::waiter& entry, std::coroutine_handle<> handle)
{
    if (!watching_ && !entry.token.can_be_cancelled())
    {
        // A cancellable token's registration below also fires on stop. For waiters without one, one registration
        // per mutex, not per wait: the context's stop wakes every waiter.
        stop_ = remote_access::on_cancel_or_stop(
            *owner_,
            {},
            [this](std::error_code)
            {
                while (first_)
                {
                    cancel(*first_, canceled());
                }
            }
        );
        watching_ = true;
    }
    if (!sync_access::arm(*owner_, entry, [this, &entry](std::error_code reason) { cancel(entry, reason); }))
    {
        return false;
    }
    entry.continuation = handle;
    entry.previous = last_;
    entry.next = nullptr;
    (last_ ? last_->next : first_) = &entry;
    last_ = &entry;
    entry.state = phase::queued;
    return true;
}

void async_mutex::take(sync_access::waiter& entry)
{
    handed_ = nullptr;
    entry.state = phase::finished;
    if (auto reason = resume_error(entry, *owner_))
    {
        unlock();
        throw std::system_error(reason);
    }
}

void async_mutex::abandon(sync_access::waiter& entry) noexcept
{
    if (entry.state == phase::queued)
    {
        unlink(entry);
        entry.state = phase::finished;
        return;
    }
    handed_ = nullptr;
    entry.state = phase::finished;
    unlock();
}

void async_mutex::cancel(sync_access::waiter& entry, std::error_code reason) noexcept
{
    if (entry.state != phase::queued)
    {
        return;
    }
    unlink(entry);
    entry.registration.cancel();
    entry.state = phase::finished;
    entry.error = reason ? reason : canceled();
    sync_access::wake(*owner_, entry.continuation);
}

void async_mutex::unlink(sync_access::waiter& entry) noexcept
{
    (entry.previous ? entry.previous->next : first_) = entry.next;
    (entry.next ? entry.next->previous : last_) = entry.previous;
    entry.previous = nullptr;
    entry.next = nullptr;
}

async_event::~async_event()
{
    assert(sync_access::on_owner(*owner_));
    if (handed_)
    {
        handed_->state = phase::finished;
        handed_->error = canceled();
        handed_ = nullptr;
    }
    if (waiting_)
    {
        cancel(*waiting_, canceled());
    }
}

void async_event::set() noexcept
{
    assert(sync_access::on_owner(*owner_));
    if (!waiting_)
    {
        set_ = true;
        return;
    }
    auto& next = *waiting_;
    waiting_ = nullptr;
    next.registration.cancel();
    next.state = phase::granted;
    handed_ = &next;
    sync_access::wake(*owner_, next.continuation);
}

bool async_event::consume()
{
    sync_access::check(*owner_, "async_event is used on its owning io_context only");
    // A waiter that set() woke is still the event's one waiter until it runs.
    if (waiting_ || handed_)
    {
        throw std::logic_error("async_event already has a pending wait");
    }
    return std::exchange(set_, false);
}

bool async_event::suspend(sync_access::waiter& entry, std::coroutine_handle<> handle)
{
    if (!watching_ && !entry.token.can_be_cancelled())
    {
        stop_ = remote_access::on_cancel_or_stop(
            *owner_,
            {},
            [this](std::error_code)
            {
                if (waiting_)
                {
                    cancel(*waiting_, canceled());
                }
            }
        );
        watching_ = true;
    }
    if (!sync_access::arm(*owner_, entry, [this, &entry](std::error_code reason) { cancel(entry, reason); }))
    {
        return false;
    }
    entry.continuation = handle;
    entry.state = phase::queued;
    waiting_ = &entry;
    return true;
}

void async_event::take(sync_access::waiter& entry)
{
    handed_ = nullptr;
    entry.state = phase::finished;
    if (auto reason = resume_error(entry, *owner_))
    {
        // The signal is not lost: it goes to the next wait.
        set();
        throw std::system_error(reason);
    }
}

void async_event::abandon(sync_access::waiter& entry) noexcept
{
    if (entry.state == phase::queued)
    {
        waiting_ = nullptr;
        entry.state = phase::finished;
        return;
    }
    handed_ = nullptr;
    entry.state = phase::finished;
    set();
}

void async_event::cancel(sync_access::waiter& entry, std::error_code reason) noexcept
{
    if (entry.state != phase::queued)
    {
        return;
    }
    waiting_ = nullptr;
    entry.registration.cancel();
    entry.state = phase::finished;
    entry.error = reason ? reason : canceled();
    sync_access::wake(*owner_, entry.continuation);
}
} // namespace pace
